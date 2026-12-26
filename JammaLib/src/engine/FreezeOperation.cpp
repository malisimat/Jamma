#include "FreezeOperation.h"
#include "Station.h"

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
