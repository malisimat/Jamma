#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <unordered_map>
#include "Station.h"
#include "../audio/LiveInputMonitor.h"
#include "../io/RigFile.h"

namespace engine
{
	struct RoutingGraph
	{
		std::uint64_t Revision = 0u;
		std::vector<io::RigFileRouting::TriggerResolution> Triggers;
	};

	struct RigSnapshotTrigger
	{
		std::string Id;
		size_t RigTriggerIndex = 0u;
		std::shared_ptr<Trigger> Instance;
		std::optional<size_t> StationIndex;
		std::shared_ptr<const std::string> DisplayName;
		// Mutable only so prepared routing vectors can be swapped at the boundary without allocation.
		mutable std::shared_ptr<base::ActionReceiver> Receiver;
		mutable std::vector<unsigned int> InputChannels;
		mutable std::vector<unsigned int> StereoLinks;
		mutable std::vector<std::string> MidiInputDevices;
		mutable std::shared_ptr<audio::AudioMixer> OverdubMixer;
		mutable std::shared_ptr<base::BounceWriter> OverdubWriter;
		// Frozen receiver identity; Receiver is swapped at the audio boundary.
		std::shared_ptr<base::ActionReceiver> BoundReceiver;
	};

	// A reused Trigger that receives a capture-route update at the audio boundary.
	struct TriggerRouteUpdate
	{
		std::shared_ptr<Trigger> Instance;
		size_t CandidateIndex = 0u;
		// Frozen comparison of Station identities, valid after Receiver swaps at publication.
		bool ReceiverChanged = false;
	};

	// An outgoing Trigger that must be idle; a matching replacement inherits its history.
	struct TriggerReplacementCheck
	{
		std::shared_ptr<Trigger> AcceptedInstance;
		std::shared_ptr<Trigger> ReplacementInstance;
	};

	struct MidiTriggerDispatch
	{
		std::string DeviceName;
		std::shared_ptr<Trigger> TriggerInstance;
	};

	struct LiveMidiDispatch
	{
		std::string DeviceName;
		std::vector<std::shared_ptr<Station>> Recipients;
	};

	struct RigManualBinding
	{
		TriggerControl Control;
		DualBinding Binding;
	};

	class RigManualBindings
	{
	public:
		void Add(TriggerControl control, const DualBinding& binding)
		{
			const auto& down = binding.Down();
			if (const auto& release = binding.Release())
				_presses[_Key(down.TriggerSource, down.Value, down.State)].push_back(
					{control, DualBinding(down, *release)});
		}
		const std::vector<RigManualBinding>* Find(TriggerSource source, unsigned int value, unsigned int state) const
		{
			const auto entry = _presses.find(_Key(source, value, state));
			return entry == _presses.end() ? nullptr : &entry->second;
		}

	private:
		static std::uint64_t _Key(TriggerSource source, unsigned int value, unsigned int state)
		{
			return (static_cast<std::uint64_t>(source) << 33u) | (static_cast<std::uint64_t>(value) << 1u) | state;
		}
		std::unordered_map<std::uint64_t, std::vector<RigManualBinding>> _presses;
	};

	struct RigInputDispatch
	{
		std::uint64_t Revision = 0u;
		std::vector<MidiTriggerDispatch> MidiTriggers;
		RigManualBindings ManualBindings;
		std::vector<LiveMidiDispatch> LiveMidi;
		std::vector<std::shared_ptr<Trigger>> SerialTriggers;
		std::vector<std::shared_ptr<Trigger>> KeyboardTriggers;
	};

	struct RigSnapshot
	{
		std::uint64_t Revision = 0u;
		io::RigFile Rig;
		std::uint64_t TopologyRevision = 0u; // Survives later rig-only publications.
		bool MembershipChange = false;
		// Off-callback metadata commit, distinct from membership/topology changes.
		std::shared_ptr<Station> RenamedStation;
		std::string StationName;
		std::shared_ptr<const std::vector<std::shared_ptr<Station>>> Stations;
		std::vector<io::JamFile::Station> StationDescriptors;
		std::vector<Station*> RemovedStations; // Identity only; controller pins outgoing owner until retirement.
		io::RigFile::Diagnostics Diagnostics;
		// Prepared job/UI values, immutable after publication. Availability readers
		// use this same snapshot rather than racing mutable coordinator caches.
		unsigned int AvailableAdcChannels = 0u;
		std::vector<std::string> AvailableMidiDevices;
		std::optional<std::vector<std::string>> AvailableSerialDevices;
		RoutingGraph Graph;
		std::vector<audio::LiveInputRoute> LiveInputRoutes;
		std::vector<RigSnapshotTrigger> Triggers;
		std::vector<TriggerReplacementCheck> TriggerReplacementChecks;
		std::vector<TriggerRouteUpdate> TriggerRouteUpdates;
		RigInputDispatch InputDispatch;
	};
}
