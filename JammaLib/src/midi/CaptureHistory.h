#pragma once

#include <bitset>
#include <cstdint>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "MidiEvent.h"
#include "MidiNote.h"

namespace engine { class LoopTake; }

namespace midi
{
	class MidiDelivery;
	struct LiveArpSettings;

	// Physical input history and source-loss tracking. The serialized non-audio
	// owner feeds capture targets; held/pedal/history state keeps its existing
	// mutex boundary. Audio timing and capture admission remain with the caller.
	class CaptureHistory
	{
	public:
		struct RecentPhysicalMidi
		{
			midi::MidiEvent Event;
			std::string Device;
			std::uint8_t PriorDeviceVelocity = 0u;
			std::uint8_t PriorAnyVelocity = 0u;
			std::uint64_t Sequence = 0u;
			bool Seed = false;
		};
		struct Replay
		{
			std::vector<std::pair<std::string, MidiNoteSnapshot>> Held;
			std::vector<RecentPhysicalMidi> Events;
		};
		void Observe(const MidiEvent& event, const std::string& deviceName, float sampleRate, bool channelAllowed);
		void CompletePump(std::uint32_t deviceSample, bool overflow);
		std::optional<Replay> PrepareReplay(std::uint32_t earliest, const LiveArpSettings* arp = nullptr) const;
		std::optional<std::pair<std::uint8_t, std::string>> LatestNoteOn(
			const std::vector<std::string>& devices, std::uint32_t through) const;
		void TrackTarget(const std::shared_ptr<engine::LoopTake>& take, bool receiveLiveMidi,
			std::shared_ptr<const LiveArpSettings> arp = {})
		{
			_midiCaptureTargets.push_back({take, receiveLiveMidi, {}, std::move(arp)});
		}
		MidiNoteSnapshot ClearSources() noexcept;
		void LoseDevice(const std::string& deviceName) noexcept;
		void FlushPendingReleases(MidiDelivery& delivery) noexcept;
		void Reset();
		void ClearRecent();

	private:
		static constexpr std::size_t MaxHistoryEvents = 4096u;
		mutable std::mutex _liveHeldMidiMutex;
		std::vector<std::pair<std::string, midi::MidiNoteSnapshot>> _liveHeldMidi;
		std::vector<std::pair<std::string, std::bitset<16>>> _liveSustainMidi; // Same non-RT held-state mutex/owner.
		std::bitset<16> _pendingLostSustain; // Job retry, protected by held-state mutex.
		// Structural/MIDI job owner; guarded with the existing held-state mutex.
		std::vector<RecentPhysicalMidi> _recentPhysicalMidi;
		// State just before retained history, so a pedal-held chord predating
		// the trigger window can be replayed without retaining a whole performance.
		struct PedalState
		{
			std::bitset<16> Down;
			MidiNoteSnapshot Tails;
			void Apply(const RecentPhysicalMidi& item);
		};
		std::map<std::string, PedalState> _pedalBeforeHistory;
		struct CaptureTarget
		{
			std::weak_ptr<engine::LoopTake> Take;
			bool ReceiveLiveMidi;
			std::vector<std::pair<MidiEvent, std::string>> Pending;
			std::shared_ptr<const LiveArpSettings> Arp;
		};
		std::vector<CaptureTarget> _midiCaptureTargets;
		std::optional<std::uint32_t> _midiHistoryDroppedThroughSample;
		std::uint64_t _physicalMidiSequence = 0u;
		midi::MidiNoteSnapshot _anonymousLiveHeldMidi;
		std::bitset<midi::MidiNote::TotalNoteSlots> _pendingLostLiveMidiNoteOffs;
	};
}
