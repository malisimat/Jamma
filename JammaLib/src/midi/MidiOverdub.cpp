#include "MidiOverdub.h"

#include <algorithm>
#include <array>

#include "MidiNote.h"
#include "MidiBlockTiming.h"

using namespace midi;

static constexpr std::size_t MaxPunchWindows = 128u;
static constexpr std::size_t MaxSourceSpans = 4096u;

struct MidiOverdubNormalizedWindow
{
	std::uint32_t Start = 0u;
	std::uint32_t End = 0u;
};

struct MidiOverdubActiveNote
{
	bool IsActive = false;
	std::uint32_t Start = 0u;
	std::uint8_t Velocity = 0u;
	std::uint8_t Flags = 0u;
};

struct MidiOverdubSourceSpan
{
	std::uint32_t Start = 0u;
	std::uint64_t End = 0u;
	std::uint8_t Channel = 0u;
	std::uint8_t Note = 0u;
	std::uint8_t Velocity = 0u;
	std::uint8_t Flags = 0u;
};

static bool IsInsideWindow(std::uint32_t sample,
	const MidiOverdubNormalizedWindow* windows,
	std::size_t windowCount) noexcept
{
	for (std::size_t i = 0u; i < windowCount; ++i)
	{
		const auto& window = windows[i];
		if (sample >= window.Start && sample < window.End)
			return true;
	}

	return false;
}

static std::size_t NormalizePunchWindows(const MidiPunchWindow* windows,
	std::size_t windowCount,
	std::uint32_t targetLength,
	MidiOverdubNormalizedWindow* outWindows,
	std::size_t outCapacity) noexcept
{
	if (!windows || !outWindows || outCapacity == 0u || targetLength == 0u)
		return 0u;

	std::size_t count = 0u;
	for (std::size_t i = 0u; i < windowCount; ++i)
	{
		auto start = windows[i].StartSample;
		auto end = windows[i].EndSample;
		if (end < start)
			std::swap(start, end);

		if (start >= targetLength)
			continue;
		if (end > targetLength)
			end = targetLength;
		if (end <= start)
			continue;

		if (count >= outCapacity)
			break;

		outWindows[count].Start = start;
		outWindows[count].End = end;
		++count;
	}

	if (count <= 1u)
		return count;

	for (std::size_t i = 1u; i < count; ++i)
	{
		const auto current = outWindows[i];
		std::size_t j = i;
		while (j > 0u && current.Start < outWindows[j - 1u].Start)
		{
			outWindows[j] = outWindows[j - 1u];
			--j;
		}
		outWindows[j] = current;
	}

	std::size_t merged = 0u;
	for (std::size_t i = 0u; i < count; ++i)
	{
		const auto& window = outWindows[i];
		if (merged == 0u)
		{
			outWindows[merged++] = window;
			continue;
		}

		auto& prev = outWindows[merged - 1u];
		if (window.Start <= prev.End)
		{
			if (window.End > prev.End)
				prev.End = window.End;
			continue;
		}

		outWindows[merged++] = window;
	}

	return merged;
}

static std::size_t BuildSourceSpans(const MidiEvent* sourceEvents,
	std::size_t sourceEventCount,
	std::uint32_t sourceLoopLength,
	MidiOverdubSourceSpan* outSpans,
	std::size_t outCapacity) noexcept
{
	if (!sourceEvents || !outSpans || outCapacity == 0u || sourceLoopLength == 0u)
		return 0u;
	if (std::any_of(sourceEvents, sourceEvents + sourceEventCount,
		[](const auto& event) { return (event.flags & MidiEvent::TriggerSeamEndpoint) != 0u; }))
	{
		const auto notes = MidiNote::ExtractSpans(sourceEvents, sourceEventCount, sourceLoopLength);
		const auto count = (std::min)(notes.size(), outCapacity);
		for (std::size_t i = 0u; i < count; ++i)
		{
			const auto& note = notes[i];
			outSpans[i] = {note.StartSample, static_cast<std::uint64_t>(note.StartSample) + note.DurationSamples,
				note.Channel, note.Note, note.Velocity, note.Flags};
		}
		return count;
	}

	std::array<MidiOverdubActiveNote, MidiEvent::PairingSlotCount> activeNotes{};
	std::size_t spanCount = 0u;

	const auto emitSpan = [&](std::uint32_t start,
		std::uint32_t end,
		std::uint8_t channel,
		std::uint8_t note,
		std::uint8_t velocity, std::uint8_t flags) noexcept
	{
		if (end <= start || spanCount >= outCapacity)
			return;

		outSpans[spanCount].Start = start;
		outSpans[spanCount].End = end;
		outSpans[spanCount].Channel = static_cast<std::uint8_t>(channel & MidiEvent::ChannelMask);
		outSpans[spanCount].Note = static_cast<std::uint8_t>(note & 0x7F);
		outSpans[spanCount].Velocity = velocity;
		outSpans[spanCount].Flags = flags;
		++spanCount;
	};

	for (std::size_t i = 0u; i < sourceEventCount; ++i)
	{
		const auto& event = sourceEvents[i];
		if (event.sampleOffset >= sourceLoopLength)
			continue;

		const auto channel = event.Channel();
		const auto note = static_cast<std::uint8_t>(event.data1 & 0x7F);
		auto& active = activeNotes[event.PairingSlot()];

		if (event.IsNoteOn())
		{
			if (active.IsActive)
				emitSpan(active.Start, event.sampleOffset, channel, note, active.Velocity, active.Flags);

			active.IsActive = true;
			active.Start = event.sampleOffset;
			active.Velocity = event.data2;
			active.Flags = event.flags;
		}
		else if (event.IsNoteOff())
		{
			if (!active.IsActive)
				continue;

			emitSpan(active.Start, event.sampleOffset, channel, note, active.Velocity, active.Flags);
			active.IsActive = false;
			active.Start = 0u;
			active.Velocity = 0u;
		}
	}

	for (std::size_t slot = 0u; slot < activeNotes.size(); ++slot)
	{
		const auto& active = activeNotes[slot];
		if (!active.IsActive)
			continue;

		const auto channel = static_cast<std::uint8_t>((slot >> 7) & MidiEvent::ChannelMask);
		const auto note = static_cast<std::uint8_t>(slot & 0x7Fu);
		emitSpan(active.Start, sourceLoopLength, channel, note, active.Velocity, active.Flags);
	}

	return spanCount;
}

static bool AppendEvent(const MidiEvent& event,
	MidiEvent* outEvents,
	std::size_t outCapacity,
	std::size_t& outCount) noexcept
{
	if (outCount >= outCapacity)
		return false;

	outEvents[outCount++] = event;
	return true;
}

std::size_t midi::BuildMidiOverdubBaseEvents(const MidiOverdubRenderParams& params,
	MidiEvent* outEvents,
	std::size_t outCapacity) noexcept
{
	if (!outEvents || outCapacity == 0u)
		return 0u;
	if (!params.SourceEvents || params.SourceEventCount == 0u)
		return 0u;
	if (params.SourceLoopLengthSamps == 0u || params.TargetLoopLengthSamps == 0u)
		return 0u;

	std::array<MidiOverdubNormalizedWindow, MaxPunchWindows> windows{};
	const auto windowCount = NormalizePunchWindows(params.PunchWindows,
		params.PunchWindowCount,
		params.TargetLoopLengthSamps,
		windows.data(),
		windows.size());

	std::array<MidiOverdubSourceSpan, MaxSourceSpans> spans{};
	const auto spanCount = BuildSourceSpans(params.SourceEvents,
		params.SourceEventCount,
		params.SourceLoopLengthSamps,
		spans.data(),
		spans.size());

	std::size_t outCount = 0u;

	for (std::uint64_t repeatStart = 0u;
		repeatStart < params.TargetLoopLengthSamps;
		repeatStart += params.SourceLoopLengthSamps)
	{
		for (std::size_t i = 0u; i < params.SourceEventCount; ++i)
		{
			const auto& sourceEvent = params.SourceEvents[i];
			if (sourceEvent.sampleOffset >= params.SourceLoopLengthSamps)
				continue;
			if (sourceEvent.IsNoteOn() || sourceEvent.IsNoteOff())
				continue;

			auto targetOffset = repeatStart + sourceEvent.sampleOffset;
			if (targetOffset >= params.TargetLoopLengthSamps)
				continue;
			if (IsInsideWindow(static_cast<std::uint32_t>(targetOffset), windows.data(), windowCount))
				continue;

			MidiEvent copied = sourceEvent;
			copied.sampleOffset = static_cast<std::uint32_t>(targetOffset);
			if (!AppendEvent(copied, outEvents, outCapacity, outCount))
				goto finalize;
		}

		for (std::size_t i = 0u; i < spanCount; ++i)
		{
			const auto& span = spans[i];
			if (span.Flags & MidiEvent::TriggerSeamEndpoint)
			{
				// Keep one complete physical note across the target seam. Project
				// punch windows onto the unwrapped span before baking endpoints.
				const bool wrap = params.TargetLoopLengthSamps % params.SourceLoopLengthSamps == 0u;
				const auto emit = [&](std::uint64_t first, std::uint64_t end)
				{
					if (first >= end) return true;
					const auto onset = static_cast<std::uint32_t>(first % params.TargetLoopLengthSamps);
					const auto release = static_cast<std::uint32_t>(wrap ? end % params.TargetLoopLengthSamps : end);
					auto flags = static_cast<std::uint8_t>(span.Flags & ~MidiEvent::TriggerSeamEndpoint);
					if (wrap && onset + end - first >= params.TargetLoopLengthSamps) flags |= MidiEvent::TriggerSeamEndpoint;
					return AppendEvent(MidiEvent::MakeNoteOn(onset, span.Channel, span.Note, span.Velocity).WithFlags(flags), outEvents, outCapacity, outCount)
						&& AppendEvent(MidiEvent::MakeNoteOff(release, span.Channel, span.Note).WithFlags(flags), outEvents, outCapacity, outCount);
				};
				const auto render = [&](std::uint64_t cursor, std::uint64_t stop)
				{
					for (unsigned int pass = 0u; pass < 2u && cursor < stop; ++pass)
					for (std::size_t w = 0u; w < windowCount && cursor < stop; ++w)
					{
						const auto first = static_cast<std::uint64_t>(windows[w].Start) + static_cast<std::uint64_t>(pass) * params.TargetLoopLengthSamps;
						const auto end = static_cast<std::uint64_t>(windows[w].End) + static_cast<std::uint64_t>(pass) * params.TargetLoopLengthSamps;
						if (end <= cursor || first >= stop) continue;
						if (first > cursor && !emit(cursor, (std::min)(first, stop))) return false;
						cursor = (std::min)((std::max)(cursor, end), stop);
					}
					return emit(cursor, stop);
				};
				if (!wrap && repeatStart == 0u && !render(0u,
					(std::min)(span.End - params.SourceLoopLengthSamps, static_cast<std::uint64_t>(params.TargetLoopLengthSamps)))) goto finalize;
				const auto stop = wrap ? repeatStart + span.End
					: (std::min)(repeatStart + span.End, static_cast<std::uint64_t>(params.TargetLoopLengthSamps));
				if (!render(repeatStart + span.Start, stop)) goto finalize;
				continue;
			}
			auto spanStart = repeatStart + span.Start;
			auto spanEnd = repeatStart + span.End;
			if (spanStart >= params.TargetLoopLengthSamps)
				continue;
			if (spanEnd > params.TargetLoopLengthSamps)
				spanEnd = params.TargetLoopLengthSamps;
			if (spanEnd <= spanStart)
				continue;

			auto cursor = static_cast<std::uint32_t>(spanStart);
			const auto stop = static_cast<std::uint32_t>(spanEnd);

			for (std::size_t w = 0u; w < windowCount; ++w)
			{
				const auto& window = windows[w];
				if (window.End <= cursor)
					continue;
				if (window.Start >= stop)
					break;

				if (window.Start > cursor)
				{
					const auto segStart = cursor;
					const auto segEnd = (window.Start < stop) ? window.Start : stop;
					if (segEnd > segStart)
					{
						if (!AppendEvent(MidiEvent::MakeNoteOn(segStart, span.Channel, span.Note, span.Velocity).WithFlags(span.Flags), outEvents, outCapacity, outCount))
							goto finalize;
						if (!AppendEvent(MidiEvent::MakeNoteOff(segEnd, span.Channel, span.Note).WithFlags(span.Flags), outEvents, outCapacity, outCount))
							goto finalize;
					}
				}

				if (window.End >= stop)
				{
					cursor = stop;
					break;
				}

				cursor = window.End;
			}

			if (cursor < stop)
			{
				if (!AppendEvent(MidiEvent::MakeNoteOn(cursor, span.Channel, span.Note, span.Velocity).WithFlags(span.Flags), outEvents, outCapacity, outCount))
					goto finalize;
				if (!AppendEvent(MidiEvent::MakeNoteOff(stop, span.Channel, span.Note).WithFlags(span.Flags), outEvents, outCapacity, outCount))
					goto finalize;
			}
		}
	}

finalize:
	MidiNote::SortMidiEvents(outEvents, outCount);
	return outCount;
}

void MidiOverdubSession::Begin(std::size_t loopCount)
{
	Reset();
	_loops.resize(loopCount);
	for (auto& loop : _loops) loop.Attacks.reserve(loop.LiveEvents.size());
}

void MidiOverdubSession::SetSource(std::size_t index, const MidiLoop& source, std::uint32_t length, std::uint32_t start, bool inheritArp) noexcept
{
	if (!HasLoop(index)) return;
	auto& state = _loops[index];
	state.Pattern = inheritArp ? source.Arp() : std::nullopt;
	state.SourceEventCount = 0u;
	state.SourceLoopLengthSamps = length;
	state.SourceStartSample = start;
	for (auto& event : state.SourceEvents)
	{
		if (!source.TryGetEvent(state.SourceEventCount, event)) break;
		++state.SourceEventCount;
	}
}

void MidiOverdubSession::TrackLiveNote(std::size_t index, const MidiEvent& event) noexcept
{
	if (!HasLoop(index)) return;
	auto& held = _loops[index].LiveHeld;
	if (event.IsNoteOn()) held.Set(event.Channel(), event.data1, event.data2);
	else if (event.IsNoteOff()) held.Clear(event.Channel(), event.data1);
}

std::optional<std::uint32_t> MidiOverdubSession::LastAttack(std::size_t index) const noexcept
{
	std::optional<std::uint32_t> result;
	if (HasLoop(index))
		for (const auto& hit : _loops[index].Attacks)
			if (!result || MidiSampleDelta(hit.Sample, *result) > 0) result = hit.Sample;
	return result;
}

bool MidiOverdubSession::AppendLiveEvent(std::size_t index, MidiEvent event, bool discardBeforePunch,
	std::optional<std::uint32_t> physicalAttack) noexcept
{
	if (!HasLoop(index)) return false;
	auto& state = _loops[index];
	// Punch edges can arrive before or after the corresponding device pump.
	// Select controllers by mapped timestamp at merge, including pre-roll.
	if (!event.IsControlChange() && event.sampleOffset < state.ActivePunchStart)
	{
		if (discardBeforePunch) return false;
		event.sampleOffset = state.ActivePunchStart;
	}
	if (!AppendEvent(event, state.LiveEvents.data(), state.LiveEvents.size(), state.LiveEventCount))
	{
		_overflow = true;
		return false;
	}
	if (physicalAttack && event.IsNoteOn()) state.Attacks.push_back({static_cast<std::uint32_t>(state.LiveEventCount - 1), *physicalAttack});
	return true;
}

MidiNoteSnapshot MidiOverdubSession::_SnapshotSource(const LoopState& loopState,
	std::uint32_t targetSample) noexcept
{
	MidiNoteSnapshot stateSnapshot;
	if (0u == loopState.SourceLoopLengthSamps)
		return stateSnapshot;

	const auto sourceSample = static_cast<std::uint32_t>(loopState.SourceStartSample + targetSample) % loopState.SourceLoopLengthSamps;

	for (std::size_t eventIndex = 0u; eventIndex < loopState.SourceEventCount; ++eventIndex)
	{
		const auto& event = loopState.SourceEvents[eventIndex];
		if (event.sampleOffset >= loopState.SourceLoopLengthSamps || event.sampleOffset >= sourceSample)
			continue;

		if (event.IsNoteOn())
			stateSnapshot.Set(event.Channel(), event.data1, event.data2);
		else if (event.IsNoteOff())
			stateSnapshot.Clear(event.Channel(), event.data1);
	}

	return stateSnapshot;
}

std::vector<MidiEvent> MidiOverdubSession::BuildPunchOutLiveReleases(std::uint32_t deviceSample) const
{
	std::bitset<MidiNote::TotalNoteSlots> liveHeld;
	for (const auto& loop : _loops)
		liveHeld |= loop.LiveHeld.Held;

	std::vector<MidiEvent> events;
	for (std::uint8_t channel = 0u; channel < 16u; ++channel)
		for (std::uint8_t note = 0u; note < 128u; ++note)
			if (liveHeld.test(MidiNote::NoteSlot(channel, note)))
				events.push_back(MidiEvent::MakeNoteOff(deviceSample, channel, note));
	return events;
}

void MidiOverdubSession::OpenPunch(std::uint32_t punchSample) noexcept
{
	for (auto& state : _loops)
	{
		if (state.ActivePunchStart != _NoPunch)
			continue;

		const auto sourceSnapshot = _SnapshotSource(state, punchSample);

		if (state.PunchWindowCount < state.PunchWindows.size())
		{
			state.PunchWindows[state.PunchWindowCount] = MidiPunchWindow{ punchSample, punchSample };
			state.SharedHeldAtPunchStart[state.PunchWindowCount] = sourceSnapshot.Held & state.LiveHeld.Held;
			state.PunchWindowCount++;
		}
		else _overflow = true;

		state.ActivePunchStart = punchSample;
		state.ActivePunchLiveEventStart = state.LiveEventCount;

		for (std::size_t slot = 0u; slot < state.LiveHeld.Velocity.size(); ++slot)
		{
			const auto velocity = state.LiveHeld.Velocity[slot];
			if (velocity == 0u || sourceSnapshot.Held.test(slot))
				continue;

			const auto channel = static_cast<std::uint8_t>((slot >> 7) & MidiEvent::ChannelMask);
			const auto note = static_cast<std::uint8_t>(slot & 0x7Fu);
			if (!AppendEvent(MidiEvent::MakeNoteOn(punchSample, channel, note, velocity),
				state.LiveEvents.data(), state.LiveEvents.size(), state.LiveEventCount)) _overflow = true;
		}
	}
}

void MidiOverdubSession::ClosePunch(std::uint32_t punchSample) noexcept
{
	for (auto& state : _loops)
	{
		if (state.ActivePunchStart == _NoPunch)
			continue;

		if (state.PunchWindowCount > 0u)
		{
			auto& window = state.PunchWindows[state.PunchWindowCount - 1u];
			window.EndSample = (punchSample > window.StartSample) ? punchSample : window.StartSample;

			if (window.EndSample <= window.StartSample)
			{
				auto kept = state.ActivePunchLiveEventStart;
				for (auto i = kept; i < state.LiveEventCount; ++i)
					if (state.LiveEvents[i].IsControlChange()) state.LiveEvents[kept++] = state.LiveEvents[i];
				state.LiveEventCount = kept;
				while (!state.Attacks.empty() && state.Attacks.back().Index >= state.ActivePunchLiveEventStart)
					state.Attacks.pop_back();
				state.ActivePunchStart = _NoPunch;
				continue;
			}
		}

		state.ActivePunchStart = _NoPunch;

		for (std::size_t slot = 0u; slot < state.LiveHeld.Velocity.size(); ++slot)
		{
			if (state.LiveHeld.Velocity[slot] == 0u)
				continue;

			const auto channel = static_cast<std::uint8_t>((slot >> 7) & MidiEvent::ChannelMask);
			const auto note = static_cast<std::uint8_t>(slot & 0x7Fu);
			if (!AppendEvent(MidiEvent::MakeNoteOff(punchSample, channel, note),
				state.LiveEvents.data(), state.LiveEvents.size(), state.LiveEventCount)) _overflow = true;
		}
	}
}

std::size_t MidiOverdubSession::_RebaseSource(const LoopState& state,
	MidiEvent* outEvents,
	std::size_t outCapacity) noexcept
{
	if (!outEvents || 0u == outCapacity || 0u == state.SourceLoopLengthSamps)
		return 0u;

	const auto sourceLoopLength = state.SourceLoopLengthSamps;
	const auto sourceStart = state.SourceStartSample % sourceLoopLength;
	const auto rebaseOffset = (sourceLoopLength - sourceStart) % sourceLoopLength;
	std::size_t outCount = 0u;

	for (std::size_t i = 0u; i < state.SourceEventCount; ++i)
	{
		const auto& sourceEvent = state.SourceEvents[i];
		if (sourceEvent.sampleOffset >= sourceLoopLength)
			continue;
		if (sourceEvent.IsNoteOn() || sourceEvent.IsNoteOff())
			continue;

		auto mapped = sourceEvent;
		mapped.sampleOffset = (sourceEvent.sampleOffset + rebaseOffset) % sourceLoopLength;
		if (!AppendEvent(mapped, outEvents, outCapacity, outCount))
			return outCount;
	}

	const auto noteSpans = MidiNote::ExtractSpans(
		state.SourceEvents.data(),
		state.SourceEventCount,
		sourceLoopLength);

	for (const auto& span : noteSpans)
	{
		if (span.DurationSamples == 0u) continue;
		const auto mappedStart = static_cast<std::uint32_t>((static_cast<std::uint64_t>(span.StartSample)
			+ rebaseOffset) % sourceLoopLength);
		const auto end = static_cast<std::uint64_t>(mappedStart) + span.DurationSamples;
		const auto mappedEnd = static_cast<std::uint32_t>(end % sourceLoopLength);
		auto flags = static_cast<std::uint8_t>(span.Flags & ~MidiEvent::TriggerSeamEndpoint);
		if (end >= sourceLoopLength) flags |= MidiEvent::TriggerSeamEndpoint;
		if (!AppendEvent(MidiEvent::MakeNoteOn(mappedStart, span.Channel, span.Note, span.Velocity).WithFlags(flags), outEvents, outCapacity, outCount))
			return outCount;
		if (!AppendEvent(MidiEvent::MakeNoteOff(mappedEnd, span.Channel, span.Note).WithFlags(flags), outEvents, outCapacity, outCount))
			return outCount;
	}

	MidiNote::SortMidiEvents(outEvents, outCount);
	return outCount;
}

// Rendering splits notes into spans and copies controllers separately.
// Recover mixed ties from the original stream before adding punch events.
void MidiOverdubSession::_RestoreSourceOrder(const LoopState& state, std::span<MidiEvent> events) noexcept
{
	if (!state.SourceLoopLengthSamps) return;
	const auto source = std::span(state.SourceEvents).first(state.SourceEventCount);
	for (auto first = events.begin(); first != events.end();)
	{
		auto end = first + 1;
		while (end != events.end() && end->sampleOffset == first->sampleOffset) ++end;
		if (end - first > 1 && first->IsControlChange() && !(end - 1)->IsControlChange())
		{
			const auto phase = (static_cast<std::uint64_t>(state.SourceStartSample) + first->sampleOffset)
				% state.SourceLoopLengthSamps;
			auto original = std::lower_bound(source.begin(), source.end(), phase,
				[](const MidiEvent& event, auto sample) { return event.sampleOffset < sample; });
			auto next = first;
			for (; original != source.end() && original->sampleOffset == phase && next != end; ++original)
			{
				auto match = std::find_if(next, end, [&](const MidiEvent& event) {
					return event.Channel() == original->Channel() && event.data1 == original->data1 &&
						(event.MessageType() == original->MessageType() || (event.IsNoteOff() && original->IsNoteOff()));
				});
				if (match == end) continue;
				std::rotate(next, match, match + 1);
				++next;
			}
		}
		first = end;
	}
}

std::size_t MidiOverdubSession::_PruneSharedTransitions(const LoopState& loopState,
	std::span<const MidiPunchWindow> windows,
	std::uint32_t targetLoopLength,
	MidiEvent* events,
	std::size_t eventCount) noexcept
{
	for (std::size_t windowIndex = 0u; windowIndex < windows.size() && windowIndex < loopState.SharedHeldAtPunchStart.size(); ++windowIndex)
	{
		const auto& sharedHeld = loopState.SharedHeldAtPunchStart[windowIndex];
		if (sharedHeld.none())
			continue;

		const auto boundarySample = windows[windowIndex].StartSample % targetLoopLength;
		std::bitset<MidiNote::TotalNoteSlots> removed;
		std::size_t writeIndex = 0u;
		for (std::size_t readIndex = 0u; readIndex < eventCount; ++readIndex)
		{
			const auto& event = events[readIndex];
			if ((event.sampleOffset == boundarySample) && event.IsNoteOff())
			{
				const auto slot = MidiNote::NoteSlot(event.Channel(), event.data1);
				if (sharedHeld.test(slot) && !removed.test(slot))
				{
					removed.set(slot);
					continue;
				}
			}

			events[writeIndex++] = event;
		}

		eventCount = writeIndex;
	}

	return eventCount;
}

std::span<const MidiEvent> MidiOverdubSession::Merge(std::size_t index, std::uint32_t targetLoopLength,
	bool includeOpenPunchWindow, MergeDiagnostics* diagnostics) noexcept
{
	if (!HasLoop(index) || targetLoopLength == 0u) return {};
	auto& state = _loops[index];
	std::array<MidiPunchWindow, _MaxPunchWindows> localWindows{};
	auto localWindowCount = state.PunchWindowCount;
	std::copy_n(state.PunchWindows.begin(), localWindowCount, localWindows.begin());

	if (includeOpenPunchWindow && state.ActivePunchStart != _NoPunch)
	{
		bool updatedActiveWindow = false;
		if (localWindowCount > 0u)
		{
			auto& lastWindow = localWindows[localWindowCount - 1u];
			if (lastWindow.StartSample == state.ActivePunchStart && lastWindow.EndSample <= lastWindow.StartSample)
			{
				lastWindow.EndSample = (targetLoopLength > lastWindow.StartSample) ?
					targetLoopLength :
					lastWindow.StartSample;
				updatedActiveWindow = true;
			}
		}

		if (!updatedActiveWindow && localWindowCount < localWindows.size())
			localWindows[localWindowCount++] = MidiPunchWindow{ state.ActivePunchStart, targetLoopLength };
	}

	std::array<MidiPunchWindow, _MaxPunchWindows> renderWindows{};
	std::size_t renderWindowCount = 0u;
	for (std::size_t i = 0u; i < localWindowCount; ++i)
	{
		auto start = localWindows[i].StartSample;
		auto end = localWindows[i].EndSample;
		if (end <= start)
			continue;

		if (start >= targetLoopLength)
			continue;

		if (end > targetLoopLength)
			end = targetLoopLength;

		if (end <= start || renderWindowCount >= renderWindows.size())
			continue;

		renderWindows[renderWindowCount++] = MidiPunchWindow{ start, end };
	}

	std::array<MidiEvent, MidiLoop::DefaultCapacity + 1u> rebasedSourceEvents{};
	const auto rebasedSourceCount = _RebaseSource(state,
		rebasedSourceEvents.data(),
		rebasedSourceEvents.size());

	MidiOverdubRenderParams renderParams;
	renderParams.SourceEvents = rebasedSourceEvents.data();
	renderParams.SourceEventCount = rebasedSourceCount;
	renderParams.SourceLoopLengthSamps = state.SourceLoopLengthSamps;
	renderParams.TargetLoopLengthSamps = targetLoopLength;
	renderParams.PunchWindows = (renderWindowCount > 0u) ? renderWindows.data() : nullptr;
	renderParams.PunchWindowCount = renderWindowCount;

	// Reconstruct only the pedal. A punch replaces [start,end), so restore
	// the source before any real events at end, including at the next wrap.
	std::size_t prefix = 0u;
	auto addPedal = [&](MidiEvent event, std::uint32_t sample) {
		event.sampleOffset = sample;
		if (!AppendEvent(event, _mergeScratch.data(), _mergeScratch.size(), prefix)) _overflow = true;
	};
	for (std::size_t i = 0; i < renderWindowCount; ++i)
	{
		const auto& window = renderWindows[i];
		auto live = state.InitialPedal;
		auto last = live;
		for (std::size_t j = 0; j < state.LiveEventCount; ++j)
		{
			const auto& event = state.LiveEvents[j];
			if (!event.IsSustain() || event.sampleOffset >= window.EndSample) continue;
			if (event.sampleOffset < window.StartSample && (!live || event.sampleOffset >= live->sampleOffset)) live = event;
			if (!last || event.sampleOffset >= last->sampleOffset) last = event;
		}
		auto sourceBefore = [&](std::uint32_t sample) {
			std::optional<MidiEvent> result;
			if (!state.SourceLoopLengthSamps) return result;
			const auto phase = sample % state.SourceLoopLengthSamps;
			for (std::size_t j = 0; j < rebasedSourceCount; ++j)
			{
				const auto& event = rebasedSourceEvents[j];
				if (!event.IsSustain()) continue;
				if (result && result->sampleOffset < phase && event.sampleOffset >= phase) break;
				result = event;
			}
			return result;
		};
		const auto before = sourceBefore(window.StartSample);
		if (live) addPedal(*live, window.StartSample);
		else if (before && before->data2) addPedal({0u, before->status, 64u, 0u}, window.StartSample);
		const auto resume = window.EndSample % targetLoopLength;
		if (std::any_of(renderWindows.begin(), renderWindows.begin() + renderWindowCount,
			[&](const auto& next) { return next.StartSample == resume; })) continue;
		if (const auto source = sourceBefore(resume)) addPedal(*source, resume);
		else if (last && last->data2) addPedal({0u, last->status, 64u, 0u}, resume);
	}

	auto mergedCount = prefix + BuildMidiOverdubBaseEvents(renderParams, _mergeScratch.data() + prefix, _mergeScratch.size() - prefix);
	// One sentinel slot distinguishes an exactly full take from truncation.
	// A transient preview can be longer than the final quantised window.
	if (!includeOpenPunchWindow && (rebasedSourceCount > MidiLoop::DefaultCapacity || mergedCount > MidiLoop::DefaultCapacity))
		_overflow = true;
	_RestoreSourceOrder(state, std::span(_mergeScratch).subspan(prefix, mergedCount - prefix));
	mergedCount = _PruneSharedTransitions(state, std::span(localWindows).first(localWindowCount),
		targetLoopLength, _mergeScratch.data(), mergedCount);

	std::size_t liveIndex = 0;
	for (; liveIndex < state.LiveEventCount; ++liveIndex)
	{
		if (mergedCount >= _mergeScratch.size())
			break;

		auto event = state.LiveEvents[liveIndex];
		if (event.IsControlChange() && std::none_of(renderWindows.begin(), renderWindows.begin() + renderWindowCount,
			[&](const auto& window) { return event.sampleOffset >= window.StartSample && event.sampleOffset < window.EndSample; }))
			continue;
		if (event.sampleOffset >= targetLoopLength)
		{
			if (event.IsNoteOff())
				event.sampleOffset = targetLoopLength - 1u;
			else
				continue;
		}

		_mergeScratch[mergedCount++] = event;
	}

	if (mergedCount > MidiLoop::DefaultCapacity)
	{
		if (!includeOpenPunchWindow) _overflow = true;
		mergedCount = MidiLoop::DefaultCapacity;
	}
	if (!includeOpenPunchWindow)
		std::erase_if(state.Attacks, [&](const auto& hit) {
			return hit.Index >= liveIndex || state.LiveEvents[hit.Index].sampleOffset >= targetLoopLength;
		});
	MidiNote::SortMidiEvents(_mergeScratch.data(), mergedCount);

	if (diagnostics)
	{
		const auto sourceLength = state.SourceLoopLengthSamps;
		*diagnostics = { sourceLength ? state.SourceStartSample % sourceLength : 0u,
			state.SourceEventCount, rebasedSourceCount, state.LiveEventCount };
		for (std::size_t i = 0; i < state.SourceEventCount; ++i)
		{
			const auto offset = state.SourceEvents[i].sampleOffset;
			if (offset >= sourceLength) continue;
			diagnostics->SourceSample = std::pair{ offset, (offset + sourceLength - diagnostics->SourceStart) % sourceLength };
			break;
		}
		if (state.LiveEventCount > 0u) diagnostics->LiveSample = state.LiveEvents[0].sampleOffset;
	}
	return std::span(_mergeScratch).first(mergedCount);
}
