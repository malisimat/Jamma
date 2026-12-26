#include "FreezeOperation.h"
#include "Station.h"
#include <bit>
#include <algorithm>

using namespace engine;

std::shared_ptr<vst::RackFreeze::Pass> FreezeOperation::PreparePrivate(Station& station,
	vst::VstChain& chain, std::uint64_t id, std::size_t available, std::string& reason)
{
	return PrepareEffects(station, chain, id, available, reason);
}

std::shared_ptr<vst::VstChain> FreezeOperation::StationChain(const Station& station)
{
	const auto state = station._AudioStateSnapshot();
	return state ? state->StationRack : nullptr;
}

std::shared_ptr<vst::RackFreeze::Pass> FreezeOperation::PrepareEffects(Station& station,
	vst::VstChain& chain, std::uint64_t id, std::size_t available, std::string& reason)
{
	reason = "No finished source";
	const auto state = station._AudioStateSnapshot();
	if (!state || !chain.IsActive()) return {};
	const auto targets = Targets({&station});
	const auto found = std::ranges::find_if(targets, [&](const auto& target) { return target.Rack.get() == &chain; });
	if (found == targets.end()) return {};
	const auto owner = found->Owner;
	const auto& midi = state->Midi;
	vst::RackFreeze::Format layout{};
	layout.Bus = !owner.Stream && !owner.Leaf;
	layout.Channels = state->VstRenderChannels;
	const auto add = [&](unsigned int length, unsigned int take, unsigned int loop = UINT_MAX) {
		if (length <= layout.Length) return;
		layout.Length = length;
		layout.TakeIndex = take;
		layout.LoopIndex = loop;
	};
	for (auto t = 0u; t < state->TakeRenders.size(); ++t)
	{
		const auto& take = state->OwnedLoopTakes[t];
		const auto& render = *state->TakeRenders[t];
		if (owner.Take && owner.Take != take.get()) continue;
		if (!take->IsCompletedRecording()) return {};
		if (take->IsMuted() || !render.Audio) continue;
		if (owner.Take) layout.Channels = static_cast<unsigned int>(render.Audio->VstBlockPtrs.size());
		if (owner.Stream)
		{
			for (const auto& lane : render.MidiStreamLanes)
				if (lane.Stream.get() == owner.Stream) layout.Channels = static_cast<unsigned int>(lane.Channels.size());
			layout.Source = owner.Stream->Revision();
		}
		else for (auto i = 0u; i < render.Audio->Loops.size(); ++i)
		{
			const auto& loop = render.Audio->Loops[i];
			if (!loop || (owner.Leaf && owner.Leaf != loop.get()) || loop->IsMuted()) continue;
			if (loop->PlayState() != Loop::STATE_PLAYING) return {};
			add(loop->LoopLength(), t, i);
			if (owner.Leaf)
			{
				layout.Channels = 1u;
				layout.Source = loop->AudioSourceGeneration();
				layout.Offset = loop->TotalPlaybackOffsetSamps();
			}
		}
		// A retained binding with an empty mask does not feed this print.
		for (auto output = 0u; output < midi.PlaybackDestinations.size(); ++output)
			for (auto route = 0u; route < midi.PlaybackDestinations[output].size(); ++route)
			{
				const auto& accepted = midi.PlaybackDestinations[output][route];
				const auto& binding = midi.MidiPlaybackRoutes[output][route];
				if (!accepted.Channels || !binding || binding->Take != take || !binding->Loop) continue;
				const auto* plugin = binding->Destination->Plugin.get();
				const bool feeds = chain.ContainsPlugin(plugin) || (layout.Bus &&
					std::ranges::any_of(midi.Racks, [&](const auto& rack) {
						return rack.Take == take.get() && rack.Chain && rack.Chain->ContainsPlugin(plugin);
					}));
				if (!feeds) continue;
				layout.Midi = true;
				if (!owner.Leaf) add(binding->Loop->LoopLengthSamps(), t);
			}
	}
	if (!layout.Length) return {};
	if (layout.Bus)
		for (auto t = 0u; t < state->TakeRenders.size(); ++t)
			for (const auto& source : state->TakeRenders[t]->MidiSources)
				if (source && (!owner.Take || state->OwnedLoopTakes[t].get() == owner.Take))
					for (auto lane = 0u; lane < midi::MidiLoop::MaxAutomationLanes; ++lane)
					{
						const auto& mapping = source->GetLane(lane).Mapping;
						if (mapping.IsActive() && chain.ContainsPlugin(mapping.TargetPlugin))
							add(source->LoopLengthSamps(), t);
					}
	layout.Rate = static_cast<unsigned int>(station.GetSampleRate());
	layout.Grouped = !owner.Take && !state->StationGroups.empty();
	layout.Latency = layout.Grouped ? chain.PrintLatency() : chain.GetLatencySamples();
	auto pass = chain.Freeze().Prepare(layout, id, available);
	reason = pass ? "" : "Rack busy, unavailable or print too large";
	return pass;
}

std::vector<FreezeOperation::Target> FreezeOperation::Targets(Scope scope)
{
	std::vector<Target> result;
	const auto state = scope.Bus->_AudioStateSnapshot();
	if (!state) return result;
	const auto add = [&](Scope owner, const auto& chain, const std::string& name) {
		if (chain && chain->NumPlugins()) result.push_back({owner, chain, name});
	};
	for (auto t = 0u; t < state->TakeRenders.size(); ++t)
	{
		const auto& render = *state->TakeRenders[t];
		auto* take = state->OwnedLoopTakes[t].get();
		if (scope.Take && scope.Take != take) continue;
		const auto name = "Take " + std::to_string(t + 1);
		if (!scope.Stream && render.Audio)
			for (auto i = 0u; i < render.LoopChains.size(); ++i)
			{
				const auto& loop = render.Audio->Loops[i];
				if (!scope.Leaf || scope.Leaf == loop.get())
					add({scope.Bus, take, loop.get()}, render.LoopChains[i], name + " Loop " + std::to_string(i + 1));
			}
		if (!scope.Leaf)
			for (const auto& lane : render.MidiStreamLanes)
				if (!scope.Stream || scope.Stream == lane.Stream.get())
					add({scope.Bus, take, nullptr, lane.Stream.get()}, lane.Chain, name + " MIDI " + std::to_string(lane.Channel + 1));
		if (!scope.Stream && !scope.Leaf) add({scope.Bus, take}, render.Chain, name);
	}
	if (!scope.Take) add(scope, state->StationRack, "Station rack");
	return result;
}

std::string FreezeOperation::Covered(Scope scope)
{
	if (scope.Take)
	{
		if (const auto bus = StationChain(*scope.Bus); bus && bus->Freeze().FixedLatency() >= 0) return "Station FX";
		if (scope.Leaf || scope.Stream)
			if (const auto take = scope.Take->PreparedVstChain(); take && take->Freeze().FixedLatency() >= 0) return "Take FX";
	}
	return {};
}

FreezeOperation::Summary FreezeOperation::Inspect(Scope scope)
{
	Summary result;
	result.Parent = Covered(scope);
	for (const auto& target : Targets(scope))
	{
		if (target.Owner != scope) continue;
		++result.Total;
		if (target.Rack->Freeze().FixedLatency() < 0) continue;
		++result.Frozen;
		result.Direct |= target.Owner == scope;
		if (const auto pass = target.Rack->Freeze().Current())
		{
			result.Missing |= pass->Missing || pass->Incomplete;
			if (target.Owner == scope) result.MissingPlugin = pass->MissingPlugin;
		}
	}
	return result;
}

std::size_t FreezeOperation::Available(Session stations, std::size_t budget)
{
	for (const auto& station : stations)
		if (station)
			for (const auto& target : Targets({station.get()}))
				if (const auto pass = target.Rack->Freeze().Current())
				{
					const auto used = (pass->Audio.Samples.size() + pass->Before.size() + pass->After.size()) * sizeof(float);
					if (used >= budget) return 0;
					budget -= used;
				}
	return budget;
}

std::vector<std::uint64_t> FreezeOperation::Dependencies(const Target& target)
{
	const auto owner = target.Owner;
	const auto state = owner.Bus->_AudioStateSnapshot();
	std::vector<std::uint64_t> values;
	if (!state) return values;
	for (auto slot = 0u; slot < target.Rack->NumPlugins(); ++slot)
		if (const auto plugin = target.Rack->GetPlugin(slot))
			values.insert(values.end(), {plugin->AutomationGeneration(), plugin->IsBypassed(), plugin->AudioEnabled(), plugin->MidiEnabled()});
	if (!owner.Take) values.insert(values.end(), {owner.Bus->LoopTakeRevision(), owner.Bus->RackRevision(), owner.Bus->RetainedMuted()});
	for (auto i = 0u; i < state->OwnedLoopTakes.size(); ++i)
	{
		const auto& take = state->OwnedLoopTakes[i];
		for (const auto& source : state->TakeRenders[i]->MidiSources)
			if (source) for (auto lane = 0u; lane < midi::MidiLoop::MaxAutomationLanes; ++lane)
			{
				const auto& automation = source->GetLane(lane);
				if (!automation.Mapping.IsActive() || !target.Rack->ContainsPlugin(automation.Mapping.TargetPlugin)) continue;
				values.push_back(reinterpret_cast<std::uintptr_t>(automation.PublishedPoints.load().get()));
				values.push_back(automation.Mapping.MatchKey.load());
			}
		if (owner.Take && owner.Take != take.get()) continue;
		values.push_back(take->IsMuted());
		values.push_back(static_cast<unsigned int>(take->TakeState()));
		values.push_back(static_cast<unsigned int>(take->SavedSharedPlaybackOffset()));
		if (!owner.Take)
		{
			values.push_back(std::bit_cast<std::uint64_t>(take->MasterLevelForExport()));
			for (auto level : take->BusLevelsForExport()) values.push_back(std::bit_cast<std::uint64_t>(level));
		}
		if (!owner.Leaf && !owner.Stream) values.push_back(take->RackRevision());
		const auto& render = *state->TakeRenders[i];
		if (!owner.Stream && render.Audio)
			for (const auto& loop : render.Audio->Loops)
			{
				if (owner.Leaf && owner.Leaf != loop.get()) continue;
				values.insert(values.end(), {loop->RackRevision(), loop->AudioSourceGeneration(),
					loop->AppliedSpectralRevision(), static_cast<std::uint64_t>(loop->TotalPlaybackOffsetSamps()),
					loop->IsMuted(), loop->LoopLength()});
				if (!owner.Leaf && loop->Mixer()) values.push_back(std::bit_cast<std::uint64_t>(
					static_cast<double>(loop->Mixer()->UnmutedLevel())));
			}
		if (!owner.Leaf)
			for (const auto& stream : render.MidiSources)
				if (stream && (!owner.Stream || owner.Stream == stream.get()))
					values.push_back(stream->Revision());
	}
	return values;
}

bool FreezeOperation::Start(Session stations, Scope scope, Action action, Editor editor)
{
	if (!scope.Bus || Includes(scope) || std::ranges::none_of(stations, [&](const auto& item) { return item.get() == scope.Bus; }))
		return false;
	for (auto& target : Targets(scope))
	{
		if (target.Owner != scope || (action != Action::Freeze && !target.Rack->Freeze().Frozen())) continue;
		target.Command = action;
		target.IsOpen = std::move(editor);
		_targets.push_back(std::move(target));
		return true;
	}
	_status = "No matching rack";
	return false;
}

bool FreezeOperation::Includes(Scope scope) const
{
	return std::ranges::any_of(_targets, [&](const auto& target) { return target.Owner == scope; });
}

void FreezeOperation::_Finish(std::string message)
{
	auto& target = _targets.front();
	auto& freeze = target.Rack->Freeze();
	if (target.Attempt && freeze.Current() == target.Attempt && !freeze.Frozen()) freeze.Cancel();
	freeze.Collect();
	_status = target.Name + " - " + message;
	_targets.erase(_targets.begin());
	_activation.reset();
}

float FreezeOperation::Fraction(Scope scope) const
{
	for (const auto& target : _targets)
		if (target.Owner == scope && target.Attempt)
			return static_cast<float>(target.Attempt->Copied.load()) / target.Attempt->Audio.Layout.Length;
	return 0.0f;
}

std::string FreezeOperation::Progress() const
{
	return Busy() ? std::to_string(static_cast<int>(Fraction(_targets.front().Owner) * 100)) + "%" : "";
}

void FreezeOperation::Cancel(Scope scope)
{
	for (auto i = _targets.begin(); i != _targets.end(); ++i)
		if (i->Owner == scope)
		{
			if (i->Attempt && i->Rack->Freeze().Current() == i->Attempt) i->Rack->Freeze().Cancel();
			if (i == _targets.begin()) _activation.reset();
			_targets.erase(i);
			_status = "Freeze cancelled";
			return;
		}
}

void FreezeOperation::Cancel()
{
	while (Busy()) Cancel(_targets.back().Owner);
}

void FreezeOperation::Tick(Session stations)
{
	using State = vst::RackFreeze::State;
	if (!Busy()) return;
	// A waiting rack owns only its intent. Never let it starve another rack.
	const auto eligible = [&](const Target& item) {
		return item.Command != Action::Freeze || item.Attempt || item.Rack->Freeze().QuietFrames() >= item.Delay;
	};
	std::erase_if(_targets, [&](auto& item) {
		if (std::ranges::any_of(stations, [&](const auto& bus) { return bus.get() == item.Owner.Bus; })
			&& std::ranges::any_of(Targets(item.Owner), [&](const auto& rack) {
				return rack.Owner == item.Owner && rack.Rack == item.Rack;
			})) return false;
		_status = "Rack removed";
		if (item.Attempt && item.Rack->Freeze().Current() == item.Attempt) item.Rack->Freeze().Cancel();
		if (_activation && _activation->Rack == item.Rack) _activation.reset();
		return true;
	});
	if (!Busy()) { _activation.reset(); return; }
	const auto wake = std::ranges::find_if(_targets, [](const auto& item) { return item.Command != Action::Freeze; });
	const auto next = wake != _targets.end() ? wake : std::ranges::find_if(_targets, eligible);
	if (next == _targets.end()) return;
	std::rotate(_targets.begin(), next, std::next(next));
	auto& target = _targets.front();
	const auto scope = target.Owner;
	auto& rack = *target.Rack;
	auto& freeze = rack.Freeze();
	struct PublishLocks
	{
		Station& Bus;
		~PublishLocks() { FreezeOperation::RefreshLocks(Bus); }
	} publish{*scope.Bus};
	const auto current = Targets(scope);
	if (std::ranges::none_of(current, [&](const auto& item) { return item.Owner == scope && item.Rack == target.Rack; }))
		return _Finish("rack changed");
	auto& pass = target.Attempt;
	if (pass && freeze.Current() != pass) return _Finish("source removed");
	if (target.Command != Action::Freeze)
	{
		if (!pass)
		{
			const auto saved = freeze.Current();
			if (saved && saved->SampleRate && !_activation)
			{
				_activation = std::make_shared<Activation>(target.Rack, scope.Bus->GetSampleRate());
				_status = "Loading original";
				return;
			}
			if ((_activation && !_activation->Ready) || !freeze.Restore()) return _Finish("original unavailable or layout changed");
			pass = freeze.Current();
		}
		if (pass->Status.load() == State::Live) return _Finish("unfrozen");
		if (pass->Status.load() == State::Frozen || pass->Status.load() == State::Changed) return _Finish("unable to restore original");
		_status = "Unfreezing";
		return;
	}
	if (!pass)
	{
		if (freeze.Frozen()) return _Finish("frozen");
		if (!Covered(scope).empty()) return _Finish("covered by parent");
		if (target.IsOpen)
			for (auto i = 0u; i < rack.NumPlugins(); ++i)
				if (const auto plugin = rack.GetPlugin(i); plugin && target.IsOpen(plugin)) return _Finish("close editor first");
		target.Revisions = Dependencies(target);
		std::string reason;
		pass = PrepareEffects(*scope.Bus, rack, ++_id, Available(stations), reason);
		if (!pass) return _Finish(reason);
	}
	auto state = pass->Status.load();
	if (state == State::Frozen) return _Finish("frozen");
	if (state == State::Interrupted || Dependencies(target) != target.Revisions)
	{
		freeze.Cancel();
		pass.reset();
		if (state == State::Interrupted)
		{
			const auto rate = static_cast<unsigned int>(scope.Bus->GetSampleRate());
			target.Delay = target.Delay ? (std::min)(4u * rate, 2u * target.Delay) : rate / 2u;
			_status = "Live input \xc2\xb7 waiting to retry";
		}
		else _status = "Source changed, retrying";
		std::rotate(_targets.begin(), std::next(_targets.begin()), _targets.end());
		return;
	}
	if (state == State::Discontinuity)
	{
		if (!freeze.Retry(pass->Id)) return _Finish("timing interrupted twice");
		state = State::Waiting;
	}
	_status = target.Name + " ";
	switch (state)
	{
	case State::Waiting: _status += "Waiting for wrap"; break;
	case State::Capturing: _status += "Capturing " + Progress(); break;
	case State::Checking: _status += "Checking"; freeze.Validate(pass->Id); break;
	case State::FadingIn: case State::Switching: case State::Releasing: _status += "Switching"; break;
	case State::Skipped: return _Finish("processor busy");
	case State::Invalid: return _Finish("bad samples");
	default: return _Finish("timing or format changed");
	}
}

void FreezeOperation::RefreshLocks(Station& station)
{
	const auto state = station._AudioStateSnapshot();
	if (!state) return;
	const auto locked = [](const auto& chain) {
		if (!chain || !chain->Freeze().Active()) return false;
		return chain->Freeze().FixedLatency() >= 0 || chain->Freeze().AudioState() == vst::RackFreeze::State::Switching;
	};
	const bool bus = locked(state->StationRack);
	station._busFrozen.store(bus);
	for (const auto& rack : state->Midi.Racks)
		if (rack.Chain)
		{
			const auto baked = locked(rack.Chain);
			for (auto index = 0u; index < rack.Chain->NumPlugins(); ++index)
				if (const auto plugin = rack.Chain->GetPlugin(index)) plugin->FrozenForEdit.store(baked);
		}
	for (auto t = 0u; t < state->TakeRenders.size(); ++t)
	{
		const auto& take = state->OwnedLoopTakes[t];
		const auto& render = *state->TakeRenders[t];
		const bool parent = bus || locked(render.Chain);
		bool any = parent;
		take->_mixFrozen.store(bus);
		take->_rackFrozen.store(parent);
		if (render.Audio)
			for (auto i = 0u; i < render.Audio->Loops.size(); ++i)
			{
				const auto& loop = render.Audio->Loops[i];
				const bool frozen = parent || locked(render.LoopChains[i]);
				loop->_mixFrozen.store(parent);
				loop->_rackFrozen.store(frozen);
				any |= frozen;
			}
		for (const auto& stream : render.MidiSources)
		{
			const bool frozen = parent || std::ranges::any_of(render.MidiStreamLanes, [&](const auto& lane) {
				return lane.Stream == stream && locked(lane.Chain);
			});
			if (stream)
			{
				stream->SetFrozenForEdit(frozen);
				std::uint32_t mask = 0u;
				for (auto lane = 0u; lane < midi::MidiLoop::MaxAutomationLanes; ++lane)
				{
					const auto& mapping = stream->GetLane(lane).Mapping;
					if (mapping.IsActive() && std::ranges::any_of(state->Midi.Racks, [&](const auto& rack) {
						return locked(rack.Chain) && rack.Chain->ContainsPlugin(mapping.TargetPlugin);
					})) mask |= 1u << lane;
				}
				stream->SetFrozenAutomation(mask);
			}
			any |= frozen;
		}
		take->_hasFrozenMaterial.store(any);
	}
}
