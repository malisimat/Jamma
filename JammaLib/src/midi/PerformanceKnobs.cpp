#include "PerformanceKnobs.h"
#include "MidiRouter.h"
#include "../engine/Station.h"

using namespace midi;

bool KnobInput::Matches(std::string_view device, const MidiEvent& event) const noexcept
{
	return !Device.empty() && Device == device && Channel == event.Channel() && CC == event.data1;
}

std::uint64_t KnobPort::Compile(const KnobProfile& profile, std::string_view device, bool learn)
{
	std::uint64_t result = learn ? 1ull << 48 : 0;
	for (unsigned int i = 0; i < profile.size(); ++i)
		if (!profile[i].Device.empty() && device == profile[i].Device)
			result |= (1ull + profile[i].Channel * 128u + profile[i].CC) << (12 * i);
	return result;
}

bool KnobPort::Route(const MidiEvent& event, std::atomic<std::uint64_t>& sequence, bool insert) noexcept
{
	if (event.MessageType() != 0xb0 || event.data1 >= 128 || event.data2 >= 128) return false;
	const auto lookup = Lookup.load(std::memory_order_acquire);
	if (!lookup) return false;
	const auto key = 1u + event.Channel() * 128u + event.data1;
	auto i = 0u;
	while (i < 4 && ((lookup >> (12 * i)) & 4095u) != key) ++i;
	if (i == 4 && !(lookup >> 48)) return false;
	const auto serial = sequence.fetch_add(1) + 1;
	if (!Events.Push({event, serial, insert}) && i < 4)
		Overflow[i].store((serial << 24) | (std::uint64_t{key} << 8) | event.data2);
	// Learning observes unreserved CCs without stealing trigger or pedal releases.
	return i < 4;
}

std::optional<PerformanceKnobs::Assignment> PerformanceKnobs::_Find(const Assignment* saved) const
{
	std::optional<Assignment> result;
	const auto probe = [&](const std::shared_ptr<vst::IVstPlugin>& plugin, const std::string& scope,
		const std::string& station = {}, const std::string& take = {}, const std::string& loop = {}) {
		if (!plugin || result || (saved && (plugin->StateId() != saved->PluginId || station != saved->StationId ||
			take != saved->TakeId || loop != saved->LoopId || scope != saved->Scope))) return;
		const auto control = saved ? plugin->Describe(saved->Index) : plugin->LastGesture();
		if (!control || (saved && (control->Class != saved->Class || control->Name != saved->Name))) return;
		result = Assignment{Job::Parameter, saved ? saved->Low : 0.f, saved ? saved->High : 1.f,
			plugin, control->Id, control->Name, control->Class, plugin->StateId(), scope, station, take, loop};
	};
	if (_fx) if (const auto rack = _fx->Current(); rack && !rack->Killed.load())
		for (std::size_t i = 0; i < rack->Chain->NumPlugins(); ++i) probe(rack->Chain->GetPlugin(i), "returnA");
	if (_master) if (const auto rack = _master->Current(); rack && !rack->Live)
		for (std::size_t i = 0; i < rack->Chain->NumPlugins(); ++i) probe(rack->Chain->GetPlugin(i), "master");
	if (!result && _stations) for (const auto& station : *_stations)
	{
		if (!station || station->IsRemote() || station->MembershipRemoving() ||
			(saved && saved->StationId != station->Id())) continue;
		for (const auto& slot : station->GetVstRackSlots()) probe(slot.Plugin, "station", station->Id());
		if (!saved && !result)
			for (unsigned char ch = 0; ch < 16; ++ch)
				if (auto live = station->ResolveLiveRack(ch); live && live->Transient && live->Chain)
					for (size_t i = 0; i < live->Chain->NumPlugins(); ++i) probe(live->Chain->GetPlugin(i), "live", station->Id());
		for (const auto& take : station->GetLoopTakes())
		{
			if (result) break;
			for (const auto& slot : take->GetVstRackSlots()) probe(slot.Plugin, "take", station->Id(), take->Id());
			for (const auto& loop : take->GetLoops())
				for (const auto& slot : loop->GetVstRackSlots()) probe(slot.Plugin, "loop", station->Id(), take->Id(), loop->Id());
		}
		if (result) break;
	}
	return result;
}

bool PerformanceKnobs::_Valid(const Assignment& job) const
{
	const auto plugin = job.Plugin.lock();
	if (!plugin || !plugin->IsLoaded() || plugin->IsBypassed() || plugin->StateId() != job.PluginId) return false;
	const auto descriptor = plugin->Describe(job.Index);
	if (!descriptor || job.Class != descriptor->Class || job.Name != descriptor->Name) return false;
	if (job.Scope == "returnA" || job.Scope == "master")
	{
		const auto* bus = job.Scope == "master" ? _master : _fx;
		if (!bus) return false;
		const auto rack = bus->Current();
		return rack && !rack->Live && !rack->Killed.load() && !bus->Fault.load() && rack->Chain->ContainsPlugin(plugin.get());
	}
	if (_stations) for (const auto& s : *_stations) if (!s->MembershipRemoving() && s->Id() == job.StationId)
	{
		if (job.TakeId.empty()) return s->OwnsPlugin(plugin.get());
		for (const auto& take : s->GetLoopTakes()) if (take->Id() == job.TakeId)
		{
			if (job.LoopId.empty()) return take->OwnsPlugin(plugin.get());
			for (const auto& loop : take->GetLoops()) if (loop->Id() == job.LoopId)
			{
				const auto chain = loop->PreparedVstChain();
				return chain && chain->ContainsPlugin(plugin.get());
			}
		}
	}
	return false;
}

void PerformanceKnobs::_CancelMovement(unsigned knob)
{
	if (auto plugin = _jobs[knob].Plugin.lock()) plugin->CancelControl(knob);
}

void PerformanceKnobs::RestoreJobs()
{
	_pending.reset();
	_temporary = false;
	_moveTo.reset();
	Status.clear();
	for (unsigned i = 0; i < 4; ++i)
	{
		_CancelMovement(i);
		const auto& j = _fx->Configuration.Jobs[i];
		_jobs[i] = {j.Type, j.Low, j.High, {}, j.Index, j.Name, j.Class, j.PluginId, j.Scope, j.StationId, j.TakeId, j.LoopId};
	}
	RackChanged();
}

void PerformanceKnobs::RackChanged()
{
	_revision = 0;
	ResetPickup();
	for (unsigned i = 0; i < _jobs.size(); ++i)
	{
		auto& job = _jobs[i];
		if (job.Kind != Job::Parameter) continue;
		if (!_Valid(job)) _CancelMovement(i);
		if (_temporary) continue;
		job.Plugin.reset();
		if (auto found = _Find(&job)) job = *found;
	}
	Poll();
}

void PerformanceKnobs::Wire()
{
	if (TriggerLearning || _setup) { Status = "Finish MIDI learn first"; return; }
	if (_pending) { _pending.reset(); Status = "Wire cancelled"; ResetPickup(); return; }
	const auto job = _Find();
	if (!job || !_Valid(*job)) { Status = "Touch an available editor parameter first"; return; }
	_moveTo.reset();
	_pending = job;
	for (unsigned i = 0; i < 4; ++i) _baseline[i] = _positions[i].Raw;
	_deadline = Clock::now() + std::chrono::seconds(10);
	Status = "Move a knob -> " + job->Plugin.lock()->Name() + " / " + job->Name;
	ResetPickup();
}

void PerformanceKnobs::Poll()
{
	Drain();
	_RefreshAutomation();
	if (_pending && (Clock::now() >= _deadline || !_Valid(*_pending)))
	{
		_pending.reset();
		ResetPickup();
		Status = "Wire expired or target unavailable";
	}
}

void PerformanceKnobs::Back()
{
	if (_pending || _temporary) RestoreJobs();
}

void PerformanceKnobs::SaveDefault(unsigned i)
{
	if (i >= _jobs.size() || !_fx) return;
	const auto& job = _jobs[i];
	if (_temporary && (job.Kind != Job::Parameter || !_Valid(job))) return;
	if (job.Scope == "live" || (job.Kind == Job::Parameter && job.PluginId.empty()))
	{
		Status = "Live rack - temporary only";
		return;
	}
	auto& jobs = _fx->Configuration.Jobs;
	if (_temporary)
	{
		const auto confirmed = std::exchange(_moveTo, std::nullopt);
		for (unsigned k = 0; k < jobs.size(); ++k)
			if (k != i && jobs[k].Type == Job::Parameter && jobs[k].PluginId == job.PluginId &&
				jobs[k].Index == job.Index && confirmed != 4 * k + i)
			{
				_moveTo = 4 * k + i;
				Status = "Repeat to move from K" + std::to_string(k + 1);
				return;
			}
	}
	for (auto& prior : jobs) if (job.Kind == prior.Type && job.PluginId == prior.PluginId && job.Index == prior.Index) prior = {};
	jobs[i] = {job.Kind, job.Low, job.High, job.Index, job.Name, job.Class, job.PluginId, job.Scope,
		job.StationId, job.TakeId, job.LoopId};
	if (_temporary) Status = "Saved default K" + std::to_string(i + 1);
}

void PerformanceKnobs::ResetPickup()
{
	if (_held) _parked = true;
	_destinations = {};
	++_assignmentRevision;
	_fence = Fence();
	for (auto& pos : _positions) pos.Picked = false;
}

void PerformanceKnobs::ChangedPorts()
{
	if (_setup) Status = "Devices changed - learn cancelled";
	_setup = false;
	_pending.reset();
	for (unsigned i = 0; i < 4; ++i) _CancelMovement(i);
	_positions = {};
	ResetPickup();
}

void PerformanceKnobs::Command(unsigned int action, const io::RigFile* rig)
{
	if (action == 0) { _draft = {}; _learn = 0; _setup = true; Status = "Turn K1 - CC only"; }
	else if (action == 1 && _setup && _learn) { _draft[--_learn] = {}; Status = "Turn K" + std::to_string(_learn + 1); }
	else if (action == 2) { _setup = false; Status = "Setup cancelled"; }
	else if (action == 3) { _draft = _profile; _learn = 4; _setup = true; Status = "Test - check raw CC and direction"; }
	else if (action == 4 && _setup && _learn == 4)
	{
		for (const auto& input : _draft)
			if (input.Device.empty() || !rig || io::RigFile::KnobConflict(input, *rig)) { Status = "Missing CC or trigger conflict"; return; }
		_profile = _draft;
		_setup = false;
		Status = "Applied - Save rig as default";
	}
	else if (_setup && action >= 5 && action < 17)
	{
		auto& input = _draft[(action - 5) / 3];
		switch ((action - 5) % 3)
		{
		case 0: input.Encoding = static_cast<KnobInput::Mode>((static_cast<int>(input.Encoding) + 1) % 3); break;
		case 1: input.Invert = !input.Invert; break;
		case 2: input.Sensitivity = input.Sensitivity >= 4.f ? 0.25f : input.Sensitivity * 2.f; break;
		}
	}
	ResetPickup();
}

void PerformanceKnobs::Select(const std::vector<std::weak_ptr<engine::Station>>& sources, bool routed)
{
	std::vector<engine::SendSource> whole;
	for (const auto& source : sources) if (const auto owner = source.lock()) whole.push_back(engine::SendSource::Whole(owner));
	SelectSources(whole, routed);
}

void PerformanceKnobs::SelectSources(const std::vector<engine::SendSource>& sources, bool routed)
{
	if (routed == _routed && sources == _sources) return;
	_sources = sources;
	_routed = routed;
	ResetPickup();
}

void PerformanceKnobs::UseLastTouch(unsigned int knob, bool low, bool high)
{
	if (!_fx || knob >= 4) return;
	Status = "Touch an automatable editor control";
	if (auto found = _Find(); found && _Valid(*found))
	{
		auto next = *found;
		if (next.Scope == "live") { Status = "Live rack - temporary only"; return; }
		const auto plugin = next.Plugin.lock();
		const auto parameter = plugin->Describe(next.Index);
		if (!parameter) return;
		if (low || high)
		{
			const auto& prior = _jobs[knob];
			if (prior.Plugin.lock() != plugin || prior.Index != parameter->Id) { Status = "Touch the same parameter"; return; }
			const auto value = plugin->Observed(parameter->Id);
			if (!value) return;
			next.Low = low ? *value : prior.Low;
			next.High = high ? *value : prior.High;
			if (next.Low == next.High) { Status = "Choose distinct endpoints"; return; }
		}
		Status = plugin->Name() + " / " + next.Name + " " + std::to_string(next.Low) + " to " + std::to_string(next.High);
		SetJob(knob, std::move(next));
		return;
	}
}

void PerformanceKnobs::SetJob(unsigned int knob, Assignment job)
{
	if (knob >= 4 || _temporary || _pending) return;
	const auto confirmed = std::exchange(_moveTo, std::nullopt);
	for (unsigned int i = 0; i < 4; ++i)
	{
		const auto& other = _jobs[i];
		if (i == knob || other.Kind != job.Kind || job.Kind == Job::Off) continue;
		if (job.Kind == Job::Parameter && (other.PluginId != job.PluginId || other.Index != job.Index)) continue;
		if (confirmed != 4 * i + knob)
		{
			_moveTo = 4 * i + knob;
			Status = "Repeat to move from K" + std::to_string(i + 1);
			return;
		}
		Status = "Moved to K" + std::to_string(knob + 1);
	}
	for (unsigned int i = 0; i < 4; ++i)
	{
		auto& prior = _jobs[i];
		if (i != knob && !(prior.Kind == job.Kind && (job.Kind == Job::Send || job.Kind == Job::Trim ||
			(job.Kind == Job::Parameter && prior.PluginId == job.PluginId && prior.Index == job.Index)))) continue;
		_CancelMovement(i);
		prior = {};
	}
	_jobs[knob] = std::move(job);
	if (_fx) SaveDefault(knob);
	ResetPickup();
}

std::optional<float> PerformanceKnobs::Value(unsigned int knob) const
{
	if (!_fx || knob >= 4) return {};
	const auto rack = _fx->Current();
	if (_jobs[knob].Kind != Job::Parameter && (!rack || !rack->Chain->NumPlugins() || rack->Live || rack->Killed.load() || _fx->Fault.load())) return {};
	switch (_jobs[knob].Kind)
	{
	case Job::Send:
		if (_routed && !_sources.empty()) if (auto gain = _sources.front().Gain.lock()) return std::sqrt(gain->Value());
		break;
	case Job::Trim: return _fx->Trim.Value();
	case Job::Parameter:
	{
		const auto& job = _jobs[knob];
		const auto plugin = job.Plugin.lock();
		if (!plugin || !_Valid(job)) return {};
		if (const auto pending = plugin->PendingControl(knob, job.Index))
			return std::clamp((*pending - job.Low) / (job.High - job.Low), 0.f, 1.f);
		const auto value = plugin->Observed(job.Index);
		if (value && job.Low != job.High) return std::clamp((*value - job.Low) / (job.High - job.Low), 0.f, 1.f);
		break;
	}
	default: break;
	}
	return {};
}

void PerformanceKnobs::MoveSend(const engine::SendSource& source, float value, bool insert)
{
	if (auto gain = source.Gain.lock())
		gain->Schedule(value, _now, insert, _Record(4, value, insert, &source));
}

void PerformanceKnobs::MoveFader(bool trim, float value, bool insert)
{
	if (!_fx || (!trim && !_routed && value != 0.f)) return;
	const auto knob = trim ? 5u : 4u;
	const auto ticket = _Record(knob, value, insert);
	if (trim) _fx->Trim.Schedule(value, _now, insert, ticket);
	else for (size_t i = 0; i < _sources.size(); ++i) if (auto gain = _sources[i].Gain.lock())
	{
		if (ticket && _sources.size() > 1) _movements[(ticket >> 4) % _movements.size()].Values[i] = value;
		gain->Schedule(value, _now, insert, ticket);
	}
}

void PerformanceKnobs::Move(unsigned int knob, float travel, bool relative, std::uint32_t sample, bool insert, bool hardware)
{
	if (!hardware && knob < 4) _positions[knob].Picked = false;
	const auto before = Value(knob);
	if (!before) return;
	const auto apply = [&](audio::SendGain& gain, bool square) {
		const float prior = square ? std::sqrt(gain.Value()) : gain.Value();
		const float next = std::clamp(relative ? prior + travel : travel, 0.f, 1.f);
		const auto value = square ? next * next : next;
		gain.Schedule(value, sample ? sample : _now, insert, _Record(knob, value, insert));
	};
	if (_jobs[knob].Kind == Job::Parameter)
	{
		const auto& job = _jobs[knob];
		const auto plugin = job.Plugin.lock();
		if (!plugin) return;
		const auto mapped = std::clamp(relative ? *before + travel : travel, 0.f, 1.f);
		unsigned index = 0;
		vst::IVstPlugin::PluginCallGuard guard(*plugin);
		if (!guard || !_Valid(job) || !plugin->ResolveControl(job.Index, index)) return;
		const auto value = job.Low + mapped * (job.High - job.Low);
		if (!insert && !plugin->ControlsPending() && plugin->Observed(job.Index) == value) return;
		const auto now = sample ? sample : _now;
		MidiRouter::RefreshAutomationSuppression(plugin.get(), index, now, now + _rate * 4 / 5);
		plugin->QueueControl(knob, job.Index, value, _Record(knob, value, insert));
		_positions[knob].Expected = mapped;
		return;
	}
	if (_jobs[knob].Kind == Job::Trim) apply(_fx->Trim, false);
	else if (_sources.size() == 1)
	{
		if (auto gain = _sources.front().Gain.lock()) apply(*gain, true);
	}
	else
	{
		const auto ticket = _Record(knob, 0.f, insert);
		for (size_t i = 0; i < _sources.size(); ++i) if (auto gain = _sources[i].Gain.lock())
		{
			const float next = std::clamp(relative ? std::sqrt(gain->Value()) + travel : travel, 0.f, 1.f);
			const float value = next * next;
			if (ticket) _movements[(ticket >> 4) % _movements.size()].Values[i] = value;
			gain->Schedule(value, sample ? sample : _now, insert, ticket);
		}
	}
	_positions[knob].Expected = Value(knob).value_or(*before);
}

void PerformanceKnobs::Receive(std::string_view id, const KnobPort::Tick& tick, const io::RigFile* rig)
{
	Poll();
	if (tick.Sequence <= _fence) return;
	const auto& event = tick.Event;
	const auto& profile = _setup ? _draft : _profile;
	unsigned int i = 0;
	while (i < 4 && !profile[i].Matches(id, event)) ++i;
	if (i == 4 && Learning())
	{
		KnobInput input{std::string(id), event.Channel(), event.data1};
		if (!rig || io::RigFile::KnobConflict(input, *rig)) { Status = "Reserved pedal, channel mode or trigger"; return; }
		_positions[_learn].Raw = event.data2;
		_draft[_learn++] = std::move(input);
		Status = _learn < 4 ? "Turn K" + std::to_string(_learn + 1) : "Test all four, then Apply";
		return;
	}
	if (i == 4) return;
	auto& pos = _positions[i];
	const auto& input = profile[i];
	const int previous = std::exchange(pos.Raw, event.data2);
	if (_setup) return;
	if (_pending)
	{
		if (input.Encoding == KnobInput::Mode::Absolute)
		{
			if (_baseline[i] < 0) _baseline[i] = pos.Raw;
			if (std::abs(pos.Raw - _baseline[i]) < 2) return;
		}
		else if (pos.Raw == (input.Encoding == KnobInput::Mode::Offset64 ? 64 : 0)) return;
		for (unsigned k = 0; k < _jobs.size(); ++k)
		{
			auto& job = _jobs[k];
			if (_temporary && k != i && (job.Plugin.lock() != _pending->Plugin.lock() || job.Index != _pending->Index)) continue;
			_CancelMovement(k);
			job = {};
		}
		_temporary = true;
		_jobs[i] = *_pending;
		_pending.reset();
		Status = "Wired K" + std::to_string(i+1) + " / " + _jobs[i].Name;
		ResetPickup();
		return;
	}
	const auto current = Value(i);
	const bool recording = tick.Insert && tick.Sequence > _pressFence;
	if (!current) { pos.Picked = false; return; }
	if (input.Encoding != KnobInput::Mode::Absolute)
	{
		const int delta = input.Encoding == KnobInput::Mode::Offset64 ? pos.Raw - 64 : pos.Raw < 64 ? pos.Raw : pos.Raw - 128;
		if (delta) Move(i, static_cast<float>(input.Invert ? -delta : delta) * input.Sensitivity / 127.f, true, event.sampleOffset, recording, true);
		return;
	}
	const auto mapped = [&](int raw) { return static_cast<float>(input.Invert ? 127 - raw : raw) / 127.f; };
	const float value = mapped(pos.Raw);
	if (pos.Picked && std::abs(*current - pos.Expected) > 1.e-5f) pos.Picked = false;
	if (!pos.Picked)
	{
		const bool bottom = _jobs[i].Kind == Job::Send && *current == 0;
		const bool crossed = previous >= 0 && (mapped(previous) - *current) * (value - *current) <= 0;
		if (bottom ? value != 0 : !crossed && std::abs(value - *current) > 1.001f / 127.f) return;
		pos.Picked = true;
		pos.Expected = *current;
		return;
	}
	if (previous != pos.Raw) Move(i, value, false, event.sampleOffset, recording, true);
}

std::string PerformanceKnobs::DeviceLabel(unsigned int knob) const
{
	const auto& input = (_setup ? _draft : _profile)[knob];
	const auto& pos = _positions[knob];
	const char* modes[] = {"Abs", "2s", "Off64"};
	return "K" + std::to_string(knob + 1) + " " + (input.Device.empty() ? "unassigned" :
		input.Device + " ch" + std::to_string(input.Channel + 1) + " CC" + std::to_string(input.CC) +
		" " + modes[static_cast<int>(input.Encoding)] + (input.Invert ? " -" : " +") +
		std::to_string(input.Sensitivity).substr(0, 4) + " raw " + std::to_string(pos.Raw) +
		" [" + std::string(std::max(0, pos.Raw) * 10 / 127, '=') +
		std::string(10 - std::max(0, pos.Raw) * 10 / 127, '-') + "]");
}

std::string PerformanceKnobs::Description(unsigned int i) const
{
	const auto& job = _jobs[i];
	std::string label = "K" + std::to_string(i + 1) + " ";
	if (job.Kind == Job::Off) return label + "Off";
	label += job.Kind == Job::Send ? "Send" : job.Kind == Job::Trim ? "Trim" : job.Name;
	const auto value = Value(i);
	if (!value) return label + " -";
	const auto& pos = _positions[i];
	label += " " + std::to_string(static_cast<int>(*value * 100 + 0.5f)) + "%";
	if (!_profile[i].Device.empty() && !pos.Connected) return label + " offline";
	if (!pos.Picked && pos.Raw >= 0 && _profile[i].Encoding == KnobInput::Mode::Absolute)
		label += pos.Raw / 127.f < (_profile[i].Invert ? 1.f - *value : *value) ? " up" : " down";
	if (pos.Raw >= 0) label += " @" + std::to_string(pos.Raw);
	return label;
}

void PerformanceKnobs::Insert(bool held)
{
	Drain();
	if (!held && Status.starts_with("Insert -> ")) Status.clear();
	_held = held;
	_parked = false;
	_pressFence = Fence();
	_destinations = {};
	++_generation;
}

void PerformanceKnobs::_RefreshAutomation()
{
	if (!_fx || !_stations) return;
	_fx->Automation.Collect();
	const auto maps = PerformanceAutomation::MapRevision.load();
	if (maps != _mapRevision)
	{
		_mapRevision = maps;
		for (const auto& station : *_stations)
			if (station && !station->IsRemote() && !station->MembershipRemoving()) station->RebuildAutomationDispatch();
	}
	const auto revision = PerformanceAutomation::Revision.load();
	if (_revision == revision && _owners.size() == _stations->size() && std::equal(_owners.begin(), _owners.end(),
		_stations->begin(), [](auto old, const auto& current) { return old == current.get(); })) return;
	_revision = revision;
	_owners.clear();
	for (const auto& station : *_stations) _owners.push_back(station.get());
	_fx->Automation.Rebuild(*_stations, *_fx, _master);
	if (_fx->Automation.Conflict) Status = "Conflicting or excess automation lanes parked";
	if (!_temporary) for (auto& job : _jobs) if (job.Kind == Job::Parameter && !_Valid(job))
		if (auto found = _Find(&job)) job = *found;
}

std::shared_ptr<PerformanceKnobs::Destination> PerformanceKnobs::_Destination(unsigned knob, const engine::SendSource* direct)
{
	if (!_stations) return {};
	auto result = std::make_shared<Destination>();
	auto& job = result->Target = knob < 4 ? _jobs[knob] : Assignment{knob == 4 ? Job::Send : Job::Trim};
	result->Generation = _generation;
	if (job.Kind == Job::Parameter)
	{
		const auto plugin = job.Plugin.lock();
		if (!plugin) return {};
		vst::IVstPlugin::PluginCallGuard guard(*plugin);
		if (!guard || !plugin->ResolveControl(job.Index, result->HostIndex)) return {};
		if (job.Scope != "returnA" && job.Scope != "master")
		{
			if (job.Scope == "live") return {};
			for (const auto& station : *_stations) if (station->Id() == job.StationId)
			{
				auto owner = station->ResolveEditorAutomationTarget(plugin.get());
				if (job.Scope == "loop")
					for (const auto& take : station->GetLoopTakes()) if (take->Id() == job.TakeId)
						for (const auto& loop : take->GetMidiLoops()) if (loop->CompletedLengthForEditor()) owner = {loop, take};
				if (!owner.Loop || !owner.Loop->CompletedLengthForEditor()) return {};
				result->Owner = station;
				result->Take = owner.Take;
				result->Loop = owner.Loop;
				return result;
			}
			return {};
		}
	}
	// A MIDI selection remains a valid recording timeline even when Follow
	// depth has no independent audio tap for K1.
	if (job.Kind == Job::Trim) { job.Scope = "trim"; job.PluginId = "returnA"; }
	if (job.Kind != Job::Send && Depth == base::DEPTH_LOOP)
	{
		for (const auto& station : *_stations) if (!station->IsRemote() && !station->MembershipRemoving())
			for (const auto& take : station->GetLoopTakes())
				for (const auto& loop : take->GetMidiLoops())
				{
					if (!loop || !loop->Model() || !loop->Model()->IsSelected()) continue;
					if (!result->Loop.expired() || !loop->CompletedLengthForEditor()) return {};
					result->Owner = station;
					result->Take = take;
					result->Loop = loop;
				}
		return result->Loop.expired() ? nullptr : result;
	}
	if (!direct && _sources.empty()) return {};
	const auto& source = direct ? *direct : _sources.front();
	if (!direct && _sources.size() > 1)
	{
		// Independent siblings can share only their own Take's timeline.
		if (job.Kind != Job::Send || _sources.size() > MidiLoop::MaxAutomationLanes ||
			source.Scope != "loopSend" || source.Take.expired()) return {};
		for (const auto& sibling : _sources)
			if (sibling.Scope != source.Scope || sibling.Take.lock() != source.Take.lock()) return {};
		result->Group = _sources;
	}
	const auto station = source.Owner.lock();
	if (!station || station->MembershipRemoving()) return {};
	result->Owner = station;
	if (job.Kind == Job::Send) { job.Scope = source.Scope; job.PluginId = source.Id; }
	bool selectedTake = false;
	for (const auto& take : station->GetLoopTakes())
	{
		const bool child = job.Kind == Job::Send && source.Scope != "stationSend";
		if (child && source.Take.lock() != take) continue;
		if (!direct && Depth == base::DEPTH_LOOPTAKE && !child)
		{
			if (!take->IsSelected()) continue;
			if (selectedTake) return {};
			selectedTake = true;
		}
		for (const auto& loop : take->GetMidiLoops())
		{
			if (!loop || !loop->CompletedLengthForEditor()) continue;
			if (!direct && Depth == base::DEPTH_LOOP && !child)
			{
				if (!loop->Model() || !loop->Model()->IsSelected()) continue;
				if (!result->Loop.expired()) return {};
			}
			result->Loop = loop;
			result->Take = take;
		}
	}
	return result->Loop.expired() ? nullptr : result;
}

std::uint64_t PerformanceKnobs::_Record(unsigned knob, float value, bool insert, const engine::SendSource* direct)
{
	if (!insert || !_held) return 0;
	if (_parked) { Status = "Live only - release Insert before recording another target"; return 0; }
	auto& destination = _destinations[knob];
	// A second strip can move without changing the hierarchy selection. Never
	// credit its edge to the first strip's pinned Insert destination.
	if (destination && knob == 4)
	{
		const auto& target = destination->Target;
		const auto* source = direct ? direct : _sources.empty() ? nullptr : &_sources.front();
		if (!source || target.Scope != source->Scope || target.PluginId != source->Id ||
			(direct && !destination->Group.empty()) || (!direct && _sources.size() > 1 && destination->Group != _sources))
		{
			_parked = true;
			Status = "Release Insert to change send";
			return 0;
		}
	}
	if (!destination) destination = _Destination(knob, direct);
	if (!destination) { Status = "Live only - select a MIDI loop to record"; return 0; }
	const auto take = destination->Take.lock();
	const auto loop = destination->Loop.lock();
	if (!take || !loop) { Status = "Live only - recording loop removed"; return 0; }
	Status = "Insert -> recording automation";
	const auto ticket = (++_ticket << 4) | ((_generation & 1) << 3) | knob;
	if (!destination->Length)
	{
		destination->Length = loop->CompletedLengthForEditor();
		_fx->Automation.Receipts.Pin(ticket, take, loop->AutomationGlobalSampleOrigin(), destination->Length);
	}
	_movements[_ticket % _movements.size()] = {destination, ticket, value};
	return ticket;
}

void PerformanceKnobs::Drain()
{
	if (!_fx) return;
	auto& queue = _fx->Automation.Receipts;
	PerformanceReceipt receipt{};
	for (auto count = queue.Size(); count && queue.Pop(receipt); --count)
	{
		auto& movement = _movements[(receipt.Ticket >> 4) % _movements.size()];
		if (movement.Ticket != receipt.Ticket || !movement.To) { ++Drops; continue; }
		if (!movement.To->Group.empty())
		{
			if (movement.Received && movement.Frame != receipt.Frame)
			{
				Status = "Live only - group timing changed";
				movement = {};
				continue;
			}
			movement.Frame = receipt.Frame;
			if (++movement.Received < movement.To->Group.size()) continue;
		}
		_Commit(movement, receipt.Frame);
		movement = {};
	}
}

void PerformanceKnobs::_Commit(const Movement& movement, double frame)
{
	const auto& destination = *movement.To;
	const auto& target = destination.Target;
	const auto station = destination.Owner.lock();
	const auto take = destination.Take.lock();
	const auto loop = destination.Loop.lock();
	if (!station || station->MembershipRemoving() || !take || !loop || take->IsCaptureCancelled() ||
		!loop->CompletedLengthForEditor() || !_stations ||
		std::find(_stations->begin(), _stations->end(), station) == _stations->end()) return;
	const auto& takes = station->GetLoopTakes();
	const auto& loops = take->GetMidiLoops();
	if (std::find(takes.begin(), takes.end(), take) == takes.end() ||
		std::find(loops.begin(), loops.end(), loop) == loops.end()) return;
	if (!destination.Group.empty())
	{
		if (destination.Length == loop->CompletedLengthForEditor()) _CommitGroup(movement, frame, *loop);
		return;
	}
	const auto plugin = target.Plugin.lock();
	const bool shared = target.Kind != Job::Parameter || target.Scope == "returnA" || target.Scope == "master";
	const auto matches = [&](const AutomationMapping& mapping) {
		const auto& saved = mapping.SavedTarget;
		if (shared && (saved.Scope != target.Scope || saved.PluginId != target.PluginId)) return false;
		if (target.Kind != Job::Parameter) return true;
		if (!shared && (!plugin || mapping.TargetPlugin != plugin.get())) return false;
		return saved.Class.empty() ? mapping.TargetParameterIndex == destination.HostIndex :
			saved.NativeId == target.Index && saved.Class == target.Class && saved.Name == target.Name;
	};
	unsigned sharedCount = 0;
	AutomationLane* available = nullptr;
	AutomationLane* exact = nullptr;
	for (const auto& owner : *_stations)
	{
		if (owner->IsRemote() || (!shared && owner != station)) continue;
		for (const auto& item : owner->GetLoopTakes())
			for (const auto& timeline : item->GetMidiLoops())
				for (unsigned i = 0; i < MidiLoop::MaxAutomationLanes; ++i)
				{
					auto& lane = timeline->GetLane(i);
					if (!lane.Mapping.IsActive())
					{
						if (!available && timeline == loop) available = &lane;
						continue;
					}
					const auto& scope = lane.Mapping.SavedTarget.Scope;
					if (scope == "stationSend" || scope == "takeSend" || scope == "loopSend" || scope == "returnA" || scope == "master" || scope == "trim") ++sharedCount;
					if (!matches(lane.Mapping)) continue;
					if (timeline != loop || exact) { Status = "Live only - target already automated"; return; }
					exact = &lane;
				}
	}
	auto* lane = exact ? exact : available;
	if (!lane) { Status = "No free lane"; return; }
	if (!exact && shared && sharedCount >= PerformanceAutomation::MaxRoutes)
	{
		Status = "No free shared automation route";
		return;
	}
	if (!exact && !shared && !_Valid(target)) return;
	const auto length = loop->CompletedLengthForEditor();
	if (length != destination.Length) { Status = "Recording timeline changed"; return; }
	const auto previous = exact && lane->Gesture == destination.Generation ?
		std::optional<double>(lane->LastFrame) : std::nullopt;
	if (!lane->RecordFrame(frame, length, movement.Value, previous)) { Status = "Automation lane full"; return; }
	lane->Gesture = destination.Generation;
	lane->LastFrame = frame;
	auto& mapping = lane->Mapping;
	auto& saved = mapping.SavedTarget;
	if (!exact)
	{
		saved = {target.Scope, target.PluginId};
		mapping.TargetPlugin = shared ? nullptr : plugin.get();
		mapping.TargetParameterIndex = destination.HostIndex;
		mapping.MatchKey.store(AutomationMapping::MakeEditorMatchKey());
	}
	if (target.Kind == Job::Parameter && saved.Class.empty())
	{
		saved.Class = target.Class;
		saved.Name = target.Name;
		saved.NativeId = target.Index;
	}
	if (!exact)
	{
		station->RebuildAutomationDispatch();
		_RefreshAutomation();
	}
}

void PerformanceKnobs::_CommitGroup(const Movement& movement, double frame, MidiLoop& loop)
{
	const auto& destination = *movement.To;
	const auto& group = destination.Group;
	const auto take = destination.Take.lock();
	if (!take || group.size() > MidiLoop::MaxAutomationLanes) return;
	struct Edit
	{
		AutomationLane* Lane = nullptr;
		std::shared_ptr<const AutomationLane::PointSet> Points;
	};
	std::array<Edit, MidiLoop::MaxAutomationLanes> edits{};
	std::vector<AutomationLane*> free;
	size_t shared = 0;
	for (const auto& station : *_stations) if (!station->IsRemote())
		for (const auto& item : station->GetLoopTakes())
			for (const auto& timeline : item->GetMidiLoops())
				for (unsigned i = 0; i < MidiLoop::MaxAutomationLanes; ++i)
				{
					auto& lane = timeline->GetLane(i);
					if (!lane.Mapping.IsActive())
					{
						if (timeline.get() == &loop) free.push_back(&lane);
						continue;
					}
					const auto& saved = lane.Mapping.SavedTarget;
					if (saved.Scope != "station" && saved.Scope != "take" && saved.Scope != "loop") ++shared;
					if (saved.Scope != "loopSend") continue;
					for (size_t j = 0; j < group.size(); ++j) if (group[j].Id == saved.PluginId)
					{
						if (timeline.get() != &loop || edits[j].Lane) { Status = "Live only - conflicting group lane"; return; }
						edits[j].Lane = &lane;
					}
				}
	for (size_t j = 0; j < group.size(); ++j)
	{
		const auto gain = group[j].Gain.lock();
		if (!gain || !std::ranges::any_of(take->GetLoops(), [&](const auto& leaf) { return gain.get() == &leaf->FxSend; })) return;
		auto& edit = edits[j];
		if (!edit.Lane)
		{
			if (free.empty() || ++shared > PerformanceAutomation::MaxRoutes) { Status = "No free lane for group"; return; }
			edit.Lane = free.back();
			free.pop_back();
		}
		const auto previous = edit.Lane->Mapping.IsActive() && edit.Lane->Gesture == destination.Generation ?
			std::optional<double>(edit.Lane->LastFrame) : std::nullopt;
		edit.Points = edit.Lane->StageFrame(frame, destination.Length, movement.Values[j], previous);
		if (!edit.Points) { Status = "Group automation lane full"; return; }
	}
	// Publish only after every source and lane passed admission.
	bool changed = false;
	for (size_t j = 0; j < group.size(); ++j)
	{
		auto& lane = *edits[j].Lane;
		lane.PublishedPoints.store(std::move(edits[j].Points));
		lane.Changed();
		lane.Gesture = destination.Generation;
		lane.LastFrame = frame;
		if (lane.Mapping.IsActive()) continue;
		lane.Mapping.SavedTarget = {"loopSend", group[j].Id};
		lane.Mapping.TargetPlugin = nullptr;
		lane.Mapping.TargetParameterIndex = 0;
		lane.Mapping.MatchKey.store(AutomationMapping::MakeEditorMatchKey());
		changed = true;
	}
	if (changed)
	{
		if (const auto owner = destination.Owner.lock()) owner->RebuildAutomationDispatch();
		_RefreshAutomation();
	}
}
