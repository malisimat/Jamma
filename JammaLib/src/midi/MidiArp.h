#pragma once

#include <array>
#include <bitset>
#include "MidiQuantisation.h"

namespace midi
{
	struct ArpStep
	{
		static constexpr unsigned MediumVelocity = 80;
		std::uint16_t Mask = 0;
		std::array<std::uint8_t, 11> Velocity{};
		// Zero follows the phrase gate. Overrides belong to a single rank.
		std::array<std::uint8_t, 11> Gate{};
		// A rising phrase wraps its display every eleven rows, but keeps ascending.
		std::uint8_t RankOffset = 0;
		unsigned GateAt(unsigned rank, unsigned fallback) const noexcept { return Gate[rank] ? Gate[rank] : fallback; }
		bool HasOverrides() const noexcept;
		bool Valid() const noexcept;
		bool operator==(const ArpStep&) const = default;
	};

	struct ArpPattern
	{
		std::array<ArpStep, 32> Steps{};
		unsigned Count = 0;
		unsigned Gate = 75;
		bool Enabled = true;
		bool Retrigger = false;
		unsigned StartStep = 0;
		// Fraction of a cell until the first boundary at capture (millionths).
		unsigned FirstCellDelay = 0; // Legacy file field. Playback follows the take's transport grid.
		bool Valid() const noexcept;
		static ArpPattern Rising(unsigned count) noexcept;
		bool SameArticulations(ArpPattern other) const noexcept
		{
			// The mask identifies hits. Velocity only affects their next attack.
			for (unsigned i = 0; i < Steps.size(); ++i) other.Steps[i].Velocity = Steps[i].Velocity;
			return *this == other;
		}
		bool operator==(const ArpPattern&) const = default;
		bool HasOverrides() const noexcept;
		void CycleGate() noexcept;
	};

	// Pitches are distinct and sorted, just like the ranks in the editor.
	struct ArpChord
	{
		std::array<std::uint8_t, 32> Notes{};
		unsigned Count = 0;
		std::uint8_t Source(unsigned rank) const noexcept { return Notes[rank % Count]; }
		std::uint8_t Pitch(unsigned rank) const noexcept;
		// A folded pitch has one owner per keyboard. Prefer the longest
		// gate, then the lowest rank, including that strike's velocity.
		bool OwnsPitch(const ArpStep& step, unsigned row, unsigned gate) const noexcept;
	};

	struct ArpLesson
	{
		ArpPattern Draft;
		ArpStep Pending;
		std::array<unsigned, 12> Fingers{};
		bool Rest = false;
		bool Invalid() const noexcept { return Rest && Pending.Mask; }
		void Accept(MidiEvent event) noexcept;
		bool ToggleCell(unsigned column, unsigned row, bool cycleGate = false) noexcept;
		void Undo() noexcept;
		ArpPattern Finish() const noexcept;

	private:
		void Close() noexcept;
		std::bitset<2048> _down;
		bool _discard = false;
	};

	// Owner-only. Input is one audible lap including seam releases at zero.
	// A source owner links each generated articulation back to its dry attack.
	struct ArpCompiler
	{
		struct Input { MidiEvent Event; std::uint16_t Owner; bool SeamRelease = false; };
		struct Voice { MidiEvent Attack; std::uint32_t Duration; std::uint16_t Source; };
		static constexpr unsigned MaxCells = 8192;
		static bool Compile(const ArpPattern& pattern, const MidiQuantisationSettings& grid,
			std::uint32_t length, std::int32_t shift, std::vector<Input> source,
			std::vector<Voice>& output, std::uint64_t transportStart = 0);
	};
}
