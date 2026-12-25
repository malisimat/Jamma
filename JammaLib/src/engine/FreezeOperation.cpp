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
		reason = pass ? "" : "Rack busy, unsupported latency or print too large";
		return pass;
	}
	return {};
}
