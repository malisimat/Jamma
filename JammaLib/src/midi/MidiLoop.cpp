#include "../vst/IVstPlugin.h"
#include "../vst/ReservedMidiEvents.h"
#include "MidiLoop.h"
#include <stdexcept>
#include <limits>

#include <algorithm>
#include <cmath>
#include <thread>

#include "../graphics/MidiModel.h"
#include "MidiNote.h"
#include "MidiQuantisation.h"
#include "../../include/Constants.h"

using namespace midi;

float AutomationLane::PointSet::MsToLoopFrac(float ms, float sampleRate, std::uint32_t loopLengthSamps) noexcept
{
	if (0u == loopLengthSamps || sampleRate <= 0.0f)
		return 0.0f;

	const auto frac = (ms * sampleRate / 1000.0f) / static_cast<float>(loopLengthSamps);
	if (frac <= 0.0f) return 0.0f;
	if (frac >= 1.0f) return 1.0f;
	return frac;
}

bool AutomationLane::PointSet::FracIsAheadWithin(float candidateFrac,
	float startFrac,
	float windowFrac) noexcept
{
	if (windowFrac <= 0.0f) return false;
	if (windowFrac >= 1.0f) return true;

	float ahead = candidateFrac - startFrac;
	if (ahead < 0.0f) ahead += 1.0f;
	return ahead < windowFrac;
}

void AutomationLane::PointSet::Insert(float frac, float value,
	float sampleRate, std::uint32_t loopLengthSamps) noexcept
{
	constexpr float mergeWindowMs = 10.0f;
	constexpr float futureProtectWindowMs = 800.0f;
	const auto epsilon = MsToLoopFrac(mergeWindowMs, sampleRate, loopLengthSamps);

	// Find the first point at or ahead of frac in the sorted array.
	std::size_t insertAt = 0u;
	while (insertAt < PointCount && Points[insertAt].first < frac)
		++insertAt;

	// Prefer snapping to the ahead point the playhead will encounter next.
	if (insertAt < PointCount && (Points[insertAt].first - frac) <= epsilon)
	{
		Points[insertAt].second = value;
		return;
	}
	if (insertAt > 0u && (frac - Points[insertAt - 1u].first) <= epsilon)
	{
		Points[insertAt - 1u].second = value;
		return;
	}
	if (PointCount == MaxPoints)
	{
		// Protect the immediate future hold region used by editor automation.
		const auto protectWindowFrac = MsToLoopFrac(futureProtectWindowMs, sampleRate, loopLengthSamps);
		std::size_t evictAt = PointCount; // sentinel: no candidate yet

		// Pass 1: scan forward from the insertion position for the first ahead-point
		// that lies outside the protect window (i.e., far enough ahead to be safe to lose).
		for (std::size_t i = insertAt; i < PointCount; ++i)
		{
			if (!FracIsAheadWithin(Points[i].first, frac, protectWindowFrac))
			{
				evictAt = i;
				break;
			}
		}

		// Pass 2 (fallback): all ahead points are protected, so scan backward from the
		// insertion position looking for a point that is NOT in the wrap-around future
		// protect window (i.e., sufficiently far behind in the loop).
		// With no protection window and no ahead points, leave eviction at index 0.
		if (protectWindowFrac > 0.0f && evictAt == PointCount)
		{
			for (std::size_t i = insertAt; i > 0u; --i)
			{
				const auto idx = i - 1u;
				if (!FracIsAheadWithin(Points[idx].first, frac, protectWindowFrac))
				{
					evictAt = idx;
					break;
				}
			}
		}

		// Last resort: everything is within the protect window (e.g. all points clustered
		// around the write-head). Evict the nearest-ahead point, or index 0 if frac is
		// past all existing points.
		if (evictAt == PointCount)
			evictAt = (insertAt < PointCount) ? insertAt : 0u;

		// Compact the array by removing the evicted entry.
		for (std::size_t i = evictAt + 1u; i < PointCount; ++i)
			Points[i - 1u] = Points[i];
		--PointCount;

		if (evictAt < insertAt)
			--insertAt;
		// The scanned prefix still precedes frac. Resume here in case eviction
		// removed a NaN that had stopped the search.
		while (insertAt < PointCount && Points[insertAt].first < frac)
			++insertAt;
	}

	for (std::size_t i = PointCount; i > insertAt; --i)
		Points[i] = Points[i - 1u];
	Points[insertAt] = { frac, value };
	++PointCount;
}

MidiLoop::MidiLoop(float sampleRate, unsigned int midiSeamMergeWindowMs)
	: _eventCount(0),
	  _sampleRate(sampleRate),
	  _midiSeamMergeWindowMs(midiSeamMergeWindowMs),
	  _loopLengthSamps(0),
	  _automationGlobalSampleOrigin(0u),
	  _dropped(0),
	  _revision(0),
	  _modelRevision(0),
	  _modelLengthSamps(0),
	  _state(MidiLoopState::Empty),
	  _model(nullptr)
{
}

void MidiLoop::StartRecord() noexcept
{
	_arp.reset();
	_rejectedGrid.reset();
	_completedLengthForEditor.store(0u, std::memory_order_release);
	_eventCount = 0;
	_loopLengthSamps = 0;
	_dropped = 0;
	AcquireOwnerPublicationGate();
	_state = MidiLoopState::Recording;
	_playbackSnapshot.store(nullptr, std::memory_order_seq_cst);
	_preparedPlaybackSnapshot.store(nullptr, std::memory_order_seq_cst);
	ReleaseOwnerPublicationGate();
	++_revision;
}

bool MidiLoop::RecordEvent(const MidiEvent& ev) noexcept
{
	if (_state != MidiLoopState::Recording)
		return false;

	return AppendEventForBuild(ev);
}

bool MidiLoop::AppendEventForBuild(const MidiEvent& ev) noexcept
{
	if (_state != MidiLoopState::Recording)
		return false;

	if (_eventCount >= _events.size())
	{
		++_dropped;
		return false;
	}

	_events[_eventCount++] = ev;
	++_revision;
	return true;
}

void MidiLoop::ReplaceRecordedEvents(const MidiEvent* events,
	std::size_t count,
	std::uint32_t loopLengthSamps)
{
	const auto keepCount = (events && count > 0u)
		? (std::min)(count, _events.size()) : 0u;
	if (keepCount > 0u)
		std::copy_n(events, keepCount, _completionScratch.begin());
	MidiNote::SortMidiEvents(_completionScratch.data(), keepCount);
	PublishCompletionWithRetry(_completionScratch.data(), keepCount,
		loopLengthSamps, _revision + 1u);
	std::copy_n(_completionScratch.begin(), keepCount, _events.begin());
	_eventCount = keepCount;
	_dropped = (events && count > _events.size())
		? static_cast<std::uint64_t>(count - _events.size()) : 0u;
	_loopLengthSamps = loopLengthSamps;
	_state = MidiLoopState::Playing;
	++_revision;
	_completedLengthForEditor.store(loopLengthSamps, std::memory_order_release);
}

void MidiLoop::FinalizeOverdubBase(std::uint32_t loopLengthSamps)
{
	std::copy_n(_events.begin(), _eventCount, _completionScratch.begin());
	MidiNote::SortMidiEvents(_completionScratch.data(), _eventCount);
	PublishCompletionWithRetry(_completionScratch.data(), _eventCount,
		loopLengthSamps, _revision + 1u);
	std::copy_n(_completionScratch.begin(), _eventCount, _events.begin());
	_loopLengthSamps = loopLengthSamps;
	_state = MidiLoopState::Playing;
	++_revision;
	_completedLengthForEditor.store(loopLengthSamps, std::memory_order_release);
}

void MidiLoop::EndRecord(std::uint32_t loopLengthSamps, std::uint32_t startGlobalSample)
{
	std::copy_n(_events.begin(), _eventCount, _completionScratch.begin());
	MidiNote::SortMidiEvents(_completionScratch.data(), _eventCount);
	// Publish the final grid before making the source or editor length visible.
	PublishCompletionWithRetry(_completionScratch.data(), _eventCount,
		loopLengthSamps, _revision + 1u);
	std::copy_n(_completionScratch.begin(), _eventCount, _events.begin());
	_loopLengthSamps = loopLengthSamps;
	_automationGlobalSampleOrigin = startGlobalSample;
	_state = MidiLoopState::Playing;
	++_revision;
	_completedLengthForEditor.store(loopLengthSamps, std::memory_order_release);
}

bool MidiLoop::NormalizeTriggerCapture(std::uint32_t length, std::int64_t rotation)
{
	if (length == 0u || _state != MidiLoopState::Recording) return false;
	rotation %= static_cast<std::int64_t>(length);
	std::size_t count = 0u;
	for (std::size_t i = 0u; i < _eventCount; ++i)
		if (_events[i].sampleOffset < length) _events[count++] = _events[i];
	_eventCount = count;
	MidiNote::SortMidiEvents(_events.data(), count);
	constexpr auto End = static_cast<std::uint16_t>(DefaultCapacity);
	std::array<std::uint16_t, MidiEvent::PairingSlotCount> heads, tails;
	std::array<std::uint16_t, DefaultCapacity> next;
	std::vector<std::vector<std::size_t>> crossingOn(MidiEvent::PairingSlotCount), crossingOff(MidiEvent::PairingSlotCount);
	heads.fill(End);
	tails.fill(End);
	const auto rotate = [length, rotation](std::uint32_t sample)
	{
		auto shifted = (static_cast<std::int64_t>(sample) + rotation) % length;
		if (shifted < 0) shifted += length;
		return static_cast<std::uint32_t>(shifted);
	};
	// Pair in physical time before wrapping. Discarded tail onsets cannot
	// become attacks at content zero, and wrapped releases retain their pair.
	for (std::size_t i = 0u; i < count; ++i)
	{
		auto& event = _events[i];
		const bool wasCrossing = (event.flags & TriggerSeamEndpoint) != 0u;
		event.flags &= static_cast<std::uint8_t>(~TriggerSeamEndpoint);
		const auto slot = event.PairingSlot();
		if (wasCrossing)
		{
			if (event.IsNoteOn()) crossingOn[slot].push_back(i);
			else if (event.IsNoteOff()) crossingOff[slot].push_back(i);
			continue;
		}
		if (event.IsNoteOn())
		{
			next[i] = End;
			if (heads[slot] == End) heads[slot] = static_cast<std::uint16_t>(i);
			else next[tails[slot]] = static_cast<std::uint16_t>(i);
			tails[slot] = static_cast<std::uint16_t>(i);
		}
		else if (event.IsNoteOff() && heads[slot] != End)
		{
			const auto on = heads[slot];
			heads[slot] = next[on];
			if (rotate(_events[on].sampleOffset) > rotate(event.sampleOffset))
			{
				_events[on].flags |= TriggerSeamEndpoint;
				event.flags |= TriggerSeamEndpoint;
			}
		}
	}
	for (std::size_t slot = 0u; slot < crossingOn.size(); ++slot)
		for (std::size_t i = 0u; i < (std::min)(crossingOn[slot].size(), crossingOff[slot].size()); ++i)
		{
			auto& on = _events[crossingOn[slot][i]];
			auto& off = _events[crossingOff[slot][i]];
			if (rotate(on.sampleOffset) >= rotate(off.sampleOffset))
			{
				on.flags |= TriggerSeamEndpoint;
				off.flags |= TriggerSeamEndpoint;
			}
		}
	for (std::size_t i = 0u; i < count; ++i)
		_events[i].sampleOffset = rotate(_events[i].sampleOffset);
	MidiNote::SortMidiEvents(_events.data(), count);
	++_revision;
	return true;
}

bool MidiLoop::MapRecordedCaptureSamples(const audio::PlaybackRateHistory& history,
	std::uint64_t physicalOrigin, const audio::SourcePosition& sourceOrigin, double recordingRate) noexcept
{
	if (_state != MidiLoopState::Recording) return false;
	std::array<std::uint32_t, DefaultCapacity> mapped;
	for (std::size_t i = 0u; i < _eventCount; ++i)
	{
		const auto point = history.Query(physicalOrigin + _events[i].sampleOffset);
		if (!point) return false;
		const auto sample = point->Coordinate.Difference(sourceOrigin) / recordingRate;
		if (!std::isfinite(sample) || sample < 0.0 || sample > (std::numeric_limits<std::uint32_t>::max)()) return false;
		mapped[i] = static_cast<std::uint32_t>(std::llround(sample));
	}
	for (std::size_t i = 0u; i < _eventCount; ++i) _events[i].sampleOffset = mapped[i];
	return true;
}

void MidiLoop::PrepareRecordedCapture(std::uint32_t length, std::uint8_t channel,
	const CaptureSeed& seed, std::optional<std::int64_t> rotation, bool preserveSeededRetriggers)
{
	if (_state != MidiLoopState::Recording)
		return;

	// Circular chase would otherwise carry the final pedal down into the
	// recorded start. Leave unused channels and real sample-zero events alone.
	if (seed.PedalUp)
	{
		auto firstPedal = length;
		for (std::size_t i = 0u; i < _eventCount; ++i)
		{
			const auto& event = _events[i];
			if (event.IsSustain() && event.Channel() == channel)
				firstPedal = (std::min)(firstPedal, event.sampleOffset);
		}
		if (firstPedal > 0u && firstPedal < length
			&& RecordEvent({0u, static_cast<std::uint8_t>(0xb0u | channel), 64u, 0u}))
			std::rotate(_events.begin(), _events.begin() + _eventCount - 1u, _events.begin() + _eventCount);
	}

	const auto end = std::copy_if(_events.begin(), _events.begin() + _eventCount, _completionScratch.begin(),
		[length, channel](const MidiEvent& event) {
			return event.sampleOffset < length && event.Channel() == channel
				&& (event.IsNoteOn() || event.IsNoteOff());
		});
	MidiNote::SortMidiEvents(_completionScratch.data(), static_cast<std::size_t>(end - _completionScratch.begin()));

	std::array<std::uint8_t, CaptureSeed{}.Notes.size()> heldVelocity{};
	auto heldThroughout = seed.Notes;
	for (auto event = _completionScratch.begin(); event != end; ++event)
	{
		const auto note = event->data1 & 0x7fu;
		if (event->IsNoteOn())
			heldVelocity[note] = event->data2;
		else
		{
			heldVelocity[note] = 0u;
			heldThroughout.reset(note);
		}
	}

	for (std::uint8_t note = 0u; note < heldVelocity.size(); ++note)
	{
		if (!heldVelocity[note])
			heldThroughout.reset(note);
		else if (!heldThroughout.test(note) && !(preserveSeededRetriggers && seed.Notes.test(note)))
			RecordEvent(MidiEvent::MakeNoteOff(length - 1u, channel, note).WithFlags(MidiEvent::BoundaryHeld));
	}

	if (rotation)
		NormalizeTriggerCapture(length, *rotation);
	if (heldThroughout.none())
		return;

	const auto kept = std::remove_if(_events.begin(), _events.begin() + _eventCount,
		[channel, &heldThroughout](const MidiEvent& event) {
			return event.Channel() == channel && heldThroughout.test(event.data1 & 0x7fu)
				&& (event.IsNoteOn() || event.IsNoteOff());
		});
	_eventCount = static_cast<std::size_t>(kept - _events.begin());

	// Fit attacks first. Seam flushing ends any note whose release would exceed capacity.
	for (std::uint8_t note = 0u; note < heldVelocity.size(); ++note)
		if (heldThroughout.test(note))
			RecordEvent(MidiEvent::MakeNoteOn(0u, channel, note, heldVelocity[note]).WithFlags(MidiEvent::ExactTiming));
	if (length > 1u)
		for (std::uint8_t note = 0u; note < heldVelocity.size(); ++note)
			if (heldThroughout.test(note))
				RecordEvent(MidiEvent::MakeNoteOff(length - 1u, channel, note).WithFlags(MidiEvent::ExactTiming));
}

void MidiLoop::Reset() noexcept
{
	_arp.reset();
	_rejectedGrid.reset();
	_completedLengthForEditor.store(0u, std::memory_order_release);
	_eventCount = 0;
	_loopLengthSamps = 0;
	_dropped = 0;
	AcquireOwnerPublicationGate();
	_state = MidiLoopState::Empty;
	_playbackSnapshot.store(nullptr, std::memory_order_seq_cst);
	_preparedPlaybackSnapshot.store(nullptr, std::memory_order_seq_cst);
	ReleaseOwnerPublicationGate();
	++_revision;
}

bool MidiLoop::SnapshotForExport(ExportState& state,
	std::int32_t anchorCorrection) const
{
	const auto* snapshot = AcquirePlaybackSnapshot();
	state.LoopQuantisation = _loopQuantisationOverride;
	state.LoopLengthSamps = snapshot ? snapshot->LoopLengthSamps : _loopLengthSamps;
	state.AutomationGlobalSampleOrigin = _automationGlobalSampleOrigin
		+ static_cast<std::uint32_t>(anchorCorrection);
	const auto count = snapshot ? snapshot->EventCount : _eventCount;
	if (count > state.Events.size())
	{
		if (snapshot) ReleasePlaybackSnapshot();
		return false;
	}

	// EndRecord deliberately retains events beyond a quantised loop boundary so
	// capture can finish without modifying its source storage. Playback ignores
	// those events, and export must do the same: sidecars only represent the
	// playable loop window.
	state.EventCount = 0u;
	for (std::size_t i = 0u; i < count; ++i)
	{
		const auto& event = snapshot ? snapshot->Raw[i] : _events[i];
		if (event.sampleOffset >= state.LoopLengthSamps)
			continue;
		state.Events[state.EventCount++] = event;
	}
	if (snapshot) ReleasePlaybackSnapshot();

	for (std::size_t laneIdx = 0u; laneIdx < MaxAutomationLanes; ++laneIdx)
	{
		const auto& lane = _lanes[laneIdx];
		auto& exported = state.AutomationLanes[laneIdx];
		exported.MatchKey = lane.Mapping.MatchKey.load(std::memory_order_acquire);
		exported.TargetParameterIndex = lane.Mapping.TargetParameterIndex;
		exported.TargetPlugin = lane.Mapping.TargetPlugin;
		exported.SavedTarget = lane.Mapping.SavedTarget;
		const auto points = lane.PublishedPoints.load();
		exported.PointCount = points ? points->PointCount : 0u;
		if (exported.PointCount > exported.Points.size()) return false;
		if (points) std::copy_n(points->Points.begin(), exported.PointCount, exported.Points.begin());
	}

	return true;
}

bool MidiLoop::RestoreFromExport(const ExportState& state)
{
	OwnerPublicationGuard publication(*this);
	if (_preparedGridActivated.load(std::memory_order_seq_cst))
		CompletePreparedQuantisationOnOwner();
	if (state.LoopLengthSamps == 0u || state.EventCount > _events.size())
		return false;
	for (std::size_t i = 0u; i < state.EventCount; ++i)
	{
		if (state.Events[i].sampleOffset >= state.LoopLengthSamps)
			return false;
	}

	for (const auto& laneState : state.AutomationLanes)
	{
		if (laneState.PointCount > AutomationLane::MaxPoints)
			return false;
		const auto matchKey = laneState.MatchKey;
		const auto isEditor = matchKey == AutomationMapping::MakeEditorMatchKey();
		const auto isCc = (matchKey & (1u << 16)) != 0u
			&& (matchKey & ~0x1ffffu) == 0u
			&& ((matchKey >> 8) & 0xffu) < 16u
			&& (matchKey & 0xffu) < 128u;
		if (matchKey != AutomationMapping::kInactive && !isEditor && !isCc)
			return false;
		for (std::size_t point = 0u; point < laneState.PointCount; ++point)
		{
			const auto [frac, value] = laneState.Points[point];
			if (!std::isfinite(frac) || !std::isfinite(value) || frac < 0.0f || frac > 1.0f)
				return false;
			if (point > 0u && laneState.Points[point - 1u].first > frac)
				return false;
		}
	}
	std::array<std::shared_ptr<const AutomationLane::PointSet>, MaxAutomationLanes> restoredPoints{};
	try
	{
		for (std::size_t laneIdx = 0u; laneIdx < MaxAutomationLanes; ++laneIdx)
		{
			const auto& imported = state.AutomationLanes[laneIdx];
			if (imported.PointCount == 0u) continue;
			auto points = std::make_shared<AutomationLane::PointSet>();
			points->PointCount = imported.PointCount;
			std::copy_n(imported.Points.begin(), imported.PointCount, points->Points.begin());
			restoredPoints[laneIdx] = std::move(points);
		}
	}
	catch (const std::bad_alloc&) { return false; }
	const auto activated = _preparedGridActivated.load(std::memory_order_seq_cst);
	const auto& inherited = activated ? _preparedOwnerInheritedQuantisation : _inheritedQuantisation;
	const auto& forced = activated ? _preparedOwnerForcedQuantisationEnabled : _forcedQuantisationEnabled;
	auto restoredQuantisation = ResolveQuantisation(inherited, state.LoopQuantisation);
	if (forced) restoredQuantisation.Enabled = *forced;
	if (!PublishCompletedEvents(state.Events.data(), state.EventCount,
		state.LoopLengthSamps, _revision + 1u, restoredQuantisation,
		activated ? _preparedOwnerTransportStartSamps : _quantisationTransportStartSamps,
		true, false, true))
		return false;

	_loopQuantisationOverride = state.LoopQuantisation;
	_quantisation = restoredQuantisation;
	_eventCount = state.EventCount;
	for (std::size_t i = 0u; i < _eventCount; ++i)
		_events[i] = state.Events[i];
	_loopLengthSamps = state.LoopLengthSamps;
	_automationGlobalSampleOrigin = state.AutomationGlobalSampleOrigin;
	_dropped = 0u;
	_state = MidiLoopState::Playing;

	for (std::size_t laneIdx = 0u; laneIdx < MaxAutomationLanes; ++laneIdx)
	{
		auto& lane = _lanes[laneIdx];
		const auto& imported = state.AutomationLanes[laneIdx];
		lane.Mapping.TargetPlugin = nullptr;
		lane.Mapping.SavedTarget = imported.SavedTarget;
		lane.Mapping.TargetParameterIndex = imported.TargetParameterIndex;
		lane.Mapping.MatchKey.store(imported.MatchKey, std::memory_order_relaxed);
		lane.PublishedPoints.store(std::move(restoredPoints[laneIdx]));
	}

	++_revision;
	_completedLengthForEditor.store(state.LoopLengthSamps, std::memory_order_release);
	return true;
}

bool MidiLoop::BindAutomationLaneTarget(std::size_t laneIdx,
	vst::IVstPlugin* plugin, const std::string& identity)
{
	if (laneIdx >= MaxAutomationLanes || !plugin || !_lanes[laneIdx].Mapping.IsActive())
		return false;

	if (_lanes[laneIdx].Mapping.TargetPlugin != plugin && !_lanes[laneIdx].ResolvedTarget.expired())
		_lanes[laneIdx].Rebound = true;
	_lanes[laneIdx].Mapping.TargetPlugin = plugin;
	_lanes[laneIdx].Mapping.SavedTarget.PluginId = identity;
	return true;
}

bool MidiLoop::TryGetEvent(std::size_t index, MidiEvent& ev) const noexcept
{
	const auto* snapshot = AcquirePlaybackSnapshot();
	if (snapshot)
	{
		const bool found = index < snapshot->EventCount;
		if (found) ev = snapshot->Raw[index];
		ReleasePlaybackSnapshot();
		return found;
	}
	if (index >= _eventCount) return false;
	ev = _events[index];
	return true;
}

bool MidiLoop::TryGetPlaybackEvent(std::size_t index, MidiEvent& ev) const noexcept
{
	const auto* snapshot = AcquireEffectiveSnapshot();
	if (snapshot)
	{
		const bool found = index < (snapshot->PlaybackViewActive ? snapshot->PlaybackEventCount : snapshot->EventCount);
		if (found) ev = snapshot->PlaybackViewActive ? snapshot->Quantised[index] : snapshot->Raw[index];
		ReleasePlaybackSnapshot();
		return found;
	}
	return TryGetEvent(index, ev);
}

std::vector<MidiEvent> MidiLoop::ProjectPlaybackEvents() const
{
	std::vector<MidiEvent> events;
	events.reserve(2 * DefaultCapacity + 2 * TotalNoteSlots);
	const auto* snapshot = AcquireEffectiveSnapshot();
	if (!snapshot) throw std::runtime_error("MIDI playback is not ready for export");
	const bool active = snapshot->PlaybackViewActive;
	const auto count = active ? snapshot->PlaybackEventCount : snapshot->EventCount;
	const auto& kinds = active ? snapshot->QuantisedUnmatchedStarts : snapshot->RawUnmatchedStarts;
	auto state = active ? snapshot->QuantisedChaseHead : snapshot->RawChaseHead;
	const auto length = snapshot->LoopLengthSamps;
	for (std::size_t slot = 0; slot < TotalNoteSlots; ++slot)
		if (state.Held.test(slot))
			events.push_back(MidiEvent::MakeNoteOn(0, static_cast<std::uint8_t>(slot / 128),
				static_cast<std::uint8_t>(slot % 128), state.Velocity[slot]));
	for (std::size_t i = 0; i < count; ++i)
	{
		const auto& ev = active ? snapshot->Quantised[i] : snapshot->Raw[i];
		// Hidden merge endpoints and quantised recording tails are not played.
		if (ev.sampleOffset >= length) continue;
		const auto root = active ? snapshot->QuantisedContinuationRoots[i] : std::uint16_t{};
		const auto owner = active ? snapshot->PlaybackOwners[i] : snapshot->RawOwners[i];
		const auto slot = NoteSlot(ev.Channel(), ev.data1);
		if (ev.IsNoteOn() && ShouldSuppressContinuedAttack(state.Continuing.test(slot),
			state.MergedContinuing.test(slot), kinds[i], state.ContinuationRoot[slot], root)) continue;
		if (ev.IsNoteOff() && (!state.Held.test(slot) || (state.Owner[slot] != owner
			&& !(owner && snapshot->Owners[owner].Ambiguous)))) continue;
		events.push_back(ev);
		AdvanceChaseState(state, ev, kinds[i], root, owner);
	}
	ReleasePlaybackSnapshot();
	for (std::size_t slot = 0; slot < TotalNoteSlots; ++slot)
		if (state.Held.test(slot))
			events.push_back(MidiEvent::MakeNoteOff(length, static_cast<std::uint8_t>(slot / 128),
				static_cast<std::uint8_t>(slot % 128)));
	return events;
}

bool MidiLoop::SnapshotForEdit(EditState& state) const noexcept
{
	const auto* snapshot = AcquirePlaybackSnapshot();
	if (!snapshot) return false;
	state.EventCount = snapshot->EventCount;
	state.LoopLengthSamps = snapshot->LoopLengthSamps;
	state.SeamMergeWindowSamps = snapshot->SeamMergeWindowSamps;
	state.Revision = snapshot->Revision;
	state.SourceRevision = snapshot->SourceRevision;
	state.Quantisation = snapshot->Quantisation;
	state.QuantisationTransportStartSamps = snapshot->QuantisationTransportStartSamps;
	std::copy_n(snapshot->Raw.begin(), snapshot->EventCount, state.Events.begin());
	state.Tokens.fill(0u);
	std::copy_n(snapshot->Tokens.begin(), snapshot->EventCount, state.Tokens.begin());
	ReleasePlaybackSnapshot();
	return true;
}

bool MidiLoop::PublishEdit(const EditState& state, EditState* accepted, std::uint64_t* acceptedRevision) noexcept
{
	OwnerPublicationGuard publication(*this);
	if (_preparedGridActivated.load(std::memory_order_seq_cst))
		CompletePreparedQuantisationOnOwner();
	if (_state != MidiLoopState::Playing
		|| state.SourceRevision != _sourceRevision
		|| state.LoopLengthSamps != _loopLengthSamps || state.LoopLengthSamps == 0u
		|| state.Quantisation != _quantisation
		|| state.QuantisationTransportStartSamps != _quantisationTransportStartSamps
		|| state.EventCount > DefaultCapacity) return false;
	const auto* previous = AcquirePlaybackSnapshot();
	if (!previous || previous->Revision != state.Revision || previous->SourceRevision != state.SourceRevision
		|| previous->Quantisation != state.Quantisation || previous->QuantisationTransportStartSamps != state.QuantisationTransportStartSamps)
	{
		if (previous) ReleasePlaybackSnapshot();
		return false;
	}
	std::array<MidiEvent, DefaultCapacity> priorEvents{};
	const auto priorCount = previous->EventCount;
	std::copy_n(previous->Raw.begin(), priorCount, priorEvents.begin());
	// Non-note events belong to capture/automation and are never changed by an
	// editor gesture. Compare their complete ordered subsequence before publish.
	std::size_t oldNonNote = 0u;
	std::size_t newNonNote = 0u;
	for (;;)
	{
		while (oldNonNote < previous->EventCount &&
			(previous->Raw[oldNonNote].IsNoteOn() || previous->Raw[oldNonNote].IsNoteOff())) ++oldNonNote;
		while (newNonNote < state.EventCount &&
			(state.Events[newNonNote].IsNoteOn() || state.Events[newNonNote].IsNoteOff())) ++newNonNote;
		if (oldNonNote == previous->EventCount || newNonNote == state.EventCount) break;
		const auto& oldEvent = previous->Raw[oldNonNote++];
		const auto& newEvent = state.Events[newNonNote++];
		if (oldEvent.sampleOffset != newEvent.sampleOffset || oldEvent.status != newEvent.status
			|| oldEvent.data1 != newEvent.data1 || oldEvent.data2 != newEvent.data2 || oldEvent.flags != newEvent.flags)
		{
			ReleasePlaybackSnapshot();
			return false;
		}
	}
	const bool nonNoteCountMatches = oldNonNote == previous->EventCount && newNonNote == state.EventCount;
	ReleasePlaybackSnapshot();
	if (!nonNoteCountMatches) return false;
	// Finalised capture may retain a suffix beyond the snapped playable length.
	// It is invisible to playback/export but must survive an unrelated edit.
	std::size_t priorTail = 0u;
	while (priorTail < priorCount && priorEvents[priorTail].sampleOffset < state.LoopLengthSamps)
		++priorTail;
	std::size_t newTail = 0u;
	while (newTail < state.EventCount && state.Events[newTail].sampleOffset < state.LoopLengthSamps)
		++newTail;
	if (priorCount - priorTail != state.EventCount - newTail) return false;
	for (std::size_t i = 0u; i < priorCount - priorTail; ++i)
	{
		const auto& a = priorEvents[priorTail + i];
		const auto& b = state.Events[newTail + i];
		if (a.sampleOffset != b.sampleOffset || a.status != b.status
			|| a.data1 != b.data1 || a.data2 != b.data2 || a.flags != b.flags) return false;
	}
	std::array<std::uint32_t, MidiEvent::PairingSlotCount> activeStart{};
	std::bitset<MidiEvent::PairingSlotCount> active;
	std::bitset<MidiEvent::PairingSlotCount> invalidSlots;
	std::array<std::uint16_t, MidiEvent::PairingSlotCount> crossingReleases{};
	std::uint32_t previousOffset = 0u;
	int previousPriority = -1;
	for (std::size_t i = 0u; i < state.EventCount; ++i)
	{
		const auto& event = state.Events[i];
		if (event.sampleOffset >= state.LoopLengthSamps) break;
		const int priority = event.IsNoteOff() ? 0 : (event.IsNoteOn() ? 2 : 1);
		if (i > 0u && (event.sampleOffset < previousOffset
			|| (event.sampleOffset == previousOffset && !event.IsControlChange() && priority < previousPriority))) return false;
		previousOffset = event.sampleOffset;
		previousPriority = event.IsControlChange() ? -1 : priority;
		if (!event.IsNoteOn() && !event.IsNoteOff()) continue;
		if (event.data1 >= 128u) return false;
		const auto slot = event.PairingSlot();
		if (event.flags & TriggerSeamEndpoint)
		{
			// Circular pairs have their release before their attack in sorted
			// loop-local order; validate independently of ordinary source pairs.
			if (event.IsNoteOff()) ++crossingReleases[slot];
			else if (crossingReleases[slot] != 0u) --crossingReleases[slot];
			else invalidSlots.set(slot);
			continue;
		}
		if (event.IsNoteOn())
		{
			if (active.test(slot)) invalidSlots.set(slot);
			active.set(slot);
			activeStart[slot] = event.sampleOffset;
		}
		else
		{
			if (!active.test(slot) || event.sampleOffset <= activeStart[slot]) invalidSlots.set(slot);
			active.reset(slot);
		}
	}
	// An unmatched NoteOn legitimately lasts to the loop seam, where playback
	// emits a synthetic off. Existing malformed overlap on an untouched slot
	// must not prevent a separate note from being edited.
	for (std::size_t slot = 0u; slot < MidiEvent::PairingSlotCount; ++slot)
	{
		if (crossingReleases[slot] != 0u) invalidSlots.set(slot);
		if (!invalidSlots.test(slot)) continue;
		std::size_t oldIndex = 0u;
		std::size_t newIndex = 0u;
		for (;;)
		{
			while (oldIndex < priorCount &&
				(!priorEvents[oldIndex].IsNoteOn() && !priorEvents[oldIndex].IsNoteOff()
					|| priorEvents[oldIndex].PairingSlot() != slot)) ++oldIndex;
			while (newIndex < state.EventCount &&
				(!state.Events[newIndex].IsNoteOn() && !state.Events[newIndex].IsNoteOff()
					|| state.Events[newIndex].PairingSlot() != slot)) ++newIndex;
			if (oldIndex == priorCount || newIndex == state.EventCount) break;
			const auto& oldEvent = priorEvents[oldIndex++];
			const auto& newEvent = state.Events[newIndex++];
			if (oldEvent.sampleOffset != newEvent.sampleOffset || oldEvent.status != newEvent.status
				|| oldEvent.data1 != newEvent.data1 || oldEvent.data2 != newEvent.data2 || oldEvent.flags != newEvent.flags) return false;
		}
		if (oldIndex != priorCount || newIndex != state.EventCount) return false;
	}
	if (!PublishCompletedEvents(state.Events.data(), state.EventCount,
		state.LoopLengthSamps, _revision + 1u,
		_preparedGridActivated.load(std::memory_order_seq_cst)
			? _preparedOwnerQuantisation : _quantisation,
		_preparedGridActivated.load(std::memory_order_seq_cst)
			? _preparedOwnerTransportStartSamps : _quantisationTransportStartSamps,
		true, false, true, PublicationKind::EditorEdit, &state.Tokens)) return false;
	std::copy_n(state.Events.begin(), state.EventCount, _events.begin());
	_eventCount = state.EventCount;
	++_revision;
	if (acceptedRevision) *acceptedRevision = _revision;
	if (accepted)
	{
		*accepted = state;
		const auto* published = _playbackSnapshot.load(std::memory_order_seq_cst);
		std::copy_n(published->Tokens.begin(), state.EventCount, accepted->Tokens.begin());
		accepted->Revision = _revision; accepted->SourceRevision = _sourceRevision;
	}
	return true;
}

const MidiLoop::PlaybackSnapshot* MidiLoop::AcquirePlaybackSnapshot() const noexcept
{
	_playbackReaders.fetch_add(1u, std::memory_order_seq_cst);
	const auto* snapshot = _playbackSnapshot.load(std::memory_order_seq_cst);
	if (!snapshot) ReleasePlaybackSnapshot();
	return snapshot;
}

void MidiLoop::ReleasePlaybackSnapshot() const noexcept
{
	_playbackReaders.fetch_sub(1u, std::memory_order_seq_cst);
}

bool MidiLoop::IsQuantisationActive() const noexcept
{
	const auto* snapshot = AcquirePlaybackSnapshot();
	if (!snapshot) return false;
	const bool active = snapshot->QuantisationActive;
	ReleasePlaybackSnapshot();
	return active;
}

std::bitset<MidiLoop::TotalNoteSlots> MidiLoop::HeldNotes() const noexcept
{
	std::bitset<TotalNoteSlots> result;
	for (std::size_t slot = 0u; slot < TotalNoteSlots; ++slot)
		if (_heldPublished[slot].load(std::memory_order_seq_cst) != 0u)
			result.set(slot);
	return result;
}

std::size_t MidiLoop::EventCount() const noexcept
{
	const auto* snapshot = AcquirePlaybackSnapshot();
	if (!snapshot) return _eventCount;
	const auto count = snapshot->EventCount;
	ReleasePlaybackSnapshot();
	return count;
}

std::uint32_t MidiLoop::LoopLengthSamps() const noexcept
{
	const auto* snapshot = AcquirePlaybackSnapshot();
	if (!snapshot) return _loopLengthSamps;
	const auto length = snapshot->LoopLengthSamps;
	ReleasePlaybackSnapshot();
	return length;
}

std::uint64_t MidiLoop::Revision() const noexcept
{
	const auto* snapshot = AcquirePlaybackSnapshot();
	if (!snapshot) return _revision;
	const auto revision = snapshot->Revision;
	ReleasePlaybackSnapshot();
	return revision;
}

std::optional<MidiLoop::PlaybackPublication> MidiLoop::PublishedStateAtAudioBoundary() const noexcept
{
	const auto* snapshot = AcquirePlaybackSnapshot();
	if (!snapshot) return std::nullopt;
	const PlaybackPublication state{snapshot->Revision, snapshot->RecoveryEpoch};
	ReleasePlaybackSnapshot();
	return state;
}

bool MidiLoop::ReconcileQueuedVoice(MidiVoiceEvent& voice, MidiEvent& event, std::int32_t& endpointDelta) const noexcept
{
	endpointDelta = 0;
	const auto* snapshot = AcquireDeliveryImage();
	if (!snapshot) return false;
	const auto found = std::lower_bound(snapshot->Voices.begin(), snapshot->Voices.end(), voice.Token,
		[&](const SourceVoice& candidate, std::uint64_t token) noexcept { return snapshot->Tokens[candidate.SourceOn] < token; });
	bool valid = found != snapshot->Voices.end() && snapshot->Tokens[found->SourceOn] == voice.Token
		&& !found->Ambiguous && found->Channel == event.Channel() && found->Pitch == event.data1
		&& voice.LoopLength == snapshot->LoopLengthSamps && found->Owner != 0u;
	if (valid)
	{
		const auto& latest = snapshot->Owners[found->Owner];
		if (event.IsNoteOn()) valid = latest.Start == voice.Start;
		else
		{
			// Choose the same circular occurrence by greatest interval overlap. A queued
			// short note can already be behind the source cursor: cursor coverage is not admission.
			auto bestOverlap = std::int64_t{0};
			auto bestShift = std::int64_t{0};
			for (auto cycle = -1; cycle <= 1; ++cycle)
			{
				const auto shift = static_cast<std::int64_t>(latest.Start) - voice.Start
					+ static_cast<std::int64_t>(cycle) * voice.LoopLength;
				const auto overlap = std::min<std::int64_t>(voice.Duration, shift + latest.Duration)
					- std::max<std::int64_t>(0, shift);
				if (overlap > bestOverlap) { bestOverlap = overlap; bestShift = shift; }
			}
			valid = bestOverlap > 0;
			if (valid)
			{
				endpointDelta = static_cast<std::int32_t>(bestShift + latest.Duration - voice.Duration);
				event.data2 = latest.ReleaseVelocity;
			}
		}
		if (valid) { voice.Start = latest.Start; voice.Duration = latest.Duration; }
	}
	ReleasePlaybackSnapshot();
	return valid;
}

void MidiLoop::AttachModel(std::shared_ptr<graphics::MidiModel> model) noexcept
{
	auto publishedModel = std::move(model);
	if (publishedModel)
		publishedModel->SetAutomationSource(this);
	_model.store(std::move(publishedModel), std::memory_order_release);
	_modelRevision = 0u;
	_modelLengthSamps = 0u;
}

std::shared_ptr<graphics::MidiModel> MidiLoop::Model() const noexcept
{
	return _model.load(std::memory_order_acquire);
}

bool MidiLoop::UpdateModelFromEvents(std::uint32_t displayLengthSamps, bool force)
{
	return BuildModelFromEvents(displayLengthSamps, force, false);
}

bool MidiLoop::QueueModelUpdateFromEvents(std::uint32_t displayLengthSamps, bool force)
{
	return BuildModelFromEvents(displayLengthSamps, force, true);
}

bool MidiLoop::BuildModelFromEvents(std::uint32_t displayLengthSamps, bool force, bool queueUpdate)
{
	auto model = Model();
	if (!model)
		return false;

	const auto modelLength = (MidiLoopState::Playing == _state && _loopLengthSamps > 0u) ?
		_loopLengthSamps :
		displayLengthSamps;
	auto effectiveLength = (modelLength > 0u) ? modelLength : _loopLengthSamps;
	if (0u == effectiveLength && _eventCount > 0u)
	{
		// If loop length is not yet resolved (for example during arming/transition
		// windows), derive a temporary display span from recorded events so notes
		// remain visible instead of disappearing.
		const auto* snapshot = AcquirePlaybackSnapshot();
		const MidiEvent* eventSource = snapshot ?
			(snapshot->PlaybackViewActive ? snapshot->Quantised.data() : snapshot->Raw.data()) : _events.data();
		std::uint32_t maxOffset = 0u;
		for (std::size_t i = 0; i < (snapshot ? snapshot->EventCount : _eventCount); ++i)
			if (eventSource[i].sampleOffset > maxOffset)
				maxOffset = eventSource[i].sampleOffset;
		if (snapshot) ReleasePlaybackSnapshot();

		constexpr std::uint32_t MaxUint32 = 0xFFFFFFFFu;
		effectiveLength = (maxOffset < MaxUint32) ? (maxOffset + 1u) : maxOffset;
	}
	const auto lengthDelta = (_modelLengthSamps > effectiveLength) ?
		(_modelLengthSamps - effectiveLength) :
		(effectiveLength - _modelLengthSamps);
	const auto revisionChanged = _modelRevision != _revision;

	if (!force)
	{
		// The shared picker ring belongs to the first stream, which may stay
		// silent while another channel records. Its geometry still follows time.
		if (!revisionChanged && 0u == _eventCount && MidiLoopState::Recording != _state)
			return false;

		if (!revisionChanged)
		{
			if (effectiveLength == _modelLengthSamps)
				return false;

			if (MidiLoopState::Recording != _state || lengthDelta < MidiModelUpdateIntervalSamps)
				return false;
		}
		else if (MidiLoopState::Recording == _state && lengthDelta < MidiModelUpdateIntervalSamps)
		{
			// During recording, throttle model rebuilds so we don't rescan
			// all events on every incoming MIDI event (avoids O(N²) cost).
			return false;
		}
	}

	// Visualisation must reflect what playback emits, so use the same published
	// immutable quantised buffer that the audio thread reads from.
	const auto* snapshot = AcquirePlaybackSnapshot();
	const MidiEvent* eventSource = snapshot ?
		(snapshot->PlaybackViewActive ? snapshot->Quantised.data() : snapshot->Raw.data()) : _events.data();
	std::vector<MidiNote> spans;
	if (snapshot)
		for (const auto& projected : snapshot->Notes) spans.push_back(projected.Note);
	else spans = MidiNote::ExtractSpans(eventSource, _eventCount, effectiveLength);
	if (snapshot) ReleasePlaybackSnapshot();
	if (queueUpdate && !force)
		model->QueueModelUpdate(spans, effectiveLength);
	else
		model->UpdateModel(spans, effectiveLength);
	_modelRevision = _revision;
	_modelLengthSamps = effectiveLength;

	return true;
}

void MidiLoop::FlushPlaybackHeldNotes(std::uint32_t atGlobalSample, IMidiSink& sink) noexcept
{
	RetryPendingReleases(atGlobalSample, sink);
	FlushHeldNotes(atGlobalSample, sink);
	_heldFlushRequested.exchange(false, std::memory_order_seq_cst);
}

void MidiLoop::ReadBlock(std::uint32_t globalSample,
                         std::uint32_t numSamples,
                         IMidiSink& sink) noexcept
{
	if (numSamples > 0u) RetryPendingReleases(globalSample, sink);
	const auto* snapshot = AcquireDeliveryImage();
	if (!snapshot || 0u == snapshot->LoopLengthSamps || 0u == numSamples)
	{
		if (numSamples > 0u)
		{
			FlushHeldNotes(globalSample, sink);
			_heldFlushRequested.exchange(false, std::memory_order_seq_cst);
		}
		if (snapshot) ReleasePlaybackSnapshot();
		return;
	}
	const auto loopLength = snapshot->LoopLengthSamps;
	if (snapshot->SafeSpan && numSamples > snapshot->SafeSpan)
	{
		_arpRateOverflow.store(true);
		FlushHeldNotes(globalSample, sink);
		_relocationChaseRequested = true;
		ReleasePlaybackSnapshot();
		return;
	}
	_arpRateOverflow.store(false);
	if (_callbackRevision != snapshot->Revision)
	{
		if (_callbackRecoveryEpoch != snapshot->RecoveryEpoch)
		{
			// A dry edit can supersede a bypass before either reaches this reader.
			_chaseArpTransition = _callbackArp || snapshot->IsArpView;
			if (_chaseArpTransition) _relocationChaseRequested = true;
			else FlushHeldNotes(globalSample, sink);
		}
		else ReconcileHeldVoices(globalSample, *snapshot, sink);
		_callbackArp = snapshot->IsArpView;
		_callbackRecoveryEpoch = snapshot->RecoveryEpoch;
		_callbackRevision = snapshot->Revision;
	}
	const bool restoreControllers = _relocationChaseRequested && _chaseArpTransition;
	if (_relocationChaseRequested)
	{
		FlushHeldNotes(globalSample, sink);
		if (_held.any() || _pendingReleases.any() || _sustainHeld.any() || _pendingSustainReleases.any())
		{
			ReleasePlaybackSnapshot();
			return; // Retry before reconstructing a new voice.
		}
		_heldFlushRequested.exchange(false, std::memory_order_seq_cst);
		_chasedTails.reset();
		if (restoreControllers && !ChaseControllers(globalSample, *snapshot, sink))
		{
			ReleasePlaybackSnapshot();
			return; // No destination accepted the controller. Retry before any attack.
		}
		_relocationChaseRetry = !ChaseAtCursor(globalSample, *snapshot, sink);
		_relocationChaseRequested = false;
		_pedalChaseNeeded = false;
	}
	else if (_relocationChaseRetry)
	{
		_relocationChaseRetry = !ChaseAtCursor(globalSample, *snapshot, sink);
	}

	if (_pedalChaseNeeded && _pendingSustainReleases.none())
	{
		const auto& head = snapshot->PlaybackViewActive ? snapshot->QuantisedChaseHead : snapshot->RawChaseHead;
		_pedalChaseNeeded = head.HasPedal && !ChaseAtCursor(globalSample, *snapshot, sink, nullptr, true);
	}

	std::uint32_t remaining = numSamples;
	std::uint32_t cursor = globalSample;
	// Bound repeated short-loop scans independently of source speed. Recovery
	// retains failed releases for the existing retry path instead of stranding
	// notes after an event-dense block exceeds the prepared callback budget.
	std::size_t eventWork = 4u * DefaultCapacity;
	unsigned int wrapsRemaining = 256u;
	const auto eventCount = snapshot->PlaybackViewActive ? snapshot->PlaybackEventCount : snapshot->EventCount;

	while (remaining > 0u)
	{
		if (eventCount > eventWork || wrapsRemaining-- == 0u)
		{
			FlushHeldNotes(cursor, sink);
			break;
		}
		eventWork -= eventCount;
		const std::uint32_t loopOffset =
			static_cast<std::uint32_t>(cursor % loopLength);
		const std::uint32_t roomInLoop = loopLength - loopOffset;
		const std::uint32_t segment = (remaining < roomInLoop) ? remaining : roomInLoop;

		// Also handle a previous block ending exactly at the seam.
		// Only paired held notes are released; continuations survive both paths.
		if (loopOffset == 0u)
			FlushHeldNotes(cursor, sink, HeldFlushPolicy::Seam);

		// Rack ownership may publish after the first seam of an accepted take.
		// Reconstruct the transferred route at its first available cursor.
		bool restoredRoute = false;
		std::bitset<16> restoredPedals;
		if (remaining == numSamples && sink.BeginRouteChase())
		{
			restoredRoute = !restoreControllers && (snapshot->IsArpView || _chaseArpTransition);
			if (restoredRoute) ChaseControllers(cursor, *snapshot, sink);
			ChaseAtCursor(cursor, *snapshot, sink, &restoredPedals);
			sink.FinishRouteChase();
		}

		// globalBase is the absolute sample corresponding to loopOffset.
		const std::uint32_t globalBase = cursor - loopOffset;
		EmitEventsInRange(loopOffset, loopOffset + segment, globalBase, *snapshot, sink,
			restoreControllers && remaining == numSamples, restoredRoute, restoredPedals);

		const bool wraps = (segment == roomInLoop) && (remaining > roomInLoop);
		if (wraps)
		{
			// Wrap boundary: flush held notes at the exact wrap sample.
			const std::uint32_t wrapSample = globalBase + loopLength;
			FlushHeldNotes(wrapSample, sink, HeldFlushPolicy::Seam);
		}

		cursor += segment;
		remaining -= segment;
	}
	if (_heldFlushRequested.exchange(false, std::memory_order_seq_cst))
		FlushHeldNotes(cursor - 1u, sink);
	ReleasePlaybackSnapshot();
}

void MidiLoop::ReconcileHeldVoices(std::uint32_t sample, const PlaybackSnapshot& snapshot, IMidiSink& sink) noexcept
{
	// Fixed bounds: at most 4096 source attacks, then 2048 output slots.
	_reconcileOwner.fill(0u); _reconcileVelocity.fill(0u);
	constexpr auto Ambiguous = static_cast<std::uint16_t>(DefaultCapacity + 1u);
	const auto offset = sample % snapshot.LoopLengthSamps;
	for (const auto& voice : snapshot.Voices)
	{
		const auto slot = NoteSlot(voice.Channel, voice.Pitch);
		if (!_held.test(slot) || _pendingReleases.test(slot) || _heldToken[slot] != snapshot.Tokens[voice.SourceOn]) continue;
		const auto& owner = snapshot.Owners[voice.Owner];
		_reconcileVelocity[slot] = owner.ReleaseVelocity;
		const auto phase = (static_cast<std::uint64_t>(offset) + snapshot.LoopLengthSamps - owner.Start) % snapshot.LoopLengthSamps;
		if (voice.Ambiguous || _reconcileOwner[slot]) _reconcileOwner[slot] = Ambiguous;
		else if (phase < owner.Duration) _reconcileOwner[slot] = voice.Owner;
	}
	for (std::size_t slot = 0u; slot < TotalNoteSlots; ++slot)
	{
		if (!_held.test(slot) || _pendingReleases.test(slot)) continue;
		const auto owner = _reconcileOwner[slot];
		if (owner != 0u && owner != Ambiguous)
		{
			const auto& description = snapshot.Owners[owner];
			const auto kind = snapshot.PlaybackViewActive ? description.PlaybackKind : description.RawKind;
			_heldOwner[slot] = owner;
			_continuing.set(slot, kind == NaturalContinuation || kind == MergedContinuation);
			_mergedContinuing.set(slot, kind == MergedContinuation);
			_continuationRoot[slot] = snapshot.PlaybackViewActive ? owner : 0u;
			continue;
		}
		const auto off = MidiEvent::MakeNoteOff(sample, static_cast<std::uint8_t>(slot / 128u), static_cast<std::uint8_t>(slot % 128u), _reconcileVelocity[slot]);
		if (!sink.TryOnEvent(off)) { _pendingReleaseVelocity[slot] = off.data2; _pendingReleases.set(slot); continue; }
		_held.reset(slot); _continuing.reset(slot); _mergedContinuing.reset(slot);
		_heldToken[slot] = 0u; _heldOwner[slot] = 0u;
		_heldPublished[slot].store(0u, std::memory_order_seq_cst);
	}
}

void MidiLoop::EmitEventsInRange(std::uint32_t lo,
                                 std::uint32_t hi,
                                 std::uint32_t globalBase,
								 const PlaybackSnapshot& snapshot,
                                 IMidiSink& sink, bool restoredCursor, bool restoredRoute, std::bitset<16> restoredPedals) noexcept
{
	const MidiEvent* events = snapshot.PlaybackViewActive ? snapshot.Quantised.data() : snapshot.Raw.data();

	const auto& unmatchedStarts = snapshot.PlaybackViewActive ?
		snapshot.QuantisedUnmatchedStarts : snapshot.RawUnmatchedStarts;

	// Linear scan: small N expected, and storage is contiguous.
	for (std::size_t i = 0; i < (snapshot.PlaybackViewActive ? snapshot.PlaybackEventCount : snapshot.EventCount); ++i)
	{
		const MidiEvent& src = events[i];
		const std::uint32_t off = src.sampleOffset;
		if (off >= snapshot.LoopLengthSamps)
			continue;
		if (off < lo || off >= hi)
			continue;

		if (restoredCursor && off == lo && ControllerSlot(src) != TotalNoteSlots) continue;
		const auto slot = NoteSlot(src.Channel(), src.data1);
		// A circular release may precede its first attack on initial playback.
		const auto owner = snapshot.PlaybackViewActive ? snapshot.PlaybackOwners[i] : snapshot.RawOwners[i];
		// Legacy overlapping attacks use authored FIFO releases even when a later
		// accepted attack owns the slot. Unique pairs retain articulation protection.
		const bool ambiguousRelease = owner && snapshot.Owners[owner].Ambiguous;
		if (src.IsNoteOff() && (!_held.test(slot) || _pendingReleases.test(slot)
			|| (owner != _heldOwner[slot] && !ambiguousRelease))) continue;
		if (src.IsNoteOn() && (ShouldSuppressContinuedAttack(_continuing.test(slot),
			_mergedContinuing.test(slot), unmatchedStarts[i], _continuationRoot[slot],
			snapshot.PlaybackViewActive ? snapshot.QuantisedContinuationRoots[i] : 0u) || _pendingReleases.test(slot)))
			continue;

		// A fanout release may still be retrying one destination after another
		// accepted it. Do not establish a new pedal owner ahead of that release.
		if (src.MessageType() == 0xb0u && src.data1 == 64u && src.data2 >= 64u
			&& _pendingSustainReleases.test(src.Channel())) continue;

		MidiEvent out = src;
		out.sampleOffset = globalBase + off;
		MidiVoiceEvent provenance;
		if (owner && (src.IsNoteOn() || src.IsNoteOff()))
		{
			const auto& description = snapshot.Owners[owner];
			provenance = {snapshot.Tokens[description.SourceOn], description.Start, description.Duration, snapshot.LoopLengthSamps};
		}
		provenance.PreserveControllerOrder = snapshot.HasControllers;
		provenance.RestoredAtCursor = restoredRoute && off == lo && ControllerSlot(src) != TotalNoteSlots;
		if (off == lo && src.IsSustain() && restoredPedals[src.Channel()])
		{
			provenance.RestoredAtCursor = true;
			restoredPedals.reset(src.Channel());
		}
		// A standalone low CC64 is a value for the current route. A lift
		// after a press is also a release for the original routes only.
		provenance.PairedPedalRelease = src.IsSustain() && src.data2 < 64u && _sustainHeld.test(src.Channel());
		provenance.OrderedRelease = snapshot.IsArpView && out.IsNoteOff();
		if (!sink.TryOnVoiceEvent(out, provenance))
		{
			if (src.MessageType() == 0xb0u && src.data1 == 64u && src.data2 < 64u && _sustainHeld.test(src.Channel()))
			{
				_pendingPedalValue[src.Channel()] = src.data2;
				_pendingSustainReleases.set(src.Channel());
			}
			if (src.IsNoteOff() && _held.test(slot))
			{
				_pendingReleaseVelocity[slot] = src.data2;
				_pendingReleases.set(slot);
			}
			continue;
		}

		if (src.MessageType() == 0xb0u && src.data1 == 64u)
		{
			_sustainHeld.set(src.Channel(), src.data2 >= 64u);
			if (src.data2 < 64u) _pendingSustainReleases.reset(src.Channel());
		}
		// Track only notes delivered to an output for wrap flushing.
		if (src.IsNoteOn())
		{
			_held.set(slot);
			_heldOwner[slot] = owner;
			_heldToken[slot] = owner ? snapshot.Tokens[snapshot.Owners[owner].SourceOn] : 0u;
			_continuing.set(slot, unmatchedStarts[i] == NaturalContinuation || unmatchedStarts[i] == MergedContinuation);
			_mergedContinuing.set(slot, unmatchedStarts[i] == MergedContinuation);
			_continuationRoot[slot] = snapshot.PlaybackViewActive ? snapshot.QuantisedContinuationRoots[i] : 0u;
			_heldPublished[slot].store(1u, std::memory_order_seq_cst);
		}
		else if (src.IsNoteOff())
		{
			_held.reset(slot);
			_continuing.reset(slot);
			_mergedContinuing.reset(slot);
			_pendingReleases.reset(slot);
			_heldPublished[NoteSlot(src.Channel(), src.data1)].store(0u, std::memory_order_seq_cst);
		}
	}
}

void MidiLoop::RetryPendingReleases(std::uint32_t atGlobalSample, IMidiSink& sink) noexcept
{
	for (auto channel = 0u; channel < 16u; ++channel)
		if (_pendingSustainReleases.test(channel) && sink.TryOnVoiceEvent(
			{atGlobalSample, static_cast<std::uint8_t>(0xb0u | channel), 64u, _pendingPedalValue[channel]},
			{ .PairedPedalRelease = true }))
		{
			_pendingSustainReleases.reset(channel);
			_sustainHeld.reset(channel);
		}
	if (_pendingReleases.none()) return;
	for (std::uint8_t channel = 0u; channel < 16u; ++channel)
		for (std::uint8_t note = 0u; note < 128u; ++note)
		{
			const auto slot = NoteSlot(channel, note);
			if (!_pendingReleases.test(slot)) continue;
			const auto off = MidiEvent::MakeNoteOff(atGlobalSample, channel, note, _pendingReleaseVelocity[slot]);
			if (!sink.TryOnEvent(off)) continue;
			_pendingReleases.reset(slot);
			_continuing.reset(slot);
			_mergedContinuing.reset(slot);
			_held.reset(slot);
			_heldPublished[slot].store(0u, std::memory_order_seq_cst);
		}
}

void MidiLoop::FlushHeldNotes(std::uint32_t atGlobalSample, IMidiSink& sink,
	HeldFlushPolicy policy) noexcept
{
	// Circular seams preserve the pedal; lifecycle/relocation flushes release it.
	if (policy == HeldFlushPolicy::All) _pedalChaseNeeded = true;
	if (policy == HeldFlushPolicy::All)
		for (auto channel = 0u; channel < 16u; ++channel)
			if (_sustainHeld.test(channel) && !_pendingSustainReleases.test(channel))
			{
				if (sink.TryOnVoiceEvent({atGlobalSample, static_cast<std::uint8_t>(0xb0u | channel), 64u, 0u}, { .PairedPedalRelease = true }))
				{
					_sustainHeld.reset(channel);
					_pendingSustainReleases.reset(channel);
				}
				else
				{
					_pendingPedalValue[channel] = 0u;
					_pendingSustainReleases.set(channel);
				}
			}
	if (_held.none())
	{
		if (policy == HeldFlushPolicy::All)
		{
			_continuing.reset();
			_mergedContinuing.reset();
		}
		return;
	}

	for (std::uint8_t channel = 0; channel < 16; ++channel)
	{
		for (std::uint8_t note = 0; note < 128; ++note)
		{
			const std::size_t slot = NoteSlot(channel, note);
			if (!_held.test(slot) || (policy == HeldFlushPolicy::Seam && _continuing.test(slot)))
				continue;

			const auto velocity = _pendingReleases.test(slot) ? _pendingReleaseVelocity[slot] : 0u;
			MidiEvent off = MidiEvent::MakeNoteOff(
				static_cast<std::uint32_t>(atGlobalSample), channel, note, velocity);
			MidiVoiceEvent release;
			release.OrderedRelease = _callbackArp && policy == HeldFlushPolicy::Seam;
			if (!sink.TryOnVoiceEvent(off, release))
			{
				_pendingReleaseVelocity[slot] = velocity;
				_pendingReleases.set(slot);
				continue;
			}
			_held.reset(slot);
			_continuing.reset(slot);
			_mergedContinuing.reset(slot);
			_pendingReleases.reset(slot);
			_heldPublished[slot].store(0u, std::memory_order_seq_cst);
		}
	}
}

MidiQuantisationSettings MidiLoop::ResolveQuantisation(const MidiQuantisationSettings& inherited,
	const QuantisationOverride& overrides) noexcept
{
	auto settings = inherited;
	if (overrides.Enabled) settings.Enabled = *overrides.Enabled;
	if (overrides.Fraction) settings.Fraction = *overrides.Fraction;
	// Offsets compose once at each ownership depth; avoid signed overflow.
	if (overrides.PhaseOffsetSamps)
		settings.PhaseOffsetSamps = static_cast<std::int32_t>(std::clamp<std::int64_t>(
			static_cast<std::int64_t>(inherited.PhaseOffsetSamps) + *overrides.PhaseOffsetSamps,
			std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::max()));
	return settings;
}

bool MidiLoop::SetLoopQuantisationOverride(const QuantisationOverride& value)
{
	const auto previous = _loopQuantisationOverride;
	_loopQuantisationOverride = value;
	const auto grid = _rejectedGrid.value_or(RejectedGrid{_inheritedQuantisation,
		_quantisationTransportStartSamps, _forcedQuantisationEnabled});
	if (SetQuantisation(grid.Inherited, grid.Start, grid.Forced))
		return true;
	_loopQuantisationOverride = previous;
	return false;
}

bool MidiLoop::PrepareQuantisation(const MidiQuantisationSettings& settings,
	std::uint64_t transportStartSamps, std::optional<bool> forcedEnabled)
{
	if (_preparedGridActivated.load(std::memory_order_seq_cst))
		CompletePreparedQuantisationOnOwner();
	const auto oldQuantisation = _quantisation;
	const auto oldInherited = _inheritedQuantisation;
	const auto oldForced = _forcedQuantisationEnabled;
	const auto oldStart = _quantisationTransportStartSamps;
	_prepareNextPublication = true;
	const auto beforeRevision = _revision;
	auto result = SetQuantisation(settings, transportStartSamps, forcedEnabled);
	if (result && _state == MidiLoopState::Playing && beforeRevision == _revision)
	{
		result = PublishCompletedEvents(_events.data(), _eventCount, _loopLengthSamps,
			_revision + 1u, _quantisation, _quantisationTransportStartSamps, false, false, false,
			PublicationKind::Recovery, nullptr, &settings);
		if (result) ++_revision;
	}
	if (result)
	{
		_preparedOwnerPending = true;
		_preparedOwnerQuantisation = _quantisation;
		_preparedOwnerInheritedQuantisation = _inheritedQuantisation;
		_preparedOwnerForcedQuantisationEnabled = _forcedQuantisationEnabled;
		_preparedOwnerTransportStartSamps = _quantisationTransportStartSamps;
	}
	// Source replacements before activation continue to use the old grid.
	_quantisation = oldQuantisation;
	_inheritedQuantisation = oldInherited;
	_forcedQuantisationEnabled = oldForced;
	_quantisationTransportStartSamps = oldStart;
	_prepareNextPublication = false;
	return result;
}

void MidiLoop::CompletePreparedQuantisationOnOwner() noexcept
{
	if (!_preparedOwnerPending || !_preparedGridActivated.load(std::memory_order_seq_cst)) return;
	_preparedOwnerPending = false;
	_rejectedGrid.reset();
	_quantisation = _preparedOwnerQuantisation;
	_inheritedQuantisation = _preparedOwnerInheritedQuantisation;
	_forcedQuantisationEnabled = _preparedOwnerForcedQuantisationEnabled;
	_quantisationTransportStartSamps = _preparedOwnerTransportStartSamps;
	_preparedGridActivated.store(false, std::memory_order_seq_cst);
}

void MidiLoop::CancelPreparedQuantisationOnOwner() noexcept
{
	OwnerPublicationGuard publication(*this);
	CompletePreparedQuantisationOnOwner();
	_preparedPlaybackSnapshot.store(nullptr, std::memory_order_seq_cst);
	_preparedOwnerPending = false;
}

void MidiLoop::AcquireOwnerPublicationGate() noexcept
{
	std::uint8_t expected = 0u;
	while (!_promotionPublicationGate.compare_exchange_weak(expected, 2u,
		std::memory_order_seq_cst))
	{
		expected = 0u;
		std::this_thread::yield();
	}
}

void MidiLoop::ReleaseOwnerPublicationGate() noexcept
{
	_promotionPublicationGate.store(0u, std::memory_order_seq_cst);
}

bool MidiLoop::TryClaimPreparedQuantisationAtAudioBoundary() noexcept
{
	std::uint8_t expected = 0u;
	if (!_promotionPublicationGate.compare_exchange_strong(expected, 1u,
		std::memory_order_seq_cst)) return false;
	if (PreparedQuantisationReadyAtAudioBoundary()) return true;
	ReleasePreparedQuantisationClaimAtAudioBoundary();
	return false;
}

void MidiLoop::ReleasePreparedQuantisationClaimAtAudioBoundary() noexcept
{
	std::uint8_t expected = 1u;
	_promotionPublicationGate.compare_exchange_strong(expected, 0u,
		std::memory_order_seq_cst);
}

void MidiLoop::ActivatePreparedQuantisationAtAudioBoundary() noexcept
{
	// This version brackets the two-pointer handoff for owner-side pool reclamation.
	_playbackActivationVersion.fetch_add(1u, std::memory_order_seq_cst);
	// A take-wide reader may already be selecting the accepted candidates.
	// Keep one of the two pointers valid throughout the handoff.
	const auto* prepared = _preparedPlaybackSnapshot.load(std::memory_order_seq_cst);
	if (prepared)
	{
		_playbackSnapshot.store(prepared, std::memory_order_seq_cst);
		_preparedPlaybackSnapshot.store(nullptr, std::memory_order_seq_cst);
		_preparedGridActivated.store(true, std::memory_order_seq_cst);
	}
	_playbackActivationVersion.fetch_add(1u, std::memory_order_seq_cst);
}

bool MidiLoop::PreparedQuantisationReadyAtAudioBoundary() const noexcept
{
	if (_state.load(std::memory_order_acquire) != MidiLoopState::Playing) return true;
	_playbackReaders.fetch_add(1u, std::memory_order_seq_cst);
	const auto* prepared = _preparedPlaybackSnapshot.load(std::memory_order_seq_cst);
	const auto* active = _playbackSnapshot.load(std::memory_order_seq_cst);
	const auto ready = prepared && active &&
		prepared->SourceRevision == active->SourceRevision;
	ReleasePlaybackSnapshot();
	return ready;
}

bool MidiLoop::SetQuantisation(const MidiQuantisationSettings& inherited,
	std::uint64_t transportStartSamps, std::optional<bool> forcedEnabled, GridUpdate update)
{
	OwnerPublicationGuard publication(*this);
	if (!_prepareNextPublication && _preparedGridActivated.load(std::memory_order_seq_cst))
		CompletePreparedQuantisationOnOwner();
	auto settings = ResolveQuantisation(inherited, _loopQuantisationOverride);
	if (forcedEnabled) settings.Enabled = *forcedEnabled;
	if ((!_arp || inherited == _inheritedQuantisation) && settings == _quantisation && transportStartSamps == _quantisationTransportStartSamps)
	{
		if (!_prepareNextPublication) { _arpTooDense.store(false); _rejectedGrid.reset(); }
		_inheritedQuantisation = inherited;
		_forcedQuantisationEnabled = forcedEnabled;
		return true;
	}
	auto previousWithoutPhase = _quantisation;
	previousWithoutPhase.PhaseOffsetSamps = settings.PhaseOffsetSamps;
	const bool sharedPhaseOnly = _takePhaseTrajectory && previousWithoutPhase == settings
		&& transportStartSamps == _quantisationTransportStartSamps;
	if (_state == MidiLoopState::Playing &&
		!PublishCompletedEvents(_events.data(), _eventCount, _loopLengthSamps,
			_revision + 1u, settings, transportStartSamps, false, false, true,
			update == GridUpdate::Restore ? PublicationKind::RestoreGrid :
				sharedPhaseOnly ? PublicationKind::EditorEdit : PublicationKind::Recovery, nullptr, &inherited))
	{
		if (!_prepareNextPublication && _arpTooDense.load())
			_rejectedGrid = RejectedGrid{inherited, transportStartSamps, forcedEnabled};
		return false;
	}
	if (!_prepareNextPublication) _rejectedGrid.reset();
	_quantisation = settings;
	_inheritedQuantisation = inherited;
	_forcedQuantisationEnabled = forcedEnabled;
	_quantisationTransportStartSamps = transportStartSamps;
	++_revision;
	return true;
}

void MidiLoop::PublishCompletionWithRetry(const MidiEvent* raw, std::size_t count,
	std::uint32_t length, std::uint64_t revision) noexcept
{
	if (length == 0u)
	{
		AcquireOwnerPublicationGate();
		_playbackSnapshot.store(nullptr, std::memory_order_seq_cst);
		_preparedPlaybackSnapshot.store(nullptr, std::memory_order_seq_cst);
		ReleaseOwnerPublicationGate();
		return;
	}

	// Completion runs on the MIDI owner, never the audio callback. A reader of
	// one of the fixed buffers can finish independently, making a slot reusable.
	while (!PublishCompletedEvents(raw, count, length, revision,
		_quantisation, _quantisationTransportStartSamps, true, true))
	{
		if (AllocationFailed())
		{
			// Keep owner-side raw events for retry. Never replay a previous take.
			AcquireOwnerPublicationGate();
			_playbackSnapshot.store(nullptr, std::memory_order_seq_cst);
			_preparedPlaybackSnapshot.store(nullptr, std::memory_order_seq_cst);
			ReleaseOwnerPublicationGate();
			return;
		}
		std::this_thread::yield();
	}
}

void MidiLoop::ClassifyUnmatchedStarts(PlaybackSnapshot& snapshot) noexcept
{
	// Intrusive fixed-capacity FIFO per source pairing slot. Include capture-tail
	// releases: an endpoint outside the playable window still pairs its attack.
	constexpr std::uint16_t End = static_cast<std::uint16_t>(DefaultCapacity);
	static_assert(DefaultCapacity < std::numeric_limits<std::uint16_t>::max());
	std::array<std::uint16_t, MidiEvent::PairingSlotCount> heads;
	std::array<std::uint16_t, MidiEvent::PairingSlotCount> tails;
	std::array<std::uint16_t, DefaultCapacity> next;
	heads.fill(End);
	tails.fill(End);
	snapshot.RawUnmatchedStarts.fill(0u);
	std::bitset<TotalNoteSlots> seamHeads;
	for (std::size_t i = 0u; i < snapshot.EventCount; ++i)
	{
		const auto& event = snapshot.Raw[i];
		const auto slot = event.PairingSlot();
		if (event.IsNoteOn())
		{
			if (event.flags & TriggerSeamEndpoint) continue;
			const auto index = static_cast<std::uint16_t>(i);
			next[i] = End;
			if (heads[slot] == End) heads[slot] = index;
			else next[tails[slot]] = index;
			tails[slot] = index;
			snapshot.RawUnmatchedStarts[i] = 1u;
		}
		else if (event.IsNoteOff() && !(event.flags & TriggerSeamEndpoint) && heads[slot] != End)
		{
			const auto index = heads[slot];
			snapshot.RawUnmatchedStarts[index] = 0u;
			if (snapshot.Raw[index].sampleOffset == 0u && event.sampleOffset > 0u)
				seamHeads.set(NoteSlot(event.Channel(), event.data1));
			heads[slot] = next[index];
		}
	}
	// Only a real head at the boundary can extend an unmatched tail into
	// the next repeat. An isolated tail must release and retrigger normally.
	for (std::size_t i = 0u; i < snapshot.EventCount; ++i)
		if (!seamHeads.test(NoteSlot(snapshot.Raw[i].Channel(), snapshot.Raw[i].data1)))
			snapshot.RawUnmatchedStarts[i] = 0u;
}

bool MidiLoop::MergePlaybackSeamNotes(PlaybackSnapshot& snapshot)
{
	struct Span
	{
		std::size_t On, Off, Parent;
		std::int64_t Start, End, Shift = 0;
		bool Continuous = false;
		std::size_t Members = 0, First = 0, Release = 0;
		std::int64_t FirstSample = (std::numeric_limits<std::int64_t>::max)();
		std::int64_t LastSample = (std::numeric_limits<std::int64_t>::lowest)();
		unsigned int Rank = 0;
	};
	const auto count = snapshot.EventCount;
	const auto length = static_cast<std::int64_t>(snapshot.LoopLengthSamps);
	std::vector<Span> spans;
	spans.reserve(count / 2u);
	const auto& grid = snapshot.PlaybackQuantisation;
	const auto projected = MidiQuantisation::ProjectNotes(snapshot.Raw.data(), count,
		snapshot.LoopLengthSamps, grid, snapshot.QuantisationTransportStartSamps);
	std::vector<bool> pairedRelease(count, false);
	for (const auto& note : projected)
	{
		spans.push_back({note.On, note.Off, spans.size(), note.Start, note.End});
		if (note.Off < count) pairedRelease[note.Off] = true;
	}
	// A source orphan cannot end a different note moved ahead of it by snapping.
	bool orphanRemoved = false;
	for (std::size_t i = 0; i < count; ++i)
		if (snapshot.Raw[i].IsNoteOff() && !pairedRelease[i])
		{
			snapshot.Quantised[i].sampleOffset = snapshot.LoopLengthSamps;
			orphanRemoved = true;
		}
	auto find = [&spans](std::size_t index, std::int64_t& shift)
	{
		shift = 0;
		while (spans[index].Parent != index)
		{
			shift += spans[index].Shift;
			index = spans[index].Parent;
		}
		return index;
	};
	// Compare only compatible endpoints. In particular, an unmatched-only
	// recording must not scan every possible pair during owner publication.
	// The surrounding completion/export paths already use substantial stack
	// storage. Allocate these owner-only lookup tables away from that stack.
	std::vector<std::vector<std::size_t>> finiteByNote(TotalNoteSlots);
	std::vector<std::vector<std::size_t>> unmatchedByNote(TotalNoteSlots);
	for (std::size_t i = 0; i < spans.size(); ++i)
	{
		const auto& event = snapshot.Raw[spans[i].On];
		const auto slot = NoteSlot(event.Channel(), event.data1);
		if (projected[i].BoundaryHeld) unmatchedByNote[slot].push_back(i);
		else finiteByNote[slot].push_back(i);
	}
	// Compare original source repeats before modulo wrapping. Same-repeat
	// overlaps and endpoints that merely touch never create a merge edge.
	for (const auto& noteSpans : finiteByNote)
	for (const auto i : noteSpans)
	for (const auto j : noteSpans)
	{
		const auto& a = spans[i];
		const auto& b = spans[j];
		// A self-overlapping sustain must not absorb a shorter articulation
		// already overlapping it in the same source repeat. Its own repeat
		// establishes continuity without erasing that legitimate retrigger.
		if (i != j && (a.End - a.Start > length || b.End - b.Start > length)
			&& a.Start < b.End && b.Start < a.End) continue;
		if (snapshot.Raw[a.On].sampleOffset >= length || snapshot.Raw[b.On].sampleOffset >= length
			|| snapshot.Raw[a.On].Channel() != snapshot.Raw[b.On].Channel()
			|| snapshot.Raw[a.On].data1 != snapshot.Raw[b.On].data1
			|| a.End <= a.Start || b.End <= b.Start
			|| a.Off == count || b.Off == count
			|| a.Start >= b.End + length || b.Start + length >= a.End) continue;
		std::int64_t aShift, bShift;
		const auto aRoot = find(i, aShift);
		const auto bRoot = find(j, bShift);
		const auto translation = length + aShift - bShift;
		if (aRoot == bRoot)
		{
			if (translation != 0) spans[aRoot].Continuous = true;
		}
		else if (spans[aRoot].Rank < spans[bRoot].Rank)
		{
			spans[aRoot].Parent = bRoot;
			spans[aRoot].Shift = -translation;
			spans[bRoot].Continuous |= spans[aRoot].Continuous;
			spans[aRoot].Continuous = false;
		}
		else
		{
			spans[bRoot].Parent = aRoot;
			spans[bRoot].Shift = translation;
			spans[aRoot].Continuous |= spans[bRoot].Continuous;
			spans[bRoot].Continuous = false;
			if (spans[aRoot].Rank == spans[bRoot].Rank) ++spans[aRoot].Rank;
		}
	}
	for (std::size_t i = 0; i < spans.size(); ++i)
	{
		std::int64_t shift;
		auto& group = spans[find(i, shift)];
		const auto start = spans[i].Start + shift;
		const auto end = spans[i].End + shift;
		if (group.Members++ == 0 || start < group.FirstSample
			|| (start == group.FirstSample && snapshot.Raw[spans[i].On].sampleOffset
				> snapshot.Raw[spans[group.First].On].sampleOffset))
		{
			group.First = i;
			group.FirstSample = start;
		}
		if (end > group.LastSample)
		{
			group.LastSample = end;
			if (spans[i].Off != count) group.Release = spans[i].Off;
		}
	}
	std::vector<std::size_t> emittedOff(spans.size(), snapshot.Quantised.size());
	std::vector<std::size_t> displayOff;
	std::vector<std::int64_t> displayDuration;
	for (const auto& span : spans)
	{
		displayOff.push_back(span.Off);
		displayDuration.push_back(span.End - span.Start);
	}
	bool merged = orphanRemoved;
	// Emit complete projected spans before merging. Extra inferred releases live
	// only in this prepared view; raw/native source remains untouched.
	for (std::size_t i = 0u; i < spans.size(); ++i)
	{
		auto& span = spans[i];
		if (snapshot.Raw[span.On].sampleOffset >= length || span.End <= span.Start) continue;
		const auto start = ((span.Start % length) + length) % length;
		const auto duration = span.End - span.Start;
		const bool sourceSuffix = span.Off != count && snapshot.Raw[span.Off].sampleOffset >= length
			&& !(snapshot.Raw[span.On].flags & TriggerSeamEndpoint) && grid.PhaseOffsetSamps == 0
			&& span.Start == snapshot.Raw[span.On].sampleOffset;
		if (sourceSuffix) continue; // General capture-tail policy is unchanged.
		if (projected[i].BoundaryHeld && span.Off < count
			&& span.Start == snapshot.Raw[span.On].sampleOffset)
		{
			// A rotated artificial closure is still a capture seam, not a
			// physical post-wrap release. Matching below may extend the tail.
			snapshot.Quantised[span.Off].sampleOffset = snapshot.LoopLengthSamps;
			displayDuration[i] = length - start;
			merged = true;
			continue;
		}
		emittedOff[i] = span.Off;
		if (span.Off == count)
		{
			// A translated unmatched tail must retain its original bounded length.
			// With no translation, the existing seam flush supplies its release.
			if (span.Start == snapshot.Raw[span.On].sampleOffset)
			{ emittedOff[i] = snapshot.Quantised.size(); continue; }
			emittedOff[i] = snapshot.PlaybackEventCount++;
			snapshot.Quantised[emittedOff[i]] = MidiEvent::MakeNoteOff(0u,
				snapshot.Raw[span.On].Channel(), snapshot.Raw[span.On].data1);
		}
		snapshot.Quantised[span.On].sampleOffset = static_cast<std::uint32_t>(start);
		snapshot.Quantised[emittedOff[i]].sampleOffset = static_cast<std::uint32_t>((start + duration) % length);
		for (auto endpoint : {span.On, emittedOff[i]})
		{
			snapshot.Quantised[endpoint].flags &= static_cast<std::uint8_t>(~TriggerSeamEndpoint);
			if (start + duration >= length) snapshot.Quantised[endpoint].flags |= TriggerSeamEndpoint;
		}
		snapshot.QuantisedUnmatchedStarts[span.On] = start + duration >= length ? MergedContinuation : 0u;
		snapshot.QuantisedContinuationRoots[span.On] = static_cast<std::uint16_t>(i + 1u);
		merged = true;
	}
	for (std::size_t i = 0; i < spans.size(); ++i)
	{
		std::int64_t shift;
		const auto root = find(i, shift);
		const auto& group = spans[root];
		if (group.Members < 2u && !group.Continuous) continue;
		snapshot.QuantisedContinuationRoots[spans[i].On] = static_cast<std::uint16_t>(root + 1u);
		merged = true;
		const auto groupStart = ((group.FirstSample % length) + length) % length;
		const auto memberStart = ((spans[i].Start % length) + length) % length;
		const bool initialHead = !group.Continuous && memberStart < groupStart
			&& groupStart + group.LastSample - group.FirstSample >= length;
		// Retain the initial head articulation; later repeats suppress it while
		// this group's tail continues. Unrelated source retriggers remain ordinary.
		snapshot.Quantised[spans[i].On].sampleOffset = initialHead
			? static_cast<std::uint32_t>(memberStart) : snapshot.LoopLengthSamps;
		snapshot.QuantisedUnmatchedStarts[spans[i].On] = initialHead ? MergedHead : 0u;
		if (spans[i].Off != count)
			snapshot.Quantised[spans[i].Off].sampleOffset = snapshot.LoopLengthSamps;
	}
	for (const auto& group : spans)
	{
		if (group.Members < 2u && !group.Continuous) continue;
		const auto on = spans[group.First].On;
		const auto start = ((group.FirstSample % length) + length) % length;
		const auto duration = group.LastSample - group.FirstSample;
		displayDuration[group.First] = duration;
		displayOff[group.First] = group.Release;
		snapshot.Quantised[on].sampleOffset = static_cast<std::uint32_t>(start);
		snapshot.QuantisedUnmatchedStarts[on] = group.Continuous || start + duration >= length
			? MergedContinuation : 0u;
		if (!group.Continuous)
			snapshot.Quantised[group.Release].sampleOffset = static_cast<std::uint32_t>((start + duration) % length);
	}
	// Boundary-held tails may bridge a short forward rest, but only to a
	// real, paired attack from the beginning of the next original repeat.
	for (std::size_t slot = 0; slot < TotalNoteSlots; ++slot)
	for (const auto tailIndex : unmatchedByNote[slot])
	{
		const auto& tail = spans[tailIndex];
		std::size_t match = spans.size();
		for (const auto headIndex : finiteByNote[slot])
		{
			const auto& head = spans[headIndex];
			if (headIndex == tailIndex || head.Off >= count || head.End <= head.Start
				|| snapshot.Raw[tail.On].sampleOffset >= length
				|| snapshot.Raw[head.On].sampleOffset >= snapshot.Raw[tail.On].sampleOffset
				|| snapshot.Raw[head.On].PairingSlot() != snapshot.Raw[tail.On].PairingSlot()
				|| head.Start < 0 || head.Start >= length
				|| head.Start > snapshot.SeamMergeWindowSamps) continue;
			if (match == spans.size() || head.Start < spans[match].Start) match = headIndex;
		}
		if (match == spans.size()) continue;
		const auto& head = spans[match];
		const auto root = static_cast<std::uint16_t>(tailIndex + 1u);
		snapshot.QuantisedUnmatchedStarts[tail.On] = MergedContinuation;
		snapshot.QuantisedContinuationRoots[tail.On] = root;
		snapshot.QuantisedUnmatchedStarts[head.On] = MergedHead;
		snapshot.QuantisedContinuationRoots[head.On] = root;
		if (emittedOff[tailIndex] < snapshot.PlaybackEventCount)
			snapshot.Quantised[emittedOff[tailIndex]].sampleOffset = snapshot.LoopLengthSamps;
		displayOff[tailIndex] = head.Off;
		displayDuration[tailIndex] = head.End + length - tail.Start;
		// A tail snapped onto its head is one attack even on first playback.
		if (tail.Start == head.Start + length)
		{
			snapshot.Quantised[tail.On].sampleOffset = snapshot.LoopLengthSamps;
			// This collision is a single bounded articulation at the new onset.
			snapshot.QuantisedUnmatchedStarts[head.On] = 0u;
		}
		merged = true;
	}
	snapshot.Owners.assign(spans.size() + 1u, {});
	for (std::size_t i = 0u; i < spans.size(); ++i)
	{
		const auto& span = spans[i]; const auto& event = snapshot.Raw[span.On];
		if (event.sampleOffset >= snapshot.LoopLengthSamps) continue;
		std::int64_t shift;
		const auto root = find(i, shift); const auto& group = spans[root];
		const auto playbackRoot = snapshot.QuantisedContinuationRoots[span.On];
		const auto owner = playbackRoot ? playbackRoot : static_cast<std::uint16_t>(i + 1u);
		const auto& representative = spans[owner - 1u];
		const bool grouped = group.Members >= 2u || group.Continuous;
		const auto start = grouped ? group.FirstSample : representative.Start;
		auto duration = grouped ? group.LastSample - group.FirstSample : displayDuration[owner - 1u];
		const auto off = grouped ? group.Release : displayOff[owner - 1u];
		if (off < count && snapshot.Raw[off].sampleOffset >= snapshot.LoopLengthSamps
			&& start == snapshot.Raw[representative.On].sampleOffset) duration = (std::min)(duration, length - start);
		auto& description = snapshot.Owners[owner];
		description.SourceOn = static_cast<std::uint16_t>(representative.On);
		description.Ambiguous |= projected[i].Ambiguous;
		description.Start = static_cast<std::uint32_t>((start % length + length) % length);
		description.Duration = static_cast<std::uint32_t>(group.Continuous ? length : std::clamp(duration, std::int64_t{0}, length));
		description.RawKind = snapshot.RawUnmatchedStarts[representative.On];
		description.PlaybackKind = grouped && (group.Continuous || static_cast<std::uint64_t>(description.Start) + description.Duration >= static_cast<std::uint64_t>(length))
			? MergedContinuation : snapshot.QuantisedUnmatchedStarts[representative.On];
		description.ReleaseVelocity = off < count ? snapshot.Raw[off].data2 : 0u;
		snapshot.RawOwners[span.On] = static_cast<std::uint16_t>(i + 1u);
		if (span.Off < count) snapshot.RawOwners[span.Off] = static_cast<std::uint16_t>(i + 1u);
		snapshot.PlaybackOwners[span.On] = owner;
		if (span.Off < count) snapshot.PlaybackOwners[span.Off] = owner;
		if (emittedOff[i] < snapshot.PlaybackEventCount) snapshot.PlaybackOwners[emittedOff[i]] = owner;
		snapshot.Voices.push_back({static_cast<std::uint16_t>(span.On), owner, event.Channel(), event.data1, projected[i].Ambiguous});
	}
	snapshot.Notes.clear();
	for (std::size_t i = 0; i < spans.size(); ++i)
	{
		const auto& on = snapshot.Quantised[spans[i].On];
		if (on.sampleOffset >= length || displayDuration[i] <= 0) continue;
		auto duration = displayDuration[i];
		if (spans[i].Off != count && snapshot.Raw[spans[i].Off].sampleOffset >= length
			&& spans[i].Start == snapshot.Raw[spans[i].On].sampleOffset)
			duration = (std::min)(duration, length - on.sampleOffset);
		snapshot.Notes.push_back({{on.sampleOffset, static_cast<std::uint32_t>(duration),
			on.Channel(), on.data1, on.data2, on.flags}, spans[i].On, displayOff[i],
			projected[i].Ambiguous || displayOff[i] != spans[i].Off});
	}
	std::stable_sort(snapshot.Notes.begin(), snapshot.Notes.end(), [](const auto& a, const auto& b) {
		return a.Note.StartSample < b.Note.StartSample;
	});
	return merged;
}

bool MidiLoop::PublishCompletedEvents(const MidiEvent* raw, std::size_t count,
	std::uint32_t length, std::uint64_t revision,
	const MidiQuantisationSettings& quantisation,
	std::uint64_t transportStart, bool sourceChanged,
	bool inheritActiveGrid, bool ownerGateHeld, PublicationKind kind, const VoiceTokens* tokens,
	const MidiQuantisationSettings* takeGrid) noexcept
{
	_allocationFailed = false;
	_arpTooDense.store(false);
	if (count > DefaultCapacity || length == 0u)
		return false;
	if (!ownerGateHeld) AcquireOwnerPublicationGate();
	const auto handoffBefore = _playbackActivationVersion.load(std::memory_order_seq_cst);
	const auto* current = _playbackSnapshot.load(std::memory_order_seq_cst);
	const auto activated = _preparedGridActivated.load(std::memory_order_seq_cst);
	const auto& effectiveQuantisation = inheritActiveGrid
		? (current ? current->Quantisation
			: (activated ? _preparedOwnerQuantisation : quantisation))
		: quantisation;
	const auto effectiveTransportStart = inheritActiveGrid
		? (current ? current->QuantisationTransportStartSamps
			: (activated ? _preparedOwnerTransportStartSamps : transportStart))
		: transportStart;
	const auto* prepared = _preparedPlaybackSnapshot.load(std::memory_order_seq_cst);
	const auto readers = _playbackReaders.load(std::memory_order_seq_cst);
	const auto handoffAfter = _playbackActivationVersion.load(std::memory_order_seq_cst);
	if (readers == 0u && handoffBefore == handoffAfter && (handoffAfter & 1u) == 0u)
	{
		for (std::size_t i = 0u; i < _playbackBuffers->size(); ++i)
			if (&(*_playbackBuffers)[i] != current && &(*_playbackBuffers)[i] != prepared)
				_playbackBufferUsed[i] = false;
	}
	std::size_t slot = _playbackBuffers->size();
	for (std::size_t i = 0u; i < _playbackBuffers->size(); ++i)
		if (!_playbackBufferUsed[i]) { slot = i; break; }
	if (slot == _playbackBuffers->size())
	{
		if (!ownerGateHeld) ReleaseOwnerPublicationGate();
		return false;
	}
	auto& snapshot = (*_playbackBuffers)[slot];
	if (_nextVoiceToken > std::numeric_limits<VoiceToken>::max() - count
		|| _nextRecoveryEpoch == std::numeric_limits<std::uint64_t>::max())
	{ if (!ownerGateHeld) ReleaseOwnerPublicationGate(); return false; }
	if (tokens)
	{
		std::array<VoiceToken, DefaultCapacity> claimed{};
		std::size_t claims = 0u;
		for (std::size_t i = 0u; i < count; ++i)
			if (raw[i].IsNoteOn() && (*tokens)[i])
			{
				if ((*tokens)[i] > _nextVoiceToken) { if (!ownerGateHeld) ReleaseOwnerPublicationGate(); return false; }
				claimed[claims++] = (*tokens)[i];
			}
		std::sort(claimed.begin(), claimed.begin() + claims);
		if (std::adjacent_find(claimed.begin(), claimed.begin() + claims) != claimed.begin() + claims)
		{ if (!ownerGateHeld) ReleaseOwnerPublicationGate(); return false; }
	}
	std::copy_n(raw, count, snapshot.Raw.begin());
	snapshot.Musical = false;
	snapshot.Tokens.fill(0u);
	for (std::size_t i = 0u; i < count; ++i)
		if (raw[i].IsNoteOn())
		{
			snapshot.Musical |= raw[i].sampleOffset < length;
			const auto retained = tokens ? (*tokens)[i] : (!sourceChanged && current && i < current->EventCount ? current->Tokens[i] : 0u);
			snapshot.Tokens[i] = retained ? retained : ++_nextVoiceToken;
		}
	// Prepared-but-canceled grid snapshots do not alter the active edit lineage.
	snapshot.Generated.reset();
	snapshot.Pattern = _arp;
	snapshot.TakeGrid = takeGrid ? *takeGrid : (current ? current->TakeGrid : _inheritedQuantisation);
	snapshot.RawOwners.fill(0u); snapshot.PlaybackOwners.fill(0u); snapshot.Owners.clear(); snapshot.Voices.clear();
	snapshot.EventCount = count;
	snapshot.PlaybackEventCount = count;
	// Nearest sample, ties upward. Clamp before conversion, off the callback.
	snapshot.SeamMergeWindowSamps = std::isfinite(_sampleRate) && _sampleRate > 0.0f
		? static_cast<std::uint32_t>(std::min<double>(std::numeric_limits<std::uint32_t>::max(),
			std::floor(static_cast<double>(_sampleRate) * _midiSeamMergeWindowMs / 1000.0 + 0.5))) : 0u;
	snapshot.LoopLengthSamps = length;
	snapshot.Revision = revision;
	snapshot.SourceRevision = sourceChanged ? revision : _sourceRevision;
	snapshot.Quantisation = effectiveQuantisation;
	snapshot.PlaybackQuantisation = effectiveQuantisation;
	if (_takePhaseTrajectory) snapshot.PlaybackQuantisation.PhaseOffsetSamps = _loopQuantisationOverride.PhaseOffsetSamps.value_or(0);
	snapshot.QuantisationTransportStartSamps = effectiveTransportStart;
	snapshot.HasControllers = std::any_of(snapshot.Raw.begin(), snapshot.Raw.begin() + count,
		[](const auto& event) { return event.IsControlChange(); });
	const auto* prior = current && kind == PublicationKind::EditorEdit && current->Pattern && snapshot.Pattern
		&& current->Pattern->SameArticulations(*snapshot.Pattern)
		&& current->LoopLengthSamps == length ? current->Generated.get() : nullptr;
	try
	{
		ClassifyUnmatchedStarts(snapshot);
		// A live-style retrigger samples the chord actually held on the boundary.
		// Nearest-note snapping could move a late key back onto the previous step.
		const bool retrigger = _arp && _arp->Enabled && _arp->Retrigger && snapshot.TakeGrid.GridInterval();
		auto project = [&](bool snap) {
			snapshot.PlaybackQuantisation.Enabled = snap;
			snapshot.PlaybackEventCount = count;
			snapshot.RawOwners.fill(0u);
			snapshot.PlaybackOwners.fill(0u);
			snapshot.Owners.clear();
			snapshot.Voices.clear();
			snapshot.QuantisationActive = snapshot.PlaybackQuantisation.Enabled
				&& effectiveQuantisation.GridInterval() > 0u && effectiveQuantisation.GridDivisions() > 0u && count > 0u;
			MidiQuantisation::BuildPlaybackEvents(snapshot.Raw.data(), count,
				length, snapshot.PlaybackQuantisation, effectiveTransportStart, snapshot.Quantised.data(), false);
			const bool shifted = snapshot.PlaybackQuantisation.PhaseOffsetSamps != 0 && length > 0u;
			snapshot.QuantisedUnmatchedStarts.fill(0u);
			snapshot.QuantisedContinuationRoots.fill(0u);
			snapshot.PlaybackViewActive = MergePlaybackSeamNotes(snapshot) || snapshot.QuantisationActive || shifted;
			std::sort(snapshot.Voices.begin(), snapshot.Voices.end(), [&](const SourceVoice& left, const SourceVoice& right) { return snapshot.Tokens[left.SourceOn] < snapshot.Tokens[right.SourceOn]; });
			BuildChaseHead(snapshot, false);
			if (snapshot.PlaybackViewActive)
			{
				MidiNote::SortMidiEvents(snapshot.Quantised.data(), snapshot.PlaybackEventCount, snapshot.QuantisedUnmatchedStarts.data(),
					snapshot.QuantisedContinuationRoots.data(), nullptr, snapshot.PlaybackOwners.data());
				BuildChaseHead(snapshot, true);
			}
		};
		project(!retrigger && effectiveQuantisation.Enabled);
		if (count && _arp && _arp->Enabled && snapshot.TakeGrid.GridInterval())
		{
			try { _arpTooDense = !BuildArpView(snapshot, prior); }
			catch (const std::bad_alloc&) { _allocationFailed = true; }
		}
		if (PreparationFailed())
		{
			// A mandatory replacement (e.g. overdub completion) cannot retry
			// permanently invalid material. Retain its phrase but play the dry image.
			// A reopened phrase also needs the saved snapping, even when too dense to compile.
			if (kind != PublicationKind::RestoreGrid && (!sourceChanged || !inheritActiveGrid))
			{
				if (!ownerGateHeld) ReleaseOwnerPublicationGate();
				return false;
			}
		}
		// Always expose canonical dry snapping to the editor and mandatory fallback.
		if (retrigger && effectiveQuantisation.Enabled) project(true);
	}
	catch (const std::bad_alloc&)
	{
		_allocationFailed = true;
		if (!ownerGateHeld) ReleaseOwnerPublicationGate();
		return false;
	}
	// A stored, bypassed phrase must preserve ordinary editor token reconciliation.
	snapshot.RecoveryEpoch = kind == PublicationKind::EditorEdit && current &&
		((!current->Generated && !snapshot.Generated) || (prior && snapshot.Generated))
		? current->RecoveryEpoch : ++_nextRecoveryEpoch;
	if (snapshot.Generated) snapshot.Generated->RecoveryEpoch = snapshot.RecoveryEpoch;
	if (_rejectedGrid && !takeGrid) _arpTooDense.store(true);
	_playbackBufferUsed[slot] = true;
	if (_prepareNextPublication)
		_preparedPlaybackSnapshot.store(&snapshot, std::memory_order_seq_cst);
	else
	{
		_preparedPlaybackSnapshot.store(nullptr, std::memory_order_seq_cst);
		_playbackSnapshot.store(&snapshot, std::memory_order_seq_cst);
	}
	_sourceRevision = snapshot.SourceRevision;
	if (!ownerGateHeld) ReleaseOwnerPublicationGate();
	return true;
}

bool MidiLoop::ShouldSuppressContinuedAttack(bool continuing, bool merged,
	std::uint8_t startKind, std::uint16_t soundingRoot, std::uint16_t attackRoot) noexcept
{
	// Natural seam pairs retain their slot policy. Merged components
	// suppress only their own repeated root/head, not another articulation.
	return continuing && (!merged ||
		((startKind == MergedContinuation || startKind == MergedHead) && soundingRoot == attackRoot));
}

void MidiLoop::AdvanceChaseState(ChaseState& state, const MidiEvent& event,
	std::uint8_t startKind, std::uint16_t root, std::uint16_t owner) noexcept
{
	if (event.IsSustain())
	{
		state.HasPedal = true;
		state.Sustain[event.Channel()] = event.data2;
		if (event.data2 < 64u) state.Sustained[event.Channel()].reset();
	}
	if (!event.IsNoteOn() && !event.IsNoteOff()) return;
	const auto slot = NoteSlot(event.Channel(), event.data1);
	if (event.IsNoteOff())
	{
		if (state.Held.test(slot) && state.Sustain[event.Channel()].value_or(0u) >= 64u)
			state.Sustained[event.Channel()].set(event.data1 & 127u);
		state.Held.reset(slot);
		state.Continuing.reset(slot);
		state.MergedContinuing.reset(slot);
		return;
	}
	if (ShouldSuppressContinuedAttack(state.Continuing.test(slot), state.MergedContinuing.test(slot),
		startKind, state.ContinuationRoot[slot], root)) return;
	state.Sustained[event.Channel()].reset(event.data1 & 127u);
	state.Held.set(slot);
	state.Continuing.set(slot, startKind == NaturalContinuation || startKind == MergedContinuation);
	state.MergedContinuing.set(slot, startKind == MergedContinuation);
	state.Velocity[slot] = event.data2;
	state.Flags[slot] = event.flags;
	state.ContinuationRoot[slot] = root;
	state.Owner[slot] = owner;
}

void MidiLoop::BuildChaseHead(PlaybackSnapshot& snapshot, bool quantised) noexcept
{
	auto& head = quantised ? snapshot.QuantisedChaseHead : snapshot.RawChaseHead;
	head = {};
	const auto* events = quantised ? snapshot.Quantised.data() : snapshot.Raw.data();
	const auto& unmatched = quantised ? snapshot.QuantisedUnmatchedStarts : snapshot.RawUnmatchedStarts;
	// Two passes establish the stable state entering a repeated loop: a tail
	// continuation may suppress a paired attack at the next head.
	for (unsigned int pass = 0u; pass < 2u; ++pass)
	{
		for (std::size_t i = 0u; i < (quantised ? snapshot.PlaybackEventCount : snapshot.EventCount); ++i)
			if (events[i].sampleOffset < snapshot.LoopLengthSamps)
				AdvanceChaseState(head, events[i], unmatched[i],
					quantised ? snapshot.QuantisedContinuationRoots[i] : 0u,
					quantised ? snapshot.PlaybackOwners[i] : snapshot.RawOwners[i]);
		if (head.HasPedal)
			for (unsigned slot = 0; slot < TotalNoteSlots; ++slot)
				if (head.Held[slot] && !head.Continuing[slot] && head.Sustain[slot / 128].value_or(0u) >= 64u)
					head.Sustained[slot / 128].set(slot % 128);
		head.Held &= head.Continuing; // Ordinary paired voices release at the seam.
	}
}

std::size_t MidiLoop::ControllerSlot(const MidiEvent& event) noexcept
{
	// Reconstruct absolute values only. Never replay channel-mode commands,
	// RPN/NRPN selectors and data entry, or the separately owned pedal.
	const auto base = 128u * event.Channel();
	switch (event.MessageType())
	{
	case 0xb0:
		if (event.data1 < 120 && event.data1 != 64 && event.data1 != 6 && event.data1 != 38
			&& (event.data1 < 96 || event.data1 > 101))
			return base + event.data1;
		break;
	case 0xd0: return base + 120; // Channel pressure.
	case 0xe0: return base + 121; // Pitch bend.
	}
	return TotalNoteSlots;
}

bool MidiLoop::ChaseControllers(std::uint32_t sample, const PlaybackSnapshot& snapshot, IMidiSink& sink) noexcept
{
	const auto* events = snapshot.PlaybackViewActive ? snapshot.Quantised.data() : snapshot.Raw.data();
	const auto count = snapshot.PlaybackViewActive ? snapshot.PlaybackEventCount : snapshot.EventCount;
	const auto offset = sample % snapshot.LoopLengthSamps;
	// Both views are in playback order. Mark the last assignment in the
	// circular lap and replay in source order before reconstructing notes.
	std::bitset<TotalNoteSlots> seen;
	std::bitset<2 * DefaultCapacity> replay;
	std::size_t split = 0;
	while (split < count && events[split].sampleOffset <= offset) ++split;
	auto mark = [&](std::size_t begin, std::size_t end) {
		while (end > begin)
		{
			const auto& event = events[--end];
			const auto slot = ControllerSlot(event);
			if (slot == TotalNoteSlots || seen[slot] || event.sampleOffset >= snapshot.LoopLengthSamps) continue;
			seen.set(slot);
			replay.set(end); // Include the cursor before reconstructing any held notes.
		}
	};
	mark(0, split);
	mark(split, count);
	bool accepted = true;
	MidiVoiceEvent restore;
	restore.RestoringController = true;
	auto emit = [&](std::size_t begin, std::size_t end) {
		for (auto i = begin; i < end; ++i)
			if (replay[i])
			{
				auto event = events[i];
				event.sampleOffset = sample;
				accepted &= sink.TryOnVoiceEvent(event, restore);
			}
	};
	emit(split, count);
	emit(0, split);
	return accepted;
}

bool MidiLoop::ChaseAtCursor(std::uint32_t sample, const PlaybackSnapshot& snapshot,
	IMidiSink& sink, std::bitset<16>* routePedals, bool pedalOnly) noexcept
{
	const bool routeChase = routePedals != nullptr;
	const bool quantised = snapshot.PlaybackViewActive;
	auto state = quantised ? snapshot.QuantisedChaseHead : snapshot.RawChaseHead;
	const auto* events = quantised ? snapshot.Quantised.data() : snapshot.Raw.data();
	const auto& unmatched = quantised ? snapshot.QuantisedUnmatchedStarts : snapshot.RawUnmatchedStarts;
	const auto offset = sample % snapshot.LoopLengthSamps;
	bool accepted = true;
	for (std::size_t i = 0u; (routeChase || _chaseArpTransition || offset > 0u) && i < (quantised ? snapshot.PlaybackEventCount : snapshot.EventCount); ++i)
	{
		if (events[i].sampleOffset < offset)
			AdvanceChaseState(state, events[i], unmatched[i],
				quantised ? snapshot.QuantisedContinuationRoots[i] : 0u,
				quantised ? snapshot.PlaybackOwners[i] : snapshot.RawOwners[i]);
		// Buffered releases sort before same-sample attacks. Never chase an ending voice.
		else if ((routeChase || _chaseArpTransition) && events[i].sampleOffset == offset && events[i].IsNoteOff())
			state.Held.reset(NoteSlot(events[i].Channel(), events[i].data1));
	}
	// The circular head includes the tail pedal. Let an event exactly at
	// the cursor speak for itself, without an extra transient or duplicate.
	if (state.HasPedal)
	{
		for (std::size_t i = 0; i < (quantised ? snapshot.PlaybackEventCount : snapshot.EventCount); ++i)
		{
			if (events[i].sampleOffset > offset) break;
			if (events[i].sampleOffset != offset || !events[i].IsSustain()) continue;
			const auto channel = events[i].Channel();
			// A down-to-down update sustains the previous tail. Restore the
			// exact value before its attack on the returning binding only.
			if (routeChase && state.Sustained[channel].any() && state.Sustain[channel].value_or(0) >= 64 &&
				events[i].data2 >= 64 && !_pendingSustainReleases[channel])
			{
				if (!routePedals->test(channel)) state.Sustain[channel] = events[i].data2;
				routePedals->set(channel);
			}
			else
			{
				if (routeChase) routePedals->reset(channel);
				state.Sustain[channel].reset();
			}
		}
		for (std::uint8_t channel = 0; channel < 16u; ++channel)
		{
			const auto value = state.Sustain[channel];
			if (!value || _pendingSustainReleases.test(channel) || (!routeChase && _sustainHeld.test(channel))) continue;
			if (*value < 64u && !offset) continue;
			const bool delivered = sink.TryOnEvent({sample, static_cast<std::uint8_t>(0xb0u | channel), 64u, *value});
			if (delivered) _sustainHeld.set(channel, *value >= 64u);
			accepted &= delivered;
		}
	}
	if (pedalOnly) return accepted;
	for (std::uint8_t channel = 0u; channel < 16u; ++channel)
		for (std::uint8_t note = 0u; note < 128u; ++note)
		{
			const auto slot = NoteSlot(channel, note);
			// A returning route has its own pedal and may have missed a bypass
			// while excluded. A lift at the cursor already cleared the local value.
			const bool tail = state.Sustained[channel][note] && (routeChase
				? state.Sustain[channel].value_or(0) >= 64
				: _chaseArpTransition && _sustainHeld[channel] && !_chasedTails[slot]);
			if ((!state.Held.test(slot) && !tail) || (!routeChase && _held.test(slot))) continue;
			const auto attack = MidiEvent::MakeNoteOn(sample, channel, note,
				state.Velocity[slot]).WithFlags(state.Flags[slot]);
			MidiVoiceEvent provenance;
			if (state.Owner[slot])
			{
				const auto& description = snapshot.Owners[state.Owner[slot]];
				provenance = {snapshot.Tokens[description.SourceOn], description.Start, description.Duration, snapshot.LoopLengthSamps};
			}
			provenance.PedalTail = tail;
			if (!sink.TryOnVoiceEvent(attack, provenance)) { accepted = false; continue; }
			if (tail)
			{
				// Reconstruct pedal-only sound without leaving a physically held key.
				if (!routeChase) _chasedTails.set(slot);
				MidiVoiceEvent release;
				release.PedalTail = true;
				release.OrderedRelease = true;
				if (sink.TryOnVoiceEvent(MidiEvent::MakeNoteOff(sample, channel, note), release)) continue;
				_pendingReleaseVelocity[slot] = 0;
				_pendingReleases.set(slot);
			}
			if (_held.test(slot)) continue; // Another binding may already own the source voice.
			_held.set(slot);
			_continuing.set(slot, state.Continuing.test(slot));
			_mergedContinuing.set(slot, state.MergedContinuing.test(slot));
			_continuationRoot[slot] = state.ContinuationRoot[slot];
			_heldOwner[slot] = state.Owner[slot];
			_heldToken[slot] = state.Owner[slot] ? snapshot.Tokens[snapshot.Owners[state.Owner[slot]].SourceOn] : 0u;
			_heldPublished[slot].store(1u, std::memory_order_seq_cst);
		}
	return accepted;
}

void MidiLoop::SetAutomationValueAtFrac(std::size_t laneIdx, double frac, float value) noexcept
{
	if (laneIdx >= MaxAutomationLanes)
		return;

	auto fracF = static_cast<float>(frac);
	if (fracF < 0.0f) fracF = 0.0f;
	else if (fracF > 1.0f) fracF = 1.0f;
	_lanes[laneIdx].Edit(fracF, value, _sampleRate, _loopLengthSamps);
}

void MidiLoop::OverwriteAutomationWindow(std::size_t laneIdx,
	std::uint32_t startSample,
	std::uint32_t durationSamples,
	float value) noexcept
{
	if (laneIdx >= MaxAutomationLanes || 0u == _loopLengthSamps)
		return;

	const auto startWrapped = startSample % _loopLengthSamps;
	const auto durationWrapped = durationSamples % _loopLengthSamps;
	const bool overwritesFullLoop = durationSamples >= _loopLengthSamps && durationWrapped == 0u;
	const auto endWrapped = (startWrapped + durationWrapped) % _loopLengthSamps;
	const auto loopLength = static_cast<float>(_loopLengthSamps);
	const auto startFrac = static_cast<float>(startWrapped) / loopLength;
	const auto endFrac = static_cast<float>(endWrapped) / loopLength;
	const bool wraps = !overwritesFullLoop && durationWrapped > 0u && endWrapped <= startWrapped;
	_lanes[laneIdx].Edit(startFrac, value, _sampleRate, _loopLengthSamps,
		AutomationLane::OverwriteWindow{endFrac, wraps, overwritesFullLoop});
}

void AutomationLane::Changed() noexcept
{
	if (auto target = ResolvedTarget.lock()) target->MarkEdited();
}

void AutomationLane::ResolveTarget(const std::shared_ptr<vst::IVstPlugin>& plugin)
{
	const auto previous = ResolvedTarget.lock();
	if (previous != plugin || ResolvedParameter != Mapping.TargetParameterIndex || Rebound)
	{
		if (previous) previous->MarkEdited();
		if (previous || Rebound) plugin->MarkEdited();
		ResolvedTarget = plugin;
		ResolvedParameter = Mapping.TargetParameterIndex;
		Rebound = false;
	}
}

void AutomationLane::Edit(float frac, float value, float sampleRate, std::uint32_t loopLengthSamps,
	std::optional<OverwriteWindow> window) noexcept
{
	try
	{
		const auto current = PublishedPoints.load();
		auto updated = current ? std::make_shared<PointSet>(*current) : std::make_shared<PointSet>();
		if (window)
		{
			if (window->FullLoop)
				updated->PointCount = 0u;
			else
			{
				const auto begin = updated->Points.begin();
				const auto keptEnd = std::remove_if(begin, begin + updated->PointCount, [&](const auto& point)
				{
					return window->Wraps ? point.first >= frac || point.first < window->EndFrac
						: point.first >= frac && point.first < window->EndFrac;
				});
				updated->PointCount = static_cast<std::size_t>(keptEnd - begin);
			}
		}
		updated->Insert(frac, value, sampleRate, loopLengthSamps);
		if (window)
			updated->Insert(window->EndFrac, value, sampleRate, loopLengthSamps);
		if (current && current->PointCount == updated->PointCount &&
			std::equal(current->Points.begin(), current->Points.begin() + current->PointCount, updated->Points.begin())) return;
		PublishedPoints.store(std::move(updated));
		Changed();
	}
	catch (const std::bad_alloc&) { /* Keep the last complete publication. */ }
}

std::optional<float> AutomationLane::ValueAtCursor(double frac, std::uint16_t& cursorIdx) const noexcept
{
	const auto pointsView = PublishedPoints.borrow();
	if (!pointsView.ReadSucceeded()) return std::nullopt;
	if (!pointsView) return 0.0f;
	const auto fracF = static_cast<float>(frac);
	const auto count = pointsView->PointCount;
	if (count == 0u) return 0.0f;
	const auto& points = pointsView->Points;

	// The lease pins this one complete point set until interpolation is done.
	auto localCursor = cursorIdx;

	// Clamp cursor into range and reset on loop wrap (frac stepped backward).
	if (localCursor >= count)
		localCursor = 0u;
	if (fracF < points[localCursor].first)
		localCursor = 0u;

	// Advance forward while the next point still starts at or before frac.
	while ((localCursor + 1u) < count && points[localCursor + 1u].first <= fracF)
		++localCursor;

	// Before the first point: hold the first value. At/after the last: hold last.
	float result;
	if (fracF <= points[0].first)
		result = points[0].second;
	else if ((localCursor + 1u) >= count)
		result = points[count - 1u].second;
	else
	{
		const auto lo = points[localCursor];
		const auto hi = points[localCursor + 1u];
		const auto span = hi.first - lo.first;
		result = (span <= 0.0f) ? hi.second
			: lo.second + (fracF - lo.first) / span * (hi.second - lo.second);
	}

	cursorIdx = static_cast<std::uint16_t>(localCursor);
	return result;
}

void MidiLoop::ClearAutomationLane(std::size_t laneIdx) noexcept
{
	if (laneIdx >= MaxAutomationLanes)
		return;

	auto& lane = _lanes[laneIdx];
	if (!lane.ClearPoints()) return; // Keep the old mapping and point set together.
	++lane.Binding;
	lane.Gesture = 0;
	lane.Changed();
	lane.ResolvedTarget.reset();
	lane.Mapping.MatchKey.store(AutomationMapping::kInactive, std::memory_order_relaxed);
	lane.Mapping.TargetPlugin = nullptr;
	lane.Mapping.SavedTarget = {};
	lane.Mapping.TargetParameterIndex = 0u;
}

bool AutomationLane::ClearPoints() noexcept
{
	try { if (PublishedPoints.has_value()) { PublishedPoints.store(nullptr); Changed(); } }
	catch (const std::bad_alloc&) { return false; }
	return true;
}

std::optional<std::size_t> MidiLoop::ResolveAutomationLaneFor(const vst::IVstPlugin* plugin,
	unsigned int paramIdx) const noexcept
{
	// 1) Reuse an active lane already mapped to this exact (plugin, parameter).
	for (std::size_t i = 0u; i < MaxAutomationLanes; ++i)
	{
		const auto& mapping = _lanes[i].Mapping;
		if (mapping.IsActive()
			&& mapping.TargetPlugin == plugin
			&& mapping.TargetParameterIndex == paramIdx)
			return i;
	}

	// 2) Otherwise claim the first inactive lane.
	for (std::size_t i = 0u; i < MaxAutomationLanes; ++i)
	{
		if (!_lanes[i].Mapping.IsActive())
			return i;
	}

	// 3) All lanes occupied by other mappings.
	return std::nullopt;
}

bool MidiLoop::WireEditorAutomationLane(std::size_t laneIdx,
	vst::IVstPlugin* plugin,
	unsigned int paramIdx, const std::string& identity)
{
	if (laneIdx >= MaxAutomationLanes)
		return false;

	auto& mapping = _lanes[laneIdx].Mapping;
	const bool alreadyMapped = mapping.IsActive()
		&& mapping.TargetPlugin == plugin
		&& mapping.SavedTarget.PluginId == identity
		&& mapping.TargetParameterIndex == paramIdx;
	if (alreadyMapped)
		return false;

	// Publish the target before activating the match key so a reader that observes
	// the active key also observes the resolved plugin/parameter.
	_lanes[laneIdx].Rebound = true;
	mapping.TargetPlugin = plugin;
	mapping.SavedTarget = {};
	mapping.SavedTarget.PluginId = identity;
	mapping.TargetParameterIndex = paramIdx;
	mapping.MatchKey.store(AutomationMapping::MakeEditorMatchKey(), std::memory_order_release);
	return true;
}

void MidiLoop::CollectAutomationPointSnapshots()
{
	for (auto& lane : _lanes) lane.PublishedPoints.collect();
}

void MidiLoop::SetSampleRate(float sampleRate, std::optional<unsigned int> midiSeamMergeWindowMs) noexcept
{
	const auto seamWindow = midiSeamMergeWindowMs ?
		*midiSeamMergeWindowMs : _midiSeamMergeWindowMs;
	if (_sampleRate == sampleRate && _midiSeamMergeWindowMs == seamWindow) return;
	if (_sampleRate != sampleRate)
		_sampleRate = sampleRate;
	_midiSeamMergeWindowMs = seamWindow;
	// Resolve the ms policy with the format and publish one coherent playback view.
	if (_state == MidiLoopState::Playing)
		PublishCompletionWithRetry(_events.data(), _eventCount, _loopLengthSamps, ++_revision);
}

std::vector<MidiLoop::ProjectedNote> MidiLoop::BuildEditorNotes(const EditState& source)
{
	auto snapshot = std::make_unique<PlaybackSnapshot>();
	std::copy_n(source.Events.begin(), source.EventCount, snapshot->Raw.begin());
	snapshot->EventCount = snapshot->PlaybackEventCount = source.EventCount;
	snapshot->LoopLengthSamps = source.LoopLengthSamps;
	snapshot->Quantisation = source.Quantisation;
	snapshot->PlaybackQuantisation = source.Quantisation;
	snapshot->QuantisationTransportStartSamps = source.QuantisationTransportStartSamps;
	snapshot->SeamMergeWindowSamps = source.SeamMergeWindowSamps;
	MidiQuantisation::BuildPlaybackEvents(source.Events.data(), source.EventCount, source.LoopLengthSamps,
		source.Quantisation, source.QuantisationTransportStartSamps, snapshot->Quantised.data(), false);
	MergePlaybackSeamNotes(*snapshot);
	return std::move(snapshot->Notes);
}

const MidiLoop::PlaybackSnapshot* MidiLoop::AcquireEffectiveSnapshot() const noexcept
{
	const auto* dry = AcquirePlaybackSnapshot();
	return dry && dry->Generated ? dry->Generated.get() : dry;
}

std::optional<ArpPattern> MidiLoop::Arp() const noexcept
{
	const auto* dry = AcquirePlaybackSnapshot();
	if (!dry) return {};
	auto pattern = dry->Pattern;
	ReleasePlaybackSnapshot();
	return pattern;
}

bool MidiLoop::SetArp(const std::optional<ArpPattern>& pattern)
{
	if ((pattern && !pattern->Valid()) || State() != MidiLoopState::Playing) return false;
	OwnerPublicationGuard guard(*this);
	if (_preparedGridActivated.load(std::memory_order_seq_cst)) CompletePreparedQuantisationOnOwner();
	if (_preparedOwnerPending) return false;
	const auto previous = _arp;
	_arp = pattern;
	// A rejected DIV left the last good image active. Retry the requested
	// geometry and source snapping together when a new phrase or bypass fits.
	const auto grid = _rejectedGrid.value_or(RejectedGrid{_inheritedQuantisation,
		_quantisationTransportStartSamps, _forcedQuantisationEnabled});
	auto settings = ResolveQuantisation(grid.Inherited, _loopQuantisationOverride);
	if (grid.Forced) settings.Enabled = *grid.Forced;
	if (!PublishCompletedEvents(_events.data(), _eventCount, _loopLengthSamps, _revision + 1,
		settings, grid.Start, false, false, true,
		_rejectedGrid ? PublicationKind::Recovery : PublicationKind::EditorEdit, nullptr, &grid.Inherited))
	{
		_arp = previous;
		return false;
	}
	++_revision;
	_quantisation = settings;
	_inheritedQuantisation = grid.Inherited;
	_forcedQuantisationEnabled = grid.Forced;
	_quantisationTransportStartSamps = grid.Start;
	_rejectedGrid.reset();
	++_arpRevision;
	return true;
}

bool MidiLoop::BuildArpView(PlaybackSnapshot& dry, const PlaybackSnapshot* previous)
{
	const auto length = dry.LoopLengthSamps;
	const bool active = dry.PlaybackViewActive;
	const auto count = active ? dry.PlaybackEventCount : dry.EventCount;
	const auto& kinds = active ? dry.QuantisedUnmatchedStarts : dry.RawUnmatchedStarts;
	auto state = active ? dry.QuantisedChaseHead : dry.RawChaseHead;
	std::vector<ArpCompiler::Input> input;
	auto image = std::make_unique<PlaybackSnapshot>();
	auto& view = *image;
	view.LoopLengthSamps = length;
	view.Revision = dry.Revision;
	view.IsArpView = true;
	view.PlaybackViewActive = true;

	// Only seed indefinitely held components. A real tail attack already
	// establishes wrap state, including when its release lands exactly at zero.
	auto seed = state.Held;
	for (std::size_t i = 0; i < count; ++i)
	{
		const auto e = active ? dry.Quantised[i] : dry.Raw[i];
		if (e.sampleOffset >= length) continue;
		const auto root = active ? dry.QuantisedContinuationRoots[i] : std::uint16_t{};
		const auto owner = active ? dry.PlaybackOwners[i] : dry.RawOwners[i];
		const auto slot = NoteSlot(e.Channel(), e.data1);
		if (e.IsNoteOn() && ShouldSuppressContinuedAttack(state.Continuing[slot],
			state.MergedContinuing[slot], kinds[i], state.ContinuationRoot[slot], root)) continue;
		if (e.IsNoteOff() && (!state.Held[slot] || (state.Owner[slot] != owner &&
			!(owner && dry.Owners[owner].Ambiguous)))) continue;
		if (e.IsNoteOn() || e.IsNoteOff()) seed.reset(slot);
		if (e.IsNoteOn() || e.IsNoteOff() || (e.MessageType() == 0xb0 && e.data1 == 64))
			input.push_back({e, e.IsNoteOff() ? state.Owner[slot] : owner});
		else view.Quantised[view.PlaybackEventCount++] = e;
		AdvanceChaseState(state, e, kinds[i], root, owner);
	}
	for (unsigned slot = 0; slot < TotalNoteSlots; ++slot)
		if (seed[slot])
			input.push_back({MidiEvent::MakeNoteOn(0, static_cast<std::uint8_t>(slot / 128),
				static_cast<std::uint8_t>(slot % 128), state.Velocity[slot]), state.Owner[slot]});
		else if (state.Held[slot] && !state.Continuing[slot])
			input.push_back({MidiEvent::MakeNoteOff(0, static_cast<std::uint8_t>(slot / 128),
				static_cast<std::uint8_t>(slot % 128)), state.Owner[slot], true});

	std::vector<ArpCompiler::Voice> voices;
	if (!ArpCompiler::Compile(*dry.Pattern, dry.TakeGrid, length, dry.PlaybackQuantisation.PhaseOffsetSamps,
		std::move(input), voices, dry.QuantisationTransportStartSamps) || voices.size() > DefaultCapacity ||
		2 * voices.size() + view.PlaybackEventCount > view.Quantised.size() ||
		_nextVoiceToken > std::numeric_limits<VoiceToken>::max() - voices.size()) return false;

	view.Owners.emplace_back();
	for (const auto& voice : voices)
	{
		const auto& e = voice.Attack;
		const auto index = static_cast<std::uint16_t>(view.Voices.size());
		const auto owner = static_cast<std::uint16_t>(index + 1);
		const auto end = std::uint64_t(e.sampleOffset) + voice.Duration;
		const auto on = view.PlaybackEventCount++;
		view.Quantised[on] = e;
		view.PlaybackOwners[on] = owner;
		if (end > length) view.QuantisedUnmatchedStarts[on] = NaturalContinuation;
		// Exactly at the seam, FlushHeldNotes releases before step zero.
		if (end != length)
		{
			const auto off = view.PlaybackEventCount++;
			view.Quantised[off] = MidiEvent::MakeNoteOff(static_cast<std::uint32_t>(end % length), e.Channel(), e.data1);
			view.PlaybackOwners[off] = owner;
		}
		view.Tokens[index] = ++_nextVoiceToken;
		view.Owners.push_back({e.sampleOffset, voice.Duration, index});
		if (end > length) view.Owners.back().PlaybackKind = NaturalContinuation;
		view.Voices.push_back({index, owner, e.Channel(), e.data1, false});
	}
	MidiNote::SortMidiEvents(view.Quantised.data(), view.PlaybackEventCount,
		view.QuantisedUnmatchedStarts.data(), nullptr, nullptr, view.PlaybackOwners.data());
	// Generated token numbers are transient. Two sorted event spans can
	// retain identical articulations even if a later dry chord has changed.
	if (previous)
	{
		std::size_t first = 0;
		for (std::size_t i = 0; i < view.PlaybackEventCount; ++i)
		{
			const auto& attack = view.Quantised[i];
			if (!attack.IsNoteOn()) continue;
			while (first < previous->PlaybackEventCount && previous->Quantised[first].sampleOffset < attack.sampleOffset) ++first;
			const auto& next = view.Owners[view.PlaybackOwners[i]];
			for (auto j = first; j < previous->PlaybackEventCount; ++j)
			{
				const auto& old = previous->Quantised[j];
				if (old.sampleOffset != attack.sampleOffset) break;
				if (old.status != attack.status || old.data1 != attack.data1) continue;
				const auto& prior = previous->Owners[previous->PlaybackOwners[j]];
				if (prior.Duration == next.Duration) view.Tokens[next.SourceOn] = previous->Tokens[prior.SourceOn];
				break;
			}
		}
		std::sort(view.Voices.begin(), view.Voices.end(), [&](const auto& a, const auto& b) {
			return view.Tokens[a.SourceOn] < view.Tokens[b.SourceOn];
		});
	}
	view.SafeSpan = constants::MaxBlockSize;
	if (!FitsDeliveryBudget(view, view.SafeSpan)) return false;
	while (view.SafeSpan < 64u * constants::MaxBlockSize && FitsDeliveryBudget(view, 2 * view.SafeSpan))
		view.SafeSpan *= 2;
	BuildChaseHead(view, true);
	dry.Generated = std::move(image);
	return true;
}

void MidiLoop::BeginDeliveryBlock(GridRead grid) noexcept
{
	if (_deliveryDepth++ || grid == GridRead::ReleaseOnly) return;
	_playbackReaders.fetch_add(1u, std::memory_order_seq_cst);
	const auto* dry = grid == GridRead::Committing ? _preparedPlaybackSnapshot.load() : nullptr;
	if (!dry) dry = _playbackSnapshot.load();
	_deliveryImage = dry && dry->Generated ? dry->Generated.get() : dry;
	if (!_deliveryImage) ReleasePlaybackSnapshot();
}

void MidiLoop::EndDeliveryBlock() noexcept
{
	if (!--_deliveryDepth && _deliveryImage)
	{
		ReleasePlaybackSnapshot();
		_deliveryImage = nullptr;
	}
}

const MidiLoop::PlaybackSnapshot* MidiLoop::AcquireDeliveryImage() const noexcept
{
	if (!_deliveryDepth) return AcquireEffectiveSnapshot();
	if (_deliveryImage) _playbackReaders.fetch_add(1u, std::memory_order_seq_cst);
	return _deliveryImage;
}

std::optional<MidiLoop::PlaybackPublication> MidiLoop::DeliveryState() const noexcept
{
	if (!_deliveryDepth) return PublishedStateAtAudioBoundary();
	if (!_deliveryImage) return {};
	return PlaybackPublication{_deliveryImage->Revision, _deliveryImage->RecoveryEpoch};
}

bool MidiLoop::ArpTooDense() const noexcept
{
	if (LastPreparationTooDense()) return true;
	// A mandatory recording replacement may publish dry while retaining
	// an enabled phrase. An unchanged grid notification cannot make it audible.
	const auto* dry = AcquirePlaybackSnapshot();
	if (!dry) return false;
	const bool fallback = dry->EventCount && dry->Pattern && dry->Pattern->Enabled && dry->TakeGrid.GridInterval() && !dry->Generated;
	ReleasePlaybackSnapshot();
	return fallback;
}

bool MidiLoop::ArpWaitingForGrid() const noexcept
{
	const auto* dry = AcquirePlaybackSnapshot();
	if (!dry) return false;
	const bool waiting = dry->Pattern && dry->Pattern->Enabled && !dry->TakeGrid.GridInterval();
	ReleasePlaybackSnapshot();
	return waiting;
}

bool MidiLoop::FitsDeliveryBudget(const PlaybackSnapshot& view, std::uint32_t window)
{
	// All three slots have at most one generated child apiece. No nested
	// generation, no additional retained images. Include implicit seam offs
	// in circular density, though they take no event slots in ReadBlock.
	const auto length = view.LoopLengthSamps;
	const auto segments = 1u + (window - 1u) / length + ((window - 1u) % length != 0);
	if (segments > 256 || segments * view.PlaybackEventCount > 4 * DefaultCapacity) return false;
	std::vector<std::uint64_t> times;
	for (const auto& owner : view.Owners)
		if (std::uint64_t(owner.Start) + owner.Duration == length) times.push_back(0);
	std::bitset<TotalNoteSlots> controllers;
	for (std::size_t i = 0; i < view.PlaybackEventCount; ++i)
	{
		times.push_back(view.Quantised[i].sampleOffset);
		const auto slot = ControllerSlot(view.Quantised[i]);
		if (slot != TotalNoteSlots) controllers.set(slot);
	}
	const auto count = times.size();
	// VST queues have 256 events, 64 reserved releases. Leave headroom
	// for an eleven-note chase and retirement before accepting a new image.
	constexpr unsigned available = vst::MidiBlockCapacity::Ordinary - 22;
	if (controllers.count() > available) return false;
	const auto limit = available - controllers.count();
	const auto whole = window / length * count;
	if (whole > limit) return false;
	if (window % length == 0) return true;
	for (std::size_t i = 0; i < count; ++i) times.push_back(times[i] + length);
	for (std::size_t i = 0, j = 0; i < count; ++i)
	{
		while (j < times.size() && times[j] < times[i] + window % length) ++j;
		if (whole + j - i > limit) return false;
	}
	return true;
}


std::uint32_t MidiLoop::DeliveryLength() const noexcept
{
	if (!_deliveryDepth) return LoopLengthSamps();
	return _deliveryImage ? _deliveryImage->LoopLengthSamps : 0;
}

bool MidiLoop::HasMusicalAttack() const noexcept
{
	const auto* snapshot = AcquirePlaybackSnapshot();
	if (!snapshot) return false;
	const bool found = snapshot->Musical;
	ReleasePlaybackSnapshot();
	return found;
}

std::shared_ptr<const AutomationLane::PointSet> AutomationLane::StageFrame(double frame, unsigned length, float value, std::optional<double> previous) const
{
	if (!length || frame >= length || !std::isfinite(value)) return {};
	const auto current = PublishedPoints.load();
	auto updated = current ? std::make_shared<PointSet>(*current) : std::make_shared<PointSet>();
	const float at = static_cast<float>(frame) / length;
	const float from = previous ? static_cast<float>(*previous) / length : at;
	auto first = updated->Points.begin();
	auto last = std::remove_if(first, first + updated->PointCount, [&](const auto& p) {
		return p.first == at || (from > at ? p.first > from || p.first < at : p.first > from && p.first < at);
	});
	if (last == updated->Points.end()) return {};
	const auto position = std::lower_bound(first, last, at, [](const auto& p, float t) { return p.first < t; });
	std::move_backward(position, last, last + 1);
	*position = {at, value};
	updated->PointCount = static_cast<std::size_t>(last - first) + 1;
	return updated;
}

bool AutomationLane::RecordFrame(double frame, unsigned length, float value, std::optional<double> previous)
{
	auto updated = StageFrame(frame, length, value, previous);
	if (!updated) return false;
	PublishedPoints.store(std::move(updated));
	Changed();
	return true;
}
