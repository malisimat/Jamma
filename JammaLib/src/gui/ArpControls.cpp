#include "ArpControls.h"
#include "CableInteraction.h"
#include "GuiVstRack.h"
#include <algorithm>
#include <cmath>

using namespace gui;
using namespace midi;
using namespace engine;

LiveArpSettings ArpControls::Target::LiveSettings() const
{
	if (auto bus = Bus.lock())
		if (auto current = bus->LiveArpeggiator().Settings(); current && current->Device == Device)
			return *current;
	auto initial = LiveArpSettings::Rising(Device);
	initial.Pattern.Enabled = false;
	return initial;
}

ArpControls::Pattern ArpControls::Target::Current() const
{
	if (Live) return LiveSettings().Pattern;
	if (auto loop = Stream.lock()) return loop->Arp();
	return {};
}

bool ArpControls::Target::Same(const Target& other) const
{
	if (Live || other.Live) return Live && other.Live && Bus.lock() == other.Bus.lock() && Device == other.Device;
	return Id == other.Id && Bus.lock() == other.Bus.lock() && Take.lock() == other.Take.lock()
		&& Stream.lock() == other.Stream.lock() && !Stream.expired();
}

bool ArpControls::Target::Frozen() const
{
	auto bus = Bus.lock();
	auto take = Take.lock();
	auto stream = Stream.lock();
	if (Live) return !bus || bus->MembershipRemoving();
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

void ArpControls::RefreshLive(const RigSnapshot& rig)
{
	_live.clear();
	for (const auto& route : rig.InputDispatch.LiveMidi)
	{
		const std::string device = route.DeviceName.empty() ? "default" : route.DeviceName;
		const auto& devices = rig.Rig.User.Midi.Devices;
		const auto input = std::ranges::find_if(devices, [&](const auto& entry) { return entry.Id == device; });
		const auto& label = input != devices.end() && !input->Name.empty() ? input->Name : device;
		for (const auto& bus : route.Recipients)
		{
			if (!bus || bus->IsRemote() || bus->MembershipRemoving()) continue;
			Target row{};
			row.Bus = bus;
			row.Live = true;
			row.Device = device;
			row.Label = bus->Name() + " / " + label;
			_live.push_back(std::move(row));
		}
	}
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
				auto label = bus->Name() + " / Take " + std::to_string(number) + " / " +
					(row.Device.empty() ? "MIDI" : row.Device) + " ch " + channel;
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
		if (name == (row.Live || _device.empty() ? row.Device : _device)) return port;
	return {};
}

bool ArpControls::Active() const
{
	return Offline() || (_input && (_input->State() == Port::Learning || _input->State() == Port::Finished));
}

void ArpControls::Disarm()
{
	if (_input) _input->Cancel();
	Reservation->Port.reset();
	_input.reset();
	_target.reset();
	_replace.reset();
	_gridBounds = {};
	_source = Source::None;
	_lesson = {};
	_flash.reset();
}

void ArpControls::Cancel(std::string reason)
{
	Disarm();
	_liveMenu = _picker = _list = false;
	_filter.reset();
	Notify(std::move(reason));
}

void ArpControls::Notify(std::string message)
{
	_feedback = std::move(message);
	_feedbackUntil = std::chrono::steady_clock::now() + std::chrono::seconds(3);
}

void ArpControls::Reset(bool session)
{
	Cancel();
	for (auto& [name, port] : _ports) port->Cancel();
	_ports.clear();
	_hits.clear();
	_button.reset();
	_closeBounds = _gridBounds = {};
	if (session) _edits.clear();
	_rows.clear();
	_live.clear();
	_latest.clear();
	_pressed = _keyHeld = _back = _escape = false;
}

void ArpControls::Context(bool modal, bool editor)
{
	_modal = modal;
	_editor = editor;
	if (_modal && (_target || _picker || _list)) Cancel();
	else if (_editor && _input && !Active()) Cancel();
}

void ArpControls::Start(const Target& row, bool prepareOnly)
{
	const auto input = Input(row);
	const auto loop = row.Stream.lock();
	const auto take = row.Take.lock();
	const auto bus = row.Bus.lock();
	const auto& device = row.Live || _device.empty() ? row.Device : _device;
	std::string failure;
	if (_blocked || _modal) failure = "Finish other Learn or recording";
	else if (!row.Live && (!loop || !take || !bus || bus->MembershipRemoving() || take->IsReplacementMuted() ||
		!std::ranges::count(bus->GetLoopTakes(), take) ||
		(!row.Closing && (!take->HasSettledPlayback() || !loop->HasMusicalAttack()))))
		failure = "Recorded stream unavailable - choose Streams";
	else if (!input && row.Closing) failure = "Choose a connected input";
	else if (row.Frozen()) failure = "Unfreeze " + row.Label + " to change ARP";
	else if (std::ranges::any_of(_recording, [&](const auto& name) { return name.empty() || name == device; }))
		failure = "Keyboard is recording";
	if (!failure.empty())
	{
		if (_input) Cancel();
		if (!prepareOnly)
		{
			Notify(std::move(failure));
			if (!input && !_modal && !row.Live) { _filter = row.Take; _list = true; }
		}
		return;
	}
	if (!input)
	{
		if (prepareOnly) { Disarm(); return; }
		Cancel();
		_target = row;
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
		_liveMenu = _list = _picker = false;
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
			if (_source == Source::None && item.Event.IsNoteOn()) _source = Source::Keyboard;
			_lesson.Accept(item.Event);
			if (item.Event.IsNoteOn()) _flash.set(item.Event.data1 % 12);
		}
}

void ArpControls::Change(const Target& row, const Pattern& pattern)
{
	if (row.Live)
	{
		if (auto bus = row.Bus.lock())
		{
			auto settings = row.LiveSettings();
			if (pattern) settings.Pattern = *pattern;
			else settings.Pattern.Enabled = false;
			bus->LiveArpeggiator().Set(std::move(settings));
		}
		return;
	}
	auto loop = row.Stream.lock();
	if (!loop) return;
	const auto previous = loop->Arp();
	if (row.Apply(pattern))
	{
		_edits.push_back(std::make_shared<Edit>(row, previous, pattern, *_mutex));
		_feedback.clear();
	}
	else Notify(row.Frozen() ? "Unfreeze " + row.Label + " to change ARP" :
		loop->ArpTooDense() ? "Try a coarser Take DIV" : "ARP not applied - stream busy");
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
	RefreshLive(rig);
	for (const auto& station : stations)
		if (station && !station->IsRemote())
			if (const auto armed = station->LiveArpeggiator().Settings(); armed &&
				std::ranges::none_of(_live, [&](const Target& row) {
					return row.Bus.lock() == station && row.Device == armed->Device;
				})) station->LiveArpeggiator().Clear();
	const auto& targets = _target && _target->Live ? _live : _rows;
	if (Offline())
	{
		if (_blocked || _target->Frozen() ||
			!std::ranges::any_of(targets, [&](const auto& row) { return row.Same(*_target); })) Cancel();
		return;
	}
	if (_input && _input->State() == Port::Idle) Cancel();
	if (_blocked && _input) Cancel("ARP unavailable during Learn or recording");
	for (auto& [name, port] : _ports)
	{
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
			if (!std::ranges::any_of(targets, [&](const auto& row) { return row.Same(*_target); }) ||
				_target->Frozen() || std::ranges::any_of(_recording, [&](const auto& device) {
					return device.empty() || device == Reservation->Device;
				}))
			{ Cancel("ARP target or input unavailable"); return; }
			if (phase != Port::Finished || !_input->Settled()) return;
			Drain();
			if (_input->Overflowed(_id)) { Cancel("ARP input overflow"); return; }
			Finish();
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

ArpPattern ArpControls::GridPattern() const
{
	// The first key starts a fresh lesson. The first click edits the saved phrase.
	if (_source == Source::None && _target && !_replace)
		if (auto pattern = _target->Current()) return *pattern;
	return _lesson.Draft;
}

void ArpControls::Finish()
{
	const auto row = *_target;
	auto pattern = _lesson.Finish();
	const auto replacement = _replace;
	const auto source = _source;
	Cancel();
	if (source == Source::None) return;
	const auto current = row.Current();
	if (replacement)
	{
		if (!current || *replacement >= current->Count || pattern.Count != 1)
		{ Notify("Play one shape to replace a step"); return; }
		const auto step = pattern.Steps[0];
		pattern = *current;
		pattern.Steps[*replacement] = step;
	}
	else if (current)
	{
		pattern.Gate = current->Gate;
		pattern.Retrigger = current->Retrigger;
		pattern.FirstCellDelay = current->FirstCellDelay;
		pattern.StartStep = pattern.Count ? current->StartStep % pattern.Count : 0;
	}
	if (row.Live) pattern.Enabled = true;
	if (pattern == current) return;
	if (pattern.Valid()) Change(row, pattern);
	else if (source == Source::Grid && current) Change(row, std::nullopt);
	else Notify("No playable phrase - kept previous ARP");
}

void ArpControls::ChangeLive(const Hit& hit)
{
	const auto bus = hit.Row.Bus.lock();
	if (!bus || bus->MembershipRemoving()) return;
	const auto found = std::ranges::find_if(_live, [&](const auto& row) {
		return row.Bus.lock() == bus && row.Device == hit.Row.Device;
	});
	if (found == _live.end()) { Notify("Connect this MIDI input to the Station first"); return; }
	auto settings = found->LiveSettings();
	if (hit.Action == Command::SendLive)
	{
		auto pattern = hit.Row.Current();
		auto take = hit.Row.Take.lock();
		if (!pattern || !take) return;
		settings.Pattern = *pattern;
		settings.Pattern.StartStep = settings.Pattern.FirstCellDelay = 0;
		settings.Pattern.Enabled = settings.Pattern.Retrigger = true;
		settings.Fraction = take->ResolvedMidiQuantisation().Fraction;
		Cancel();
		Notify("Live ARP on   " + found->Label);
	}
	else if (hit.Action == Command::Channel) settings.Channel = (settings.Channel + 1) % 17;
	else if (hit.Action == Command::Division)
		settings.Fraction = MidiQuantisation::FractionDisplayOrder[
			(MidiQuantisation::FractionDisplayIndex(settings.Fraction) + 1) % MidiQuantisationFractionCount];
	else return;
	bus->LiveArpeggiator().Set(std::move(settings));
}

void ArpControls::Run(const Hit& hit)
{
	if (hit.Action == Command::Cancel) { Cancel("ARP cancelled"); return; }
	if (hit.Action == Command::Page) { _page = hit.Step; return; }
	if (Active())
	{
		if (Offline()) Finish();
		else if (hit.Action == Command::Quick) _input->Toggle();
		else if (_picker && hit.Action == Command::Learn && _target && hit.Row.Close == _target->Close)
		{ _target = hit.Row; _picker = false; }
		else if (hit.Action == Command::Learn && _target && _target->Same(hit.Row)) _input->Toggle();
		return;
	}
	if (hit.Action == Command::LiveMenu)
	{
		Disarm();
		_page = 0;
		_liveStation = hit.Row.Bus;
		_list = _liveMenu = true;
		return;
	}
	if (hit.Action == Command::Streams || hit.Action == Command::Input ||
		(hit.Action == Command::Quick && _latest.size() != 1)) Disarm();
	if (hit.Action == Command::Streams) { _filter = hit.Row.Take; _page = 0; _list = true; return; }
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
		else if (!_latest.empty() || !_rows.empty()) { _picker = true; _page = 0; Notify("Choose a MIDI stream"); }
		return;
	}
	if (!std::ranges::any_of(hit.Row.Live ? _live : _rows, [&](const auto& t) { return t.Same(hit.Row); })) return;
	if (hit.Action == Command::SendLive || hit.Action == Command::Channel || hit.Action == Command::Division)
	{ ChangeLive(hit); return; }
	if (hit.Action == Command::Learn || hit.Action == Command::Replace)
	{
		Start(hit.Row, false);
		if (Active() && hit.Action == Command::Replace) _replace = hit.Step;
		return;
	}
	auto pattern = hit.Row.Current();
	if (!pattern) return;
	if (hit.Action == Command::Power) pattern->Enabled = !pattern->Enabled;
	else if (hit.Action == Command::Retrigger) pattern->Retrigger = !pattern->Retrigger;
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
		if (down && !_back)
		{
			_back = true;
			Drain();
			if (_source == Source::None)
			{
				_lesson.Draft = GridPattern();
				if (_lesson.Draft.Count) _source = Source::Grid;
			}
			_lesson.Undo();
		}
		return true;
	}
	return false;
}

bool ArpControls::Touch(const actions::TouchAction& action)
{
	if (_modal) return false;
	const bool right = action.Touch == actions::TouchAction::TOUCH_MOUSE && action.Index == 2;
	if (action.Touch == actions::TouchAction::TOUCH_MOUSE && action.Index != 0 && !right) return false;
	if (action.State != actions::TouchAction::TOUCH_DOWN) return std::exchange(_pressed, false);
	const auto p = action.Position;
	if (Active() && _closeBounds.Contains(p))
	{
		_pressed = true;
		Cancel("ARP cancelled");
		return true;
	}
	if (Active() && _gridBounds.Contains(p))
	{
		_pressed = true;
		if (right || (_input && _input->State() != Port::Learning)) return true;
		Drain();
		// Invert the integer boundaries used for drawing, including uneven cells.
		const auto cell = [](int offset, int span, int count) {
			return static_cast<unsigned>(((offset + 1) * count - 1) / span);
		};
		const auto col = cell(p.X - _gridBounds.Left, _gridBounds.Right - _gridBounds.Left, _columns);
		const auto row = cell(p.Y - _gridBounds.Bottom, _gridBounds.Top - _gridBounds.Bottom, 12);
		if (_source == Source::None) _lesson.Draft = GridPattern();
		if (_lesson.ToggleCell(col, row)) _source = Source::Grid;
		else Notify("Release the held shape first");
		return true;
	}
	if (_button && p.X >= _button->X && p.X < _button->X + _button->W &&
		p.Y >= _button->Y && p.Y < _button->Y + _button->H)
	{
		_pressed = true;
		auto hit = *_button;
		if (right && Active()) hit.Action = Command::Cancel;
		else if (right && hit.Action != Command::Quick) hit.Action = Command::Streams;
		Run(hit);
		return true;
	}
	for (const auto& hit : _hits)
		if (p.X >= hit.X && p.X < hit.X + hit.W && p.Y >= hit.Y && p.Y < hit.Y + hit.H)
		{
			if (right && hit.Action != Command::LiveMenu) return false;
			_pressed = true;
			if (hit.Action == Command::LiveMenu && !right && hit.Step == 1)
				Run({0, 0, 0, 0, Command::Power, hit.Row, 0});
			else Run(hit);
			return true;
		}
	if (right) return false;
	if ((_list || _picker) && !Active()) Cancel();
	return false;
}

void ArpControls::Init(resources::ResourceLib& lib, bool force)
{
	// Use the rack's three-pixel nine-patch frame and render Inter at native size.
	if (!_shortcut)
	{
		GuiButtonParams p;
		p.Size = p.MinSize = ButtonSize;
		p.TextureShader = "texture";
		p.Texture = "arp_idle";
		p.OverTexture = "arp_idle_over";
		p.Text = "ARP";
		p.TextFontSize = graphics::FontOptions::FONT_SMALL;
		p.TextColor = {.78f, 1.f, .95f};
		p.OverTextColor = glm::vec3(1.f);
		_shortcut = std::make_shared<Shortcut>(p);
		_shortcut->Init();
		p.Texture = "vst_open";
		p.OverTexture = "vst_open_over";
		_learning = std::make_shared<Shortcut>(p);
		_learning->Init();
		// Share the recorded ARP's nine-patch states. The step glyph and text
		// are drawn at native resolution instead of stretching with the frame.
		p.Size = p.MinSize = LiveSize;
		p.Text.clear();
		_liveOn = std::make_shared<Shortcut>(p);
		_liveOn->Init();
		p.Texture = "arp_idle";
		p.OverTexture = "arp_idle_over";
		_liveIdle = std::make_shared<Shortcut>(p);
		_liveIdle->Init();
		GuiButtonParams close;
		close.Size = close.MinSize = {CloseSize, CloseSize};
		close.Texture = "trigger_close";
		close.OverTexture = "trigger_close_over";
		_close = std::make_shared<Shortcut>(close);
		_close->Init();
	}
	_shortcut->InitResources(lib, force);
	_learning->InitResources(lib, force);
	_close->InitResources(lib, force);
	_liveIdle->InitResources(lib, force);
	_liveOn->InitResources(lib, force);
	const std::array names{"", "arp_ring"};
	for (unsigned i = 0; i < _art.size(); ++i)
	{
		base::GuiElementParams p;
		p.Texture = names[i];
		p.TextureShader = i == 0 ? "colour" : "texture_tinted";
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
	for (auto* button : {&_shortcut, &_learning, &_close, &_liveIdle, &_liveOn})
	{
		if (!*button) continue;
		(*button)->ReleaseResources();
		(*button)->DetachGuiOwnershipForRetirement();
		button->reset();
	}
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

utils::Rect2d ArpControls::LessonBounds(utils::Size2d viewport)
{
	// Centre the note cells themselves. The key strip and HUD don't shift the grid.
	const int width = static_cast<int>(viewport.Width), height = static_cast<int>(viewport.Height);
	// Keep at least six pixels per step at 32 steps when space permits.
	const int w = std::min(std::max(0, width - 16), std::clamp(int(std::round(width * .84 * .4)), 32 * 6, 336));
	const int h = std::min(12 * 12, int(std::round(height * .56 * 2 / 3)));
	const int x = (width - w) / 2, y = (height - h) / 2;
	return {x, y, x + w, y + h};
}

utils::Rect2d ArpControls::LessonCloseBounds(utils::Size2d viewport)
{
	const auto grid = LessonBounds(viewport);
	const int top = std::min(static_cast<int>(viewport.Height), grid.Top + CloseSize + 4);
	return {grid.Right - CloseSize, top - CloseSize, grid.Right, top};
}

void ArpControls::DrawLesson(base::DrawContext& ctx, utils::Size2d size)
{
	const auto grid = LessonBounds(size);
	const int x = grid.Left, y = grid.Bottom, w = grid.Right - x, h = grid.Top - y;
	const auto phrase = GridPattern();
	const int cols = _columns;
	const glm::vec3 pale{.88f,.91f,1.f};
	const std::array<glm::vec3, 12> colors{{
		{.36f,1,.76f},{.23f,.94f,.9f},{.24f,.82f,1},{.32f,.66f,1},{.5f,.53f,1},
		{.71f,.5f,1},{.92f,.49f,.94f},{1,.44f,.68f},{1,.55f,.46f},{1,.67f,.27f},{1,.82f,.38f},pale}};
	auto& flat = *_art[0];
	flat.Paint(ctx, x, y - KeyStripHeight, w, h + KeyStripHeight, {.025f,.045f,.065f}, .76f, 8);
	if (!_replace && OccupiedColumns(phrase) < cols)
	{
		const int left = w * (cols - 1) / cols;
		flat.Paint(ctx, x + left, y, w - left, h, colors[0], .085f);
	}
	for (int i = 1; i < cols; ++i) flat.Paint(ctx, x + w*i/cols, y, 1, h, pale, i % 4 ? .15f : .38f);
	for (int i = 0; i < 12; ++i)
	{
		flat.Paint(ctx, x, y + h*i/12, w, 1, pale, .12f);
		const int base = y - 18 + ((0x54a & (1 << i)) ? 5 : 0);
		const int width = std::max(2, w / 16);
		flat.Paint(ctx, x + w*(2*i+1)/24 - width/2, base, width, i == 11 ? 3 : 6,
			colors[i], _lesson.Fingers[i] || _flash[i] ? 1.f : .32f, 3);
	}
	_flash.reset();
	for (int col = 0; col < cols && static_cast<unsigned>(col) <= phrase.Count; ++col)
	{
		const bool pending = static_cast<unsigned>(col) == phrase.Count;
		const auto& step = pending ? _lesson.Pending : phrase.Steps[col];
		const int cx = x + w*(2*col+1)/(2*cols);
		const auto alpha = pending && _lesson.Invalid() ? .28f : 1.f;
		const auto cell = std::min(float(w)/cols, float(h)/12);
		if (pending && col != cols - 1) flat.Paint(ctx, x+w*col/cols, y, w/cols, h, pale, .045f);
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

utils::Rect2d ArpControls::LayoutButton(base::SelectDepth depth, const glm::mat4& view,
	utils::Size2d size, int top, const std::shared_ptr<MidiLoop>& editor)
{
	_button.reset();
	_gridBounds = Active() && !_picker && !_list ? LessonBounds(size) : utils::Rect2d{};
	if (!_gridBounds.IsEmpty())
	{
		const auto phrase = GridPattern();
		_columns = _replace ? 1 : std::clamp(OccupiedColumns(phrase) + 1, 5, static_cast<int>(phrase.Steps.size()));
	}
	_closeBounds = !_gridBounds.IsEmpty() ? LessonCloseBounds(size) : utils::Rect2d{};
	constexpr int w = ButtonSize.Width, h = ButtonSize.Height, gap = 6;
	const int width = static_cast<int>(size.Width);
	const int bottom = std::max(GuiStyle::StatusBarHeight, GuiStyle::StatusMessageBounds(size).Top);
	if (_picker || _list || width < w + 2 * gap || top < bottom + h + 2 * gap) return {};
	auto place = [&](int x, int y, Command command, const Target& row) {
		// Keep Finish clickable when the pinned rack moves under the lesson.
		if (!_gridBounds.IsEmpty())
		{
			const utils::Rect2d panel{_gridBounds.Left, _gridBounds.Bottom - KeyStripHeight,
				_gridBounds.Right, _closeBounds.Top};
			if (!panel.Intersected({x, y, x + w, y + h}).IsEmpty())
			{
				x = std::max(gap, _closeBounds.Left - gap - w);
				y = std::min(static_cast<int>(size.Height) - h, _closeBounds.Bottom);
			}
		}
		_button = Hit{x, y, w, h, command, row, 0};
		return utils::Rect2d{x, y, x + w, y + h};
	};
	// Pin the stream, not a screen position. Use the same rack layout during Learn.
	const Target* chosen = Active() && _target ? &*_target : nullptr;
	auto command = chosen ? Command::Quick : Command::Learn;
	if (editor)
	{
		if (chosen) return place((width - w) / 2, top - h - gap, command, *chosen);
		for (const auto& row : _rows)
			if (row.Stream.lock() == editor) return place((width - w) / 2, top - h - gap, Command::Learn, row);
		return {};
	}
	if (_editor) return {};
	if (chosen && chosen->Live) return place((width - w) / 2, top - h - gap, command, *chosen);

	// Selection affects only this button. The pedal and F11 retain recording recency.
	if (!chosen) for (const auto& row : _rows)
	{
		const auto take = row.Take.lock();
		const auto stream = row.Stream.lock();
		if (!take || !stream || !take->IsSelected()) continue;
		if (depth == base::DEPTH_LOOP && (!stream->Model() || !stream->Model()->IsSelected())) continue;
		if (!chosen) chosen = &row;
		else if (chosen->Take.lock() == take) command = Command::Streams;
		else { chosen = nullptr; break; }
	}
	if (!chosen)
	{
		if (_groupClosing) return {};
		// A silent recording can acquire its first notes in the editor. Use the
		// take's close time for placement without fabricating a physical attack.
		const auto recent = std::ranges::max_element(_rows, {}, [](const Target& row) {
			return std::pair{row.Close, row.Last};
		});
		if (recent == _rows.end()) return {};
		if (!recent->Close) return place(width - w - gap, top - h - gap, Command::Quick, {});
		chosen = &*recent;
		if (_latest.size() > 1 && _latest.front().Close == recent->Close) command = Command::Quick;
		else if (std::ranges::count_if(_rows, [&](const Target& row) {
			return row.Take.lock() == recent->Take.lock();
		}) > 1) command = Command::Streams;
	}
	const auto station = chosen->Bus.lock();
	const auto take = chosen->Take.lock();
	if (!station || !take) return {};
	const auto fit = [&](double x, double y) {
		return place(static_cast<int>(std::clamp(x, double(gap), double(width - w - gap))),
			static_cast<int>(std::clamp(y, double(bottom + gap), double(top - h - gap))), command, *chosen);
	};
	const bool atStation = depth == base::DEPTH_STATION;
	const auto rack = atStation ? station->GetGuiRack() : take->GetGuiRack();
	const auto fader = rack ? rack->GetMasterSlider() : nullptr;
	const auto project = [&](utils::Position3d p) {
		return CableInteraction::ProjectAnchor(view * glm::vec4(p.X, p.Y, p.Z, 1.f), size);
	};
	const auto origin = station->PresentationModelPosition();
	if (fader && fader->Parent() && fader->Parent()->IsVisible() && rack->IsInView(size))
	{
		const auto pos = fader->GlobalPosition();
		double left = pos.X;
		double above = pos.Y + static_cast<int>(fader->GetSize().Height) + gap;
		double below = rack->GlobalPosition().Y - gap - h;
		if (const auto vst = rack->VstRack())
			below -= static_cast<int>(vst->BottomExtension() + vst->BottomInset());
		if (atStation)
		{
			// At Station depth the name occupies the spot just above the fader.
			const auto anchor = project(origin);
			if (!anchor) return fit(width - w - gap, top - h - gap);
			const auto offset = station->GlobalPosition();
			left += anchor->x - offset.X;
			if (const auto label = rack->StationLabel())
				above = label->GlobalPosition().Y + static_cast<int>(label->GetSize().Height) + gap;
			above += anchor->y - offset.Y;
			below += anchor->y - offset.Y;
		}
		const auto x = left + (static_cast<int>(fader->GetSize().Width) - w) / 2;
		// Stacked racks can leave only eight pixels between a fader and the next VST row.
		const auto clear = [&](double y) {
			if (y < bottom + gap || y + h > top - gap) return false;
			return atStation || std::ranges::none_of(station->GetLoopTakes(), [&](const auto& sibling) {
				if (!sibling || sibling == take) return false;
				const auto other = sibling->GetGuiRack();
				if (!other || !other->IsInView(size)) return false;
				const int low = other->GlobalPosition().Y;
				const int extension = other->VstRack() ? static_cast<int>(other->VstRack()->BottomExtension()) : 0;
				return low + static_cast<int>(other->GetSize().Height) > y && low - extension < y + h;
			});
		};
		if (clear(above)) return fit(x, above);
		if (clear(below)) return fit(x, below);
		return fit(left - w - gap, above - h - gap);
	}
	// With the controls off screen, follow the projected take to the viewport edge.
	const auto scale = static_cast<float>(station->ModelScale());
	const auto anchor = project(origin + take->ModelPosition() * utils::Position3d{scale, scale, scale});
	if (!anchor) return fit(width - w - gap, top - h - gap);
	return fit(anchor->x - w / 2, anchor->y - h / 2);
}

std::string ArpControls::Feedback(utils::Position2d cursor) const
{
	if (Active() && _closeBounds.Contains(cursor)) return "Cancel ARP Learn (Esc)";
	for (const auto& hit : _hits)
		if (cursor.X >= hit.X && cursor.X < hit.X + hit.W && cursor.Y >= hit.Y && cursor.Y < hit.Y + hit.H)
		{
			if (hit.Action == Command::LiveMenu) return hit.Row.Label + (hit.Step == 1
				? "   Click to toggle Live ARP / Right-click to edit" : "   Choose a keyboard for Live ARP");
			if (hit.Action == Command::SendLive) return "Copy phrase, gate and Take DIV to Live ARP with retrigger";
			if (hit.Action == Command::Retrigger) return "Retrig restarts after releasing all notes and sustain. Cont. keeps counting.";
			if (hit.Row.Live) return hit.Row.Label + "   Edit phrase / Channel / DIV / Gate / Retrigger / Power";
		}

	if (!_feedback.empty() && std::chrono::steady_clock::now() < _feedbackUntil) return _feedback;
	if (Active() && (_gridBounds.Contains(cursor) || Offline()))
		return std::string(Offline() ? "No MIDI input selected. " : "") +
			"Click to toggle notes. Bottom row rests. ARP to apply, Esc to cancel.";
	if (!_button || cursor.X < _button->X || cursor.X >= _button->X + _button->W ||
		cursor.Y < _button->Y || cursor.Y >= _button->Y + _button->H) return {};
	const auto& row = _button->Row;
	if (Active()) return row.Label + "   Finish ARP / Esc to cancel";
	if (_button->Action != Command::Learn) return "ARP   Choose a MIDI stream";
	const auto take = row.Take.lock();
	return (take && take->IsMuted() ? "MUTED  " : "") + row.Label + "   " + Status(row)
		+ "   Right-click for streams";
}

void ArpControls::LayoutLiveButtons(utils::Size2d size, utils::Rect2d sourceStrip, utils::Rect2d selection)
{
	_hits.clear();
	constexpr int w = LiveSize.Width, h = LiveSize.Height, gap = 6;
	if (Active() || _editor || _list || _picker) return;
	for (const auto& row : _live)
	{
		const auto bus = row.Bus.lock();
		if (!bus || !bus->IsVisible() || std::ranges::any_of(_hits, [&](const Hit& hit) {
			return hit.Row.Bus.lock() == bus;
		})) continue;
		const auto rack = bus->GetGuiRack();
		if (!rack || !rack->IsVisible() || !rack->IsInView(size)) continue;
		const auto fader = rack->GetMasterSlider();
		const auto name = rack->StationLabel();
		if (!name || name->Active() || !fader || !fader->Parent() || !fader->Parent()->IsVisible()) continue;
		const int left = fader->GlobalPosition().X + (static_cast<int>(fader->GetSize().Width) - w) / 2;
		const auto clear = [&](int y) {
			const utils::Rect2d bounds{left, y, left + w, y + h};
			if (left < gap || left + w > int(size.Width) - gap || y < GuiStyle::StatusBarHeight + gap ||
				y + h > int(size.Height) - gap || !bounds.Intersected(sourceStrip).IsEmpty() ||
				!bounds.Intersected(selection).IsEmpty()) return false;
			if (_button && !bounds.Intersected({_button->X, _button->Y,
				_button->X + _button->W, _button->Y + _button->H}).IsEmpty()) return false;
			return std::ranges::none_of(_hits, [&](const Hit& hit) {
				return !bounds.Intersected({hit.X, hit.Y, hit.X + w, hit.Y + h}).IsEmpty();
			});
		};
		int y = name->GlobalPosition().Y + static_cast<int>(name->GetSize().Height) + gap;
		if (!clear(y))
		{
			y = rack->GlobalPosition().Y - h - gap;
			if (const auto vst = rack->VstRack()) y -= static_cast<int>(vst->BottomExtension() + vst->BottomInset());
			if (!clear(y)) continue;
		}
		const auto inputs = std::ranges::count_if(_live, [&](const Target& t) { return t.Bus.lock() == bus; });
		const auto armed = bus->LiveArpeggiator().Settings();
		const auto current = std::ranges::find_if(_live, [&](const Target& t) {
			return armed && t.Bus.lock() == bus && t.Device == armed->Device;
		});
		_hits.push_back({left, y, w, h, Command::LiveMenu, current == _live.end() ? row : *current,
			static_cast<unsigned>(inputs)});
	}
}

void ArpControls::Draw(base::DrawContext& ctx, utils::Size2d size, utils::Position2d cursor,
	const std::shared_ptr<MidiLoop>& editor, int top, base::SelectDepth depth, const glm::mat4& view, bool suppressed,
	utils::Rect2d sourceStrip, utils::Rect2d selection)
{
	_hits.clear();
	_button.reset();
	_closeBounds = _gridBounds = {};
	if (!_shortcut || size.Width < 80 || size.Height < 70 || (suppressed && !Active())) return;
	const int width = static_cast<int>(size.Width), height = std::clamp(top, 70, static_cast<int>(size.Height));
	const int w = std::min(610, width - 16), x = (width - w) / 2;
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
	auto control = [&](int left, int bottom, int span, const std::string& title, Command command,
		const Target& row, bool lit = false) {
		const utils::Rect2d bounds{left, bottom, left + span, bottom + 28};
		flat.Paint(ctx, left, bottom, span - 2, 28, lit ? glm::vec3{.06f,.39f,.29f} : glm::vec3{.08f,.15f,.19f},
			bounds.Contains(cursor) || lit ? 1.f : .94f, 4);
		text(left + 6, bottom + 2, span - 10, title, lit || bounds.Contains(cursor) ? mint : white);
		_hits.push_back({left, bottom, span, 28, command, row, 0});
	};
	if (!_list && !_picker)
	{
		const auto rect = LayoutButton(depth, view, size, top, editor);
		const bool active = Active();
		if (_button)
			(active ? _learning : _shortcut)->Paint(ctx, {rect.Left, rect.Bottom}, rect.Contains(cursor));
		if (!active && !editor && !_live.empty())
		{
			LayoutLiveButtons(size, sourceStrip, selection);
			for (const auto& hit : _hits)
			{
				const auto enabled = hit.Row.LiveSettings().Pattern.Enabled;
				const utils::Rect2d bounds{hit.X, hit.Y, hit.X + hit.W, hit.Y + hit.H};
				const bool over = bounds.Contains(cursor);
				(enabled ? _liveOn : _liveIdle)->Paint(ctx, {hit.X, hit.Y}, over);
				const glm::vec3 ink = enabled ? glm::vec3{.03f,.16f,.18f} : over ? white : mint;
				for (int step = 0; step < 3; ++step)
					for (int rank = 0; rank < 3; ++rank)
						flat.Paint(ctx, hit.X + 11 + 9*step, hit.Y + 9 + 7*rank,
							7, 5, ink, step == rank ? 1.f : .18f, 1.3f);
				text(hit.X + 44, hit.Y + (hit.H - 24)/2, hit.W - 49, "LIVE ARP", ink);
			}
		}
		if (active)
		{
			DrawLesson(ctx, size);
			_close->Paint(ctx, {_closeBounds.Left, _closeBounds.Bottom}, _closeBounds.Contains(cursor));
		}
		return;
	}
	if (_liveMenu && width < 436) { Cancel(); return; }
	auto rows = _liveMenu ? _live : _picker && !_latest.empty() ? _latest : _rows;
	if (_liveMenu)
	{
		const auto bus = _liveStation.lock();
		std::erase_if(rows, [&](const Target& row) { return !bus || row.Bus.lock() != bus; });
	}
	else if (!_picker)
	{
		const auto filter = _filter.lock();
		std::erase_if(rows, [&](const Target& row) {
			return !filter || row.Take.lock() != filter || (editor && row.Stream.lock() != editor);
		});
	}
	if (rows.empty()) { Cancel(); return; }
	const unsigned count = std::clamp((height - 160)/34, 1, 7);
	if (_page >= rows.size()) _page = 0;
	const int base = height - 38;
	flat.Paint(ctx,x,base,w,30,{.09f,.14f,.18f},.98f,5);
	if (_liveMenu) text(x+8,base+3,w-164,"Live ARP   /   " + rows.front().Label,mint);
	else
	{
		text(x+8,base+3,w-164,"Input   " + (_device.empty() ? std::string("Recorded device") : _device) + "   >   All layers on channel",mint);
		_hits.push_back({x,base,w-156,30,Command::Input,{},0});
	}
	text(x+w-68,base+3,64,"Close",white);
	_hits.push_back({x+w-74,base,74,30,Command::Cancel,{},0});
	if (rows.size() > count)
	{
		text(x+w-148,base+3,66,"Next >",white);
		_hits.push_back({x+w-156,base,82,30,Command::Page,{},_page+count});
	}
	const auto last = std::ranges::max_element(rows, {}, &Target::Last);
	for (unsigned i = _page; i < rows.size() && i < _page + count; ++i)
	{
		const auto& row = rows[i];
		const int bottom = base - 34 * (int(i-_page)+1);
		if (row.Live)
		{
			const auto settings = row.LiveSettings();
			const auto& phrase = settings.Pattern;
			const auto channel = settings.Channel ? std::to_string(settings.Channel) : "All";
			const int right = x + w;
			control(x, bottom, w-356, row.Label + "   Edit", Command::Learn, row);
			control(right-356, bottom, 76, "Ch " + channel, Command::Channel, row);
			control(right-280, bottom, 88, std::string("DIV ") + MidiQuantisation::FractionLabel(settings.Fraction), Command::Division, row);
			control(right-192, bottom, 64, std::to_string(phrase.Gate) + "%", Command::Gate, row);
			control(right-128, bottom, 74, phrase.Retrigger ? "Retrig" : "Cont.", Command::Retrigger, row);
			control(right-54, bottom, 54, phrase.Enabled ? "ON" : "OFF", Command::Power, row, phrase.Enabled);
			continue;
		}
		auto loop = row.Stream.lock();
		auto take = row.Take.lock();
		if (!loop || !take) continue;
		const auto pattern = loop->Arp();
		flat.Paint(ctx,x,bottom,w,32,{.08f,.12f,.16f},.97f,5);
		auto detail = row.Label + (take->IsMuted() ? "  MUTED" : "");
		if (auto bus = row.Bus.lock()) detail += bus->MidiDestinationNames(*loop, row.Channel);
		const int extra = pattern && !_picker && w >= 390 ? 160 : 0;
		text(x+8,bottom+4,w-160-extra,detail,
			_picker && row.Played && &row == &*last ? mint : white);
		text(x+w-148,bottom+4,104,"ARP Learn",mint);
		if (extra)
		{
			control(x+w-315, bottom+2, 76, pattern->Retrigger ? "Retrig" : "Cont.", Command::Retrigger, row);
			control(x+w-239, bottom+2, 84, "> LIVE", Command::SendLive, row);
		}
		_hits.push_back({x,bottom,w-69,32,Command::Learn,row,0});
		if (pattern)
		{
			text(x+w-61,bottom+4,59,pattern->Enabled ? "ON" : "OFF",pattern->Enabled ? mint : white);
			_hits.push_back({x+w-69,bottom,69,32,Command::Power,row,0});
		}
		if (_picker || rows.size() != 1 || !pattern) continue;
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
			const bool lit = pattern->Enabled && !pattern->Retrigger && (k + pattern->StartStep) % pattern->Count == j;
			flat.Paint(ctx,left+1,bottom-67,cell-2,32,mint,lit ? .4f : .09f,3);
			if (!step.Mask) flat.Paint(ctx,left+cell/2-4,bottom-52,8,2,white,.9f);
			for (int r = 0; r < 11; ++r)
				if (step.Velocity[r]) flat.Paint(ctx,left+cell/2-3,bottom-65+int(r*2.6f),6,3,mint,.35f+.65f*step.Velocity[r]/127,1);
			_hits.push_back({left,bottom-68,cell,34,Command::Replace,row,j});
		}
	}
}
