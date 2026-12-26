#include "FreezeOperation.h"
#include "Station.h"
#include "../io/FreezeFile.h"
#include <bit>
#include <algorithm>

using namespace engine;

std::shared_ptr<vst::RackFreeze::Pass> FreezeOperation::PreparePrivate(Station& station,
	vst::VstChain& chain, std::uint64_t id, std::size_t available, std::string& reason)
{
	reason = "Rack is no longer available";
	const auto state = station._AudioStateSnapshot();
	if (!state) return {};
	const auto& midi = state->Midi;
	for (const auto& rack : midi.Racks)
	{
		if (rack.Chain.get() != &chain) continue;
		reason = "Shared or live instrument";
		if (!rack.Take || !rack.RecordedOnly || !rack.RecordedSource || rack.Loop || rack.ActiveTemplate
			|| rack.TransientDepth) return {};
		reason = "Waiting for a private recorded source";
		if (!rack.Take->IsCompletedRecording() || rack.Take->IsMuted()
			|| (!rack.MidiStreamOwner && (!rack.Take->GetLoops().empty() || rack.Take->GetMidiLoops().size() != 1u))) return {};
		bool routed = false;
		for (auto index = std::size_t{0u}; index < midi.MidiDestinations.size(); ++index)
		{
			const auto& destination = midi.MidiDestinations[index];
			if (!chain.ContainsPlugin(destination->Plugin.get())) continue;
			if (midi.DestinationLiveChannels[index]) return {};
			for (auto output = std::size_t{0u}; output < midi.PlaybackDestinations.size(); ++output)
				for (auto route = std::size_t{0u}; route < midi.PlaybackDestinations[output].size(); ++route)
				{
					const auto& accepted = midi.PlaybackDestinations[output][route];
					if (accepted.Index != index || !accepted.Channels) continue;
					const auto& binding = midi.MidiPlaybackRoutes[output][route];
					if (binding->Loop.get() != rack.RecordedSource || binding->Take.get() != rack.Take) return {};
					routed = true;
				}
		}
		if (!routed) return {};
		const auto& stream = *rack.RecordedSource;
		auto pass = chain.Freeze().Prepare({stream.LoopLengthSamps(), rack.RenderChannels, stream.Revision(),
			0, chain.GetLatencySamples(), true}, id, available);
		reason = pass ? "" : "Rack busy, unavailable or print too large";
		return pass;
	}
	return {};
}

std::shared_ptr<vst::VstChain> FreezeOperation::StationChain(const Station& station)
{
	const auto state = station._AudioStateSnapshot();
	return state ? state->Midi.MidiChain : nullptr;
}

std::shared_ptr<vst::RackFreeze::Pass> FreezeOperation::PrepareEffects(Station& station,
	vst::VstChain& chain, std::uint64_t id, std::size_t available, std::string& reason)
{
	reason = "No active effects";
	const auto state = station._AudioStateSnapshot();
	if (!state || !chain.IsActive()) return {};
	reason = "Shared or live instrument";
	for (auto i = 0u; i < chain.NumPlugins(); ++i)
		if (const auto plugin = chain.GetPlugin(i); !plugin || plugin->Role() != vst::RenderRole::Effect) return {};
	for (auto i = 0u; i < state->Midi.MidiDestinations.size(); ++i)
	{
		if (!chain.ContainsPlugin(state->Midi.MidiDestinations[i]->Plugin.get())) continue;
		if (state->Midi.DestinationLiveChannels[i]) return {};
		for (const auto& output : state->Midi.PlaybackDestinations)
			for (const auto& route : output)
				if (route.Index == i && route.Channels) return {};
	}

	const bool stationFx = state->Midi.MidiChain.get() == &chain;
	reason = "Live or draining Station group";
	if (stationFx && (state->ActiveTemplateChain || !state->StationGroups.empty()
		|| !state->TransientGroups.empty() || !state->LatencySuspendedLiveGroups.empty()
		|| !state->RackOutputTails.empty() || station.RetainedMuted())) return {};
	vst::RackFreeze::Format layout{};
	std::vector<unsigned int> periods;
	const auto add = [&](unsigned int length, unsigned int take, unsigned int loop = UINT_MAX) {
		periods.push_back(length);
		if (length <= layout.Length) return;
		layout.Length = length;
		layout.TakeIndex = take;
		layout.LoopIndex = loop;
	};
	const auto settled = [](const auto& rack) {
		return !rack || !rack->NumPlugins() || rack->Freeze().Frozen();
	};
	reason = "No finished source";
	for (auto t = 0u; t < state->TakeRenders.size(); ++t)
	{
		const auto& take = state->OwnedLoopTakes[t];
		const auto& render = *state->TakeRenders[t];
		const bool takeFx = render.Chain.get() == &chain;
		const auto found = std::find_if(render.LoopChains.begin(), render.LoopChains.end(),
			[&](const auto& rack) { return rack.get() == &chain; });
		if (!stationFx && !takeFx && found == render.LoopChains.end()) continue;
		if (!take->IsCompletedRecording() || take->IsMuted() || !render.Audio) return {};
		if (stationFx && (!settled(render.Chain) || take->RecordingPlaybackRate() != state->OwnedLoopTakes.front()->RecordingPlaybackRate()))
		{
			reason = "Live take rack or different recording rates";
			return {};
		}
		if (!stationFx && !takeFx)
		{
			const auto& loop = render.Audio->Loops[found - render.LoopChains.begin()];
			if (!loop || loop->IsMuted() || loop->PlayState() != Loop::STATE_PLAYING) return {};
			layout = {loop->LoopLength(), 1u, loop->AudioSourceGeneration(), loop->TotalPlaybackOffsetSamps()};
			break;
		}
		layout.Bus = true;
		layout.Channels = stationFx ? state->VstRenderChannels : static_cast<unsigned int>(render.Audio->VstBlockPtrs.size());
		if (stationFx && render.Chain && render.Chain->Freeze().Frozen() && render.Chain->Freeze().Layout().Midi)
			add(render.Chain->Freeze().Layout().Length, t);
		reason = "Child still live or muted";
		for (auto i = 0u; i < render.Audio->Loops.size(); ++i)
		{
			const auto& loop = render.Audio->Loops[i];
			if (!loop || loop->IsMuted() || loop->PlayState() != Loop::STATE_PLAYING || !settled(render.LoopChains[i]))
				return {};
			add(loop->LoopLength(), t, i);
		}
		for (const auto& lane : render.MidiStreamLanes)
		{
			if (!lane.Stream || !settled(lane.Chain)) return {};
			add(lane.Stream->LoopLengthSamps(), t);
		}
	}
	if (!layout.Length) return {};
	reason = "Incompatible lengths";
	for (const auto length : periods) if (!length || layout.Length % length) return {};
	layout.Latency = chain.GetLatencySamples();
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
	if (!scope.Take) add(scope, state->Midi.MidiChain, "Station rack");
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
		++result.Total;
		if (target.Rack->Freeze().FixedLatency() < 0) continue;
		++result.Frozen;
		result.Direct |= target.Owner == scope;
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
	if (!owner.Take) values = {owner.Bus->LoopTakeRevision(), owner.Bus->RackRevision(), owner.Bus->RetainedMuted()};
	for (auto i = 0u; i < state->OwnedLoopTakes.size(); ++i)
	{
		const auto& take = state->OwnedLoopTakes[i];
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
	if (Busy() || !scope.Bus || std::ranges::none_of(stations, [&](const auto& item) { return item.get() == scope.Bus; }))
		return false;
	_targets = Targets(scope);
	_scope = scope;
	_action = action;
	_editor = std::move(editor);
	if (action != Action::Freeze)
	{
		std::erase_if(_targets, [&](const Target& item) {
			return !item.Rack->Freeze().Frozen() || (action == Action::ParentOnly && item.Owner != scope);
		});
		std::reverse(_targets.begin(), _targets.end());
	}
	_done = _index = 0u;
	_cancel = false;
	_failure.clear();
	_status = Busy() ? "Preparing racks" : "No matching racks";
	return Busy();
}

void FreezeOperation::_Finish(std::string failure)
{
	if (_pass)
	{
		auto& freeze = _targets[_index].Rack->Freeze();
		if (!freeze.Frozen()) freeze.Cancel();
		freeze.Collect();
		_pass.reset();
	}
	if (!failure.empty())
	{
		if (_failure.empty()) _failure = _targets[_index].Name + " - " + failure;
	}
	else ++_done;
	if (++_index < _targets.size() && !_cancel) return;
	_status = (_cancel ? "Cancelled - " : "") + std::to_string(_done) +
		(_action == Action::Freeze ? " racks frozen" : " racks restored");
	if (!_failure.empty()) _status += " / " + _failure;
	_targets.clear();
	_editor = {};
}

void FreezeOperation::Cancel()
{
	if (!Busy()) return;
	_cancel = true;
	if (_pass) _targets[_index].Rack->Freeze().Cancel();
	else _Finish("cancelled");
}

void FreezeOperation::Tick(Session stations)
{
	using State = vst::RackFreeze::State;
	using Failure = vst::RackFreeze::Failure;
	if (!Busy()) return;
	const auto& target = _targets[_index];
	auto& rack = *target.Rack;
	auto& freeze = rack.Freeze();
	if (std::ranges::none_of(stations, [&](const auto& item) { return item.get() == _scope.Bus; }))
	{
		_cancel = true;
		return _Finish("session closed");
	}
	const auto current = Targets(_scope);
	if (std::ranges::none_of(current, [&](const auto& item) { return item.Owner == target.Owner && item.Rack == target.Rack; }))
		return _Finish("rack changed");
	const bool capture = _action == Action::Freeze;
	if (!_pass && capture && freeze.Frozen()) return _Finish();
	if (const auto parent = Covered(target.Owner); !parent.empty()) return _Finish("Unfreeze " + parent + " first");
	if (_editor)
		for (auto i = 0u; i < rack.NumPlugins(); ++i)
			if (const auto plugin = rack.GetPlugin(i); plugin && _editor(plugin.get())) return _Finish("close editor first");
	const auto label = target.Name + " " + std::to_string(_index + 1) + "/" + std::to_string(_targets.size()) + " ";
	if (!_pass)
	{
		if (capture)
		{
			_dependencies = Dependencies(target);
			std::string reason;
			const auto available = Available(stations);
			const auto id = ++_id;
			_pass = PreparePrivate(*_scope.Bus, rack, id, available, reason);
			if (!_pass) _pass = PrepareEffects(*_scope.Bus, rack, id, available, reason);
			if (!_pass) return _Finish(reason);
		}
		else
		{
			for (const auto& child : Targets(target.Owner))
				if (child.Rack != target.Rack)
					if (const auto saved = child.Rack->Freeze().Current(); saved && (saved->Missing || saved->Incomplete))
						return _Finish("repair missing child print first");
			if (!io::FreezeFile::Activate(rack, _scope.Bus->GetSampleRate()) || !freeze.Restore())
				return _Finish("original unavailable or layout changed");
			_pass = freeze.Current();
		}
	}
	auto state = _pass->Status.load();
	if (!capture)
	{
		if (state == State::Live) return _Finish();
		if (state == State::Frozen) return _Finish(_pass->RestoreFailure.load() == Failure::Headroom
			? "low CPU headroom, retry later" : "print kept, retry Unfreeze");
		_status = label + (_cancel ? "Stopping" : "Warming up");
		return;
	}
	if (state == State::Frozen) return _Finish();
	if (_cancel || state == State::Cancelled) return _Finish("cancelled");
	if (Dependencies(target) != _dependencies) return _Finish("source or mix changed");
	if (state == State::Discontinuity)
	{
		if (!freeze.Retry(_pass->Id)) return _Finish("timing interrupted twice");
		state = State::Waiting;
	}
	_status = label + (_pass->Retried.load() ? "Retry 1/1 " : "");
	switch (state)
	{
	case State::Waiting: _status += "Waiting for wrap"; break;
	case State::Capturing:
		_status += "Capturing " + std::to_string(std::uint64_t{100} * _pass->Copied.load() / _pass->Audio.Layout.Length) + "%";
		break;
	case State::Checking: _status += "Checking"; freeze.Validate(_pass->Id); break;
	case State::Switching: case State::Releasing: _status += "Switching"; break;
	case State::Skipped: return _Finish("processor busy");
	case State::Invalid: return _Finish("bad samples or seam");
	default: return _Finish("timing or format changed");
	}
}
