#pragma once

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "MidiEvent.h"

namespace midi
{
	struct MidiNote
	{
	private:
		struct ActiveNote
		{
			bool IsActive = false;
			std::uint32_t StartSample = 0u;
			std::uint8_t Velocity = 0u;
			std::uint8_t Flags = 0u;
		};

		static void AddSpan(std::vector<MidiNote>& spans,
			std::uint32_t startSample,
			std::uint32_t endSample,
			std::uint8_t channel,
			std::uint8_t note,
			std::uint8_t velocity,
			std::uint8_t flags);

	public:
		std::uint32_t StartSample;
		std::uint32_t DurationSamples;
		std::uint8_t Channel;
		std::uint8_t Note;
		std::uint8_t Velocity;
		std::uint8_t Flags = 0u; // MidiEvent::flags of the NoteOn

		static constexpr std::size_t TotalNoteSlots = 16u * 128u;
		static constexpr std::size_t NoteSlot(std::uint8_t channel, std::uint8_t note) noexcept
		{
			return (static_cast<std::size_t>(channel & MidiEvent::ChannelMask) << 7) | (note & 0x7F);
		}

		static std::vector<MidiNote> ExtractSpans(const MidiEvent* events,
			std::size_t eventCount,
			std::uint32_t loopLengthSamps);

		// Canonical playback order: sampleOffset ascending; same-sample NoteOffs
		// before NoteOns within runs separated by CCs. Stable for ties. Optional unmatched-start
		// metadata follows its event through the same permutation.
		static void SortMidiEvents(MidiEvent* events,
			std::size_t eventCount, std::uint8_t* unmatchedStarts = nullptr,
			std::uint16_t* continuationRoots = nullptr, std::uint64_t* tokens = nullptr,
			std::uint16_t* owners = nullptr) noexcept;
	};

	struct MidiNoteSnapshot
	{
		std::bitset<MidiNote::TotalNoteSlots> Held{};
		std::array<std::uint8_t, MidiNote::TotalNoteSlots> Velocity{};

		void Set(std::uint8_t channel, std::uint8_t note, std::uint8_t velocity) noexcept
		{
			const auto slot = MidiNote::NoteSlot(channel, note);
			Held.set(slot);
			Velocity[slot] = velocity;
		}

		void Clear(std::uint8_t channel, std::uint8_t note) noexcept
		{
			const auto slot = MidiNote::NoteSlot(channel, note);
			Held.reset(slot);
			Velocity[slot] = 0u;
		}
	};
}
