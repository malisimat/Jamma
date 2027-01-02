#include "ArpControls.h"
#include "../midi/MidiBlockTiming.h"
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
		if (auto current = bus->LiveArpeggiator().Settings(); current)
			return *current;
	auto initial = LiveArpSettings::Rising(Device);
	initial.Devices = Devices;
	initial.ReplacePattern(ArpPattern::Rising(3));
	initial.Pattern.Enabled = false;
	return initial;
}

MidiQuantisationFraction ArpControls::Target::Division() const
{
	if (auto take = Take.lock()) return take->ResolvedMidiQuantisation().Fraction;
	return LiveSettings().Fraction;
}

bool ArpControls::Target::SetDivision(MidiQuantisationFraction fraction, std::string& refusal) const
{
	const auto owner = Bus.lock();
	if (!owner || owner->MembershipRemoving() || owner->IsRemote() || Frozen()) return false;
	if (!Live)
	{
		const auto take = Take.lock();
		if (!take || take->IsReplacementMuted() || !std::ranges::count(owner->GetLoopTakes(), take)) return false;
	}
	if (fraction == Division()) return true;
	if (auto take = Take.lock())
	{
		auto settings = take->MidiQuantisation();
		settings.Fraction = fraction;
		auto stream = Stream.lock();
		return stream && take->TryEditMidiGrid(settings, stream.get(), &refusal);
	}
	else if (auto bus = Bus.lock(); Live && bus)
	{
		auto settings = LiveSettings();
		settings.Fraction = fraction;
		bus->LiveArpeggiator().Set(std::move(settings));
		return true;
	}
	return false;
}

ArpControls::Pattern ArpControls::Target::Current() const
{
	if (Live) return LiveSettings().ResolvedPattern();
	if (auto loop = Stream.lock()) return loop->Arp();
	return {};
}

// Called only by window feedback. Refresh on the job thread must never
// reconcile presentation order or use it to decide Quick Learn recency.
std::string ArpControls::Target::DisplayLabel() const
{
	const auto bus = Bus.lock();
	if (Live || !bus) return Label;
	const auto& takes = bus->GetLoopTakesInDisplayOrder();
	const auto it = std::ranges::find(takes, Take.lock());
	if (it == takes.end()) return Label;
	return bus->Name() + " / Take " + std::to_string(it - takes.begin() + 1) + " / " + Label;
}

bool ArpControls::Target::Same(const Target& other) const
{
	if (Live || other.Live) return Live && other.Live && Bus.lock() == other.Bus.lock();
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
	if (Live)
	{
		if (!bus) return false;
		auto settings = LiveSettings();
		if (value)
		{
			auto current = settings.ResolvedPattern();
			current.Enabled = value->Enabled;
			if (*value == current) settings.Pattern.Enabled = value->Enabled;
			else settings.ReplacePattern(*value);
		}
		else settings.Pattern.Enabled = false;
		bus->LiveArpeggiator().Set(std::move(settings));
		return true;
	}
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
		for (const auto& bus : route.Recipients)
		{
			if (!bus || bus->IsRemote() || bus->MembershipRemoving()) continue;
			const auto found = std::ranges::find_if(_live, [&](const Target& t) { return t.Bus.lock() == bus; });
			if (found != _live.end())
			{
				if (!std::ranges::count(found->Devices, device)) found->Devices.push_back(device);
				continue;
			}
			Target row{};
			row.Bus = bus;
			row.Live = true;
			row.Device = device;
			row.Label = bus->Name();
			row.Devices.push_back(device);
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
		for (const auto& take : bus->GetLoopTakes())
		{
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
				auto label = (row.Device.empty() ? "MIDI" : row.Device) + " ch " + channel;
				if (row.Loop->ArpWaitingForGrid()) label += "  Waiting for beat grid";
				else if (row.Loop->AllocationFailed()) label += "  ARP out of memory";
				else if (row.Loop->ArpTooDense() || row.Loop->ArpRateOverflow()) label += "  Try a coarser Take DIV";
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

// Refresh may run on the job thread. Only the window applies its result,
// including negative transitions for retained, replacement-muted takes.
bool ArpControls::ApplyRackRows(const Stations& stations) const
{
	bool changed = false;
	for (const auto& station : stations)
	{
		if (!station || station->IsRemote()) continue;
		bool any = false;
		for (const auto& take : station->GetLoopTakes())
		{
			if (!take) continue;
			const bool visible = !take->IsReplacementMuted() && std::ranges::any_of(_rows,
				[&](const Target& row) { return row.Take.lock() == take; });
			any |= visible;
			if (const auto rack = take->GetGuiRack()) changed |= rack->SetArpRowVisible(visible);
		}
		if (const auto rack = station->GetGuiRack()) changed |= rack->SetArpRowVisible(any);
	}
	return changed;
}

bool ArpControls::Connected(const Target& row, const std::string& device) const
{
	return std::ranges::any_of(_live, [&](const Target& t) {
		return t.Bus.lock() == row.Bus.lock() && std::ranges::count(t.Devices, device);
	});
}

std::shared_ptr<ArpInput> ArpControls::Input(const Target& row) const
{
	for (const auto& [name, port] : _ports)
		if (name == row.Device && Connected(row, name)) return port;
	for (const auto& [name, port] : _ports)
		if (Connected(row, name)) return port;
	return {};
}

bool ArpControls::Active() const
{
	return Viewing() || (_input && (_input->State() == Port::Learning || _input->State() == Port::Finished));
}

void ArpControls::Disarm()
{
	CancelDrag();
	if (_target && _target->Live)
	{
		const auto pattern = _target->LiveSettings().Pattern;
		if (!pattern.Count && pattern.Enabled) Change(*_target, std::nullopt);
	}
	if (Viewing())
		for (const auto& [name, port] : _ports)
			if (port->State() == Port::Choose) port->Cancel();
	if (_input)
	{
		_input->Cancel();
		for (const auto& [name, port] : _ports) port->LinkSwitch({}, 0);
	}
	for (auto& teacher : _teachers) teacher.Input->Cancel();
	_teachers.clear();
	Reservation->Others.clear();
	Reservation->Port.reset();
	_input.reset();
	_target.reset();
	_displayGate = {};
	_tools.clear();
	_stayOpen = false;
	_replace.reset();
	_gridBounds = {};
	_source = Source::None;
	_lesson = {};
	_flash.reset();
}

void ArpControls::Cancel(std::string reason)
{
	Disarm();
	ClearPresentation();
	_picker = _list = false;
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
	_pressed.reset();
	_keyHeld = _back = _escape = false;
}

void ArpControls::Context(bool modal, bool editor)
{
	if (modal != _modal || editor != _editor) ClearPresentation();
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
	std::string failure;
	if (_blocked || _modal) failure = "Finish other Learn or recording";
	else if (!row.Live && (!loop || !take || !bus || bus->MembershipRemoving() || take->IsReplacementMuted() ||
		!std::ranges::count(bus->GetLoopTakes(), take) ||
		(!row.Closing && (!take->HasSettledPlayback() || !loop->HasMusicalAttack()))))
		failure = "Recorded stream unavailable";
	else if (!input && row.Closing) failure = "Choose a connected input";
	else if (row.Frozen()) failure = "Unfreeze " + row.Label + " to change ARP";
	else if (std::ranges::any_of(_recording, [&](const auto& name) { return name.empty() || Connected(row, name); }))
		failure = "Keyboard is recording";
	if (!failure.empty())
	{
		if (_input) Cancel();
		if (!prepareOnly) Notify(std::move(failure));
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
		if (_input) Disarm();
		_input = input;
		_lesson = {};
		_flash.reset();
		for (const auto& [name, port] : _ports) if (port == input) Reservation->Device = name;
		Reservation->Port = input;
		_input->Prepare(++_id, _rig);
		for (const auto& [name, port] : _ports) port->LinkSwitch(_input, _id);
	}
	_target = row;
	if (!prepareOnly)
	{
		if (_list || _picker) ClearPresentation();
		_list = _picker = false;
		_feedback.clear();
		_input->Toggle();
		JoinInputs();
	}
}

void ArpControls::JoinInputs()
{
	if (!_teachers.empty() || !_input || !_target || _input->State() != Port::Learning) return;
	_teachers.push_back({_input});
	for (const auto& [name, port] : _ports)
		if (port && port != _input && Connected(*_target, name))
		{
			Reservation->Others.emplace_back(name, port);
			port->Prepare(_id, _rig);
			port->Toggle();
			_teachers.push_back({port});
		}
}

void ArpControls::FinishInputs()
{
	if (_input->State() == Port::Learning) _input->Toggle();
	for (auto& teacher : _teachers)
		if (teacher.Input->State() == Port::Learning) teacher.Input->Toggle();
}

void ArpControls::Drain()
{
	if (!_input) return;
	// Merge the endpoint queues in sample order. A shared pitch stays down
	// until the last keyboard releases it.
	if (_teachers.empty()) _teachers.push_back({_input});
	for (size_t i = 0; i < 256 * _teachers.size(); ++i)
	{
		Teacher* next = nullptr;
		Port::Item item{}, candidate{};
		for (auto& teacher : _teachers)
			if (teacher.Input->Notes.Peek(candidate) && (!next ||
				MidiSampleDelta(candidate.Event.sampleOffset, item.Event.sampleOffset) < 0))
			{
				next = &teacher;
				item = candidate;
			}
		if (!next) break;
		if (!next->Input->Notes.Pop(item) || item.Lesson != _id) continue;
		const auto& event = item.Event;
		const auto slot = event.Channel()*128 + (event.data1 & 127);
		next->Held[slot] = event.IsNoteOn();
		if (event.IsNoteOff() && std::ranges::any_of(_teachers, [&](const Teacher& t) { return t.Held[slot]; })) continue;
		if (_source == Source::None && event.IsNoteOn()) _source = Source::Keyboard;
		_lesson.Accept(event);
		if (event.IsNoteOn()) _flash.set(event.data1 % 12);
	}
}

void ArpControls::Change(const Target& row, const Pattern& pattern)
{
	if (row.Live)
	{
		row.Apply(pattern);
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

bool ArpControls::IsStaleUndo(const std::shared_ptr<base::ActionUndo>& entry)
{
	const auto edit = std::dynamic_pointer_cast<Edit>(entry);
	if (!edit) return false;
	const auto bus = edit->Row.Bus.lock();
	const auto take = edit->Row.Take.lock();
	const auto stream = edit->Row.Stream.lock();
	return !bus || !take || !stream || !std::ranges::count(bus->GetLoopTakes(), take)
		|| !std::ranges::count(take->GetMidiLoops(), stream);
}

void ArpControls::TransferUndo(actions::ActionUndoHistory& history)
{
	for (auto& edit : _edits) history.Add(edit);
	_edits.clear();
}

void ArpControls::Pump(std::mutex& mutex, const Stations& stations, const RigSnapshot& rig, MidiRouter::ArpPorts ports, bool blocked, bool gateOpen)
{
	_mutex = &mutex;
	// A saved grid has no teaching port. A reorder briefly closes input
	// admission and republishes the Rig without replacing the grid's owner.
	if ((_rig != rig.Revision && !Viewing()) || _ports != ports) Reset();
	_rig = rig.Revision;
	_ports = std::move(ports);
	_blocked = blocked || _modal || !gateOpen;
	_keyBound = false;
	for (const auto& trigger : rig.Rig.Triggers)
		for (const auto* list : {&trigger.ControlBindings.Activate, &trigger.ControlBindings.Ditch})
			for (const auto& b : *list)
				if (b.Source == io::RigFile::BindingSource::Keyboard &&
					(b.Press.Code == VK_F10 || b.Release.Code == VK_F10)) _keyBound = true;
	Refresh(stations);
	RefreshLive(rig);
	for (const auto& station : stations)
	{
		if (!station || station->IsRemote()) continue;
		if (station->ConsumeMidiOverload())
			Notify(station->Name() + " MIDI overload - reduce notes or use a coarser DIV");
		auto& arp = station->LiveArpeggiator();
		const auto current = arp.Settings();
		const auto route = std::ranges::find_if(_live, [&](const Target& t) { return t.Bus.lock() == station; });
		if (route == _live.end())
		{
			if (current && !current->Devices.empty())
			{
				auto offline = *current;
				offline.Devices.clear();
				arp.Set(std::move(offline));
			}
			continue;
		}
		// Track physical keys before the first click on Live ARP.
		if (!current) arp.Set(route->LiveSettings());
		else if (route->Devices != current->Devices)
		{
			auto updated = *current;
			updated.Devices = route->Devices;
			arp.Set(std::move(updated));
		}
	}
	const auto& targets = _target && _target->Live ? _live : _rows;
	// A visible grid need not own the keyboard. Keep the MIDI port free for
	// playback until Learn is explicitly armed or a new stream needs a phrase.
	if (Viewing())
	{
		// Consume pedal edges here so closing a grid cannot arm a later lesson.
		for (auto& [name, port] : _ports)
			if (port->State() == Port::Choose) port->Cancel();
		if (blocked || _modal || _target->Frozen() ||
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
		JoinInputs();
		for (const auto& teacher : _teachers)
		{
			const auto state = teacher.Input->State();
			if (state == Port::Failed || state == Port::Busy || state == Port::Idle)
			{ Cancel(state == Port::Busy ? "Release keys/pedal" : "ARP input unavailable"); return; }
			if (state == Port::Finished) FinishInputs();
		}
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
			// Do not replace draft notes underneath a detached drag preview.
			if (_drag) return;
			Drain();
			if (_target->Closing)
			{
				if (_latest.empty() || _latest.front().Close != _target->Close ||
					!std::ranges::any_of(_latest, [&](const Target& t) {
						return t.Take.lock() == _target->Take.lock() && t.Device == _target->Device &&
							(!_target->Played || t.Same(*_target)); }))
				{ Cancel("Recording failed or empty"); return; }
				if (_groupClosing) return;
				if (_latest.size() > 1) { if (!_picker) ClearPresentation(); _picker = true; return; }
				_target = _latest.front();
			}
			if (!std::ranges::any_of(targets, [&](const auto& row) { return row.Same(*_target); }) ||
				_target->Frozen() || std::ranges::any_of(_recording, [&](const auto& device) {
					return Reservation->Uses(device);
				}))
			{ Cancel("ARP target or input unavailable"); return; }
			if (phase != Port::Finished || std::ranges::any_of(_teachers, [](const Teacher& t) {
				return !t.Input->Settled();
			})) return;
			Drain();
			if (std::ranges::any_of(_teachers, [&](const Teacher& t) { return t.Input->Overflowed(_id); })) { Cancel("ARP input overflow"); return; }
			const auto resume = _stayOpen ? _target : std::nullopt;
			Finish();
			if (resume) _target = resume;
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
	if (_drag && !_drag->StartDivision) return _drag->Preview;
	// The first key starts a fresh lesson. The first click edits the saved phrase.
	if (_source == Source::None && _target && !_replace)
	{
		if (auto pattern = _target->Current()) return *pattern;
		if (_input)
		{
			auto pattern = ArpPattern::Rising(3);
			pattern.Retrigger = false;
			return pattern;
		}
	}
	return _lesson.Draft;
}

void ArpControls::Finish()
{
	SyncGridUndo();
	const auto row = *_target;
	auto pattern = _lesson.Finish();
	const auto replacement = _replace;
	const auto source = _source;
	const bool useDefault = source == Source::None && _input && !row.Current() && !replacement;
	if (useDefault) pattern = GridPattern();
	Cancel();
	if (source == Source::None && !useDefault) return;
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
		pattern.Enabled = current->Enabled;
		pattern.Gate = current->Gate;
		pattern.Retrigger = current->Retrigger;
		pattern.FirstCellDelay = current->FirstCellDelay;
		pattern.StartStep = pattern.Count ? current->StartStep % pattern.Count : 0;
	}
	if (row.Live) pattern.Enabled = true;
	if (pattern == current) return;
	if (pattern.Valid()) Change(row, pattern);
	else if (source == Source::Grid && current)
	{
		if (row.Live)
		{
			pattern.Count = pattern.StartStep = 0;
			Change(row, pattern);
		}
		else Change(row, std::nullopt);
	}
	else Notify("No playable phrase - kept previous ARP");
}

void ArpControls::Open(Target row)
{
	if (!row.Live && !row.Current()) { Start(row, false); return; }
	Cancel();
	if (row.Frozen()) { Notify("Unfreeze " + row.Label + " to change ARP"); return; }
	_target = row;
}

void ArpControls::SyncGridUndo()
{
	// Empty columns are a local convenience after deleting the last cell.
	// Once undo restores a saved phrase it owns the grid again.
	if (Viewing() && !_target->Live && _source == Source::Grid && !_lesson.Draft.Valid()
		&& _target->Current())
	{
		_lesson.Draft = {};
		_source = Source::None;
	}
}

void ArpControls::ApplyCells()
{
	if (!Viewing() || _replace) return;
	auto pattern = _lesson.Draft;
	const auto current = _target->Current();
	if (current)
	{
		pattern.Gate = current->Gate;
		pattern.Retrigger = current->Retrigger;
		pattern.Enabled = current->Enabled;
	}
	pattern.StartStep = pattern.Count ? pattern.StartStep % pattern.Count : 0;
	const bool audible = pattern.Valid();
	if (!audible && _target->Live) pattern.Count = pattern.StartStep = 0;
	const Pattern value = audible || _target->Live ? Pattern{pattern} : std::nullopt;
	if (current != value) Change(*_target, value);
	// Keep empty columns available while building a phrase out of rests.
	if (audible || !_lesson.Draft.Count)
	{
		_lesson.Draft = {};
		_source = Source::None;
	}
}

void ArpControls::CopyToLive(const Target& row)
{
	const auto bus = row.Bus.lock();
	const auto take = row.Take.lock();
	auto pattern = row.Current();
	if (!bus || !take || !pattern) return;
	const auto found = std::ranges::find_if(_live, [&](const Target& t) { return t.Bus.lock() == bus; });
	if (found == _live.end()) { Notify("Connect a MIDI input to this Station"); return; }
	auto settings = found->LiveSettings();
	settings.ReplacePattern(*pattern);
	settings.Pattern.StartStep = settings.Pattern.FirstCellDelay = 0;
	settings.Pattern.Enabled = settings.Pattern.Retrigger = true;
	settings.Fraction = take->ResolvedMidiQuantisation().Fraction;
	bus->LiveArpeggiator().Set(std::move(settings));
	Notify("Copied to Live   " + found->Label);
}

void ArpControls::GridAction(Tool hit)
{
	if (!_target || _target->Frozen()) return;
	if (hit.Action == Command::Velocity)
	{
		_drawVelocity = static_cast<std::uint8_t>(hit.Step);
		return;
	}
	const auto row = *_target;
	const auto bus = row.Bus.lock();
	const auto take = row.Take.lock();
	if (!bus || (!row.Live && !take)) return;
	if (hit.Action == Command::Learn)
	{
		if (_input)
		{
			if (_input->State() == Port::Learning) { _stayOpen = true; FinishInputs(); }
			return;
		}
		if (!Input(row)) { Notify("No MIDI input"); return; }
		if (_source != Source::None) Finish();
		Start(row, false);
		return;
	}
	if (hit.Action == Command::Channel)
	{
		auto settings = row.LiveSettings();
		settings.Channel = (settings.Channel + 1) % 17;
		bus->LiveArpeggiator().Set(std::move(settings));
		return;
	}
	auto pattern = row.Current();
	if (!pattern) return;
	if (hit.Action == Command::Power) pattern->Enabled = !pattern->Enabled;
	else if (hit.Action == Command::Retrigger) pattern->Retrigger = !pattern->Retrigger;
	else if (hit.Action == Command::Gate) pattern->CycleGate();
	else return;
	Change(row, pattern);
}

void ArpControls::Run(const Hit& hit)
{
	if (hit.Action == Command::Page) { _page = hit.Step; ClearPresentation(); return; }
	if (hit.Action == Command::Live)
	{
		if (!std::ranges::any_of(_live, [&](const Target& t) { return t.Same(hit.Row); })) return;
		auto pattern = hit.Row.LiveSettings().ResolvedPattern();
		pattern.Enabled = !pattern.Enabled;
		Cancel();
		Change(hit.Row, pattern);
		if (pattern.Enabled) Open(hit.Row);
		return;
	}
	if (Active())
	{
		if (_picker && hit.Action == Command::Open && _target && hit.Row.Close == _target->Close)
		{ _target = hit.Row; _picker = false; ClearPresentation(); }
		else if (hit.Action == Command::Quick)
		{
			if (Viewing()) Finish();
			else FinishInputs();
		}
		return;
	}
	if (hit.Action == Command::Streams)
	{
		Disarm();
		ClearPresentation();
		_filter = hit.Row.Take;
		_page = 0;
		_list = true;
		return;
	}
	if (hit.Action == Command::Quick)
	{
		if (_latest.size() == 1) Start(_latest.front(), false);
		else if (!_latest.empty() || !_rows.empty())
		{ Disarm(); ClearPresentation(); _picker = true; _page = 0; }
		return;
	}
	if (hit.Action == Command::Open &&
		std::ranges::any_of(_rows, [&](const auto& t) { return t.Same(hit.Row); })) Open(hit.Row);
}

bool ArpControls::Key(const actions::KeyAction& key, bool contextual)
{
	const bool down = key.KeyActionType == actions::KeyAction::KEY_DOWN;
	if (key.KeyChar == VK_F10)
	{
		if (!down && _keyHeld) { _keyHeld = false; return true; }
		if (_keyBound || contextual || _modal) return false;
		if (down && !_keyHeld && !_drag) Run({0, 0, 0, 0, Command::Quick, {}, 0});
		_keyHeld = down;
		return true;
	}
	if (!down && key.KeyChar == VK_BACK && std::exchange(_back, false)) return true;
	if (!down && key.KeyChar == VK_ESCAPE && std::exchange(_escape, false)) return true;
	if (_modal) return false;
	if (key.KeyChar == VK_ESCAPE && (Active() || _list || _picker))
	{
		if (down) { _escape = true; Cancel(Viewing() && !_replace ? "" : "ARP cancelled"); }
		return true;
	}
	if (key.KeyChar == VK_BACK && Active())
	{
		SyncGridUndo();
		if (_drag) return true;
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
			ApplyCells();
		}
		return true;
	}
	return false;
}

void ArpControls::CancelDrag()
{
	if (_drag && _drag->VelocityMoved && Viewing() && _drag->Before != _drag->Preview &&
		_target->Current() == _drag->Preview)
		_target->Apply(_drag->Before);
	_drag.reset();
}

bool ArpControls::Move(const actions::TouchMoveAction& action)
{
	if (action.Origin == actions::TouchMoveAction::Provenance::CaptureCancellation) _pressed.reset();
	if (!_drag) return false;
	if (_pressed && (action.Touch != _pressed->first || (action.Touch == actions::TouchAction::TOUCH_FINGER
		&& action.Index != _pressed->second))) return false;
	if (action.Origin == actions::TouchMoveAction::Provenance::CaptureCancellation || !Active())
	{
		CancelDrag();
		_pressed.reset();
		return true;
	}
	if (action.Origin != actions::TouchMoveAction::Provenance::DeliveredPointer) return true;
	auto& drag = *_drag;
	drag.Delta = action.IsRelative ? std::clamp(drag.Delta + action.RelativeDelta.Y, -1000000, 1000000)
		: action.Position.Y - drag.StartY;
	auto& pattern = drag.Preview;
	if (drag.StartDivision)
	{
		std::string refusal;
		if (!_target->SetDivision(MidiQuantisation::ResolveDragFraction(*drag.StartDivision, drag.Delta), refusal))
			Notify(refusal.empty() ? "DIV unchanged - target unavailable" : refusal);
		else _feedback.clear();
	}
	else if (drag.Button == 2)
	{
		const int initial = drag.Before.Steps[drag.Column].Velocity[drag.Rank];
		drag.VelocityMoved |= std::abs(drag.Delta) >= 4;
		const auto next = static_cast<std::uint8_t>(std::clamp(initial + drag.Delta / 4, 1, 127));
		auto& velocity = pattern.Steps[drag.Column].Velocity[drag.Rank];
		if (velocity == next) return true;
		// Publish for the next attack. Learn and replacement drafts stay private.
		if (Viewing() && _target->Current() != pattern) return true;
		const auto previous = std::exchange(velocity, next);
		if (Viewing() && !_target->Apply(pattern))
		{
			velocity = previous;
			Notify("ARP not applied - stream busy");
		}
	}
	else
	{
		pattern = drag.Before;
		pattern.Count = std::clamp(int(pattern.Count) + drag.Delta / 10, 0, int(pattern.Steps.size()));
		std::fill(pattern.Steps.begin() + pattern.Count, pattern.Steps.end(), ArpStep{});
	}
	return true;
}

bool ArpControls::Touch(const actions::TouchAction& action,
	const std::function<bool(int, utils::Position2d)>& beginRelative)
{
	SyncGridUndo();
	const auto pointer = std::pair{action.Touch, action.Index};
	if (action.State == actions::TouchAction::TOUCH_UP && _pressed != pointer) return false;
	if (action.State == actions::TouchAction::TOUCH_DOWN && (_modal || _pressed)) return false;
	const bool right = action.Touch == actions::TouchAction::TOUCH_MOUSE && action.Index == 2;
	if (action.Touch == actions::TouchAction::TOUCH_MOUSE && action.Index != 0 && !right) return false;
	if (_drag)
	{
		if (action.State == actions::TouchAction::TOUCH_UP && action.Index == _drag->Button)
		{
			const bool cycle = right && !_drag->VelocityMoved;
			if (Active() && _drag->VelocityMoved && _drag->Preview != _drag->Before)
				_drawVelocity = _drag->Preview.Steps[_drag->Column].Velocity[_drag->Rank];
			if (_drag->VelocityMoved && Viewing())
			{
				// Playback already has the last successful value. Record one undo for the gesture.
				if (!_target->Live && _drag->Preview != _drag->Before && _target->Current() == _drag->Preview)
					_edits.push_back(std::make_shared<Edit>(*_target, _drag->Before, _drag->Preview, *_mutex));
			}
			else if (Active() && (cycle || _drag->Preview != _drag->Before))
			{
				_lesson.Draft = _drag->Preview;
				if (cycle) _lesson.ToggleCell(_drag->Column, _drag->Rank + 1, true);
				_source = Source::Grid;
				ApplyCells();
			}
			_drag.reset();
			_pressed.reset();
		}
		return true;
	}
	if (action.State == actions::TouchAction::TOUCH_UP) { _pressed.reset(); return true; }
	const auto p = action.Position;
	const auto begin = [&](unsigned column, unsigned rank) {
		const auto phrase = GridPattern();
		_drag = Drag{phrase, phrase, action.Index, p.Y, 0, column, rank};
		if (beginRelative && action.Touch == actions::TouchAction::TOUCH_MOUSE) beginRelative(action.Index, p);
	};
	if (Active() && _closeBounds.Contains(p))
	{
		_pressed = pointer;
		if (Viewing() && !_replace) Cancel();
		else Cancel("ARP cancelled");
		return true;
	}
	if (Active()) for (const auto& tool : _tools)
		if (p.X >= tool.X && p.X < tool.X + tool.W && p.Y >= tool.Y && p.Y < tool.Y + tool.H)
		{
			_pressed = pointer;
			if (tool.Action == Command::Division && !right)
			{
				begin(0, 0);
				_drag->StartDivision = _target->Division();
			}
			else if (tool.Action == Command::Length)
			{
				if (!right && !_lesson.Pending.Mask && !_lesson.Rest) begin(0, 0);
			}
			else if (!right) GridAction(tool);
			return true;
		}
	if (Active() && _gridBounds.Contains(p))
	{
		_pressed = pointer;
		if (_input && _input->State() != Port::Learning) return true;
		Drain();
		// Invert the integer boundaries used for drawing, including uneven cells.
		const auto cell = [](int offset, int span, int count) {
			return static_cast<unsigned>(((offset + 1) * count - 1) / span);
		};
		const auto col = cell(p.X - _gridBounds.Left, _gridBounds.Right - _gridBounds.Left, _columns);
		const auto row = cell(p.Y - _gridBounds.Bottom, _gridBounds.Top - _gridBounds.Bottom, 12);
		if (right)
		{
			const auto phrase = GridPattern();
			if (row && col < phrase.Count && phrase.Steps[col].Velocity[row-1])
			{
				begin(col, row-1);
				return true;
			}
			if (!row && Viewing() && !_target->Live && _source == Source::None && col < phrase.Count)
			{
				const auto row = *_target;
				Start(row, false);
				if (Active()) _replace = col;
			}
			if (!row) return true;
		}
		if (_source == Source::None) _lesson.Draft = GridPattern();
		auto& draft = _lesson.Draft;
		if (!right && (action.Modifiers & base::Action::MODIFIER_ALT) && !_replace)
		{
			if (col < draft.Count)
			{
				std::move(draft.Steps.begin()+col+1, draft.Steps.begin()+draft.Count, draft.Steps.begin()+col);
				draft.Steps[--draft.Count] = {};
				_source = Source::Grid;
				ApplyCells();
			}
			return true;
		}
		const bool adding = row && !draft.Steps[col].Velocity[row-1];
		if (_lesson.ToggleCell(col, row, (action.Modifiers & base::Action::MODIFIER_SHIFT) != 0))
		{
			if (adding) draft.Steps[col].Velocity[row-1] = _drawVelocity;
			_source = Source::Grid;
			ApplyCells();
		}
		else Notify("Release the held shape first");
		return true;
	}
	if (_button && p.X >= _button->X && p.X < _button->X + _button->W &&
		p.Y >= _button->Y && p.Y < _button->Y + _button->H)
	{
		_pressed = pointer;
		const auto hit = *_button;
		if (right) { if (!hit.Row.Live) CopyToLive(hit.Row); return true; }
		Run(hit);
		return true;
	}
	for (const auto& hit : _hits)
		if (p.X >= hit.X && p.X < hit.X + hit.W && p.Y >= hit.Y && p.Y < hit.Y + hit.H)
		{
			_pressed = pointer;
			if (!right) Run(Hit(hit));
			else if (hit.Action == Command::Live && !Active() && hit.Row.LiveSettings().Pattern.Enabled)
				Open(hit.Row);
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
		p.Size = ButtonSize;
		p.MinSize = {80, ButtonSize.Height};
		p.TextureShader = "texture";
		p.Texture = "arp_idle";
		p.OverTexture = "arp_idle_over";
		_shortcut = std::make_shared<Shortcut>(p);
		_shortcut->Init();
		p.Texture = "vst_open";
		p.OverTexture = "vst_open_over";
		_learning = std::make_shared<Shortcut>(p);
		_learning->Init();
		GuiButtonParams close;
		close.Size = close.MinSize = {ToolHeight, ToolHeight};
		close.Texture = "trigger_close";
		close.OverTexture = "trigger_close_over";
		_close = std::make_shared<Shortcut>(close);
		_close->Init();
	}
	_shortcut->InitResources(lib, force);
	_learning->InitResources(lib, force);
	_close->InitResources(lib, force);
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
	for (auto& label : {&_arpLabel, &_liveLabel, &_lengthLabel, &_divisionLabel, &_gridLabel})
	{
		auto p = GuiLabelParams::PanelHeader("", 480, 24);
		if (label == &_divisionLabel || label == &_gridLabel) p.CenterHorizontally = true;
		p.MinSize = {0, 0};
		p.WrapWidth = 0;
		p.Ellipsize = true;
		if (!*label) *label = std::make_shared<GuiLabel>(p);
		(*label)->InitResources(lib, force);
	}
}

void ArpControls::Release()
{
	for (auto* button : {&_shortcut, &_learning, &_close})
	{
		if (!*button) continue;
		(*button)->ReleaseResources();
		(*button)->DetachGuiOwnershipForRetirement();
		button->reset();
	}
	for (auto& shape : _art) if (shape) shape->ReleaseResources();
	for (auto& label : {&_arpLabel, &_liveLabel, &_lengthLabel, &_divisionLabel, &_gridLabel}) if (*label) (*label)->ReleaseResources();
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
	const int top = std::min(static_cast<int>(viewport.Height), grid.Top + ToolHeight + ToolGap);
	return {grid.Right - ToolHeight, top - ToolHeight, grid.Right, top};
}

void ArpControls::DrawLesson(base::DrawContext& ctx, utils::Size2d size)
{
	const auto grid = LessonBounds(size);
	const int x = grid.Left, y = grid.Bottom, w = grid.Right - x, h = grid.Top - y;
	const auto phrase = GridPattern();
	const int cols = _columns;
	const auto now = std::chrono::steady_clock::now();
	const auto elapsed = std::chrono::duration<float>(now - _lastGridFrame).count();
	_lastGridFrame = now;
	// Ease the gate itself so an interrupted change resumes from the visible shape.
	const float blend = 1.f - std::exp(-elapsed / .045f);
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
		const int left = x + w*col/cols, right = x + w*(col+1)/cols;
		const int span = std::max(1, right - left - (right-left >= 20 ? 6 : 2));
		for (unsigned r = 0; r < step.Velocity.size(); ++r)
		{
			auto& shown = _displayGate[col][r];
			const auto velocity = step.Velocity[r];
			if (!velocity) { shown = 0; continue; }
			const float gate = static_cast<float>(step.GateAt(r, phrase.Gate));
			shown = !shown || pending ? gate : std::lerp(shown, gate, blend);
			const float stretch = pending ? 0.f : std::clamp((shown-25.f)/75.f, 0.f, 1.f);
			// At full size the velocity presets are 5, 8 and 11 px tall. Reserve width for gate length.
			// Keep at least 2, 3 and 4 px for the presets on narrow 32-step grids.
			const float scale = std::min(cell, std::max(4.5f, span*.65f));
			const float diameter = scale * (.18f + .72f*(velocity-1)/126);
			const int d = std::max(1, int(std::round(diameter)));
			const float shortWidth = std::min(float(d), span*.65f);
			const int width = int(std::round(std::lerp(shortWidth, float(span), stretch)));
			const float radius = std::lerp(d*.5f, std::min(2.5f, d*.25f), stretch);
			const int cy = y + h*(2*int(r)+3)/24;
			_art[pending ? 1 : 0]->Paint(ctx, left+(right-left-width+1)/2, cy-d/2,
				width, d, colors[r], alpha, radius);
		}
	}
}

utils::Rect2d ArpControls::LayoutButton(base::SelectDepth depth, const glm::mat4& view,
	utils::Size2d size, int top, const std::shared_ptr<MidiLoop>& editor)
{
	SyncGridUndo();
	_button.reset();
	_gridBounds = Active() && !_picker && !_list ? LessonBounds(size) : utils::Rect2d{};
	if (!_gridBounds.IsEmpty())
	{
		const auto phrase = GridPattern();
		_columns = _replace ? 1 : std::clamp(OccupiedColumns(phrase) + 1, 1, static_cast<int>(phrase.Steps.size()));
	}
	_closeBounds = !_gridBounds.IsEmpty() ? LessonCloseBounds(size) : utils::Rect2d{};
	constexpr int w = ButtonSize.Width, h = ButtonSize.Height, gap = 6;
	LayoutTools();
	const int width = static_cast<int>(size.Width);
	const int bottom = std::max(GuiStyle::StatusBarHeight, GuiStyle::StatusMessageBounds(size).Top);
	if (_picker || _list || width < w + 2 * gap || top < bottom + h + 2 * gap) return {};
	auto place = [&](int x, int y, Command command, const Target& row) {
		// Keep Finish clickable when the pinned rack moves under the lesson.
		if (!_gridBounds.IsEmpty())
		{
			const utils::Rect2d panel{_gridBounds.Left, _gridBounds.Bottom - KeyStripHeight - ToolGap - ToolHeight,
				_gridBounds.Right, _closeBounds.Top};
			if (!panel.Intersected({x, y, x + w, y + h}).IsEmpty())
			{
				x = (width - w) / 2;
				y = panel.Top + gap;
				if (y + h > top) y = std::max(0, panel.Bottom - gap - h);
			}
		}
		_button = Hit{x, y, w, h, command, row, 0};
		return utils::Rect2d{x, y, x + w, y + h};
	};
	// Pin the stream, not a screen position. Use the same rack layout during Learn.
	if (Active() && _target->Live)
	{
		// Keep just this shortcut when the Station rack is suppressed. Closing
		// the editor must leave the current live pattern playing.
		if (const auto station = _target->Bus.lock(); station && depth == base::DEPTH_STATION)
		{
			const auto label = station->GetGuiRack()->StationLabel();
			if (label)
			{
				const auto p = label->GlobalPosition();
				const auto x = p.X + (static_cast<int>(GuiStationLabel::LabelWidth) - w) / 2;
				const auto y = p.Y - h - gap;
				if (x >= gap && x + w + gap <= width && y >= bottom + gap && y + h <= top)
					return place(x, y, Command::Quick, *_target);
			}
		}
		return place((width - w) / 2, top - h - gap, Command::Quick, *_target);
	}
	const Target* chosen = Active() ? &*_target : nullptr;
	auto command = chosen ? Command::Quick : Command::Open;
	if (editor)
	{
		if (chosen) return place((width - w) / 2, top - h - gap, command, *chosen);
		for (const auto& row : _rows)
			if (row.Stream.lock() == editor) return place((width - w) / 2, top - h - gap, Command::Open, row);
		return {};
	}
	if (_editor) return {};

	// Selection affects only this button. The pedal and F10 retain recording recency.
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
		if (!recent->Close) return place(width - w - gap, top - h - gap, _rows.size() == 1 ? Command::Open : Command::Quick, *recent);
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
	if (fader && fader->Parent() && (Active() || fader->Parent()->IsVisible()) && rack->IsInView(size))
	{
		const auto pos = fader->GlobalPosition();
		double left = pos.X + (static_cast<int>(fader->GetSize().Width) - w) / 2;
		double below = pos.Y - GuiRack::ArpGap - h;
		if (atStation)
		{
			const auto anchor = project(origin);
			if (!anchor) return fit(width - w - gap, top - h - gap);
			const auto offset = station->GlobalPosition();
			left += anchor->x - offset.X;
			below += anchor->y - offset.Y;
		}
		// Clamping a clipped row upward can steal the bottom of a fader.
		if (below < bottom + gap)
		{
			const double rackLeft = left - (static_cast<int>(fader->GetSize().Width) - w) / 2
				+ rack->GlobalPosition().X - pos.X;
			const auto right = rackLeft + rack->GetSize().Width + gap;
			if (right + w + gap <= width) return fit(right, below);
			if (rackLeft >= w + 2 * gap) return fit(rackLeft - w - gap, below);
			const auto above = below + GuiRack::ArpGap + h + fader->GetSize().Height + rack->SendRowHeight() + gap;
			if (above + h + gap <= top) return fit(left, above);
			return {};
		}
		return fit(left, below);
	}
	// With the controls off screen, follow the projected take to the viewport edge.
	const auto scale = static_cast<float>(station->ModelScale());
	const auto anchor = project(origin + take->ModelPosition() * utils::Position3d{scale, scale, scale});
	if (!anchor) return fit(width - w - gap, top - h - gap);
	return fit(anchor->x - w / 2, anchor->y - h / 2);
}

void ArpControls::LayoutTools()
{
	_tools.clear();
	if (_gridBounds.IsEmpty() || !_target || _replace) return;
	const auto& row = *_target;
	const auto bus = row.Bus.lock();
	if (!bus) return;
	const int left = _gridBounds.Left, width = _gridBounds.Right - left;
	int x = left;
	const int slot = std::min(32, (width - ToolHeight - 40) / 4);
	const auto add = [&](Command command, unsigned value = 0) {
		if (slot >= 16)
			_tools.push_back({x, _closeBounds.Bottom, slot - 2, ToolHeight, command, value});
		x += slot;
	};
	const int bottom = _gridBounds.Bottom - KeyStripHeight - ToolGap - ToolHeight;
	_gridLabelBounds = {};
	const int divisionWidth = std::min(width, std::clamp(width - 108, 84, 100));
	const int labelSpace = width >= 192 ? 56 : 0;
	const int presetWidth = std::min(32, (width - divisionWidth - labelSpace - 4) / 3);
	if (presetWidth >= 16)
	{
		int presetX = left;
		for (unsigned velocity : {48u, midi::ArpStep::MediumVelocity, 127u})
		{
			_tools.push_back({presetX, bottom, presetWidth - 2, ToolHeight, Command::Velocity, velocity});
			presetX += presetWidth;
		}
		if (labelSpace)
		{
			const int right = _gridBounds.Right - divisionWidth - ToolGap;
			const int labelWidth = std::min(76, right - presetX - ToolGap);
			const int start = presetX + (right - presetX - labelWidth + ToolGap) / 2;
			_gridLabelBounds = {start, bottom, start + labelWidth, bottom + ToolHeight};
		}
	}
	_tools.push_back({_gridBounds.Right - divisionWidth, bottom, divisionWidth, ToolHeight, Command::Division, 0});
	if (Input(row)) add(Command::Learn, _input != nullptr);
	if (width >= 64) _tools.push_back({_closeBounds.Left - 38, _closeBounds.Bottom, 34, ToolHeight, Command::Length, GridPattern().Count});
	if (!Viewing()) return;
	const auto pattern = row.Current();
	if (pattern)
	{
		if (!row.Live) add(Command::Power, pattern->Enabled);
		add(Command::Gate, pattern->Gate);
		add(Command::Retrigger, pattern->Retrigger);
		if (row.Live) add(Command::Channel, row.LiveSettings().Channel);
	}
}

std::string ArpControls::Feedback(utils::Position2d cursor) const
{
	if (!_feedback.empty() && std::chrono::steady_clock::now() < _feedbackUntil) return _feedback;
	if (_drag && _drag->Button == 2) return "Velocity " +
		std::to_string(_drag->Preview.Steps[_drag->Column].Velocity[_drag->Rank]);
	if (_gridBounds.Contains(cursor)) return "Right-click a strike for length or the rest lane to replace. Right-drag for velocity";
	if (Active() && _closeBounds.Contains(cursor))
		return Viewing() && !_replace ? "Close grid" : "Cancel edits (Esc)";
	for (const auto& t : _tools)
		if (cursor.X >= t.X && cursor.X < t.X+t.W && cursor.Y >= t.Y && cursor.Y < t.Y+t.H)
		{
			switch (t.Action)
			{
			case Command::Learn: {
				std::string names;
				for (const auto& [name, port] : _ports)
					if (Connected(*_target, name)) names += (names.empty() ? " " : ", ") + name;
				return (t.Step ? "Finish Learn" : "Learn from") + (names.empty() ? " (no MIDI input)" : names);
			}
			case Command::Power: return t.Step ? "Bypass ARP" : "Enable ARP";
			case Command::Gate: return (GridPattern().HasOverrides() ? "Mixed gates. Set all to " : "Set all gates to ") +
				std::to_string(t.Step % 100 + 25) + "%";
			case Command::Retrigger: return t.Step ? "Restart after release. Click to continue through gaps" :
				"Continue through gaps. Click to restart after release";
			case Command::Channel: return t.Step ? "Live MIDI channel " + std::to_string(t.Step) + ". Click for next" :
				"All MIDI channels. Click to select a channel";
			case Command::Length: return "Drag up or down to set length. Zero clears the phrase";
			case Command::Velocity: return "Draw new notes at velocity " + std::to_string(t.Step);
			case Command::Division: return std::string(_target->Live ? "Live DIV " : "Take DIV ") +
				MidiQuantisation::FractionLabel(_target->Division()) + ". Drag up or down";
			default: break;
			}
		}
	for (const auto& hit : _hits)
		if (cursor.X >= hit.X && cursor.X < hit.X+hit.W && cursor.Y >= hit.Y && cursor.Y < hit.Y+hit.H)
			return hit.Action == Command::Page ? "Next" : hit.Row.DisplayLabel();
	if (Viewing() && !_target->Live && !Input(*_target)) return "No MIDI input";
	if (_button && cursor.X >= _button->X && cursor.X < _button->X+_button->W &&
		cursor.Y >= _button->Y && cursor.Y < _button->Y+_button->H)
		return (Active() ? std::string("Finish ARP") : _button->Row.DisplayLabel()) +
			(!_button->Row.Live && _button->Row.Current() ? "   Right-click to copy to Live" : "");
	return {};
}

void ArpControls::DrawTools(base::DrawContext& ctx, utils::Position2d cursor)
{
	if (_tools.empty() || !_target) return;
	const auto fraction = _target->Division();
	auto& flat = *_art[0];
	const glm::vec3 mint{.44f,1,.79f}, pale{.73f,.8f,.87f}, coral{1,.34f,.37f};
	const glm::vec3 dark{.035f,.075f,.105f};
	if (!_gridLabelBounds.IsEmpty())
	{
		const auto& b = _gridLabelBounds;
		flat.Paint(ctx,b.Left,b.Bottom,b.Right-b.Left,ToolHeight,{.18f,.72f,1.f},.2f,4);
		_gridLabel->SetPosition({b.Left, b.Bottom});
		_gridLabel->SetSize({static_cast<unsigned>(b.Right-b.Left), ToolHeight});
		_gridLabel->SetTextColor({.9f,.98f,1.f});
		_gridLabel->SetString("ARP");
		_gridLabel->Draw(ctx);
	}
	for (const auto& t : _tools)
	{
		const int x = t.X + t.W/2, y = t.Y + t.H/2;
		const bool over = utils::Rect2d{t.X,t.Y,t.X+t.W,t.Y+t.H}.Contains(cursor);
		const auto ink = over ? glm::vec3(1.f) : pale;
		const bool dragging = t.Action == Command::Division && _drag && _drag->StartDivision;
		flat.Paint(ctx,t.X,t.Y,t.W-1,t.H,dark,over || dragging ? 1.f : .89f,4);
		switch (t.Action)
		{
		case Command::Learn:
			_art[t.Step ? 0 : 1]->Paint(ctx,x-7,y-7,14,14,coral,over || t.Step ? 1.f : .8f,7);
			break;
		case Command::Power:
			_art[1]->Paint(ctx,x-7,y-8,14,14,t.Step ? mint : ink,1);
			flat.Paint(ctx,x-3,y+1,6,7,dark,1);
			flat.Paint(ctx,x-1,y,2,8,t.Step ? mint : ink,1);
			break;
		case Command::Gate:
		{
			const float alpha = GridPattern().HasOverrides() ? .42f : 1.f;
			for (unsigned i = 0; i < 4; ++i)
				flat.Paint(ctx,x-8+4*int(i),y-5,3,10,ink,i*25 < t.Step ? alpha : .15f,1);
			break;
		}
		case Command::Retrigger:
			flat.Paint(ctx,x-7,y-6,2,13,t.Step ? mint : ink,t.Step ? 1.f : .25f);
			flat.Paint(ctx,x-5,y-1,11,2,ink,1);
			for (int i = 0; i < 5; ++i) flat.Paint(ctx,x+2+i,y-4+i,2,10-2*i,ink,1);
			break;
		case Command::Length:
			_lengthLabel->SetPosition({x - (t.Step < 10 ? 5 : 10), t.Y});
			_lengthLabel->SetSize({30, 24});
			_lengthLabel->SetTextColor(ink);
			_lengthLabel->SetString(std::to_string(t.Step));
			_lengthLabel->Draw(ctx);
			break;
		case Command::Channel:
			for (unsigned i = 0; i < 16; ++i)
				flat.Paint(ctx,x-8+4*int(i%4),y+5-4*int(i/4),3,3,ink,!t.Step || t.Step == i+1 ? 1.f : .18f,1);
			break;
		case Command::Velocity:
		{
			const bool selected = t.Step == _drawVelocity;
			const int radius = std::min(8, t.W/2 - 1) * (1 + int(t.Step)/16) / 8;
			flat.Paint(ctx,x-radius,y-radius,2*radius,2*radius,selected ? mint : ink,selected || over ? 1.f : .6f,radius);
			if (selected) flat.Paint(ctx,t.X+2,t.Y,t.W-5,2,mint,1,1);
			break;
		}
		case Command::Division:
		{
			_divisionLabel->SetPosition({t.X, t.Y});
			_divisionLabel->SetSize({static_cast<unsigned>(t.W), ToolHeight});
			_divisionLabel->SetTextColor(over || dragging ? glm::vec3(1.f) : mint);
			_divisionLabel->SetString(std::string("DIV ") + MidiQuantisation::FractionLabel(fraction));
			_divisionLabel->Draw(ctx);
			break;
		}
		default: break;
		}
	}
}

void ArpControls::DrawShortcut(base::DrawContext& ctx, const Hit& hit, bool enabled, utils::Position2d cursor)
{
	const bool over = utils::Rect2d{hit.X, hit.Y, hit.X+hit.W, hit.Y+hit.H}.Contains(cursor);
		auto& button = enabled ? _learning : _shortcut;
	button->SetSize({static_cast<unsigned>(hit.W), static_cast<unsigned>(hit.H)});
	button->Paint(ctx, {hit.X, hit.Y}, over);
	const glm::vec3 ink = enabled ? glm::vec3{.03f,.16f,.18f} : over ? glm::vec3(1.f) : glm::vec3{.44f,1,.79f};
	for (int step = 0; step < 3; ++step)
		for (int rank = 0; rank < 3; ++rank)
			_art[0]->Paint(ctx, hit.X + 10 + 9*step, hit.Y + 9 + 7*rank,
				7, 5, ink, step == rank ? 1.f : .18f, 1.3f);
	auto& label = hit.Row.Live ? _liveLabel : _arpLabel;
	label->SetPosition({hit.X+43, hit.Y+(hit.H-24)/2});
	label->SetSize({static_cast<unsigned>(hit.W-46), 24});
	label->SetTextColor(ink);
	label->SetString(hit.Row.Live ? "Live" : "ARP");
	label->Draw(ctx);
}

void ArpControls::LayoutStationLabel(const std::shared_ptr<Station>& station) const
{
	const auto rack = station->GetGuiRack();
	const auto name = rack->StationLabel();
	const auto fader = rack->GetMasterSlider();
	if (!name || !fader) return;
	const bool live = std::ranges::any_of(_live, [&](const Target& row) { return row.Bus.lock() == station; });
	auto pos = name->Position();
	pos.X = fader->Position().X + (static_cast<int>(fader->GetSize().Width) - static_cast<int>(GuiStationLabel::LabelWidth)) / 2;
	pos.Y = fader->Position().Y + static_cast<int>(fader->GetSize().Height) + rack->SendRowHeight() + 6;
	if (live) pos.Y += ButtonSize.Height + 6;
	if (pos.X != name->Position().X || pos.Y != name->Position().Y) name->SetPosition(pos);
}

void ArpControls::LayoutLiveButtons(utils::Size2d size)
{
	_hits.clear();
	constexpr int w = ButtonSize.Width, h = ButtonSize.Height, gap = 6;
	if (Active() || _editor || _list || _picker) return;
	for (const auto& row : _live)
	{
		const auto bus = row.Bus.lock();
		if (!bus || !bus->IsVisible()) continue;
		const auto rack = bus->GetGuiRack();
		if (!rack || !rack->IsVisible() || !rack->IsInView(size)) continue;
		const auto fader = rack->GetMasterSlider();
		const auto name = rack->StationLabel();
		if (!name || name->Active() || !fader || !fader->Parent() || !fader->Parent()->IsVisible()) continue;
		const int left = fader->GlobalPosition().X + (static_cast<int>(fader->GetSize().Width) - w) / 2;
		const auto clear = [&](int y) {
			const utils::Rect2d bounds{left, y, left + w, y + h};
			if (left < gap || left + w > int(size.Width) - gap || y < GuiStyle::StatusBarHeight + gap ||
				y + h > int(size.Height) - gap) return false;
			if (!_gridBounds.IsEmpty() && !bounds.Intersected({_gridBounds.Left,
				_gridBounds.Bottom - KeyStripHeight - ToolGap - ToolHeight, _gridBounds.Right, _closeBounds.Top}).IsEmpty()) return false;
			if (_button && !bounds.Intersected({_button->X, _button->Y,
				_button->X + _button->W, _button->Y + _button->H}).IsEmpty()) return false;
			return std::ranges::none_of(_hits, [&](const Hit& hit) {
				return !bounds.Intersected({hit.X, hit.Y, hit.X + w, hit.Y + h}).IsEmpty();
			});
		};
		int y = name->GlobalPosition().Y - h - gap;
		if (!clear(y))
		{
			y = rack->GlobalPosition().Y - h - gap;
			if (const auto vst = rack->VstRack()) y -= static_cast<int>(vst->BottomExtension() + vst->BottomInset());
			if (!clear(y)) continue;
		}
		_hits.push_back({left, y, w, h, Command::Live, row, 0});
	}
}

bool ArpControls::ShortcutAt(utils::Position2d p) const
{
	const auto contains = [p](const Hit& hit) {
		return utils::Rect2d{hit.X, hit.Y, hit.X + hit.W, hit.Y + hit.H}.Contains(p);
	};
	return (_button && contains(*_button)) || std::ranges::any_of(_hits, [&](const Hit& hit) {
		return hit.Action == Command::Live && contains(hit);
	});
}

bool ArpControls::Covers(utils::Position2d point) const
{
	const auto contains = [point](const auto& hit) {
		return utils::Rect2d{hit.X, hit.Y, hit.X + hit.W, hit.Y + hit.H}.Contains(point);
	};
	return _pressed || (_button && contains(*_button)) || std::ranges::any_of(_hits, contains)
		|| (Active() && (_closeBounds.Contains(point) || _gridBounds.Contains(point)
			|| std::ranges::any_of(_tools, contains)));
}

void ArpControls::ClearPresentation()
{
	_hits.clear();
	_button.reset();
	_closeBounds = _gridBounds = {};
	_tools.clear();
}

void ArpControls::LayoutPresentation(utils::Size2d size, const std::shared_ptr<MidiLoop>& editor,
	int top, base::SelectDepth depth, const glm::mat4& view, bool suppressed)
{
	ClearPresentation();
	if (size.Width < 80 || size.Height < 70 || _modal || (suppressed && !Active())) return;
	if (!_list && !_picker)
	{
		LayoutButton(depth, view, size, top, editor);
		if (suppressed && !Active()) _button.reset();
		else if (!editor && !_live.empty()) LayoutLiveButtons(size);
		return;
	}
	const int width = static_cast<int>(size.Width), height = std::clamp(top, 70, static_cast<int>(size.Height));
	// Only simultaneous streams need a choice. Keep their names in the status bar.
	auto rows = _picker && !_latest.empty() ? _latest : _rows;
	if (_list)
	{
		const auto filter = _filter.lock();
		std::erase_if(rows, [&](const Target& row) { return !filter || row.Take.lock() != filter; });
	}
	if (rows.empty()) { Cancel(); return; }
	if (_page >= rows.size()) _page = 0;
	const unsigned count = std::clamp((width-48)/32, 1, 12);
	const auto end = std::min<unsigned>(static_cast<unsigned>(rows.size()), _page + count);
	const int left = (width - 32*int(end-_page) - (rows.size() > count ? 32 : 0))/2;
	const int y = height/2;
	for (unsigned i = _page; i < end; ++i)
	{
		const int x = left + int(i-_page)*32;
		const auto& row = rows[i];
		_hits.push_back({x,y,30,30,Command::Open,row,0});
	}
	if (rows.size() > count)
		_hits.push_back({left + 32*int(end-_page),y,30,30,Command::Page,{},end});
}

void ArpControls::DrawShortcuts(base::DrawContext& ctx, utils::Position2d cursor)
{
	if (!_shortcut || _list || _picker) return;
	if (_button) DrawShortcut(ctx, *_button, Active(), cursor);
	for (const auto& hit : _hits)
		DrawShortcut(ctx, hit, hit.Row.LiveSettings().Pattern.Enabled, cursor);
}

void ArpControls::DrawOverlay(base::DrawContext& ctx, utils::Size2d size, utils::Position2d cursor)
{
	if (!_shortcut) return;
	if (!_list && !_picker)
	{
		if (Active() && !_gridBounds.IsEmpty())
		{
			DrawLesson(ctx, size);
			DrawTools(ctx, cursor);
			_close->Paint(ctx, {_closeBounds.Left, _closeBounds.Bottom}, _closeBounds.Contains(cursor));
		}
		return;
	}
	for (const auto& hit : _hits)
	{
		const int x = hit.X, y = hit.Y;
		_art[0]->Paint(ctx,x,y,30,30,{.04f,.1f,.13f},.95f,5);
		if (hit.Action == Command::Page)
		{
			for (int i = 0; i < 3; ++i) _art[0]->Paint(ctx,x+6+i*7,y+13,4,4,{.7f,.8f,.9f},1,2);
			continue;
		}
		const auto pattern = hit.Row.Current();
		const bool over = utils::Rect2d{x,y,x+30,y+30}.Contains(cursor);
		const glm::vec3 ink{.44f,1,.79f};
		for (int j = 0; j < 3; ++j)
			_art[0]->Paint(ctx,x+5+j*7,y+5+j*7,6,5,ink,over || (pattern && pattern->Enabled) ? 1.f : .4f,1);
	}
}
