#pragma once

#include <array>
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
		struct Pedals
		{
			std::bitset<16> Down;
			std::array<std::optional<std::uint8_t>, 16> Values{};
		};
		struct RecentPhysicalMidi
		{
			midi::MidiEvent Event;
			std::string Device;
			std::uint8_t PriorDeviceVelocity = 0u;
			std::uint8_t PriorAnyVelocity = 0u;
			std::uint64_t Sequence = 0u;
			std::optional<std::uint8_t> PriorPedal;
			bool Seed = false;
		};
		struct Replay
		{
			std::vector<std::pair<std::string, MidiNoteSnapshot>> Held;
			std::vector<RecentPhysicalMidi> Events;
			std::vector<std::pair<std::string, Pedals>> Sustain;
			std::optional<std::uint8_t> PedalFor(const std::string& device, std::uint8_t channel,
				std::optional<std::uint8_t> ifUnseen = std::nullopt) const;
		};
		void Observe(const MidiEvent& event, const std::string& deviceName, float sampleRate, bool channelAllowed);
		void CompletePump(std::uint32_t deviceSample, bool overflow);
		std::optional<Replay> PrepareReplay(std::uint32_t earliest, const LiveArpSettings* arp = nullptr) const;
		std::optional<std::pair<std::uint8_t, std::string>> LatestNoteOn(
			const std::vector<std::string>& devices, std::uint32_t through) const;
		void TrackTarget(const std::shared_ptr<engine::LoopTake>& take, bool receiveLiveMidi = true)
		{
			_midiCaptureTargets.push_back({take, receiveLiveMidi, {}});
		}
		std::unique_lock<std::mutex> ReserveSources() { return std::unique_lock(_liveHeldMidiMutex, std::try_to_lock); }
		std::unique_lock<std::mutex> LockSources() { return std::unique_lock(_liveHeldMidiMutex); }
		void ClearSources(MidiDelivery& delivery) noexcept { ClearSources(delivery, LockSources()); }
		void ClearSources(MidiDelivery& delivery, const std::unique_lock<std::mutex>& reservation) noexcept;
		void LoseDevice(const std::string& deviceName) noexcept;
		void FlushPendingReleases(MidiDelivery& delivery) noexcept;
		void Reset();
		void ClearRecent();

	private:
		void _FlushPendingReleasesLocked(MidiDelivery& delivery) noexcept;
		static constexpr std::size_t MaxHistoryEvents = 4096u;
		mutable std::mutex _liveHeldMidiMutex;
		std::vector<std::pair<std::string, midi::MidiNoteSnapshot>> _liveHeldMidi;
		std::vector<std::pair<std::string, Pedals>> _liveSustainMidi; // Same non-RT held-state mutex/owner.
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
		};
		std::vector<CaptureTarget> _midiCaptureTargets;
		std::optional<std::uint32_t> _midiHistoryDroppedThroughSample;
		std::uint64_t _physicalMidiSequence = 0u;
		midi::MidiNoteSnapshot _anonymousLiveHeldMidi;
		std::bitset<midi::MidiNote::TotalNoteSlots> _pendingLostLiveMidiNoteOffs;
	};
}
