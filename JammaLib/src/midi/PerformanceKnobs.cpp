#include "PerformanceKnobs.h"
#include "MidiRouter.h"
#include "../engine/Station.h"
#include "../engine/PerformanceGroups.h"

using namespace midi;

bool KnobInput::Matches(std::string_view device, const MidiEvent& event) const noexcept
{
	return !Device.empty() && Device == device && Channel == event.Channel() && CC == event.data1;
}

void KnobPort::Configure(const KnobProfile& profile, std::string_view device, const io::RigFile* rig,
	std::shared_ptr<std::atomic<unsigned>> capture, unsigned port, const KnobInput* suppressed)
{
	auto routes = std::make_shared<Routes>();
	if (suppressed && suppressed->Device == device)
		routes->Suppressed = suppressed->Channel * 128 + suppressed->CC;
	if (rig && capture)
	{
		routes->Capture = std::move(capture);
		routes->Port = port;
		KnobInput input{std::string(device)};
		for (input.Channel = 0; input.Channel < 16; ++input.Channel)
			for (input.CC = 0; input.CC < 120; ++input.CC)
				if (!io::RigFile::KnobConflict(input, *rig))
					routes->Eligible.set(input.Channel * 128 + input.CC);
	}
	routes->Revision = ++Revision;
	for (const auto& input : profile)
		if (device == input.Device && input.Channel < 16 && input.CC < 128)
		{
			const auto key = input.Channel * 128 + input.CC;
			routes->Reserved.set(key);
			routes->Absolute.set(key, input.Encoding == KnobInput::Mode::Absolute);
		}
	_recovered.clear();
	_recovered.reserve(routes->Absolute.count());
	Lookup.store(std::move(routes));
}

bool KnobPort::Route(const MidiEvent& event, std::atomic<std::uint64_t>& sequence, bool insert) noexcept
{
	if (event.MessageType() != 0xb0 || event.data1 >= 128 || event.data2 >= 128) return false;
	const auto lookup = Lookup.borrow();
	if (!lookup) return false;
	const unsigned key = event.Channel() * 128u + event.data1;
	if (lookup->Suppressed == key) return true;
	if (!lookup->Reserved[key])
	{
		if (!lookup->Capture || !lookup->Eligible[key]) return false;
		// Only swallow the first new physical input and its follow-up events
		// while the job publishes the rig. Other CCs continue to the instrument.
		const unsigned identity = 1 + lookup->Port * 2048 + key;
		unsigned empty = 0;
		if (!lookup->Capture->compare_exchange_strong(empty, identity)) return empty == identity;
		if (!Events.Push({event, sequence.fetch_add(1) + 1, insert, lookup->Revision}))
			lookup->Capture->store(0);
		return true;
	}
	const auto serial = sequence.fetch_add(1) + 1;
	if (!Events.Push({event, serial, insert, lookup->Revision}) && lookup->Absolute[key])
	{
		lookup->Latest[key].store((serial << 7) | event.data2, std::memory_order_release);
		lookup->Overflow.store(true, std::memory_order_release);
	}
	return true;
}

void KnobPort::BeginPump(std::uint32_t now)
{
	// Freeze this pass before reading mailboxes so a later FIFO arrival
	// cannot overtake a recovered position. No invented Insert timestamp.
	_remaining = Events.Size();
	const auto routes = Lookup.load();
	if (!routes || !routes->Overflow.exchange(false)) return;
	for (unsigned key = 0; key < routes->Absolute.size(); ++key)
	{
		if (!routes->Absolute[key]) continue;
		const auto packed = routes->Latest[key].exchange(0);
		if (!packed) continue;
		std::erase_if(_recovered, [key](const Tick& tick) {
			return tick.Event.Channel() * 128u + tick.Event.data1 == key;
		});
		_recovered.push_back({{now, static_cast<std::uint8_t>(0xb0 | (key >> 7)),
			static_cast<std::uint8_t>(key & 127), static_cast<std::uint8_t>(packed & 127)},
			packed >> 7, false, routes->Revision, true});
	}
	std::ranges::sort(_recovered, std::greater<>{}, &Tick::Sequence);
}

bool KnobPort::Peek(Tick& next) const noexcept
{
	const bool queued = _remaining && Events.Peek(next);
	if (_recovered.empty()) return queued;
	if (!queued || _recovered.back().Sequence < next.Sequence) next = _recovered.back();
	return true;
}

void KnobPort::Consume(const Tick& next) noexcept
{
	if (!_recovered.empty() && _recovered.back().Sequence == next.Sequence)
		_recovered.pop_back();
	else
	{
		Tick ignored;
		if (Events.Pop(ignored)) --_remaining;
	}
}

std::optional<PerformanceKnobs::Assignment> PerformanceKnobs::_Find(const Assignment* saved) const
{
	if (!saved)
	{
		const auto latest = vst::IVstPlugin::LatestGesture();
		if (latest <= _sessionStart) return {};
		if (_stripGesture == latest) return _touched;
	}
	std::optional<Assignment> result;
	const auto probe = [&](const std::shared_ptr<vst::IVstPlugin>& plugin, const std::string& scope,
		const std::string& station = {}, const std::string& take = {}, const std::string& loop = {}) {
		if (!plugin || result || (saved && (plugin->StateId() != saved->PluginId || station != saved->StationId ||
			take != saved->TakeId || loop != saved->LoopId || scope != saved->Scope))) return;
		const auto control = saved ? plugin->Describe(saved->Index) : plugin->LastGesture();
		if (!control || plugin->StateId().empty() || (saved && (control->Class != saved->Class || control->Name != saved->Name))) return;
		result = Assignment{Job::Parameter, saved ? saved->Low : 0.f, saved ? saved->High : 1.f,
			plugin, control->Id, control->Name, control->Class, plugin->StateId(), scope, station, take, loop};
	};
	if (_fx) if (const auto rack = _fx->Current(); rack)
		for (std::size_t i = 0; i < rack->Chain->NumPlugins(); ++i) probe(rack->Chain->GetPlugin(i), "returnA");
	if (_master) if (const auto rack = _master->Current(); rack)
		for (std::size_t i = 0; i < rack->Chain->NumPlugins(); ++i) probe(rack->Chain->GetPlugin(i), "master");
	if (!result && _stations) for (const auto& station : *_stations)
	{
		if (!station || station->IsRemote() || station->MembershipRemoving() ||
			(saved && saved->StationId != station->Id())) continue;
		for (const auto& slot : station->GetVstRackSlots()) probe(slot.Plugin, "station", station->Id());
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

void PerformanceKnobs::TouchSend(const engine::SendSource& source, std::uint64_t gesture)
{
	const auto station = source.Owner.lock();
	if (!station) return;
	_stripGesture = gesture;
	_touched = {Job::FixedSend};
	_touched.Scope = source.Scope == "loopSend" ? "loop" : source.Scope == "takeSend" ? "take" : "station";
	_touched.StationId = station->Id();
	if (const auto take = source.Take.lock()) _touched.TakeId = take->Id();
	if (source.Scope == "loopSend") _touched.LoopId = source.Id;
}

std::vector<engine::SendSource> PerformanceKnobs::_Fixed(const Assignment& job) const
{
	if (!_stations) return {};
	if (job.Kind == Job::StationGroup)
	{
		std::vector<engine::SendSource> group;
		for (const auto& id : job.StationIds)
		{
			const auto member = std::ranges::find_if(*_stations, [&](const auto& s) { return s && s->Id() == id; });
			if (member == _stations->end() || (*member)->IsRemote() || (*member)->MembershipRemoving()) return {};
			group.push_back(engine::SendSource::Whole(*member));
		}
		return group;
	}
	const audio::SendGain* gain = nullptr;
	for (const auto& station : *_stations)
	{
		if (!station || station->IsRemote() || station->MembershipRemoving() || station->Id() != job.StationId) continue;
		if (job.Scope == "station") return {engine::SendSource::Whole(station)};
		else for (const auto& take : station->GetLoopTakes()) if (take->Id() == job.TakeId)
		{
			if (job.Scope == "take") gain = &take->FxSend;
			else for (const auto& loop : take->GetLoops()) if (loop->Id() == job.LoopId) gain = &loop->FxSend;
		}
		if (gain) return engine::SendSelection::Resolve({station}, base::DEPTH_STATION, true, nullptr, gain).Sources;
		break;
	}
	return {};
}

engine::SendSelection PerformanceKnobs::_ResolveSend(const engine::SendSource& source) const
{
	const auto owner = source.Owner.lock();
	const auto gain = source.Gain.lock();
	if (owner && gain && (!_stations || std::ranges::find(*_stations, owner) != _stations->end()))
	{
		auto current = engine::SendSelection::Resolve({owner}, base::DEPTH_STATION, true, nullptr, gain.get());
		if (current.Sources.size() == 1 && current.Sources.front() == source) return current;
	}
	return {{}, "Send target unavailable"};
}

bool PerformanceKnobs::_Valid(const Assignment& job) const
{
	if (job.Kind == Job::Send) return true;
	if (job.Kind == Job::FixedSend || job.Kind == Job::StationGroup)
	{
		const auto sources = _Fixed(job);
		return !sources.empty() && std::ranges::all_of(sources, [&](const auto& source) { return _ResolveSend(source).Reason.empty(); });
	}
	const auto plugin = job.Plugin.lock();
	if (!plugin || !plugin->IsLoaded() || plugin->IsBypassed() || plugin->StateId() != job.PluginId) return false;
	const auto descriptor = plugin->Describe(job.Index);
	if (!descriptor || job.Class != descriptor->Class || job.Name != descriptor->Name) return false;
	if (job.Scope == "returnA" || job.Scope == "master")
	{
		const auto* bus = job.Scope == "master" ? _master : _fx;
		if (!bus) return false;
		const auto rack = bus->Current();
		return rack && !bus->Fault.load() && rack->Chain->ContainsPlugin(plugin.get());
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

void PerformanceKnobs::RestoreProfile(const KnobProfile& profile, std::uint64_t rigRevision)
{
	// Appending a newly acknowledged input must leave the pickup state
	// and recording destinations of every other control intact.
	if (RegistrationSubmitted() && rigRevision == _registrationRevision && profile.size() == _profile.size() + 1 &&
		profile.back() == *_registration && std::equal(_profile.begin(), _profile.end(), profile.begin()))
	{
		Drain();
		_profile.push_back(profile.back());
		_positions.emplace_back();
		_jobs.push_back(*_pending);
		_destinations.emplace_back();
		_Assign(_profile.size() - 1);
		return;
	}
	_profile = profile;
	Status.clear();
	_positions.assign(_profile.size(), {});
	_ResolveJobs();
}

void PerformanceKnobs::BeginSession()
{
	Status.clear();
	++_session;
	_sessionStart = vst::IVstPlugin::LatestGesture();
	_saved = _fx->Configuration.Controls;
	_held = false;
	++_generation;
	std::ranges::fill(_movements, Movement{});
	_ResolveJobs();
}

void PerformanceKnobs::ResetSessionAfterDrain(bool removeVsts)
{
	// Takes and Loops are discarded in either mode. Keep only surviving targets.
	std::erase_if(_saved, [removeVsts](const auto& entry) {
		const auto& job = entry.second;
		if (job.Type == Job::FixedSend) return job.Scope != "station";
		return job.Type == Job::Parameter && (removeVsts || job.Scope == "take" || job.Scope == "loop");
	});
	_fx->Configuration.Controls = _saved;
	SelectSources({}, true);
	BeginSession();
}

void PerformanceKnobs::Saved(std::uint64_t session, io::JamFile::Bindings bindings)
{
	if (_session == session) _saved = std::move(bindings);
}

void PerformanceKnobs::RestoreJobs()
{
	++FeedbackRevision;
	if (RegistrationSubmitted()) { Status = "Wire submitted - waiting for routing to apply"; return; }
	if (!_fx || TriggerLearning) { Status = "Finish MIDI learn first"; return; }
	_fx->Configuration.Controls = _saved;
	_ResolveJobs();
	Status = "Saved wiring restored";
}

void PerformanceKnobs::_ResolveJobs()
{
	Drain();
	if (!RegistrationSubmitted()) _CancelWire();
	_jobs.assign(_profile.size(), {});
	if (_fx) for (size_t i = 0; i < _profile.size(); ++i)
	{
		const auto& bindings = _fx->Configuration.Controls;
		const auto found = bindings.find(_profile[i].Id);
		if (found == bindings.end()) continue;
		const auto& j = found->second;
		_jobs[i] = {j.Type, j.Low, j.High, {}, j.Index, j.Name, j.Class, j.PluginId, j.Scope, j.StationId, j.TakeId, j.LoopId, j.StationIds, j.MonitorFallback};
	}
	RackChanged();
}

bool PerformanceKnobs::HasPendingSends() const
{
	return std::ranges::any_of(_movements, [](const auto& movement) {
		return movement.To && movement.To->Target.Kind != Job::Parameter;
	});
}

void PerformanceKnobs::RestartSendsAfterDrain()
{
	if (!_fx) return;
	// Commit heard movements before cancelling edges which have lost their
	// render path. Keep native parameter acknowledgements on their own clock.
	Drain();
	for (auto& movement : _movements)
	{
		if (!movement.To || movement.To->Target.Kind == Job::Parameter) continue;
		_fx->Automation.Receipts.Release(movement.Ticket);
		movement = {};
		Status = "Live only - pending FX A automation cancelled";
	}
	const auto restart = [](audio::SendGain& gain) { gain.RestartAfterDrain(gain.Value()); };
	restart(_fx->Trim);
	restart(_fx->MonitorSend);
	if (_stations) for (const auto& station : *_stations) if (station)
	{
		restart(station->FxSend);
		for (const auto& take : station->GetLoopTakes()) if (take)
		{
			restart(take->FxSend);
			for (const auto& loop : take->GetLoops()) if (loop) restart(loop->FxSend);
		}
	}
}

void PerformanceKnobs::RelocateChildren(const std::function<void(engine::GroupTargetId&, const std::string&)>& relocate)
{
	// A confirmed ownership change also follows offline controls and the
	// restore point. Never search for a similarly named replacement rack.
	const auto update = [&](auto& job) {
		if (job.Scope != "take" && job.Scope != "loop") return;
		engine::GroupTargetId path{job.Scope == "take" ? engine::GroupTargetKind::Take :
			engine::GroupTargetKind::AudioLoop, job.StationId, job.TakeId, job.LoopId};
		relocate(path, job.PluginId);
		job.StationId = std::move(path.StationId);
		job.TakeId = std::move(path.TakeId);
	};
	if (_fx) for (auto& entry : _fx->Configuration.Controls) update(entry.second);
	for (auto& entry : _saved) update(entry.second);
	for (auto& job : _jobs) update(job);
	if (_pending) update(*_pending);
	update(_touched);
	// Keep the existing processor and movement pins. Old ticks must not
	// establish pickup or write to the new owner's timeline.
	ResetPickup();
	_revision = 0;
}

void PerformanceKnobs::RackChanged()
{
	_revision = 0;
	ResetPickup();
	for (unsigned i = 0; i < _jobs.size(); ++i)
	{
		auto& job = _jobs[i];
		if (job.Kind != Job::Parameter) continue;
		job.Plugin.reset();
		if (auto found = _Find(&job)) job = *found;
	}
	Poll();
}

void PerformanceKnobs::Wire(const vst::IVstPlugin* editor)
{
	++FeedbackRevision;
	if (RegistrationSubmitted()) { Status = "Wire submitted - waiting for routing to apply"; return; }
	if (TriggerLearning) { Status = "Finish trigger learn first"; return; }
	if (_pending) { _CancelWire(); Status = "Wire cancelled"; return; }
	auto job = _Find();
	if (editor && (!job || job->Plugin.lock().get() != editor))
	{
		Status = "Touch a parameter in this editor first";
		return;
	}
	if (!job || !_Valid(*job)) { Status = "Touch an available parameter or strip send first"; return; }
	std::string label;
	if (job->Kind == Job::FixedSend && job->Scope == "station")
	{
		const auto selected = engine::SendSelection::Resolve(*_stations, base::DEPTH_STATION, false);
		if (!selected.Reason.empty()) { Status = selected.Reason; return; }
		if (selected.Sources.empty())
		{
			job = Assignment{Job::Send};
			label = "follow selection";
		}
		else if (selected.Sources.size() == 1)
		{
			job->StationId = selected.Sources.front().Id;
			label = selected.Sources.front().Label + " send";
		}
		else
		{
			job = Assignment{Job::StationGroup};
			for (const auto& source : selected.Sources) job->StationIds.push_back(source.Id);
			label = std::to_string(selected.Sources.size()) + " Station sends";
		}
	}
	else label = job->Kind == Job::FixedSend ? job->Scope + " send" : job->Name;
	_pending = std::move(job);
	_deadline = Clock::now() + std::chrono::seconds(10);
	Status = "Waiting for MIDI CC input - " + label;
	_fence = Fence();
}

void PerformanceKnobs::Poll()
{
	Drain();
	_RefreshAutomation();
	if (_pending && !RegistrationSubmitted() && (Clock::now() >= _deadline || !_Valid(*_pending)))
	{
		_CancelWire();
		ResetPickup();
		Status = "Wire expired or target unavailable";
	}
}

void PerformanceKnobs::ResetPickup()
{
	if (_held) _recordBlocked = true;
	_destinations.assign(_jobs.size(), {});
	_strip.reset();
	_fence = Fence();
	for (auto& pos : _positions) pos = {};
}

void PerformanceKnobs::ChangedPorts()
{
	if (!RegistrationSubmitted())
	{
		if (_pending) Status = "Devices changed - wiring cancelled";
		_CancelWire();
	}
	_positions.assign(_profile.size(), {});
	ResetPickup();
}

void PerformanceKnobs::_CancelWire()
{
	_pending.reset();
	_registration.reset();
	_registrationRevision = 0;
	_fence = Fence();
}

void PerformanceKnobs::SubmitRegistration(std::uint64_t rigRevision)
{
	_registrationRevision = rigRevision;
	Status = "Wire submitted - waiting for routing to apply";
}

void PerformanceKnobs::RejectRegistration(std::uint64_t rigRevision)
{
	if (!_registration || rigRevision != _registrationRevision) return;
	_CancelWire();
	Status = "Rig busy or CC unavailable - retry Ctrl+W";
}

void PerformanceKnobs::_Assign(size_t index)
{
	const auto& input = _profile[index];
	const auto& job = *_pending;
	if (_held) _recordBlocked = true;
	auto& bindings = _fx->Configuration.Controls;
	if (job.Kind == Job::Parameter)
	{
		// Only a successful learn replaces aliases, including ones absent from this rig.
		std::erase_if(bindings, [&](const auto& entry) {
			const auto& prior = entry.second;
			return entry.first != input.Id && prior.Type == Job::Parameter &&
				prior.Scope == job.Scope && prior.StationId == job.StationId &&
				prior.TakeId == job.TakeId && prior.LoopId == job.LoopId &&
				prior.PluginId == job.PluginId && prior.Class == job.Class && prior.Index == job.Index;
		});
		for (size_t i = 0; i < _jobs.size(); ++i)
		{
			if (i == index || _jobs[i].Kind != Job::Parameter || bindings.contains(_profile[i].Id)) continue;
			_jobs[i] = {};
			_positions[i] = {};
			_destinations[i].clear();
		}
	}
	bindings[input.Id] = {job.Kind, job.Low, job.High, job.Index, job.Name, job.Class,
		job.PluginId, job.Scope, job.StationId, job.TakeId, job.LoopId, job.StationIds};
	Status = "Wired " + input.Device + " CC " + std::to_string(input.CC) + " / " +
		(job.Kind == Job::Parameter ? job.Name : job.Kind == Job::Send ? "follow selection" : "send");
	if (RegistrationSubmitted())
	{
		if (!_Valid(job)) Status += " - target unavailable";
		Status += " - save rig and JAM";
	}
	_pending.reset();
	_registration.reset();
	_registrationRevision = 0;
}

void PerformanceKnobs::SelectSources(const std::vector<engine::SendSource>& sources, bool routed)
{
	if (routed == _selectionAvailable && sources == _sources) return;
	_selectionFence = Fence();
	_sources = sources;
	_selectionAvailable = routed;
	for (size_t i = 0; i < _jobs.size(); ++i)
	{
		const auto& job = _jobs[i];
		if (job.Kind == Job::Send) _positions[i] = {};
		if (_held && (job.Kind == Job::Send || job.Kind == Job::Trim ||
			job.Scope == "returnA" || job.Scope == "master")) _recordBlocked = true;
	}
}

std::optional<float> PerformanceKnobs::Value(unsigned int knob) const
{
	if (!_fx || knob >= _jobs.size()) return {};
	const auto& job = _jobs[knob];
	const auto rack = _fx->Current();
	if (_jobs[knob].Kind != Job::Parameter && (!rack || !rack->Chain->NumPlugins() || _fx->Fault.load())) return {};
	const auto normalize = [&](float value) { return std::clamp((value - job.Low) / (job.High - job.Low), 0.f, 1.f); };
	switch (job.Kind)
	{
	case Job::StationGroup:
		if (!_Valid(job)) return {};
		[[fallthrough]];
	case Job::FixedSend:
		if (const auto sources = _Fixed(job); !sources.empty())
			if (const auto gain = sources.front().Gain.lock()) return normalize(std::sqrt(gain->Value()));
		break;
	case Job::Send:
		if (_selectionAvailable && _sources.empty() && job.MonitorFallback) return normalize(std::sqrt(_fx->MonitorSend.Value()));
		if (!_sources.empty()) if (auto gain = _sources.front().Gain.lock()) return normalize(std::sqrt(gain->Value()));
		break;
	case Job::Trim: return normalize(_fx->Trim.Value());
	case Job::Parameter:
	{
		const auto plugin = job.Plugin.lock();
		if (!plugin || !_Valid(job)) return {};
		if (const auto pending = plugin->PendingControl(job.Index)) return normalize(*pending);
		if (const auto value = plugin->Observed(job.Index)) return normalize(*value);
		break;
	}
	default: break;
	}
	return {};
}

void PerformanceKnobs::MoveSend(const engine::SendSource& source, float value, bool insert)
{
	const auto current = _ResolveSend(source);
	if (current.Sources.empty() || (value != 0.f && !current.Reason.empty())) return;
	if (const auto gain = source.Gain.lock())
		gain->Schedule(value, _now, insert, _Record(_strip, {Job::Send}, value, insert && current.Reason.empty(), &source));
}

void PerformanceKnobs::Move(unsigned int knob, float travel, bool relative, std::uint32_t sample, bool insert)
{
	const auto before = Value(knob);
	if (!before) return;
	const auto& job = _jobs[knob];
	const auto mapped = std::clamp(relative ? *before + travel : travel, 0.f, 1.f);
	const auto value = job.Low + mapped * (job.High - job.Low);
	auto& destinations = _destinations[knob];
	if (destinations.empty()) destinations.resize(job.StationIds.empty() ? 1 : job.StationIds.size());
	auto& destination = destinations.front();
	if (job.Kind == Job::Parameter)
	{
		const auto plugin = job.Plugin.lock();
		if (!plugin) return;
		unsigned index = 0;
		vst::IVstPlugin::PluginCallGuard guard(*plugin);
		if (!guard || !_Valid(job) || !plugin->ResolveControl(job.Index, index)) return;
		if (!insert && !plugin->ControlsPending() && plugin->Observed(job.Index) == value) return;
		const auto now = sample ? sample : _now;
		const auto ticket = _Record(destination, job, value, insert);
		if (!plugin->QueueControl(job.Index, value, ticket))
		{
			if (ticket)
			{
				_fx->Automation.Receipts.Release(ticket);
				_movements[ticket % _movements.size()] = {};
			}
			++Drops;
			return;
		}
		MidiRouter::RefreshAutomationSuppression(plugin.get(), index, now, now + _rate * 4 / 5);
		_positions[knob].Expected = mapped;
		return;
	}
	const auto when = sample;
	if (job.Kind == Job::Trim)
		_fx->Trim.Schedule(value, when, insert, _Record(destination, job, value, insert));
	else if (job.Kind == Job::Send && _sources.empty() && job.MonitorFallback)
		_fx->MonitorSend.Schedule(value * value, when, insert);
	else
	{
		const bool fixed = job.Kind != Job::Send;
		const auto resolved = fixed ? _Fixed(job) : std::vector<engine::SendSource>{};
		const auto& sources = fixed ? resolved : _sources;
		struct SendEdit { std::shared_ptr<audio::SendGain> Gain; float Level; bool Available; };
		std::vector<SendEdit> edits;
		edits.reserve(sources.size());
		for (const auto& source : sources)
		{
			const auto gain = source.Gain.lock();
			if (!gain) return;
			const auto next = relative ? std::clamp(std::sqrt(gain->Value()) + travel * (job.High - job.Low),
				std::min(job.Low, job.High), std::max(job.Low, job.High)) : value;
			const auto current = _ResolveSend(source);
			if (!fixed && !_selectionAvailable && next != 0.f) return;
			if (current.Sources.empty() || (next != 0.f && !current.Reason.empty()))
			{
				Status = current.Reason;
				return;
			}
			edits.push_back({gain, next * next, current.Reason.empty()});
		}
		// Excluded sources can close live. A grouped Insert needs a receipt from every member.
		const auto ticket = !fixed && _selectionAvailable && std::ranges::all_of(edits, &SendEdit::Available)
			? _Record(destination, job, value * value, insert) : 0;
		for (size_t i = 0; i < edits.size(); ++i)
		{
			const auto& edit = edits[i];
			// Each fixed Station has its own recording timeline and applied receipt.
			if (ticket && edits.size() > 1) _movements[ticket % _movements.size()].Values[i] = edit.Level;
			edit.Gain->Schedule(edit.Level, when, insert,
				fixed ? _Record(destinations[i], job, edit.Level, insert && edit.Available, &sources[i]) : ticket);
		}
	}
	_positions[knob].Expected = mapped;
}

void PerformanceKnobs::Receive(std::string_view id, const KnobPort::Tick& tick, const io::RigFile* rig)
{
	Poll();
	if (tick.Sequence <= _fence || (tick.Recovered && Wiring())) return;
	const auto& event = tick.Event;
	const auto matches = [&](const KnobInput& input) { return input.Matches(id, event); };
	const auto found = std::ranges::find_if(_profile, matches);
	if (found == _profile.end())
	{
		if (!_pending || _registration || !rig || id.empty()) return;
		KnobInput input{std::string(id), event.Channel(), event.data1};
		if (io::RigFile::KnobConflict(input, *rig)) return;
		input.Id = utils::GetGuid();
		_registration = std::move(input);
		Status = "Registering MIDI CC " + std::to_string(event.data1);
		return;
	}
	const auto i = static_cast<unsigned>(found - _profile.begin());
	if ((!_pending || _registration) && _jobs[i].Kind == Job::Send && tick.Sequence <= _selectionFence) return;
	auto& pos = _positions[i];
	const auto& input = *found;
	const int previous = std::exchange(pos.Raw, event.data2);
	if (_pending && !_registration)
	{
		if (input.Encoding == KnobInput::Mode::Absolute ? previous == pos.Raw :
			pos.Raw == (input.Encoding == KnobInput::Mode::Offset64 ? 64 : 0)) return;
		_destinations[i].clear();
		pos.Picked = false;
		_jobs[i] = *_pending;
		_Assign(i);
		return;
	}
	const auto current = Value(i);
	const bool recording = tick.Insert && tick.Sequence > _pressFence;
	// A hidden source cannot grant hardware pickup. Explicit strip resets
	// can still close an old send through MoveSend.
	const auto& job = _jobs[i];
	if (!current || (job.Kind == Job::FixedSend && !_Valid(job)) ||
		(job.Kind == Job::Send && (!_selectionAvailable || std::ranges::any_of(_sources,
			[&](const auto& source) { return !_ResolveSend(source).Reason.empty(); }))))
	{
		pos = {};
		return;
	}
	if (input.Encoding != KnobInput::Mode::Absolute)
	{
		const int delta = input.Encoding == KnobInput::Mode::Offset64 ? pos.Raw - 64 : pos.Raw < 64 ? pos.Raw : pos.Raw - 128;
		if (delta) Move(i, static_cast<float>(input.Invert ? -delta : delta) * input.Sensitivity / 127.f, true, event.sampleOffset, recording);
		return;
	}
	const auto mapped = [&](int raw) { return static_cast<float>(input.Invert ? 127 - raw : raw) / 127.f; };
	const float value = mapped(pos.Raw);
	if (pos.Picked && std::abs(*current - pos.Expected) > 1.e-5f) pos.Picked = false;
	if (!pos.Picked)
	{
		const bool bottom = (_jobs[i].Kind == Job::Send || _jobs[i].Kind == Job::FixedSend) && *current == 0;
		const bool crossed = previous >= 0 && (mapped(previous) - *current) * (value - *current) <= 0;
		if (bottom ? value != 0 : !crossed && std::abs(value - *current) > 1.001f / 127.f) return;
		pos.Picked = true;
		pos.Expected = *current;
		return;
	}
	if (previous != pos.Raw) Move(i, value, false, event.sampleOffset, recording);
}

void PerformanceKnobs::Insert(bool held)
{
	Drain();
	if (!held && Status.starts_with("Insert -> ")) Status.clear();
	_held = held;
	_recordBlocked = false;
	_pressFence = Fence();
	_destinations.assign(_jobs.size(), {});
	_strip.reset();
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
	for (auto& job : _jobs) if (job.Kind == Job::Parameter && !_Valid(job))
		if (auto found = _Find(&job)) job = *found;
}

std::shared_ptr<PerformanceKnobs::Destination> PerformanceKnobs::_Destination(const Assignment& assignment, const engine::SendSource* direct)
{
	if (!_stations) return {};
	auto result = std::make_shared<Destination>();
	auto& job = result->Target = assignment;
	if (direct) job.Kind = Job::Send;
	result->Generation = _generation;
	if (job.Kind == Job::Parameter)
	{
		const auto plugin = job.Plugin.lock();
		if (!plugin) return {};
		vst::IVstPlugin::PluginCallGuard guard(*plugin);
		if (!guard || !plugin->ResolveControl(job.Index, result->HostIndex)) return {};
		if (job.Scope != "returnA" && job.Scope != "master")
		{
			for (const auto& station : *_stations) if (station->Id() == job.StationId)
			{
				auto owner = station->ResolveEditorAutomationTarget(plugin.get(), result->HostIndex);
				if (!owner.Loop && job.Scope == "loop")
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
	// depth has no independent audio tap for a selection send.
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
	if (job.Kind == Job::Send)
	{
		job.Scope = source.Scope;
		job.PluginId = source.Id;
		// A split can leave the existing curve on the original MIDI Loop.
		// Continue that curve without inventing a second recording clock.
		if (result->Group.empty() && job.Scope != "stationSend")
			if (const auto gain = source.Gain.lock())
				if (auto route = _fx->Automation.RecordingRoute(*gain); route.Timeline)
				{
					result->Owner = route.Owner;
					result->Take = route.Take;
					result->Loop = route.Timeline;
					return result;
				}
	}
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

std::uint64_t PerformanceKnobs::_Record(std::shared_ptr<Destination>& destination, const Assignment& job, float value, bool insert, const engine::SendSource* direct)
{
	if (!insert || !_held) return 0;
	if (job.Kind != Job::Parameter)
	{
		const auto rack = _fx ? _fx->Current() : nullptr;
		if (!rack || !rack->Enabled || !rack->Chain->NumPlugins() || _fx->Fault)
		{
			Status = "Live only - FX A is unavailable or muted";
			return 0;
		}
	}
	if (_recordBlocked) { Status = "Live only - release Insert before recording another target"; return 0; }
	// A second strip can move without changing the hierarchy selection. Never
	// credit its edge to the first strip's pinned Insert destination.
	if (destination && direct)
	{
		const auto& target = destination->Target;
		if (target.Scope != direct->Scope || target.PluginId != direct->Id)
		{
			_recordBlocked = true;
			Status = "Release Insert to change send";
			return 0;
		}
	}
	if (!destination) destination = _Destination(job, direct);
	if (!destination) { Status = "Live only - select a MIDI loop to record"; return 0; }
	const auto take = destination->Take.lock();
	const auto loop = destination->Loop.lock();
	if (!take || !loop) { Status = "Live only - recording loop removed"; return 0; }
	Status = "Insert -> recording automation";
	const auto ticket = ++_ticket;
	auto& movement = _movements[ticket % _movements.size()];
	if (movement.To) ++Drops;
	if (!destination->Length) destination->Length = loop->CompletedLengthForEditor();
	_fx->Automation.Receipts.Pin(ticket, take, loop->AutomationGlobalSampleOrigin(), destination->Length);
	movement = {destination, ticket, value};
	return ticket;
}

void PerformanceKnobs::Drain()
{
	if (!_fx) return;
	auto& queue = _fx->Automation.Receipts;
	PerformanceReceipt receipt{};
	for (auto count = queue.Size(); count && queue.Pop(receipt); --count)
	{
		auto& movement = _movements[receipt.Ticket % _movements.size()];
		if (movement.Ticket != receipt.Ticket || !movement.To) { ++queue.Missed; continue; }
		if (!movement.To->Group.empty())
		{
			if (movement.Received && movement.Frame != receipt.Frame)
			{
				Status = "Live only - group timing changed";
				queue.Release(receipt.Ticket);
				movement = {};
				continue;
			}
			movement.Frame = receipt.Frame;
			if (++movement.Received < movement.To->Group.size()) continue;
		}
		queue.Release(receipt.Ticket);
		_Commit(movement, receipt.Frame);
		movement = {};
	}
}

bool PerformanceKnobs::_Matches(const Destination& destination, const AutomationLane& lane)
{
	const auto& mapping = lane.Mapping;
	const auto& saved = mapping.SavedTarget;
	if (!destination.Group.empty())
		return saved.Scope == "loopSend" && std::ranges::any_of(destination.Group,
			[&](const auto& source) { return saved.PluginId == source.Id; });
	const auto& target = destination.Target;
	const bool shared = target.Kind != Job::Parameter || target.Scope == "returnA" || target.Scope == "master";
	if (shared && (saved.Scope != target.Scope || saved.PluginId != target.PluginId)) return false;
	if (target.Kind != Job::Parameter) return true;
	const auto plugin = target.Plugin.lock();
	if (!shared && (!plugin || mapping.TargetPlugin != plugin.get())) return false;
	return saved.Class.empty() ? mapping.TargetParameterIndex == destination.HostIndex :
		saved.NativeId == target.Index && saved.Class == target.Class && saved.Name == target.Name;
}

bool PerformanceKnobs::ClearLane(MidiLoop& loop, std::size_t index)
{
	if (index >= MidiLoop::MaxAutomationLanes) return false;
	const auto& lane = loop.GetLane(index);
	// Preserve unrelated late acknowledgements, including those arriving
	// after Insert release. A sibling-group movement commits as one edit.
	std::vector<Movement*> pending;
	if (lane.Mapping.IsActive()) for (auto& movement : _movements)
		if (movement.To && movement.To->Loop.lock().get() == &loop && _Matches(*movement.To, lane))
			pending.push_back(&movement);
	loop.ClearAutomationLane(index);
	if (lane.Mapping.IsActive()) return false;
	for (auto* movement : pending)
	{
		if (_fx) _fx->Automation.Receipts.Release(movement->Ticket);
		*movement = {};
	}
	_RefreshAutomation();
	return true;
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
					if (!_Matches(destination, lane)) continue;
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
