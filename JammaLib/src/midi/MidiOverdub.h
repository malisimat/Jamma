#pragma once

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "MidiEvent.h"
#include "MidiLoop.h"
#include "MidiNote.h"

namespace midi
{
	struct MidiPunchWindow
	{
		std::uint32_t StartSample;
		std::uint32_t EndSample;
	};

	struct MidiOverdubRenderParams
	{
		const MidiEvent* SourceEvents = nullptr;
		std::size_t SourceEventCount = 0u;
		std::uint32_t SourceLoopLengthSamps = 0u;
		std::uint32_t TargetLoopLengthSamps = 0u;
		const MidiPunchWindow* PunchWindows = nullptr;
		std::size_t PunchWindowCount = 0u;
	};

	class MidiOverdubSession
	{
	public:
		struct MergeDiagnostics
		{
			std::uint32_t SourceStart = 0u;
			std::size_t SourceCount = 0u;
			std::size_t RebasedSourceCount = 0u;
			std::size_t LiveCount = 0u;
			std::optional<std::pair<std::uint32_t, std::uint32_t>> SourceSample;
			std::optional<std::uint32_t> LiveSample;
		};

		void Begin(std::size_t loopCount);
		void Reset() noexcept { _loops.clear(); _overflow = false; }
		bool Overflowed() const noexcept { return _overflow; }
		void SeedPedal(std::size_t index, MidiEvent pedal) noexcept
		{
			if (HasLoop(index)) _loops[index].InitialPedal = pedal;
		}
		bool Active() const noexcept { return !_loops.empty(); }
		bool HasLoop(std::size_t index) const noexcept { return index < _loops.size(); }
		void SetSource(std::size_t index, const MidiLoop& source, std::uint32_t length, std::uint32_t start, bool inheritArp = false) noexcept;
		std::optional<ArpPattern> SourceArp(std::size_t index) const noexcept
			{ return HasLoop(index) ? _loops[index].Pattern : std::nullopt; }
		void TrackLiveNote(std::size_t index, const MidiEvent& event) noexcept;
		bool AppendLiveEvent(std::size_t index, MidiEvent event, bool discardBeforePunch,
			std::optional<std::uint32_t> physicalAttack = {}) noexcept;
		std::optional<std::uint32_t> LastAttack(std::size_t index) const noexcept;
		void OpenPunch(std::uint32_t punchSample) noexcept;
		void ClosePunch(std::uint32_t punchSample) noexcept;
		std::vector<MidiEvent> BuildPunchOutLiveReleases(std::uint32_t deviceSample) const;

		template<typename MapOffset>
		bool MapCaptureOffsets(MapOffset mapOffset) noexcept
		{
			for (auto& loop : _loops)
			{
				for (std::size_t i = 0u; i < loop.PunchWindowCount; ++i)
					if (!mapOffset(loop.PunchWindows[i].StartSample) || !mapOffset(loop.PunchWindows[i].EndSample))
						return false;
				if (loop.ActivePunchStart != _NoPunch && !mapOffset(loop.ActivePunchStart)) return false;
				for (std::size_t i = 0u; i < loop.LiveEventCount; ++i)
					if (!mapOffset(loop.LiveEvents[i].sampleOffset)) return false;
			}
			return true;
		}

		// Borrowed result for immediate publication; overwritten by the next merge.
		std::span<const MidiEvent> Merge(std::size_t index, std::uint32_t targetLoopLength,
			bool includeOpenPunchWindow, MergeDiagnostics* diagnostics = nullptr) noexcept;

	private:
		static constexpr auto _MaxPunchWindows = 128u;
		static constexpr auto _NoPunch = (std::numeric_limits<std::uint32_t>::max)();

		struct LoopState
		{
			std::array<MidiEvent, MidiLoop::DefaultCapacity> SourceEvents{};
			std::size_t SourceEventCount = 0u;
			std::optional<ArpPattern> Pattern;
			std::uint32_t SourceLoopLengthSamps = 0u;
			std::uint32_t SourceStartSample = 0u;
			std::array<MidiPunchWindow, _MaxPunchWindows> PunchWindows{};
			std::array<std::bitset<MidiNote::TotalNoteSlots>, _MaxPunchWindows> SharedHeldAtPunchStart{};
			std::size_t PunchWindowCount = 0u;
			std::uint32_t ActivePunchStart = _NoPunch;
			std::size_t ActivePunchLiveEventStart = 0u;
			std::array<MidiEvent, MidiLoop::DefaultCapacity> LiveEvents{};
			std::size_t LiveEventCount = 0u;
			// Job-side physical attacks only, indexed before the final merge sort.
			struct Attack { std::uint32_t Index, Sample; };
			std::vector<Attack> Attacks;
			MidiNoteSnapshot LiveHeld{};
			std::optional<MidiEvent> InitialPedal;
		};

		static MidiNoteSnapshot _SnapshotSource(const LoopState& state, std::uint32_t targetSample) noexcept;
		static std::size_t _RebaseSource(const LoopState& state, MidiEvent* outEvents, std::size_t outCapacity) noexcept;
		static void _RestoreSourceOrder(const LoopState& state, std::span<MidiEvent> events) noexcept;
		static std::size_t _PruneSharedTransitions(const LoopState& state, std::span<const MidiPunchWindow> windows,
			std::uint32_t targetLoopLength, MidiEvent* events, std::size_t eventCount) noexcept;

		bool _overflow = false;
		std::vector<LoopState> _loops;
		std::array<MidiEvent, MidiLoop::DefaultCapacity + 1u> _mergeScratch{};
	};

	// Build source-derived base events for a MIDI overdub target.
	//
	// Behavior:
	// - Repeat source events across the target timeline.
	// - Remove material inside punch windows.
	// - Split crossing notes at punch boundaries and emit canonical NoteOn/NoteOff pairs.
	// - Treat velocity-zero NoteOn as NoteOff.
	// - Sort events into playback-safe order (same-sample NoteOff before NoteOn).
	//
	// Returns the number of written events (<= outCapacity).
	std::size_t BuildMidiOverdubBaseEvents(const MidiOverdubRenderParams& params,
		MidiEvent* outEvents,
		std::size_t outCapacity) noexcept;
}
