#include "ArpControls.h"
#include "GuiVstRack.h"
#include <algorithm>
#include <cmath>

using namespace gui;
using namespace midi;
using namespace engine;

bool ArpControls::Target::Same(const Target& other) const
{
	return Id == other.Id && Bus.lock() == other.Bus.lock() && Take.lock() == other.Take.lock()
		&& Stream.lock() == other.Stream.lock() && !Stream.expired();
}

bool ArpControls::Target::Frozen() const
{
	auto bus = Bus.lock();
	auto take = Take.lock();
	auto stream = Stream.lock();
	return !bus || !take || !stream || take->ArpFrozen(*stream);
}

bool ArpControls::Target::Apply(const Pattern& value) const
{
	auto bus = Bus.lock();
	auto take = Take.lock();
	auto stream = Stream.lock();
	return bus && take && stream && !bus->MembershipRemoving() && !bus->IsRemote() && !take->IsReplacementMuted()
		&& std::ranges::count(bus->GetLoopTakes(), take) && !Frozen() && take->PublishArp(stream, value);
}

void ArpControls::Refresh(const Stations& stations)
{
	_rows.clear();
	_latest.clear();
	_recording.clear();
	// During confirmation the picker belongs to the pinned close group.
	// A later recording on another keyboard only affects the next Quick press.
	const auto pinned = Active() && _target && _target->Closing ? _target->Close : 0ull;
	std::uint64_t latest = 0;
	for (const auto& bus : stations)
	{
		if (!bus || bus->MembershipRemoving() || bus->IsRemote()) continue;
		unsigned number = 0;
		for (const auto& take : bus->GetLoopTakes())
		{
			++number;
			if (!take || take->IsReplacementMuted()) continue;
			for (const auto& row : take->ArpStreams())
			{
				if (!row.Closing && !take->HasSettledPlayback())
				{
					_recording.push_back(row.Device);
					continue;
				}
				if (!row.Closing && !row.Attack && !row.Loop->HasMusicalAttack()) continue;
				const auto channel = std::to_string(row.Channel + 1);
				auto label = bus->Name() + " / Take " + std::to_string(number) + " / " + row.Device + " ch " + channel;
				if (row.Loop->ArpTooDense() || row.Loop->ArpRateOverflow()) label += "  Try a coarser Take DIV";
				Target target{bus, take, row.Loop, bus->Id() + "/" + take->Id() + "/" + row.Loop->Id(),
					row.Device, label, row.Channel, row.Close, row.Closing, row.Attack.has_value(), row.Attack.value_or(0)};
				if (!row.Closing && row.Loop->HasMusicalAttack()) _rows.push_back(target);
				if ((pinned && row.Close != pinned) || !row.Close || (!row.Attack && !row.Closing) || row.Close < latest) continue;
				if (row.Close > latest) { _latest.clear(); latest = row.Close; }
				_latest.push_back(target);
			}
		}
	}
	_groupClosing = std::ranges::any_of(_latest, &Target::Closing);
	if (_groupClosing) for (auto& row : _latest) row.Closing = true;
	// Empty armed siblings cannot outvote musical attacks. If nothing has
	// drained yet, allow one unambiguous device to buffer a provisional lesson.
	if (std::ranges::any_of(_latest, &Target::Played))
		std::erase_if(_latest, [](const Target& t) { return !t.Played; });
	else if (!_latest.empty() && std::ranges::all_of(_latest, [&](const Target& t) {
		return t.Closing && t.Take.lock() == _latest.front().Take.lock() && t.Device == _latest.front().Device;
	})) _latest.resize(1);
}

std::shared_ptr<ArpInput> ArpControls::Input(const Target& row) const
{
	for (const auto& [name, port] : _ports)
		if (name == (_device.empty() ? row.Device : _device)) return port;
	return {};
}

bool ArpControls::Active() const
{
	return _input && (_input->State() == Port::Learning || _input->State() == Port::Finished);
}

void ArpControls::Disarm()
{
	if (_input) _input->Cancel();
	Reservation->Port.reset();
	_input.reset();
	_target.reset();
	_replace.reset();
	_lesson = {};
	_flash.reset();
}

void ArpControls::Cancel(std::string reason)
{
	Disarm();
	_picker = _list = false;
	_feedback = std::move(reason);
}

void ArpControls::Reset(bool session)
{
	Cancel();
	for (auto& [name, port] : _ports) { port->Controller.store(128); port->Cancel(); }
	_ports.clear();
	_hits.clear();
	if (session) _edits.clear();
	_rows.clear();
	_latest.clear();
	_pressed = _keyHeld = _back = _escape = false;
	_filter.reset();
}

void ArpControls::Context(bool modal, bool editor)
{
	_modal = modal;
	_editor = editor;
	if (_modal && (_input || _picker || _list)) Cancel();
	else if (_editor && _input && !Active()) Cancel();
}

void ArpControls::Start(const Target& row, bool prepareOnly)
{
	const auto input = Input(row);
	const auto loop = row.Stream.lock();
	const auto take = row.Take.lock();
	const auto bus = row.Bus.lock();
	const auto& device = _device.empty() ? row.Device : _device;
	std::string failure;
	if (_blocked || _modal) failure = "Finish other Learn or recording";
	else if (!loop || !take || !bus || bus->MembershipRemoving() || take->IsReplacementMuted() ||
		!std::ranges::count(bus->GetLoopTakes(), take) ||
		(!row.Closing && (!take->HasSettledPlayback() || !loop->HasMusicalAttack())))
		failure = "Recorded stream unavailable - choose Streams";
	else if (!input) failure = "Choose a connected input";
	else if (row.Frozen()) failure = "Unfreeze " + row.Label + " to change ARP";
	else if (std::ranges::any_of(_recording, [&](const auto& name) { return name.empty() || name == device; }))
		failure = "Keyboard is recording";
	if (!failure.empty())
	{
		if (_input) Cancel();
		if (!prepareOnly)
		{
			_feedback = std::move(failure);
			if (!input && !_modal) _list = true;
		}
		return;
	}
	if (!_target || !_target->Same(row) || _input != input || _input->State() == Port::Idle)
	{
		if (_input) _input->Cancel();
		_input = input;
		_lesson = {};
		_flash.reset();
		Reservation->Device = device;
		Reservation->Port = input;
		_input->Prepare(++_id, _rig);
	}
	_target = row;
	if (!prepareOnly)
	{
		_list = _picker = false;
		_feedback.clear();
		_input->Toggle();
	}
}

void ArpControls::Drain()
{
	if (!_input) return;
	Port::Item item;
	for (unsigned i = 0; i < 256 && _input->Notes.Pop(item); ++i)
		if (item.Lesson == _id)
		{
			_lesson.Accept(item.Event);
			if (item.Event.IsNoteOn()) _flash.set(item.Event.data1 % 12);
		}
}

void ArpControls::Change(const Target& row, const Pattern& pattern)
{
	auto loop = row.Stream.lock();
	if (!loop) return;
	const auto previous = loop->Arp();
	if (row.Apply(pattern))
	{
		_edits.push_back(std::make_shared<Edit>(row, previous, pattern, *_mutex));
		_feedback.clear();
	}
	else _feedback = row.Frozen() ? "Unfreeze " + row.Label + " to change ARP" :
		loop->ArpTooDense() ? "Try a coarser Take DIV" : "ARP not applied - stream busy";
}

void ArpControls::TransferUndo(actions::ActionUndoHistory& history)
{
	for (auto& edit : _edits) history.Add(edit);
	_edits.clear();
}

void ArpControls::Pump(std::mutex& mutex, const Stations& stations, const RigSnapshot& rig, MidiRouter::ArpPorts ports, bool blocked)
{
	_mutex = &mutex;
	if (_rig != rig.Revision || _ports != ports) Reset();
	_rig = rig.Revision;
	_ports = std::move(ports);
	_blocked = blocked || _modal;
	_keyBound = false;
	for (const auto& trigger : rig.Rig.Triggers)
		for (const auto* list : {&trigger.ControlBindings.Activate, &trigger.ControlBindings.Ditch})
			for (const auto& b : *list)
				if (b.Source == io::RigFile::BindingSource::Keyboard &&
					(b.Press.Code == VK_F11 || b.Release.Code == VK_F11)) _keyBound = true;
	Refresh(stations);
	if (_input && _input->State() == Port::Idle) Cancel();
	if (_blocked && _input) Cancel("ARP unavailable during Learn or recording");
	for (auto& [name, port] : _ports)
	{
		port->Rig.store(_rig);
		port->Controller.store(name == rig.Rig.User.Midi.ArpDevice ? rig.Rig.User.Midi.ArpCC : 128);
		if (port->State() == Port::Choose)
		{
			port->Cancel();
			if (!_blocked && (!_editor || Active())) Run({0, 0, 0, 0, Command::Quick, {}, 0});
		}
	}
	if (_input && _target)
	{
		const auto phase = _input->State();
		if (phase == Port::Failed || phase == Port::Busy)
		{ Cancel(phase == Port::Failed ? "ARP input overflow" : "Release keys/pedal"); return; }
		if (phase == Port::Learning || phase == Port::Finished)
		{
			// A late sibling may win the picker without changing the keyboard
			// which taught the already buffered phrase.
			if (!std::ranges::any_of(_ports, [&](const auto& pair) {
				return pair.first == Reservation->Device && pair.second == _input; }))
			{ Cancel("Teaching input changed"); return; }
			Drain();
			if (_target->Closing)
			{
				if (_latest.empty() || _latest.front().Close != _target->Close ||
					!std::ranges::any_of(_latest, [&](const Target& t) {
						return t.Take.lock() == _target->Take.lock() && t.Device == _target->Device &&
							(!_target->Played || t.Same(*_target)); }))
				{ Cancel("Recording failed or empty"); return; }
				if (_groupClosing) return;
				if (_latest.size() > 1) { _picker = true; return; }
				_target = _latest.front();
			}
			if (!std::ranges::any_of(_rows, [&](const auto& row) { return row.Same(*_target); }) ||
				_target->Frozen() || std::ranges::any_of(_recording, [&](const auto& device) {
					return device.empty() || device == Reservation->Device;
				}))
			{ Cancel("ARP target or input unavailable"); return; }
			if (phase != Port::Finished || !_input->Settled()) return;
			Drain();
			if (_input->Overflowed(_id)) { Cancel("ARP input overflow"); return; }
			auto row = *_target;
			auto pattern = _lesson.Finish();
			auto replacement = _replace;
			Cancel();
			if (replacement && pattern.Count != 1) { _feedback = "Play one shape to replace a step"; return; }
			if (auto current = row.Stream.lock()->Arp())
			{
				if (replacement && pattern.Count == 1 && *replacement < current->Count)
				{
					current->Steps[*replacement] = pattern.Steps[0];
					pattern = *current;
				}
				else pattern.Gate = current->Gate;
			}
			if (pattern.Valid()) Change(row, pattern);
			else _feedback = "No playable phrase - kept previous ARP";
			return;
		}
	}
	if (_blocked || _editor || _latest.size() != 1 || _picker || _list)
	{
		if (_input) Disarm();
		return;
	}
	Start(_latest.front(), true);
}

void ArpControls::Run(const Hit& hit)
{
	if (hit.Action == Command::Cancel) { Cancel("ARP cancelled"); return; }
	if (hit.Action == Command::Page) { _page = hit.Step; return; }
	if (Active())
	{
		if (hit.Action == Command::Quick) _input->Toggle();
		else if (_picker && hit.Action == Command::Learn && _target && hit.Row.Close == _target->Close)
		{ _target = hit.Row; _picker = false; }
		else if (hit.Action == Command::Learn && _target && _target->Same(hit.Row)) _input->Toggle();
		return;
	}
	if (hit.Action == Command::Badge || hit.Action == Command::List || hit.Action == Command::Input ||
		(hit.Action == Command::Quick && _latest.size() != 1)) Disarm();
	if (hit.Action == Command::Badge) { _filter = hit.Row.Take; _page = 0; _list = true; return; }
	if (hit.Action == Command::List) { _filter.reset(); _list = !_list; _picker = false; _page = 0; return; }
	if (hit.Action == Command::Input)
	{
		auto it = std::ranges::find_if(_ports, [&](const auto& p) { return p.first == _device; });
		if (it == _ports.end()) it = _ports.begin();
		else ++it;
		_device = it == _ports.end() ? "" : it->first;
		_feedback.clear();
		return;
	}
	if (hit.Action == Command::Quick)
	{
		if (_latest.size() == 1) Start(_latest.front(), false);
		else { _picker = true; _page = 0; _feedback = "Choose a MIDI stream"; }
		return;
	}
	if (!std::ranges::any_of(_rows, [&](const auto& t) { return t.Same(hit.Row); })) return;
	if (hit.Action == Command::Learn || hit.Action == Command::Replace)
	{
		Start(hit.Row, false);
		if (Active() && hit.Action == Command::Replace) _replace = hit.Step;
		return;
	}
	auto stream = hit.Row.Stream.lock();
	auto pattern = stream ? stream->Arp() : Pattern{};
	if (!pattern) return;
	if (hit.Action == Command::Power) pattern->Enabled = !pattern->Enabled;
	else if (hit.Action == Command::Gate) pattern->Gate = pattern->Gate % 100 + 25;
	else return;
	Change(hit.Row, pattern);
}

bool ArpControls::Key(const actions::KeyAction& key, bool contextual)
{
	const bool down = key.KeyActionType == actions::KeyAction::KEY_DOWN;
	if (key.KeyChar == VK_F11)
	{
		if (!down && _keyHeld) { _keyHeld = false; return true; }
		if (_keyBound || contextual || _modal) return false;
		if (down && !_keyHeld) Run({0, 0, 0, 0, Command::Quick, {}, 0});
		_keyHeld = down;
		return true;
	}
	if (!down && key.KeyChar == VK_BACK && std::exchange(_back, false)) return true;
	if (!down && key.KeyChar == VK_ESCAPE && std::exchange(_escape, false)) return true;
	if (_modal) return false;
	if (key.KeyChar == VK_ESCAPE && (Active() || _list || _picker))
	{
		if (down) { _escape = true; Cancel("ARP cancelled"); }
		return true;
	}
	if (key.KeyChar == VK_BACK && Active())
	{
		if (down && !_back) { _back = true; Drain(); _lesson.Undo(); }
		return true;
	}
	return false;
}

bool ArpControls::Touch(const actions::TouchAction& action)
{
	if (_modal) return false;
	if (action.Touch == actions::TouchAction::TOUCH_MOUSE && action.Index != 0) return false;
	if (action.State != actions::TouchAction::TOUCH_DOWN) return std::exchange(_pressed, false);
	const auto p = action.Position;
	for (const auto& hit : _hits)
		if (p.X >= hit.X && p.X < hit.X + hit.W && p.Y >= hit.Y && p.Y < hit.Y + hit.H)
		{
			_pressed = true;
			Run(hit);
			return true;
		}
	return false;
}

void ArpControls::Init(resources::ResourceLib& lib, bool force)
{
	const std::array names{"", "arp_ring", "arp", "arp_over", "arp_down"};
	for (unsigned i = 0; i < _art.size(); ++i)
	{
		base::GuiElementParams p;
		p.Texture = names[i];
		p.TextureShader = i == 0 ? "colour" : i == 1 ? "texture_tinted" : "texture";
		p.MinSize = {0, 0};
		if (!_art[i]) _art[i] = std::make_shared<Shape>(p);
		_art[i]->InitResources(lib, force);
	}
	for (auto& label : _labels)
	{
		auto p = GuiLabelParams::PanelHeader("", 480, 24);
		p.MinSize = {0, 0};
		p.WrapWidth = 0;
		p.Ellipsize = true;
		if (!label) label = std::make_shared<GuiLabel>(p);
		label->InitResources(lib, force);
	}
}

void ArpControls::Release()
{
	for (auto& shape : _art) if (shape) shape->ReleaseResources();
	for (auto& label : _labels) if (label) label->ReleaseResources();
}

void ArpControls::Shape::Paint(base::DrawContext& ctx, int x, int y, int w, int h, glm::vec3 color, float alpha, float radius)
{
	if (w <= 0 || h <= 0) return;
	SetPosition({x, y});
	SetSize({static_cast<unsigned>(w), static_cast<unsigned>(h)});
	_guiParams.TintColor = color;
	_guiParams.CornerRadius = radius;
	auto opacity = ctx.WithOpacity(alpha);
	Draw(ctx);
}

void ArpControls::DrawLesson(base::DrawContext& ctx, utils::Size2d size)
{
	const int w = std::min(840, static_cast<int>(size.Width * .84));
	const int h = std::min(384, static_cast<int>(size.Height * .56));
	const int x = (static_cast<int>(size.Width) - w) / 2, y = (static_cast<int>(size.Height) - h) / 2 + 12;
	const auto& phrase = _lesson.Draft;
	const int cols = std::min(32, static_cast<int>(phrase.Count + 1));
	const glm::vec3 pale{.88f,.91f,1.f};
	const std::array<glm::vec3, 12> colors{{
		{.36f,1,.76f},{.23f,.94f,.9f},{.24f,.82f,1},{.32f,.66f,1},{.5f,.53f,1},
		{.71f,.5f,1},{.92f,.49f,.94f},{1,.44f,.68f},{1,.55f,.46f},{1,.67f,.27f},{1,.82f,.38f},pale}};
	auto& flat = *_art[0];
	flat.Paint(ctx, x, y - 23, w, h + 23, {.04f,.07f,.1f}, .66f, 8);
	for (int i = 1; i < cols; ++i) flat.Paint(ctx, x + w*i/cols, y, 1, h, pale, .15f);
	for (int i = 0; i < 12; ++i)
	{
		flat.Paint(ctx, x, y + h*i/12, w, 1, pale, .12f);
		const int base = y - 18 + ((0x54a & (1 << i)) ? 5 : 0);
		const int width = std::max(2, w / 16);
		flat.Paint(ctx, x + w*(2*i+1)/24 - width/2, base, width, i == 11 ? 3 : 6,
			colors[i], _lesson.Fingers[i] || _flash[i] ? 1.f : .32f, 3);
	}
	_flash.reset();
	for (int col = 0; col < cols; ++col)
	{
		const bool pending = static_cast<unsigned>(col) == phrase.Count;
		const auto& step = pending ? _lesson.Pending : phrase.Steps[col];
		const int cx = x + w*(2*col+1)/(2*cols);
		const auto alpha = pending && _lesson.Invalid() ? .28f : 1.f;
		const auto cell = std::min(float(w)/cols, float(h)/12);
		if (pending) flat.Paint(ctx, x+w*col/cols, y, w/cols, h, pale, .045f);
		if (pending ? _lesson.Rest : !step.Mask)
		{
			const int width = std::max(2, int(cell*.58f));
			flat.Paint(ctx, cx-width/2, y+h/24-1, width, 3, pale, alpha, 1);
		}
		for (unsigned r = 0; r < 11; ++r)
			if (const auto velocity = step.Velocity[r])
			{
				const int d = std::max(1, int(std::round(cell * (.4f + .5f*(velocity-1)/126))));
				const int cy = y + h*(2*int(r)+3)/24;
				_art[pending ? 1 : 0]->Paint(ctx, cx-d/2, cy-d/2, d, d, colors[r], alpha, d*.5f);
			}
	}
}

std::string ArpControls::Status(const Target& row) const
{
	auto loop = row.Stream.lock();
	if (!loop) return "Unavailable";
	if (loop->ArpTooDense() || loop->ArpRateOverflow()) return "Try a coarser Take DIV";
	if (loop->ArpWaitingForGrid()) return "Waiting for take grid";
	auto pattern = loop->Arp();
	if (!pattern) return row.Closing ? "Closing" : "Learn";
	if (loop->ArpApplying()) return "Applying...";
	return pattern->Enabled ? "ON  " + std::to_string(pattern->Count) + " steps" : "OFF";
}

void ArpControls::Draw(base::DrawContext& ctx, utils::Size2d size, utils::Position2d cursor,
	const std::shared_ptr<MidiLoop>& editor, int top)
{
	_hits.clear();
	if (!_art[0] || size.Width < 80 || size.Height < 70) return;
	const int width = static_cast<int>(size.Width), height = std::clamp(top, 70, static_cast<int>(size.Height));
	const int w = std::min(610, width - 16), x = (width - w) / 2, y = height - 46;
	const glm::vec3 mint{.44f,1,.79f}, white{.93f,.96f,1};
	unsigned used = 0;
	auto text = [&](int left, int bottom, int span, const std::string& title, glm::vec3 color) {
		if (used >= _labels.size() || span < 1) return;
		auto& label = _labels[used++];
		label->SetPosition({left, bottom});
		label->SetSize({static_cast<unsigned>(span), 24});
		label->SetTextColor(color);
		label->SetString(title);
		label->Draw(ctx);
	};
	auto& flat = *_art[0];
	const bool active = Active();
	const bool hover = cursor.X >= x && cursor.X < x + 64 && cursor.Y >= y && cursor.Y < y + 32;
	flat.Paint(ctx, x, y, w, 32, {.07f,.11f,.15f}, .94f, 7);
	_art[_pressed || active ? 4 : hover ? 3 : 2]->Paint(ctx, x, y, 64, 32, white, 1);
	_hits.push_back({x,y,64,32,Command::Quick,{},0});
	auto quick = _latest.size() == 1 ? _latest.front().Label + "   " + Status(_latest.front()) :
		_latest.empty() ? std::string("Choose MIDI stream") : std::string("Choose recorded stream");
	if (_latest.size() == 1)
	{
		const auto& row = _latest.front();
		auto take = row.Take.lock();
		if (take && take->IsMuted()) quick = "MUTED  " + quick;
		if (!_device.empty()) quick = "Input " + _device + "   " + quick;
	}
	if (active && _target) quick = _target->Label + "   Learn / " + Reservation->Device;
	if (!_feedback.empty() && !active) quick = _feedback;
	text(x+73, y+4, w-150, quick, white);
	text(x+w-70, y+4, 68, active ? "Cancel" : "Streams", mint);
	_hits.push_back({x+w-72,y,72,32,active ? Command::Cancel : Command::List,{},0});
	_hits.push_back({x+64,y,w-136,32,Command::Quick,{},0});
	if (active && !_picker) { DrawLesson(ctx, {size.Width, static_cast<unsigned>(y)}); return; }
	auto rows = _picker && !_latest.empty() ? _latest : _rows;
	if (_list && !_picker)
		if (auto filter = _filter.lock())
			std::erase_if(rows, [&](const Target& row) { return row.Take.lock() != filter; });
	if (!_list && !_picker)
	{
		if (!editor)
		{
			std::shared_ptr<LoopTake> previous;
			for (const auto& row : rows)
			{
				auto take = row.Take.lock();
				auto loop = row.Stream.lock();
				if (!take || previous == take || !loop || !loop->Arp()) continue;
				previous = take;
				const auto rack = take->GetGuiRack();
				if (!rack || (rack->VstRack() && !rack->VstRack()->ChannelsCollapsed()) || !rack->IsInView(size) || take->GetRackState() != GuiRackParams::RACK_MASTER
					|| !rack->GetMasterSlider() || !rack->GetMasterSlider()->Parent()
					|| !rack->GetMasterSlider()->Parent()->IsVisible()) continue;
				const auto pos = rack->GlobalPosition();
				const auto top = pos.Y + static_cast<int>(rack->GetSize().Height);
				_art[2]->Paint(ctx, pos.X, top, 40, 20, white, 1);
				_hits.push_back({pos.X,top,40,20,Command::Badge,row,0});
			}
		}
		std::erase_if(rows, [&](const Target& row) {
			auto take = row.Take.lock();
			if (editor) return row.Stream.lock() != editor;
			const auto rack = take ? take->GetGuiRack() : nullptr;
			const auto midi = rack ? rack->VstRack() : nullptr;
			return !midi || !midi->IsPresented() || midi->ChannelsCollapsed() || !midi->IsInView(size);
		});
		if (rows.empty()) return;
	}
	const unsigned count = std::clamp((height - 160)/34, 1, 9);
	if (_page >= rows.size()) _page = 0;
	const int base = y - 32;
	flat.Paint(ctx,x,base,w,30,{.09f,.14f,.18f},.98f,5);
	text(x+8,base+3,w-90,"Input   " + (_device.empty() ? std::string("Recorded device") : _device) + "   >   All layers on channel",mint);
	_hits.push_back({x,base,w-78,30,Command::Input,{},0});
	if (rows.size() > count)
	{
		text(x+w-70,base+3,66,"Next >",white);
		_hits.push_back({x+w-78,base,78,30,Command::Page,{},_page+count});
	}
	const auto last = std::ranges::max_element(rows, {}, &Target::Last);
	for (unsigned i = _page; i < rows.size() && i < _page + count; ++i)
	{
		const auto& row = rows[i];
		auto loop = row.Stream.lock();
		auto take = row.Take.lock();
		if (!loop || !take) continue;
		const auto pattern = loop->Arp();
		const int bottom = base - 34 * (int(i-_page)+1);
		flat.Paint(ctx,x,bottom,w,32,{.08f,.12f,.16f},.97f,5);
		auto detail = row.Label + (take->IsMuted() ? "  MUTED" : "");
		if (auto bus = row.Bus.lock()) detail += bus->MidiDestinationNames(*loop, row.Channel);
		text(x+8,bottom+4,w-160,detail,
			_picker && row.Played && &row == &*last ? mint : white);
		text(x+w-148,bottom+4,104,"ARP Learn",mint);
		_hits.push_back({x,bottom,w-69,32,Command::Learn,row,0});
		if (pattern)
		{
			text(x+w-61,bottom+4,59,pattern->Enabled ? "ON" : "OFF",pattern->Enabled ? mint : white);
			_hits.push_back({x+w-69,bottom,69,32,Command::Power,row,0});
		}
		if (editor != loop || _list || _picker || !pattern) continue;
		const auto clock = loop->ArpClock(take->MidiPlayIndex());
		const auto grid = clock.first;
		flat.Paint(ctx,x,bottom-70,w,68,{.05f,.09f,.13f},.96f,5);
		text(x+8,bottom-30,w-118,std::string("Take DIV ") + MidiQuantisation::FractionLabel(grid.Fraction)
			+ "   shared by all streams   " + Status(row),white);
		text(x+w-103,bottom-30,100,"Gate " + std::to_string(pattern->Gate) + "%",mint);
		_hits.push_back({x+w-110,bottom-34,110,34,Command::Gate,row,0});
		const auto pos = clock.second;
		auto k = MidiQuantisation::NearestBoundaryIndex(pos, grid.GridInterval(), grid.GridDivisions());
		if (MidiQuantisation::BoundarySampleAt(k, grid.GridInterval(), grid.GridDivisions()) > pos) --k;
		for (unsigned j = 0; j < pattern->Count; ++j)
		{
			const int left = x + w*int(j)/int(pattern->Count), cell = w/int(pattern->Count);
			const auto& step = pattern->Steps[j];
			const bool lit = pattern->Enabled && k % pattern->Count == j;
			flat.Paint(ctx,left+1,bottom-67,cell-2,32,mint,lit ? .4f : .09f,3);
			if (!step.Mask) flat.Paint(ctx,left+cell/2-4,bottom-52,8,2,white,.9f);
			for (int r = 0; r < 11; ++r)
				if (step.Velocity[r]) flat.Paint(ctx,left+cell/2-3,bottom-65+int(r*2.6f),6,3,mint,.35f+.65f*step.Velocity[r]/127,1);
			_hits.push_back({left,bottom-68,cell,34,Command::Replace,row,j});
		}
	}
}
