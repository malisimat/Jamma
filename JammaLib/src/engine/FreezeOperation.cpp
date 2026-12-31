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
	const auto targets = Targets({&station}, true);
	const auto found = std::ranges::find_if(targets, [&](const auto& target) { return target.Rack.get() == &chain; });
	if (found == targets.end()) return {};
	const auto owner = found->Owner;
	const auto& midi = state->Midi;
	vst::RackFreeze::Format layout{};
	layout.Bus = !owner.Stream && !owner.Leaf;
	layout.Grouped = !owner.Take && !state->StationGroups.empty();
	layout.SeparateInput = layout.Bus && !chain.ProcessesBusInput(layout.Grouped);
	layout.Channels = state->VstRenderChannels;
	const auto add = [&](unsigned int length, unsigned int take, unsigned int loop = UINT_MAX) {
		// Compare audible durations. Different recording baselines can make a
		// shorter source the longest contributor to this best-effort lap.
		const auto step = state->OwnedLoopTakes[take]->_settledSourceStep.load(std::memory_order_relaxed);
		if (!length || length / step <= layout.Length / layout.Step) return;
		layout.Step = step;
		layout.Length = length;
		layout.TakeIndex = take;
		layout.LoopIndex = loop;
	};
	for (auto t = 0u; t < state->TakeRenders.size(); ++t)
	{
		const auto& take = state->OwnedLoopTakes[t];
		const auto& render = *state->TakeRenders[t];
		if (owner.Take && owner.Take != take.get()) continue;
		if (take->HasPendingTriggerCapture()) return {};
		if (!take->HasSettledPlayback()) continue;
		if (take->IsMuted() || !render.Audio) continue;
		if (owner.Take) layout.Channels = static_cast<unsigned int>(render.Audio->VstBlockPtrs.size());
		if (owner.Stream)
		{
			for (const auto& lane : render.MidiStreamLanes)
				if (lane.Stream.get() == owner.Stream) layout.Channels = static_cast<unsigned int>(lane.Channels.size());
			layout.Source = owner.Stream->Revision();
		}
		else if (!layout.SeparateInput) for (auto i = 0u; i < render.Audio->Loops.size(); ++i)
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
				const bool feeds = chain.ContainsPlugin(plugin) || (layout.Bus && !layout.SeparateInput &&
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
	for (const auto& inputs : state->Prints)
		if (inputs.Rack == &chain) layout.Inputs = inputs.Revision();
	layout.Rate = static_cast<unsigned int>(station.GetSampleRate());
	layout.Latency = layout.Grouped ? chain.PrintLatency() : chain.GetLatencySamples();
	auto pass = chain.Freeze().Prepare(layout, id, available);
	reason = pass ? "" : "Rack busy, unavailable or print too large";
	return pass;
}

std::vector<FreezeOperation::Target> FreezeOperation::Targets(Scope scope, bool descendants, bool displayNames)
{
	std::vector<Target> result;
	const auto state = scope.Bus->_AudioStateSnapshot();
	if (!state) return result;
	const auto add = [&](Scope owner, const auto& chain, const std::string& name) {
		if (chain && chain->NumPlugins()) result.push_back({owner, chain, name});
	};
	for (auto t = 0u; (descendants || scope.Take) && t < state->TakeRenders.size(); ++t)
	{
		const auto& render = *state->TakeRenders[t];
		auto* take = state->OwnedLoopTakes[t].get();
		if (scope.Take && scope.Take != take) continue;
		auto number = t + 1;
		if (displayNames)
		{
			const auto& order = scope.Bus->GetLoopTakesInDisplayOrder();
			const auto slot = std::ranges::find(order, state->OwnedLoopTakes[t]);
			if (slot != order.end()) number = static_cast<unsigned int>(slot - order.begin()) + 1;
		}
		const auto name = "Take " + std::to_string(number);
		if ((descendants || scope.Leaf) && !scope.Stream && render.Audio)
			for (auto i = 0u; i < render.LoopChains.size(); ++i)
			{
				const auto& loop = render.Audio->Loops[i];
				if (!scope.Leaf || scope.Leaf == loop.get())
					add({scope.Bus, take, loop.get()}, render.LoopChains[i], name + " Loop " + std::to_string(i + 1));
			}
		if ((descendants || scope.Stream) && !scope.Leaf)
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
		if (const auto bus = StationChain(*scope.Bus); bus && !bus->Freeze().Layout().SeparateInput && bus->Freeze().FixedLatency() >= 0) return "Station FX";
		if (scope.Leaf || scope.Stream)
			if (const auto take = scope.Take->PreparedVstChain(); take && !take->Freeze().Layout().SeparateInput && take->Freeze().FixedLatency() >= 0) return "Take FX";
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
		if (!target.Rack->Freeze().Frozen()) continue;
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
			for (const auto& target : Targets({station.get()}, true))
			{
				const auto used = target.Rack->Freeze().RetainedBytes();
				if (used >= budget) return 0;
				budget -= used;
			}
	return budget;
}

bool FreezeOperation::Start(Session stations, Scope scope, Action action)
{
	if (!scope.Bus || Includes(scope) || std::ranges::none_of(stations, [&](const auto& item) { return item.get() == scope.Bus; }))
		return false;
	for (auto& target : Targets(scope, false, true))
	{
		if (target.Owner != scope || (action != Action::Freeze && !target.Rack->Freeze().Frozen())) continue;
		target.Rack->Freeze().ClearIntent();
		target.Command = action;
		// Pin only identities and revision numbers. A queued print must not
		// silently restart on another phrase, including bypass followed by undo.
		if (action == Action::Freeze)
			if (const auto state = scope.Bus->_AudioStateSnapshot())
				for (const auto& inputs : state->Prints)
					if (inputs.Rack == target.Rack.get())
						for (const auto& group : state->Midi.SourceGroups)
							for (const auto& stream : group.Sources)
								if (stream && (scope.Stream == stream.get() ||
									std::ranges::count(inputs.Streams, stream.get())))
									target.ArpInputs.emplace_back(stream, stream->ArpRevision());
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
			return static_cast<float>(target.Attempt->Copied.load()) / target.Attempt->Audio.Layout.CaptureFrames();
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
			i->Rack->Freeze().ClearIntent();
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
	_captureNotice.clear();
	using State = vst::RackFreeze::State;
	for (const auto& station : stations)
	{
		if (!station) continue;
		const auto view = station->_AudioStateSnapshot();
		if (!view) continue;
		for (auto it = view->Prints.rbegin(); it != view->Prints.rend(); ++it)
		{
			const auto& inputs = *it;
			auto& freeze = inputs.Rack->Freeze();
			if (!freeze.Active() && !freeze.Refreeze()) continue;
			if (freeze.AudioState() == State::Live) freeze.Cancel();
			if (!freeze.Refreeze() || freeze.Active() || station->_flipTakeBuffer) continue;
			for (const auto& item : Targets({station.get()}, true))
				if (item.Rack.get() == inputs.Rack && !Includes(item.Owner) && Start(stations, item.Owner, Action::Freeze))
				{
					_targets.back().Automatic = true;
					_targets.back().BeforeRetry = inputs.ManualRevision();
				}
		}
	}
	if (!Busy()) return;
	// A waiting rack owns only its intent. Never let it starve another rack.
	const auto eligible = [&](const Target& item) {
		if (item.Command != Action::Freeze || item.Attempt) return true;
		if (!Covered(item.Owner).empty()) return false;
		if (item.Rack->Freeze().Active() && !item.Rack->Freeze().Frozen()) return false;
		if ((!item.Owner.Take || item.Automatic) && (item.Owner.Bus->_flipTakeBuffer || std::ranges::any_of(item.Owner.Bus->_loopTakes,
			[](const auto& take) { return take && take->HasPendingTriggerCapture(); }))) return false;
		return item.Rack->Freeze().QuietFrames() >= item.Delay;
	};
	std::erase_if(_targets, [&](auto& item) {
		if (std::ranges::any_of(stations, [&](const auto& bus) { return bus.get() == item.Owner.Bus; })
			&& std::ranges::any_of(Targets(item.Owner), [&](const auto& rack) {
				return rack.Owner == item.Owner && rack.Rack == item.Rack;
			}))
		{
			for (const auto& [weak, revision] : item.ArpInputs)
			{
				const auto stream = weak.lock();
				if (stream && stream->ArpRevision() == revision) continue;
				item.Rack->Freeze().ClearIntent();
				if (item.Attempt && item.Rack->Freeze().Current() == item.Attempt) item.Rack->Freeze().Cancel();
				_status = "ARP changed, freeze cancelled";
				return true;
			}
			if (item.Automatic && item.BeforeRetry && !item.Attempt)
			{
				const auto view = item.Owner.Bus->_AudioStateSnapshot();
				for (const auto& inputs : view->Prints)
					if (inputs.Rack == item.Rack.get() && inputs.ManualRevision() != item.BeforeRetry)
					{
						_status = "Edited, recording rack left live";
						return true;
					}
			}
			return false;
		}
		_status = "Rack removed";
		if (item.Attempt && item.Rack->Freeze().Current() == item.Attempt) item.Rack->Freeze().Cancel();
		if (_activation && _activation->Rack == item.Rack) _activation.reset();
		return true;
	});
	if (!Busy()) { _activation.reset(); return; }
	const auto wake = std::ranges::find_if(_targets, [](const auto& item) { return item.Command != Action::Freeze; });
	const auto active = std::ranges::find_if(_targets, [](const auto& item) { return item.Attempt != nullptr; });
	const auto next = wake != _targets.end() ? wake : active != _targets.end() ? active : std::ranges::find_if(_targets, eligible);
	if (next == _targets.end())
	{
		const auto& waiting = _targets.front();
		const auto parent = Covered(waiting.Owner);
		if (!parent.empty()) _status = "Waiting for " + parent + " to wake";
		else if (waiting.Rack->Freeze().QuietFrames() < waiting.Delay) _status = "Live input \xc2\xb7 waiting to retry";
		else if (waiting.Rack->Freeze().Active()) _status = "Waiting for rack to wake";
		else _status = "Waiting for recording to finish";
		return;
	}
	std::rotate(_targets.begin(), next, std::next(next));
	auto& target = _targets.front();
	const auto scope = target.Owner;
	auto& rack = *target.Rack;
	auto& freeze = rack.Freeze();
	const auto current = Targets(scope, false, true);
	const auto live = std::ranges::find_if(current, [&](const auto& item) { return item.Owner == scope && item.Rack == target.Rack; });
	if (live == current.end()) return _Finish("rack changed");
	target.Name = live->Name;
	auto& pass = target.Attempt;
	if (pass && freeze.Current() != pass)
	{
		if (target.Command != Action::Freeze) return _Finish("unfrozen");
		if (!freeze.Refreeze()) return _Finish("source removed");
		pass.reset();
	}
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
			if (!Covered(scope).empty())
			{
				// An inaudible child cannot drive a ramp until its parent wakes.
				freeze.Discard();
				return _Finish("unfrozen");
			}
			pass = freeze.Current();
		}
		if (pass->Status.load() == State::Live) return _Finish("unfrozen");
		if (pass->Status.load() == State::Frozen || pass->Status.load() == State::Changed) return _Finish("unable to restore original");
		_status = "Unfreezing";
		return;
	}
	if (!pass)
	{
		freeze.ClearIntent();
		if (freeze.Frozen()) return _Finish("frozen");
		std::string reason;
		pass = PrepareEffects(*scope.Bus, rack, ++_id, Available(stations), reason);
		if (!pass) return _Finish(reason);
	}
	auto state = pass->Status.load();
	if (state == State::Frozen && !pass->Invalidated.load())
	{
		_captureNotice = target.Name + " - capture complete (frozen)";
		return _Finish("frozen");
	}
	// A short lap can reach Checking between UI ticks. Announce once per
	// request, even when an interruption forces another pass.
	if (!target.CaptureAnnounced && (state == State::Capturing || state == State::Checking))
	{
		target.CaptureAnnounced = true;
		_captureNotice = target.Name + " - capture started";
	}
	if (state == State::Interrupted || pass->Invalidated.load())
	{
		if (target.Automatic && pass->Invalidated.load() && !freeze.Refreeze()) return _Finish("edited");
		target.Automatic |= freeze.Refreeze();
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
	case State::FadingOut: case State::FadingIn: case State::Switching: case State::Releasing: _status += "Switching"; break;
	case State::Skipped: return _Finish("processor busy");
	case State::Invalid: return _Finish("bad samples");
	default: return _Finish("timing or format changed");
	}
}

void FreezeOperation::WakeForRecording(Station& station, const LoopTake* source)
{
	const auto state = station._AudioStateSnapshot();
	if (!state) return;
	if (state->StationRack) state->StationRack->Freeze().Invalidate(true);
	if (source)
		for (const auto& rack : state->Midi.Racks)
			if (rack.Take == source && rack.Chain) rack.Chain->Freeze().Invalidate(true);
}

void FreezeOperation::WakeForMembership(Station& station, const LoopTake* removed)
{
	const auto state = station._AudioStateSnapshot();
	if (!state) return;
	if (state->StationRack) state->StationRack->Freeze().Invalidate(true);
	if (removed)
		for (const auto& rack : state->Midi.Racks)
			if (rack.Take == removed && rack.Chain) rack.Chain->Freeze().Discard();
}

void FreezeOperation::CheckBeforeSave(const Station& station)
{
	// Save may stop playback between an edit and its first DAC boundary.
	if (const auto state = station._AudioStateSnapshot())
		for (const auto& inputs : state->Prints)
			if (inputs.Rack->Freeze().Active()) inputs.Rack->Freeze().CheckInputs(inputs.Revision());
}

void FreezeOperation::PrepareInputs(Station::AudioState& state)
{
	const auto& midi = state.Midi;
	const auto append = [&](vst::VstChain* chain, const LoopTake* take, const Loop* leaf, bool stream) {
		if (!chain || !chain->NumPlugins()) return;
		auto& inputs = state.Prints.emplace_back();
		inputs.Rack = chain;
		using OutputScope = Station::PrintInputs::Scope;
		inputs.Output = stream ? OutputScope::MidiStream : leaf ? OutputScope::AudioLoop : OutputScope::Bus;
		const bool separate = !leaf && !stream && !chain->ProcessesBusInput(!take);
		for (auto i = 0u; i < state.TakeRenders.size(); ++i)
		{
			const auto* source = state.OwnedLoopTakes[i].get();
			if (take && take != source) continue;
			const auto& render = *state.TakeRenders[i];
			if (separate)
			{
				if (take) inputs.Takes.push_back(source);
				continue;
			}
			inputs.Takes.push_back(source);
			if (!take) inputs.Mixers.push_back(source->_masterMixer.get());
			if (!render.Audio || stream) continue;
			if (!take) for (const auto& mixer : render.Audio->OutputMixers)
				if (mixer) inputs.Mixers.push_back(mixer.get());
			for (const auto& loop : render.Audio->Loops)
				if (loop && (!leaf || leaf == loop.get()))
				{
					inputs.Loops.push_back(loop.get());
					if (!leaf && loop->_mixer) inputs.Mixers.push_back(loop->_mixer.get());
				}
		}
		for (const auto& rack : midi.Racks)
		{
			if (!rack.Chain || rack.TransientDepth) continue;
			if (separate && (take ? rack.Chain.get() != chain : rack.Take != nullptr)) continue;
			if (take && (rack.Take != take || ((leaf || stream) && rack.Chain.get() != chain))) continue;
			for (auto i = 0u; i < rack.Chain->NumPlugins(); ++i)
				if (const auto plugin = rack.Chain->GetPlugin(i)) inputs.Plugins.push_back(plugin.get());
		}
		for (auto output = 0u; output < midi.PlaybackDestinations.size(); ++output)
			for (auto route = 0u; route < midi.PlaybackDestinations[output].size(); ++route)
			{
				const auto& accepted = midi.PlaybackDestinations[output][route];
				const auto& binding = midi.MidiPlaybackRoutes[output][route];
				if (!accepted.Channels || !binding || !binding->Loop || !binding->Destination) continue;
				const auto* plugin = binding->Destination->Plugin.get();
				if (std::ranges::find(inputs.Plugins, plugin) == inputs.Plugins.end()) continue;
				if (separate && !take) inputs.Takes.push_back(binding->Take.get());
				inputs.Streams.push_back(binding->Loop.get());
				inputs.Routes = inputs.Routes * 1099511628211ull + reinterpret_cast<std::uintptr_t>(plugin) + accepted.Channels;
			}
	};
	append(state.StationRack.get(), nullptr, nullptr, false);
	for (const auto& rack : midi.Racks)
		if (rack.Take) append(rack.Chain.get(), rack.Take, rack.Loop.get(), rack.MidiStreamOwner);
}

std::uint64_t Station::PrintInputs::ManualRevision() const noexcept
{
	// Membership and recording state may change while the take settles.
	// An explicit fader, routing or editor change supersedes automatic retry.
	std::uint64_t value = 1u;
	for (const auto* plugin : Plugins) value += plugin->EditRevision() + plugin->AutomationGeneration();
	for (const auto* mixer : Mixers)
		value += mixer->RoutingRevision() + std::bit_cast<std::uint64_t>(mixer->UnmutedLevel())
			- std::bit_cast<std::uint64_t>(audio::AudioMixer::DefaultLevel);
	return value;
}

std::uint64_t Station::PrintInputs::Revision() const noexcept
{
	// Compare only upstream changes. All topology and lifetimes come from one
	// published Station view. The render thread reads only scalar publications.
	auto value = Routes;
	const auto add = [&](std::uint64_t part) { value = (value ^ part) * 1099511628211ull; };
	for (const auto* take : Takes)
	{
		add(reinterpret_cast<std::uintptr_t>(take));
		add(take->SavedSharedPlaybackOffset());
		add(take->IsUserOrSourceMuted());
	}
	for (const auto* loop : Loops)
	{
		add(reinterpret_cast<std::uintptr_t>(loop));
		add(loop->AudioSourceGeneration());
		add(loop->AppliedSpectralRevision());
		add(loop->TotalPlaybackOffsetSamps());
		add(loop->LoopLength());
		add(loop->IsUserOrSourceMuted());
	}
	for (const auto* mixer : Mixers)
	{
		add(std::bit_cast<std::uint64_t>(mixer->UnmutedLevel()));
		add(mixer->RoutingRevision());
	}
	for (const auto* stream : Streams)
	{
		add(reinterpret_cast<std::uintptr_t>(stream));
		const auto state = stream->PublishedStateAtAudioBoundary();
		add(state ? state->Revision : 0u);
	}
	for (const auto* plugin : Plugins)
	{
		add(reinterpret_cast<std::uintptr_t>(plugin));
		add(plugin->AutomationGeneration());
		add(plugin->EditRevision());
		add(plugin->GetLatencySamples());
		add(plugin->IsBypassed());
		add(plugin->AudioEnabled());
		add(plugin->MidiEnabled());
	}
	return value ? value : 1u;
}
