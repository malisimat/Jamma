#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <thread>
#include <vector>

#include "gtest/gtest.h"
#include "../../TestPaths.h"
#include "midi/MidiEvent.h"
#include "engine/LoopTake.h"
#include "engine/Quantiser.h"
#include "midi/MidiLoop.h"
#include "midi/MidiIndexedOutputSink.h"
#include "midi/MidiEditOperations.h"
#include "midi/MidiGridGesture.h"
#include "midi/LoopGridEditor.h"
#include "graphics/LoopGridProjection.h"
#include "glm/ext.hpp"
#include "midi/MidiLoopEditUndo.h"
#include "actions/ActionUndoHistory.h"
#include "graphics/MidiModel.h"
#include "midi/MidiQuantisation.h"
#include "engine/Scene.h"
#include "engine/Station.h"
#include "Timer.h"
#include "io/UserConfig.h"
#include "io/NativeMidiSidecar.h"

using midi::IMidiSink;
using midi::IMidiOutputSink;
using engine::LoopTake;
using engine::LoopTakeParams;
using engine::Quantiser;
using midi::MidiEvent;
using midi::MidiLoop;
using midi::MidiLoopState;
using graphics::MidiModel;
using graphics::MidiModelParams;
using midi::MidiQuantisationFraction;
using midi::MidiQuantisationSettings;
using engine::Scene;
using engine::SceneParams;
using engine::Station;
using engine::StationParams;
using utils::Timer;
using actions::TouchAction;
using actions::TouchMoveAction;
using audio::MergeMixBehaviourParams;
using base::Audible;

class MidiLoopCapturingSink : public IMidiSink
{
public:
	std::vector<MidiEvent> events;
	void OnEvent(const MidiEvent& ev) noexcept override { events.push_back(ev); }
	void Clear() noexcept { events.clear(); }
};

class MidiLoopRejectingSink : public IMidiSink
{
public:
	std::vector<MidiEvent> events;
	unsigned int RejectAttacks = 0u;
	void OnEvent(const MidiEvent& ev) noexcept override { events.push_back(ev); }
	bool TryOnEvent(const MidiEvent& ev) noexcept override
	{
		if (ev.IsNoteOn() && RejectAttacks > 0u)
		{
			--RejectAttacks;
			return false;
		}
		OnEvent(ev);
		return true;
	}
};

class MidiLoopCapturingOutputSink : public IMidiOutputSink
{
public:
	struct CapturedEvent
	{
		unsigned int outputIndex;
		MidiEvent event;
	};

	std::vector<CapturedEvent> events;
	void OnEvent(unsigned int outputIndex, const MidiEvent& ev) noexcept override
	{
		events.push_back({ outputIndex, ev });
	}
};

TEST(MidiPlaybackRate, SourceCrossingsUsePhysicalFramesAndPreserveTieOrder)
{
	MidiLoopCapturingOutputSink output;
	const audio::PlaybackRateBlock block{2.0, 2.0, 1.0, 4u, 1u};
	midi::MidiIndexedOutputSink sink(output, 3u, 100u, 0xfffffffdu);
	sink.SetPlaybackRate(block, 1.0, 0.25);
	ASSERT_TRUE(sink.TryOnEvent(MidiEvent::MakeNoteOn(101u, 0u, 60u, 100u)));
	ASSERT_TRUE(sink.TryOnEvent(MidiEvent::MakeNoteOff(102u, 0u, 60u)));
	ASSERT_TRUE(sink.TryOnEvent(MidiEvent::MakeNoteOn(103u, 0u, 61u, 100u)));
	ASSERT_TRUE(sink.TryOnEvent(MidiEvent::MakeNoteOff(108u, 0u, 61u)));
	ASSERT_EQ(4u, output.events.size());
	EXPECT_EQ(0xfffffffdu, output.events[0].event.sampleOffset);
	EXPECT_EQ(0xfffffffdu, output.events[1].event.sampleOffset);
	EXPECT_EQ(0xfffffffeu, output.events[2].event.sampleOffset);
	EXPECT_EQ(0u, output.events[3].event.sampleOffset);
	EXPECT_TRUE(output.events[0].event.IsNoteOn());
	EXPECT_TRUE(output.events[1].event.IsNoteOff());
}

TEST(MidiPlaybackRate, CapturedEndpointsUseIntegratedSourceHistory)
{
	audio::PlaybackRateHistory history(8u);
	ASSERT_TRUE(history.Append(100u, {1.0, 1.0, 1.0, 8u, 1u}));
	ASSERT_TRUE(history.Append(108u, {2.0, 2.0, 1.0, 8u, 2u}));
	const auto origin = history.Query(100u);
	ASSERT_TRUE(origin);
	MidiLoop loop(48000.0f);
	loop.StartRecord();
	ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(4u, 0u, 60u, 100u)));
	ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOff(12u, 0u, 60u)));
	ASSERT_TRUE(loop.MapRecordedCaptureSamples(history, 100u, origin->Coordinate, 1.0));
	MidiEvent event;
	ASSERT_TRUE(loop.TryGetEvent(0u, event));
	EXPECT_EQ(4u, event.sampleOffset);
	ASSERT_TRUE(loop.TryGetEvent(1u, event));
	EXPECT_EQ(16u, event.sampleOffset);
}

class MidiLoopCapturingGuiReceiver : public base::ActionReceiver
{
public:
	actions::ActionResult OnAction(actions::GuiAction action) override
	{
		Actions.push_back(action);
		return actions::ActionResult::NoAction();
	}

	std::vector<actions::GuiAction> Actions;
};

static std::shared_ptr<LoopTake> MakeLoopTake(const std::string& id = "take-0")
{
	LoopTakeParams params;
	params.Id = id;
	params.Size = { 100, 100 };
	MergeMixBehaviourParams merge;
	auto mixerParams = LoopTake::GetMixerParams(params.Size, merge);
	return std::make_shared<LoopTake>(params, mixerParams);
}

static std::shared_ptr<MidiLoop> FindRecordedMidiStream(const std::shared_ptr<LoopTake>& take,
	const std::string& device, unsigned int channel)
{
	const auto& loops = take->GetMidiLoops();
	const auto& channels = take->MidiLoopChannels();
	const auto& devices = take->MidiLoopDevices();
	for (std::size_t index = 0u; index < loops.size(); ++index)
		if (channels[index] == channel && devices[index] == device) return loops[index];
	return nullptr;
}

static std::shared_ptr<Station> MakeStation(const std::string& name = "station")
{
	StationParams params;
	params.Name = name;
	params.Size = { 100, 100 };
	MergeMixBehaviourParams merge;
	auto mixerParams = Station::GetMixerParams(params.Size, merge);
	return std::make_shared<Station>(params, mixerParams);
}

class MidiLoopTestScene : public Scene
{
public:
	MidiLoopTestScene(SceneParams params,
		io::UserConfig user) :
		Scene(params, user)
	{
	}

	void AddStationForTest(const std::shared_ptr<Station>& station)
	{
		_AddStation(station);
	}

	void SetSelectDepthForTest(base::SelectDepth depth)
	{
		_workspace->UpdateSelectDepth(static_cast<unsigned int>(depth), { _sceneMutex, _stations }, _WorkspaceInputPresentation());
	}
};

static constexpr unsigned int ScenePhaseDragSampleRate = 48000u;

static io::UserConfig MakeSceneUserConfig()
{
	io::UserConfig userConfig = {};
	userConfig.Audio.SampleRate = ScenePhaseDragSampleRate;
	return userConfig;
}

static std::int32_t ExpectedPhaseOffsetForDrag(const utils::Position2d& start,
	const utils::Position2d& finish)
{
	return engine::Quantiser::ResolvePhaseOffsetDrag(0,
		finish.X - start.X,
		ScenePhaseDragSampleRate);
}

static std::vector<unsigned char> HoverPathFor(const std::shared_ptr<base::GuiElement>& element)
{
	std::vector<unsigned char> hoverPath;
	for (auto idPart : element->GlobalId())
		hoverPath.push_back(static_cast<unsigned char>(idPart + 1u));
	hoverPath.push_back(0u);
	return hoverPath;
}

static void AddRecordedLoopForVisual(std::shared_ptr<LoopTake> take,
	const std::string& stationName,
	std::uint64_t transportStartSamps)
{
	take->Record({ 0u }, stationName, {}, {}, {}, transportStartSamps);
	take->EndMultiWrite(1000u, true, Audible::AUDIOSOURCE_ADC);
	take->Play(0u, 1000u, 0u);
}

TEST(MidiLoop, DefaultStateIsEmpty) {
	MidiLoop loop;
	ASSERT_EQ(MidiLoopState::Empty, loop.State());
	ASSERT_EQ(0u, loop.EventCount());
	ASSERT_EQ(0u, loop.LoopLengthSamps());
}

TEST(MidiLoop, RecordEventRejectedWhenNotRecording) {
	MidiLoop loop;
	ASSERT_FALSE(loop.RecordEvent(MidiEvent::MakeNoteOn(0u, 0, 60, 100)));
	ASSERT_EQ(0u, loop.EventCount());
}

TEST(MidiLoop, StartRecordTransitionsAndAcceptsEvents) {
	MidiLoop loop;
	loop.StartRecord();
	ASSERT_EQ(MidiLoopState::Recording, loop.State());

	ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(100u, 0, 60, 100)));
	ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOff(500u, 0, 60)));
	ASSERT_EQ(2u, loop.EventCount());
}

TEST(MidiLoop, DefaultCapacityDropsNewestEventsWhenFull) {
	MidiLoop loop;
	loop.StartRecord();

	const auto capacity = MidiLoop::Capacity();
	for (std::size_t i = 0; i < capacity; ++i)
	{
		ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(static_cast<std::uint32_t>(i), 0u, static_cast<std::uint8_t>(i % 128u), 100u)));
	}

	ASSERT_EQ(capacity, loop.EventCount());
	ASSERT_EQ(0u, loop.DroppedEventCount());

	ASSERT_FALSE(loop.RecordEvent(MidiEvent::MakeNoteOn(static_cast<std::uint32_t>(capacity), 0u, 64u, 100u)));
	ASSERT_FALSE(loop.RecordEvent(MidiEvent::MakeNoteOff(static_cast<std::uint32_t>(capacity + 1u), 0u, 64u)));

	ASSERT_EQ(capacity, loop.EventCount());
	ASSERT_EQ(2u, loop.DroppedEventCount());

	loop.EndRecord(static_cast<std::uint32_t>(capacity + 2u));

	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, static_cast<std::uint32_t>(capacity + 2u), sink);
	ASSERT_EQ(capacity, sink.events.size());
	ASSERT_EQ(0u, sink.events.front().sampleOffset);
	ASSERT_EQ(capacity - 1u, sink.events.back().sampleOffset);
}

TEST(MidiLoop, EmptyLoopProducesNoEvents) {
	MidiLoop loop;
	loop.StartRecord();
	loop.EndRecord(1000u);

	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 1000u, sink);
	ASSERT_TRUE(sink.events.empty());
}

TEST(MidiLoop, PlaysBackEventsAtCorrectGlobalSamples) {
	MidiLoop loop;
	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(100u, 0, 60, 100));
	loop.RecordEvent(MidiEvent::MakeNoteOff(900u, 0, 60));
	loop.EndRecord(1000u);

	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 1000u, sink);
	ASSERT_EQ(2u, sink.events.size());
	ASSERT_EQ(100u, sink.events[0].sampleOffset);
	ASSERT_TRUE(sink.events[0].IsNoteOn());
	ASSERT_EQ(900u, sink.events[1].sampleOffset);
	ASSERT_TRUE(sink.events[1].IsNoteOff());
}

TEST(MidiLoop, EventOnBlockBoundaryEmittedExactlyOnce) {
	MidiLoop loop;
	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(256u, 0, 60, 100));
	loop.EndRecord(1024u);

	MidiLoopCapturingSink sink;
	// First block ends at 256 exclusive — event at 256 must NOT fire here.
	loop.ReadBlock(0u, 256u, sink);
	ASSERT_TRUE(sink.events.empty());

	// Next block [256, 512) — event at 256 fires exactly once.
	loop.ReadBlock(256u, 256u, sink);
	ASSERT_EQ(1u, sink.events.size());
	ASSERT_EQ(256u, sink.events[0].sampleOffset);
}

TEST(MidiLoop, EventsSplitAcrossMultipleSmallBlocks) {
	MidiLoop loop;
	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(50u,  0, 60, 100));
	loop.RecordEvent(MidiEvent::MakeNoteOn(150u, 0, 62, 100));
	loop.RecordEvent(MidiEvent::MakeNoteOn(250u, 0, 64, 100));
	loop.RecordEvent(MidiEvent::MakeNoteOff(50u + 300u,  0, 60));
	loop.RecordEvent(MidiEvent::MakeNoteOff(150u + 300u, 0, 62));
	loop.RecordEvent(MidiEvent::MakeNoteOff(250u + 300u, 0, 64));
	loop.EndRecord(1000u);

	MidiLoopCapturingSink sink;
	for (std::uint32_t s = 0; s < 1000u; s += 64u)
		loop.ReadBlock(s, 64u, sink);

	ASSERT_EQ(6u, sink.events.size());
	// Verify global sample ordering and exact values for the first pass.
	ASSERT_EQ(50u,  sink.events[0].sampleOffset);
	ASSERT_EQ(150u, sink.events[1].sampleOffset);
	ASSERT_EQ(250u, sink.events[2].sampleOffset);
	ASSERT_EQ(350u, sink.events[3].sampleOffset);
	ASSERT_EQ(450u, sink.events[4].sampleOffset);
	ASSERT_EQ(550u, sink.events[5].sampleOffset);
}

TEST(MidiLoop, LoopWrapRebasesGlobalTimestamps) {
	MidiLoop loop;
	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(100u, 0, 60, 100));
	loop.RecordEvent(MidiEvent::MakeNoteOff(200u, 0, 60));
	loop.EndRecord(1000u);

	MidiLoopCapturingSink sink;
	// One block that wraps the loop boundary at sample 1000.
	loop.ReadBlock(900u, 400u, sink);
	// Expect: nothing in 900..999 (no events in that span), then events at 1100, 1200.
	ASSERT_EQ(2u, sink.events.size());
	ASSERT_EQ(1100u, sink.events[0].sampleOffset);
	ASSERT_TRUE(sink.events[0].IsNoteOn());
	ASSERT_EQ(1200u, sink.events[1].sampleOffset);
	ASSERT_TRUE(sink.events[1].IsNoteOff());
}

TEST(MidiLoop, ResetReturnsToEmpty) {
	MidiLoop loop;
	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(0u, 0, 60, 100));
	loop.EndRecord(500u);
	ASSERT_EQ(MidiLoopState::Playing, loop.State());

	loop.Reset();
	ASSERT_EQ(MidiLoopState::Empty, loop.State());
	ASSERT_EQ(0u, loop.EventCount());
	ASSERT_EQ(0u, loop.LoopLengthSamps());
}

// HeldNotes() tracks notes that have been played (NoteOn emitted) but not yet released.
// Station::_DitchLoopTake reads HeldNotes() before calling Ditch() to enqueue NoteOff
// events, preventing stuck notes in the VST instrument.
TEST(MidiLoop, HeldNotesTracksPlayedButUnreleasedNotes) {
	MidiLoop loop;
	loop.StartRecord();
	// NoteOn with no matching NoteOff — note will remain held after playback.
	loop.RecordEvent(MidiEvent::MakeNoteOn(10u, 0, 60, 100));
	loop.EndRecord(1000u);

	// Before any ReadBlock, no notes are held.
	EXPECT_TRUE(loop.HeldNotes().none());

	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 100u, sink); // block [0,100) — plays the NoteOn at loopOffset 10.

	ASSERT_EQ(1u, sink.events.size());
	ASSERT_TRUE(sink.events[0].IsNoteOn());

	// After playback, the note should be tracked as held.
	EXPECT_TRUE(loop.HeldNotes().test(MidiLoop::NoteSlot(0, 60)));

	// Other notes and channels are not held.
	EXPECT_FALSE(loop.HeldNotes().test(MidiLoop::NoteSlot(0, 61)));
	EXPECT_FALSE(loop.HeldNotes().test(MidiLoop::NoteSlot(1, 60)));
}


TEST(MidiLoop, EventsBeyondLoopLengthAreNotPlayed) {
	MidiLoop loop;
	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(100u,  0, 60, 100));
	loop.RecordEvent(MidiEvent::MakeNoteOn(1500u, 0, 64, 100)); // beyond loop length
	loop.EndRecord(1000u);

	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 1000u, sink);
	ASSERT_EQ(1u, sink.events.size());
	ASSERT_EQ(60u, sink.events[0].data1);
}

TEST(MidiLoopTriggerCapture, FiltersPhysicalWindowBeforeSignedRotation)
{
	for (const auto rotation : { -200ll, 0ll, 200ll })
	{
		MidiLoop loop;
		loop.StartRecord();
		ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(250u, 2u, 36u, 97u)));
		ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOff(300u, 2u, 36u, 23u)));
		ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(1000u, 2u, 38u, 110u)));
		ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOff(1010u, 2u, 38u)));
		ASSERT_TRUE(loop.NormalizeTriggerCapture(1000u, rotation));
		loop.EndRecord(1000u);
		MidiLoop::ExportState saved;
		ASSERT_TRUE(loop.SnapshotForExport(saved));
		ASSERT_EQ(2u, saved.EventCount);
		EXPECT_EQ(static_cast<std::uint32_t>(250 + rotation), saved.Events[0].sampleOffset);
		EXPECT_EQ(97u, saved.Events[0].data2);
		EXPECT_EQ(23u, saved.Events[1].data2);
	}
}

TEST(MidiLoopTriggerCapture, RotatesWholeNoteAcrossSeamAndSurvivesReload)
{
	for (const auto rotation : { -200ll, 200ll })
	{
		MidiLoop source;
		source.StartRecord();
		const auto onset = rotation < 0 ? 100u : 700u;
		ASSERT_TRUE(source.RecordEvent(MidiEvent::MakeNoteOn(onset, 0u, 36u, 95u)));
		ASSERT_TRUE(source.RecordEvent(MidiEvent::MakeNoteOff(onset + 200u, 0u, 36u, 41u)));
		ASSERT_TRUE(source.NormalizeTriggerCapture(1000u, rotation));
		source.EndRecord(1000u);
		MidiLoop::ExportState saved;
		ASSERT_TRUE(source.SnapshotForExport(saved));
		ASSERT_EQ(2u, saved.EventCount);
		EXPECT_TRUE(saved.Events[0].IsNoteOff());
		EXPECT_EQ(100u, saved.Events[0].sampleOffset);
		EXPECT_TRUE(saved.Events[1].IsNoteOn());
		EXPECT_EQ(900u, saved.Events[1].sampleOffset);
		const auto spans = midi::MidiNote::ExtractSpans(saved.Events.data(), saved.EventCount, 1000u);
		ASSERT_EQ(1u, spans.size());
		EXPECT_EQ(900u, spans[0].StartSample);
		EXPECT_EQ(200u, spans[0].DurationSamples);
		io::NativeMidiSidecar::Stream asset;
		asset.LogicalLength = 1000u;
		for (std::size_t i = 0u; i < saved.EventCount; ++i)
		{
			const auto& event = saved.Events[i];
			asset.Events.push_back({event.sampleOffset, event.status, event.data1, event.data2, event.flags});
		}
		std::stringstream bytes(std::ios::in | std::ios::out | std::ios::binary);
		ASSERT_TRUE(io::NativeMidiSidecar::ToStream(asset, bytes));
		bytes.seekg(0);
		const auto loaded = io::NativeMidiSidecar::FromStream(bytes);
		ASSERT_TRUE(loaded);
		for (std::size_t i = 0u; i < saved.EventCount; ++i)
		{
			const auto& event = loaded->Events[i];
			saved.Events[i] = {event.SampleOffset, event.Status, event.Data1, event.Data2, event.Flags};
		}
		MidiLoop restored;
		ASSERT_TRUE(restored.RestoreFromExport(saved));
		for (auto* loop : { &source, &restored })
		{
			MidiLoopCapturingSink sink;
			loop->ReadBlock(800u, 500u, sink);
			ASSERT_EQ(2u, sink.events.size());
			EXPECT_TRUE(sink.events[0].IsNoteOn());
			EXPECT_EQ(900u, sink.events[0].sampleOffset);
			EXPECT_TRUE(sink.events[1].IsNoteOff());
			EXPECT_EQ(1100u, sink.events[1].sampleOffset);
			EXPECT_EQ(41u, sink.events[1].data2);
		}
	}
}

TEST(MidiLoopTriggerCapture, GuardRetainsMeasuredEarlyOnsets)
{
	struct Case { std::int64_t EventMinusTrigger; std::int64_t Delay; std::uint32_t Seam; std::uint32_t Expected; };
	for (const auto test : { Case{-3713, 3793, 4234u, 80u},
		Case{-4052, 3793, 4234u, 99741u}, Case{0, 3793, 4234u, 3793u} })
	{
		MidiLoop loop;
		loop.StartRecord();
		const auto physical = static_cast<std::uint32_t>(test.EventMinusTrigger + test.Seam);
		ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(physical, 0u, 36u, 100u)));
		ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOff(physical + 500u, 0u, 36u)));
		ASSERT_TRUE(loop.NormalizeTriggerCapture(100000u, test.Delay - test.Seam));
		loop.EndRecord(100000u);
		MidiLoop::ExportState saved;
		ASSERT_TRUE(loop.SnapshotForExport(saved));
		ASSERT_EQ(2u, saved.EventCount);
		const auto attack = std::find_if(saved.Events.begin(), saved.Events.begin() + saved.EventCount,
			[](const auto& event) { return event.IsNoteOn(); });
		ASSERT_NE(saved.Events.begin() + saved.EventCount, attack);
		EXPECT_EQ(test.Expected, attack->sampleOffset);
	}
}

TEST(MidiLoopTriggerCapture, NegativeDelayRotatesPhysicalHeldReleaseAndPreservesEqualTimeOrder)
{
	MidiLoop loop;
	loop.StartRecord();
	ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(0u, 0u, 36u, 100u)));
	// LoopTake supplies the physical source-end release before normalization.
	ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOff(999u, 0u, 36u, 17u)));
	ASSERT_TRUE(loop.RecordEvent(MidiEvent{500u, 0xb0u, 1u, 11u}));
	ASSERT_TRUE(loop.RecordEvent(MidiEvent{500u, 0xb0u, 1u, 22u}));
	ASSERT_TRUE(loop.NormalizeTriggerCapture(1000u, -200));
	loop.EndRecord(1000u);
	MidiLoop::ExportState saved;
	ASSERT_TRUE(loop.SnapshotForExport(saved));
	ASSERT_EQ(4u, saved.EventCount);
	EXPECT_EQ(300u, saved.Events[0].sampleOffset);
	EXPECT_EQ(11u, saved.Events[0].data2);
	EXPECT_EQ(300u, saved.Events[1].sampleOffset);
	EXPECT_EQ(22u, saved.Events[1].data2);
	EXPECT_TRUE(saved.Events[2].IsNoteOff());
	EXPECT_EQ(799u, saved.Events[2].sampleOffset);
	EXPECT_EQ(17u, saved.Events[2].data2);
	EXPECT_TRUE(saved.Events[3].IsNoteOn());
	EXPECT_EQ(800u, saved.Events[3].sampleOffset);
	MidiLoopCapturingSink sink;
	loop.ReadBlock(800u, 1000u, sink);
	const auto release = std::find_if(sink.events.begin(), sink.events.end(),
		[](const auto& event) { return event.IsNoteOff(); });
	ASSERT_NE(sink.events.end(), release);
	EXPECT_EQ(1799u, release->sampleOffset);
}

TEST(MidiLoopTriggerCapture, QuantisedCircularNoteUsesSameEditorAndPlaybackEndpoints)
{
	MidiLoop loop;
	loop.StartRecord();
	ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(100u, 0u, 36u, 100u)));
	ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOff(300u, 0u, 36u)));
	ASSERT_TRUE(loop.NormalizeTriggerCapture(1000u, -200));
	loop.EndRecord(1000u);
	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.GrainSamps = 200u;
	settings.Fraction = MidiQuantisationFraction::Whole;
	ASSERT_TRUE(loop.SetQuantisation(settings));
	MidiLoop::EditState state;
	ASSERT_TRUE(loop.SnapshotForEdit(state));
	const auto targets = midi::MidiGridTargets::Build(state);
	ASSERT_EQ(1u, targets.Notes.size());
	EXPECT_EQ(0u, targets.Notes[0].Start);
	EXPECT_EQ(200u, targets.Notes[0].End);
	EXPECT_LT(targets.Notes[0].Off, state.EventCount);
	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 300u, sink);
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_TRUE(sink.events[0].IsNoteOn());
	EXPECT_EQ(0u, sink.events[0].sampleOffset);
	EXPECT_TRUE(sink.events[1].IsNoteOff());
	EXPECT_EQ(200u, sink.events[1].sampleOffset);
	EXPECT_TRUE(midi::MidiEditOperations::RemoveNote(state, targets.Notes[0].On));
	EXPECT_EQ(0u, state.EventCount);
}

TEST(MidiLoopTriggerCapture, HoverTargetsMatchRenderedNotesAfterPredelayRotation)
{
	for (const bool quantised : {false, true})
	{
		SCOPED_TRACE(quantised);
		MidiLoop loop;
		auto model = std::make_shared<MidiModel>(MidiModelParams());
		loop.AttachModel(model);
		loop.StartRecord();
		ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(100u, 0u, 60u, 100u)));
		ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOff(300u, 0u, 60u)));
		ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(500u, 0u, 60u, 100u)));
		ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOff(600u, 0u, 60u)));
		ASSERT_TRUE(loop.NormalizeTriggerCapture(1000u, -200));
		loop.EndRecord(1000u);
		MidiQuantisationSettings settings;
		settings.Enabled = quantised;
		settings.GrainSamps = 200u;
		settings.Fraction = MidiQuantisationFraction::Whole;
		settings.PhaseOffsetSamps = quantised ? 600 : 0;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		ASSERT_TRUE(loop.UpdateModelFromEvents(1000u, true));
		MidiLoop::EditState state;
		ASSERT_TRUE(loop.SnapshotForEdit(state));
		const auto targets = midi::MidiGridTargets::Build(state);
		ASSERT_EQ(2u, targets.Notes.size());
		const std::array<midi::MidiNote, 2> expected = quantised
			? std::array{midi::MidiNote{0u, 100u, 0u, 60u, 100u, 0u},
				midi::MidiNote{600u, 200u, 0u, 60u, 100u, 0u}}
			: std::array{midi::MidiNote{300u, 100u, 0u, 60u, 100u, 0u},
				midi::MidiNote{900u, 200u, 0u, 60u, 100u, MidiEvent::TriggerSeamEndpoint}};
		for (std::size_t i = 0u; i < expected.size(); ++i)
		{
			const auto& note = expected[i];
			const auto hover = targets.Resolve(note.StartSample + 1u, note.Note, nullptr);
			ASSERT_TRUE(hover.NoteIndex);
			EXPECT_EQ(i, *hover.NoteIndex);
			EXPECT_EQ(note.Flags, targets.Notes[*hover.NoteIndex].Flags);
			EXPECT_TRUE(model->EditorNoteMatches(*hover.NoteIndex, note, 1000u));
		}
	}
}

TEST(MidiLoopTriggerCapture, CircularOverdubPreservesOneAttackAndPunchesBothSidesOfSeam)
{
	for (const auto rotation : {-200ll, 200ll})
	for (const auto targetLength : {1000u, 2000u})
	for (const bool punched : {false, true})
	{
		MidiLoop source;
		source.StartRecord();
		const auto onset = rotation < 0 ? 100u : 700u;
		ASSERT_TRUE(source.RecordEvent(MidiEvent::MakeNoteOn(onset, 0u, 36u, 93u)));
		ASSERT_TRUE(source.RecordEvent(MidiEvent::MakeNoteOff(onset + 200u, 0u, 36u)));
		ASSERT_TRUE(source.NormalizeTriggerCapture(1000u, rotation));
		source.EndRecord(1000u);
		MidiLoop::ExportState saved;
		ASSERT_TRUE(source.SnapshotForExport(saved));
		const midi::MidiPunchWindow window{50u, 80u};
		midi::MidiOverdubRenderParams params;
		params.SourceEvents = saved.Events.data();
		params.SourceEventCount = saved.EventCount;
		params.SourceLoopLengthSamps = 1000u;
		params.TargetLoopLengthSamps = targetLength;
		params.PunchWindows = punched ? &window : nullptr;
		params.PunchWindowCount = punched ? 1u : 0u;
		std::array<MidiEvent, MidiLoop::DefaultCapacity> built;
		const auto count = midi::BuildMidiOverdubBaseEvents(params, built.data(), built.size());
		const auto notes = midi::MidiNote::ExtractSpans(built.data(), count, targetLength);
		ASSERT_EQ(targetLength / 1000u + (punched ? 1u : 0u), notes.size());
		std::uint32_t duration = 0u;
		for (const auto& note : notes)
		{
			duration += note.DurationSamples;
			EXPECT_NE(0u, note.StartSample); // Crossing a repeat cannot fabricate an attack.
		}
		EXPECT_EQ(200u * (targetLength / 1000u) - (punched ? 30u : 0u), duration);
		// Final take normalization may rotate an already circular source pair.
		MidiLoop target;
		target.StartRecord();
		for (std::size_t i = 0u; i < count; ++i) ASSERT_TRUE(target.RecordEvent(built[i]));
		ASSERT_TRUE(target.NormalizeTriggerCapture(targetLength, 0));
		target.EndRecord(targetLength);
		MidiLoop::ExportState roundtrip;
		ASSERT_TRUE(target.SnapshotForExport(roundtrip));
		const auto restoredNotes = midi::MidiNote::ExtractSpans(roundtrip.Events.data(), roundtrip.EventCount, targetLength);
		std::uint32_t restoredDuration = 0u;
		for (const auto& note : restoredNotes) restoredDuration += note.DurationSamples;
		EXPECT_EQ(duration, restoredDuration);
	}
}

TEST(MidiLoopTriggerCapture, LoopTakeOverdubRebaseKeepsCircularDuration)
{
	auto source = MakeLoopTake("circular-source");
	source->Record({}, "station", {0u}, {""});
	source->Play(0u, 1000u, 0u);
	const std::array events{
		MidiEvent::MakeNoteOff(100u, 0u, 36u).WithFlags(MidiEvent::TriggerSeamEndpoint),
		MidiEvent::MakeNoteOn(900u, 0u, 36u, 93u).WithFlags(MidiEvent::TriggerSeamEndpoint)};
	source->GetMidiLoops()[0]->ReplaceRecordedEvents(events.data(), events.size(), 1000u);
	auto target = MakeLoopTake("circular-target");
	target->Overdub({}, "station", {0u}, {""}, source);
	target->Play(0u, 1000u, 0u);
	MidiLoop::ExportState saved;
	ASSERT_TRUE(target->GetMidiLoops()[0]->SnapshotForExport(saved));
	const auto notes = midi::MidiNote::ExtractSpans(saved.Events.data(), saved.EventCount, 1000u);
	ASSERT_EQ(1u, notes.size());
	EXPECT_EQ(900u, notes[0].StartSample);
	EXPECT_EQ(200u, notes[0].DurationSamples);
}

TEST(MidiLoop, SnapshotForExportSkipsEventsOutsidePlayableWindow) {
	MidiLoop loop;
	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(100u, 0, 60, 100));
	loop.RecordEvent(MidiEvent::MakeNoteOn(1500u, 0, 64, 100));
	loop.EndRecord(1000u);

	MidiLoop::ExportState saved;
	ASSERT_TRUE(loop.SnapshotForExport(saved));
	ASSERT_EQ(1000u, saved.LoopLengthSamps);
	ASSERT_EQ(1u, saved.EventCount);
	EXPECT_EQ(100u, saved.Events[0].sampleOffset);
	EXPECT_EQ(60u, saved.Events[0].data1);
}

TEST(MidiLoop, AttachedModelUpdatesFromRecordedNoteSpans) {
	MidiLoop loop;
	auto model = std::make_shared<MidiModel>(MidiModelParams());
	loop.AttachModel(model);

	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(100u, 0, 60, 100));
	loop.RecordEvent(MidiEvent::MakeNoteOff(500u, 0, 60));

	ASSERT_TRUE(loop.UpdateModelFromEvents(1000u, true));
	EXPECT_EQ(1u, model->NoteInstanceCount());
	EXPECT_FALSE(loop.UpdateModelFromEvents(1000u, false));
}

TEST(MidiLoop, AttachedModelClampsRecordingNoteToDisplayLength) {
	MidiLoop loop;
	auto model = std::make_shared<MidiModel>(MidiModelParams());
	loop.AttachModel(model);

	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(250u, 0, 64, 90));

	ASSERT_TRUE(loop.UpdateModelFromEvents(1000u, true));
	EXPECT_EQ(1u, model->NoteInstanceCount());
}

TEST(MidiModelDisc, EmptyLoopWithLengthStillRendersDiscInstance) {
	auto model = std::make_shared<MidiModel>(MidiModelParams());
	model->UpdateModel({}, 1000u);

	// No notes, but the middle-C plane disc is always present so the loop
	// remains a reliable hover/select target.
	EXPECT_EQ(0u, model->NoteInstanceCount());
	EXPECT_GE(model->TotalInstanceCount(), 1u);
}

TEST(MidiModelDisc, ZeroLengthLoopRendersNoInstances) {
	auto model = std::make_shared<MidiModel>(MidiModelParams());
	model->UpdateModel({}, 0u);

	EXPECT_EQ(0u, model->NoteInstanceCount());
	EXPECT_EQ(0u, model->TotalInstanceCount());
}

TEST(MidiModelDisc, LoopWithNotesRendersDiscPlusEachNote) {
	MidiLoop loop;
	auto model = std::make_shared<MidiModel>(MidiModelParams());
	loop.AttachModel(model);

	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(100u, 0, 60, 100));
	loop.RecordEvent(MidiEvent::MakeNoteOff(500u, 0, 60));

	ASSERT_TRUE(loop.UpdateModelFromEvents(1000u, true));
	EXPECT_EQ(1u, model->NoteInstanceCount());
	// One disc instance is appended on top of the per-note instances.
	EXPECT_EQ(model->NoteInstanceCount() + 1u, model->TotalInstanceCount());
}

TEST(LoopTakeMidiVisualization, RecordCreatesMidiModelChild)
{
	auto take = MakeLoopTake();

	take->Record({}, "station", { 3u });

	auto child = take->TryGetChild(1u);
	auto midiModel = std::dynamic_pointer_cast<MidiModel>(child);
	ASSERT_NE(nullptr, midiModel);
	EXPECT_EQ(0u, midiModel->NoteInstanceCount());
}

TEST(LoopTakeMidiVisualization, PlayFinalizesMidiModelSpans)
{
	auto take = MakeLoopTake();
	take->Record({}, "station", { 3u });
	ASSERT_EQ(1u, take->GetMidiLoops().size());
	auto midiLoop = take->GetMidiLoops()[0];
	auto midiModel = midiLoop->Model();
	ASSERT_NE(nullptr, midiModel);

	EXPECT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 3, 60, 100), 0u));
	take->EndMultiWrite(480u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOff(0u, 3, 60), 0u));

	take->Play(0ul, 960ul, 0u);
	EXPECT_TRUE(midiLoop->UpdateModelFromEvents(960u, true));

	EXPECT_EQ(1u, midiModel->NoteInstanceCount());
}

class RecordingMidiModel : public MidiModel
{
public:
	explicit RecordingMidiModel(bool drawRing) :
		gui::GuiModel(Params(drawRing)), MidiModel(Params(drawRing)) {}
	using MidiModel::ApplyPendingModelUpdate;

	const std::vector<float>& Attribute(unsigned int index) const
	{
		return _backInstanceAttributes.at(index).Data;
	}

private:
	static MidiModelParams Params(bool drawRing)
	{
		MidiModelParams params;
		params.DrawSelectionRing = drawRing;
		return params;
	}
};

TEST(LoopTakeMidiVisualization, RecordingSnapshotsRefitExistingNotesWhenPitchExtremesGrow)
{
	MidiLoop loop;
	auto model = std::make_shared<RecordingMidiModel>(false);
	constexpr float takeHeight = 120.0f, radialScale = 0.8f;
	constexpr auto displayInterval = constants::DefaultSampleRate / 30u + 1u;
	model->SetModelScale(radialScale);
	loop.AttachModel(model);
	loop.StartRecord();
	ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(100u, 0u, 60u, 90u)));

	// MIDI ingress and periodic jobs use this throttled, immutable snapshot path.
	// Each display interval just exceeds 1/30 second; nothing forces a synchronous rebuild.
	auto generation = model->EditorModelGeneration();
	ASSERT_TRUE(loop.QueueModelUpdateFromEvents(displayInterval, false));
	EXPECT_EQ(generation, model->EditorModelGeneration());
	EXPECT_EQ(0u, model->NoteInstanceCount());
	// A new source event cannot mutate the already queued model snapshot.
	ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(displayInterval + 10u, 0u, 58u, 90u)));
	const auto singleRange = model->PrepareSceneGeometry();
	EXPECT_EQ((MidiModel::PitchRange{60, 60}), singleRange);
	EXPECT_EQ(++generation, model->EditorModelGeneration());
	ASSERT_EQ(1u, model->NoteInstanceCount());
	model->SetSceneLayout(takeHeight / radialScale, singleRange);
	const auto single = MidiModel::FitPitch(60, takeHeight / radialScale, singleRange, radialScale);
	EXPECT_FLOAT_EQ(0.0f, single.first);
	EXPECT_NEAR(18.0f, single.second * radialScale, 0.0001f);

	ASSERT_TRUE(loop.QueueModelUpdateFromEvents(2u * displayInterval, false));
	EXPECT_EQ(generation, model->EditorModelGeneration());
	EXPECT_EQ(1u, model->NoteInstanceCount());
	const auto lowRange = model->PrepareSceneGeometry();
	EXPECT_EQ((MidiModel::PitchRange{58, 60}), lowRange);
	EXPECT_EQ(++generation, model->EditorModelGeneration());
	EXPECT_EQ(2u, model->NoteInstanceCount());
	model->SetSceneLayout(takeHeight / radialScale, lowRange);
	const auto previous = MidiModel::FitPitch(60, takeHeight / radialScale, lowRange, radialScale);
	EXPECT_GT(previous.first, single.first); // The already recorded note moves with the new scale.

	ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(2u * displayInterval + 10u, 0u, 84u, 90u)));
	ASSERT_TRUE(loop.QueueModelUpdateFromEvents(3u * displayInterval, false));
	EXPECT_EQ(generation, model->EditorModelGeneration());
	EXPECT_EQ(2u, model->NoteInstanceCount());
	const auto fullRange = model->PrepareSceneGeometry();
	EXPECT_EQ((MidiModel::PitchRange{58, 84}), fullRange);
	EXPECT_EQ(++generation, model->EditorModelGeneration());
	EXPECT_EQ(3u, model->NoteInstanceCount());
	model->SetSceneLayout(takeHeight / radialScale, fullRange);
	const auto current = MidiModel::FitPitch(60, takeHeight / radialScale, fullRange, radialScale);
	EXPECT_LT(current.first, previous.first);
	EXPECT_LT(current.second, previous.second);
	const auto lowest = MidiModel::FitPitch(58, takeHeight / radialScale, fullRange, radialScale);
	const auto highest = MidiModel::FitPitch(84, takeHeight / radialScale, fullRange, radialScale);
	EXPECT_GE((lowest.first - lowest.second * 0.5f) * radialScale, -takeHeight * 0.5f);
	EXPECT_LE((highest.first + highest.second * 0.5f) * radialScale, takeHeight * 0.5f);
	EXPECT_NEAR((highest.first - lowest.first) / 26.0f,
		(current.first - lowest.first) / 2.0f, 0.0001f); // Semitones keep their proportional spacing.
	EXPECT_FLOAT_EQ(-61.0f, model->Attribute(1u)[4u + 3u]); // Original pitch/event identity survives refitting.
	EXPECT_EQ(generation, model->EditorModelGeneration());
	EXPECT_EQ(fullRange, model->PrepareSceneGeometry()); // No queued content means no frame-by-frame rebuild.
	EXPECT_EQ(generation, model->EditorModelGeneration());
}

TEST(LoopTakeMidiVisualization, SilentRecordingRingGrowsThroughUpdateJobs)
{
	auto take = MakeLoopTake();
	take->Record({}, "station", { 0u });
	auto model = std::make_shared<RecordingMidiModel>(true);
	take->GetMidiLoops()[0]->AttachModel(model);

	float previousRadius = 50.0f;
	for (const auto elapsed : { 24000u, 48000u, 96000u })
	{
		take->EndMultiWrite(elapsed - take->NumRecordedSamps(), true, Audible::AUDIOSOURCE_ADC);
		const auto jobs = take->CommitChanges();
		const auto job = std::find_if(jobs.begin(), jobs.end(), [](const actions::JobAction& action)
		{
			return action.JobActionType == actions::JobAction::JOB_UPDATELOOPS;
		});
		ASSERT_NE(jobs.end(), job);
		take->OnAction(*job);
		model->ApplyPendingModelUpdate();
		ASSERT_EQ(1u, model->TotalInstanceCount());
		const auto radius = model->Attribute(1u)[0u];
		EXPECT_GT(radius, previousRadius);
		previousRadius = radius;
		EXPECT_FALSE(take->GetMidiLoops()[0]->UpdateModelFromEvents(elapsed));
		EXPECT_FALSE(take->GetMidiLoops()[0]->UpdateModelFromEvents(elapsed + 1u));
	}

	take->Play(0u, 96000u, 0u);
	EXPECT_FLOAT_EQ(previousRadius, model->Attribute(1u)[0u]);
}

TEST(LoopTakeMidiVisualization, NotesGrowWithSilentSharedRingDuringRecordingGaps)
{
	auto take = MakeLoopTake();
	take->Record({}, "station", { 0u, 1u });
	auto ring = std::make_shared<RecordingMidiModel>(true);
	auto notes = std::make_shared<RecordingMidiModel>(false);
	take->GetMidiLoops()[0]->AttachModel(ring);
	take->GetMidiLoops()[1]->AttachModel(notes);
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 1u, 72u, 100u), 0u));
	take->EndMultiWrite(2000u, true, Audible::AUDIOSOURCE_ADC);
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOff(0u, 1u, 72u), 0u));

	float previousRadius = 50.0f;
	for (const auto elapsed : { 24000u, 48000u, 96000u })
	{
		take->EndMultiWrite(elapsed - take->NumRecordedSamps(), true, Audible::AUDIOSOURCE_ADC);
		actions::JobAction update;
		update.JobActionType = actions::JobAction::JOB_UPDATELOOPS;
		take->OnAction(update);
		ring->ApplyPendingModelUpdate();
		notes->ApplyPendingModelUpdate();
		ASSERT_EQ(1u, ring->TotalInstanceCount());
		ASSERT_EQ(1u, notes->NoteInstanceCount());
		const auto radius = ring->Attribute(1u)[0u];
		EXPECT_GT(radius, previousRadius);
		EXPECT_FLOAT_EQ(radius, notes->Attribute(1u)[0u]);
		EXPECT_NEAR(radius * 12.0f * 0.035f, notes->Attribute(0u)[2u], 0.0001f);
		EXPECT_NEAR(radius * 0.035f, notes->Attribute(1u)[1u], 0.0001f);
		previousRadius = radius;
	}

	take->Play(0u, 96000u, 0u);
	EXPECT_FLOAT_EQ(previousRadius, ring->Attribute(1u)[0u]);
	EXPECT_FLOAT_EQ(previousRadius, notes->Attribute(1u)[0u]);
}

TEST(LoopTakeMidiVisualization, FinalGeometrySupersedesPendingRecordingGeometry)
{
	auto take = MakeLoopTake();
	take->Record({}, "station", { 0u });
	auto model = std::make_shared<RecordingMidiModel>(true);
	take->GetMidiLoops()[0]->AttachModel(model);
	take->EndMultiWrite(24000u, true, Audible::AUDIOSOURCE_ADC);
	actions::JobAction update;
	update.JobActionType = actions::JobAction::JOB_UPDATELOOPS;
	take->OnAction(update);

	// Finish before the render thread consumes the earlier recording snapshot.
	take->Play(0u, 96000u, 0u);
	const auto finalRadius = model->Attribute(1u)[0u];
	const auto generation = model->EditorModelGeneration();
	model->ApplyPendingModelUpdate();
	EXPECT_EQ(generation, model->EditorModelGeneration());
	EXPECT_FLOAT_EQ(finalRadius, model->Attribute(1u)[0u]);
}

TEST(LoopTakeMidiVisualization, RecordMatchesConfiguredMidiDevices)
{
	auto take = MakeLoopTake();
	take->Record({}, "station", { 3u }, { "Keys A", "Keys B" });

	auto firstMidiModel = std::dynamic_pointer_cast<MidiModel>(take->TryGetChild(1u));
	auto secondMidiModel = std::dynamic_pointer_cast<MidiModel>(take->TryGetChild(2u));
	ASSERT_NE(nullptr, firstMidiModel);
	ASSERT_NE(nullptr, secondMidiModel);
	// Device/channel streams remain separate loops, but share one visible pick ring.
	EXPECT_EQ(1u, firstMidiModel->TotalInstanceCount());
	EXPECT_EQ(0u, secondMidiModel->TotalInstanceCount());

	EXPECT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 3, 60, 100), "Keys A", 0u));
	EXPECT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 3, 61, 100), "Keys B", 0u));
	EXPECT_FALSE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 3, 62, 100), "Keys C", 0u));
	EXPECT_FALSE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 2, 63, 100), "Keys A", 0u));
}

TEST(LoopTakeMidiTiming, ResolveMidiRecordSampleCompensatesQueueDelay)
{
	EXPECT_EQ(200u, LoopTake::ResolveMidiRecordSample(1200u, 1600u, 600u));
	EXPECT_EQ(0u, LoopTake::ResolveMidiRecordSample(700u, 1600u, 600u));
	EXPECT_EQ(600u, LoopTake::ResolveMidiRecordSample(1650u, 1600u, 600u));
}

TEST(LoopTakeMidiTiming, FirstMasterRecordsFromMidiPressBeforeAudioTakeIsPublished)
{
	auto take = MakeLoopTake();
	take->Record({}, "station", { 0u }, {}, {}, 0u, 1000u);
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(1200u, 0u, 38u, 100u), 1300u));
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(1600u, 0u, 36u, 100u), 1700u));
	take->Play(0u, 2000u, 0u);

	ASSERT_EQ(1u, take->GetMidiLoops().size());
	MidiEvent event{};
	ASSERT_TRUE(take->GetMidiLoops()[0]->TryGetEvent(0u, event));
	EXPECT_EQ(200u, event.sampleOffset);
	ASSERT_TRUE(take->GetMidiLoops()[0]->TryGetEvent(1u, event));
	EXPECT_EQ(600u, event.sampleOffset);
	EXPECT_EQ(0u, LoopTake::ResolveMidiRecordSampleFromTrigger(900u, 1000u));
	EXPECT_EQ(200u, LoopTake::ResolveMidiRecordSampleFromTrigger(100u, 0xffff'ff9cu));
}

static void CheckFirstMidiMasterRepeats(bool prepareWhileIngressIsPending)
{
	auto station = MakeStation("midi-master");
	auto take = MakeLoopTake();
	auto clock = std::make_shared<Timer>();
	station->SetClock(clock);
	station->AddTake(take);
	station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::All);

	constexpr std::uint32_t triggerSample = 10000u;
	constexpr std::uint32_t loopLength = 88200u;
	constexpr std::uint32_t stopSample = triggerSample + loopLength;
	constexpr std::uint32_t grace = 4410u;
	constexpr std::uint32_t activationSample = stopSample + grace;
	constexpr std::uint32_t gridOnset = 22050u;
	audio::PlaybackRateHistory history(16u);
	ASSERT_TRUE(history.Append(triggerSample - 128u, { 1.0, 1.0, 1.0, 128u, 1u }));
	clock->Tick(triggerSample, 0u);
	take->ConfigureTriggerCapture({ triggerSample, 0, 2u * grace, 0u, 0u });
	take->Record({}, station->Name(), { 0u }, {}, {}, 0u, triggerSample);
	station->CommitChanges();
	ASSERT_EQ(1u, take->GetMidiLoops().size());

	MidiLoopCapturingOutputSink output;
	output.events.reserve(4u);
	std::uint32_t deviceSample = triggerSample;
	const auto runBlock = [&](std::uint32_t frames, bool readMidi)
	{
		station->ApplyFirstMasterRecordingAtAudioBoundary(*clock, deviceSample);
		clock->AdvanceMusicalTransport();
		audio::PlaybackRateBlock block{ 1.0, 1.0, 1.0, frames, 1u };
		block.MasterPositionWhole = clock->AbsoluteSamplePos();
		block.MasterPositionFraction = clock->MusicalFractionAtAudioBoundary();
		block.MasterLength = clock->SeedSourceLength();
		ASSERT_TRUE(history.Append(deviceSample, block));
		take->BeginPlaybackRateBlock(block, deviceSample, &history, false, 1.0);
		clock->SetBlockMusicalAdvance(block.Advance(frames), block.RateAt(0u));
		station->BeginCaptureAudioBoundary(deviceSample, clock->SceneSamplePos(), clock->AbsoluteSamplePos());
		if (readMidi)
			EXPECT_EQ(1u, take->ReadMidiBlock(deviceSample, frames, output));
		take->EndMultiPlay(frames);
		take->EndMultiWrite(frames, true, Audible::AUDIOSOURCE_ADC);
		clock->Tick(frames, 0u);
		deviceSample += frames;
	};
	ASSERT_NO_FATAL_FAILURE(runBlock(prepareWhileIngressIsPending ? loopLength : loopLength + grace, false));
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(triggerSample + 22000u, 0u, 60u, 100u), deviceSample));
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOff(triggerSample + 23000u, 0u, 60u), deviceSample));

	actions::TriggerAction stop;
	stop.ActionType = actions::TriggerAction::TRIGGER_REC_END;
	stop.TargetId = take->Id();
	stop.SampleCount = loopLength;
	stop.MidiSample = stopSample;
	io::UserConfig config{};
	config.Audio.SampleRate = 44100u;
	stop.SetUserConfig(config);
	ASSERT_TRUE(station->OnAction(stop).IsEaten);
	station->CommitChanges();
	ASSERT_TRUE(take->FirstMasterActivationPending());
	ASSERT_TRUE(take->MidiTriggerCapturePending());
	ASSERT_EQ(loopLength, take->VisualLoopLengthSamps());
	if (prepareWhileIngressIsPending)
	{
		ASSERT_NO_FATAL_FAILURE(runBlock(grace, true));
		EXPECT_TRUE(output.events.empty());
		EXPECT_EQ(0u, clock->SeedSourceLength());
		ASSERT_TRUE(take->FirstMasterActivationPending());
	}

	ASSERT_EQ(activationSample, deviceSample);
	take->CompleteMidiIngressPump(deviceSample);
	ASSERT_FALSE(take->MidiTriggerCapturePending());
	ASSERT_EQ(2u, take->GetMidiLoops().front()->EventCount());
	EXPECT_TRUE(take->ResolvedMidiQuantisation().Enabled);
	EXPECT_EQ(MidiQuantisationFraction::Quarter, take->ResolvedMidiQuantisation().Fraction);

	// Let one repeat settle. Each subsequent read covers the grid line and
	// the late onset the stale cursor would emit at the same phase each lap.
	constexpr std::uint32_t lead = 32u;
	constexpr std::uint32_t readFrames = grace + 2048u;
	ASSERT_NO_FATAL_FAILURE(runBlock(loopLength + gridOnset - grace - lead, false));
	ASSERT_FALSE(take->FirstMasterActivationPending());
	ASSERT_EQ(loopLength, clock->SeedSourceLength());
	for (const auto repeat : { 2u, 3u })
	{
		SCOPED_TRACE(repeat);
		ASSERT_EQ(gridOnset - lead, clock->SampOffset());
		const auto expectedOnset = deviceSample + gridOnset - clock->SampOffset();
		EXPECT_EQ(triggerSample + repeat * loopLength + gridOnset, expectedOnset);
		output.events.clear();
		ASSERT_NO_FATAL_FAILURE(runBlock(readFrames, true));
		const auto onset = std::find_if(output.events.begin(), output.events.end(),
			[](const auto& captured) { return captured.event.IsNoteOn(); });
		ASSERT_NE(output.events.end(), onset);
		EXPECT_EQ(expectedOnset, onset->event.sampleOffset);
		EXPECT_EQ(1, std::count_if(output.events.begin(), output.events.end(),
			[](const auto& captured) { return captured.event.IsNoteOn(); }));
		if (repeat == 2u)
			ASSERT_NO_FATAL_FAILURE(runBlock(loopLength - readFrames, false));
	}
}

TEST(LoopTakeMidiTiming, FirstMasterRepeatsOnTransportGridAfterPendingIngress)
{
	CheckFirstMidiMasterRepeats(true);
}

TEST(LoopTakeMidiTiming, FirstMasterRepeatsOnTransportGridWhenIngressIsReady)
{
	CheckFirstMidiMasterRepeats(false);
}

enum class PredelayGridTransition { Stable, RateChange, Reclock, RemoveMaster };

static void CheckPredelayRepeatsOnAcceptedMasterGrid(int startFromActivation, double delayMs,
	PredelayGridTransition transition = PredelayGridTransition::Stable)
{
	auto station = MakeStation("predelay-grid");
	auto master = MakeLoopTake();
	auto clock = std::make_shared<Timer>();
	station->SetClock(clock);
	station->SetSampleRate(48000.0f);
	station->SetVisible(true);
	station->SetEnabled(true);
	station->AddTake(master);
	station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::All);

	constexpr std::uint32_t loopLength = 48000u;
	constexpr std::uint32_t activation = 200000u;
	constexpr std::uint32_t masterStart = activation - loopLength - 5000u;
	constexpr std::uint32_t stopSample = masterStart + loopLength;
	const auto trigger = static_cast<std::uint32_t>(activation + startFromActivation);
	const auto effective = static_cast<std::uint32_t>(trigger - std::llround(delayMs * 48.0));
	audio::PlaybackRateHistory history(16u);
	ASSERT_TRUE(history.Append(100000u, { 1.0, 1.0, 1.0, masterStart - 100000u }));
	clock->Tick(masterStart, 0u);
	master->ConfigureTriggerCapture({ masterStart, 0, 9600u, 0u, 0u });
	master->Record({}, station->Name(), { 0u }, {}, {}, 0u, masterStart);
	station->CommitChanges();

	std::uint32_t deviceSample = masterStart;
	std::shared_ptr<LoopTake> take;
	MidiLoopCapturingOutputSink output;
	output.events.reserve(4u);
	const auto runBlock = [&](std::uint32_t frames, bool readMidi = false, double rate = 1.0)
	{
		station->ApplyFirstMasterRecordingAtAudioBoundary(*clock, deviceSample);
		clock->AdvanceMusicalTransport();
		audio::PlaybackRateBlock block{ rate, rate, 1.0, frames };
		block.MasterPositionWhole = clock->AbsoluteSamplePos();
		block.MasterPositionFraction = clock->MusicalFractionAtAudioBoundary();
		block.MasterRecordingRate = clock->MasterRecordingPlaybackRate();
		block.MasterLength = clock->SeedSourceLength();
		ASSERT_TRUE(history.Append(deviceSample, block));
		station->BeginPlaybackRateBlock(block, deviceSample, &history, false, 1.0);
		station->BeginCaptureAudioBoundary(deviceSample, clock->SceneSamplePos(), clock->AbsoluteSamplePos(),
			std::nullopt, {}, clock.get());
		if (readMidi) take->ReadMidiBlock(deviceSample, frames, output);
		for (const auto& active : { master, take })
			if (active)
			{
				active->EndMultiPlay(frames);
				active->EndMultiWrite(frames, true, Audible::AUDIOSOURCE_ADC);
			}
		clock->SetBlockMusicalAdvance(block.Advance(frames, block.MasterRecordingRate), block.RateAt(0u));
		clock->Tick(frames, 0u);
		deviceSample += frames;
	};
	const auto firstStopBoundary = (std::min)(trigger, activation);
	if (transition == PredelayGridTransition::Stable || transition == PredelayGridTransition::RemoveMaster)
		ASSERT_NO_FATAL_FAILURE(runBlock(firstStopBoundary - masterStart));
	else
	{
		ASSERT_NO_FATAL_FAILURE(runBlock(firstStopBoundary - masterStart - 1024u));
		if (transition == PredelayGridTransition::Reclock) clock->Clear();
		ASSERT_NO_FATAL_FAILURE(runBlock(1024u, false, transition == PredelayGridTransition::RateChange ? 1.5 : 1.0));
	}
	ASSERT_TRUE(master->RecordMidiEvent(MidiEvent::MakeNoteOn(masterStart + 12000u, 0u, 59u, 100u), deviceSample));
	ASSERT_TRUE(master->RecordMidiEvent(MidiEvent::MakeNoteOff(masterStart + 12500u, 0u, 59u), deviceSample));

	io::UserConfig config;
	config.Audio.SampleRate = 48000u;
	actions::TriggerAction stop;
	stop.ActionType = actions::TriggerAction::TRIGGER_REC_END;
	stop.TargetId = master->Id();
	stop.SampleCount = loopLength;
	stop.MidiSample = stopSample;
	stop.SetUserConfig(config);
	ASSERT_TRUE(station->OnAction(stop).IsEaten);
	station->CommitChanges();
	ASSERT_TRUE(clock->PendingRecordingSeedOnOwner());

	actions::TriggerAction start;
	start.ActionType = actions::TriggerAction::TRIGGER_REC_START;
	start.MidiSample = trigger;
	start.PreDelayMs = delayMs;
	start.MidiInputDevices = { "Keys" };
	start.SetUserConfig(config);
	if (trigger >= activation)
	{
		master->CompleteMidiIngressPump(activation);
		ASSERT_FALSE(master->MidiTriggerCapturePending());
		ASSERT_NO_FATAL_FAILURE(runBlock(trigger - activation, false,
			transition == PredelayGridTransition::RateChange ? 0.5 : 1.0));
		ASSERT_EQ(loopLength, clock->SeedSourceLength());
		ASSERT_FALSE(clock->PendingRecordingSeedOnOwner());
	}
	if (transition == PredelayGridTransition::RemoveMaster)
	{
		station->CommitChanges(); // Drain the callback receipt before owner-side removal.
		ASSERT_TRUE(clock->RecordingSeedAnchorAtAudioBoundary());
		ASSERT_TRUE(station->DitchTake(master));
		ASSERT_FALSE(clock->RecordingSeedAnchorAtAudioBoundary());
		EXPECT_EQ(loopLength, clock->SeedSourceLength());
		return;
	}
	const auto started = station->OnAction(start);
	ASSERT_TRUE(started.IsEaten);
	take = station->GetLoopTakes().back();
	ASSERT_EQ(started.TargetId, take->Id());
	station->CommitChanges();
	if (trigger < activation)
	{
		ASSERT_NO_FATAL_FAILURE(runBlock(activation - trigger));
		master->CompleteMidiIngressPump(activation);
		ASSERT_FALSE(master->MidiTriggerCapturePending());
	}
	// The 512 extra source samples before acceptance are balanced by the 512
	// fewer after it. Playback settles at unity, but device subtraction at
	// the anchor would still save a grid origin 512 samples away.
	if (transition == PredelayGridTransition::RateChange) ASSERT_NO_FATAL_FAILURE(runBlock(512u, false, 0.5));
	ASSERT_NO_FATAL_FAILURE(runBlock(8192u));
	ASSERT_EQ(loopLength, clock->SeedSourceLength());
	ASSERT_FALSE(clock->PendingRecordingSeedOnOwner());
	ASSERT_TRUE(history.Query(effective));
	ASSERT_EQ(effective >= activation, history.QueryMusicalPosition(effective).has_value());
	const auto anchor = clock->RecordingSeedAnchorAtAudioBoundary();
	ASSERT_TRUE(anchor);
	ASSERT_EQ(activation, anchor->DeviceSample);
	if (transition == PredelayGridTransition::Reclock)
	{
		EXPECT_EQ(activation - 1024u, anchor->EpochStartDeviceSample);
		EXPECT_EQ(0u, take->MidiQuantisationTransportStartSamps());
		return;
	}
	if (transition == PredelayGridTransition::RateChange)
		EXPECT_EQ(872u, take->MidiQuantisationTransportStartSamps());

	auto settings = take->MidiQuantisation();
	settings.GrainSamps = clock->QuantiseSamps();
	take->SetMidiQuantisation(settings);
	const auto interval = take->ResolvedMidiQuantisation().GridInterval();
	ASSERT_GT(interval, 0u);
	ASSERT_EQ(0u, loopLength % interval);
	const auto minimumNote = (std::max)(trigger, effective) + 3000u;
	const auto expectedRecordingOnset = static_cast<std::uint32_t>(masterStart
		+ ((minimumNote - masterStart + interval - 1u) / interval) * interval);
	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(expectedRecordingOnset - 100u, 0u, 60u, 100u), "Keys");
	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOff(expectedRecordingOnset + 400u, 0u, 60u), "Keys");
	ASSERT_NO_FATAL_FAILURE(runBlock(trigger + loopLength - deviceSample));
	stop.TargetId = take->Id();
	stop.MidiSample = trigger + loopLength;
	ASSERT_TRUE(station->OnAction(stop).IsEaten);
	station->CompleteMidiIngressPump(trigger + loopLength + 12000u);
	ASSERT_FALSE(take->MidiTriggerCapturePending());
	ASSERT_FALSE(take->IsCaptureCancelled());
	ASSERT_EQ(loopLength, take->VisualLoopLengthSamps());
	station->CommitChanges();

	ASSERT_NO_FATAL_FAILURE(runBlock(loopLength));
	const auto recordingPhase = (expectedRecordingOnset - masterStart) % loopLength;
	constexpr auto lead = 2048u;
	const auto toOnset = (loopLength + recordingPhase - clock->SampOffset()) % loopLength;
	ASSERT_GT(toOnset, lead);
	ASSERT_NO_FATAL_FAILURE(runBlock(toOnset - lead));
	for (const auto repeat : { 1u, 2u })
	{
		SCOPED_TRACE(repeat);
		const auto expected = deviceSample + (loopLength + recordingPhase - clock->SampOffset()) % loopLength;
		output.events.clear();
		ASSERT_NO_FATAL_FAILURE(runBlock(2u * lead, true));
		const auto onset = std::find_if(output.events.begin(), output.events.end(),
			[](const auto& captured) { return captured.event.IsNoteOn(); });
		ASSERT_NE(output.events.end(), onset);
		EXPECT_EQ(expected, onset->event.sampleOffset);
		EXPECT_EQ(1, std::count_if(output.events.begin(), output.events.end(),
			[](const auto& captured) { return captured.event.IsNoteOn(); }));
		if (repeat == 1u) ASSERT_NO_FATAL_FAILURE(runBlock(loopLength - 2u * lead));
	}
}

TEST(LoopTakeMidiTiming, PositivePredelayAcrossMasterAcceptanceRepeatsOnTransportGrid)
{
	CheckPredelayRepeatsOnAcceptedMasterGrid(512, 86.0);
}

TEST(LoopTakeMidiTiming, PositivePredelayAfterMasterAcceptanceRepeatsOnTransportGrid)
{
	CheckPredelayRepeatsOnAcceptedMasterGrid(8192, 86.0);
}

TEST(LoopTakeMidiTiming, ZeroPredelayAfterMasterAcceptanceRepeatsOnTransportGrid)
{
	CheckPredelayRepeatsOnAcceptedMasterGrid(512, 0.0);
}

TEST(LoopTakeMidiTiming, NegativePredelayAcrossMasterAcceptanceRepeatsOnTransportGrid)
{
	CheckPredelayRepeatsOnAcceptedMasterGrid(-512, -86.0);
}

TEST(LoopTakeMidiTiming, PositivePredelayAcrossMasterAcceptanceIntegratesRateHistory)
{
	CheckPredelayRepeatsOnAcceptedMasterGrid(512, 86.0, PredelayGridTransition::RateChange);
}

TEST(LoopTakeMidiTiming, PositivePredelayDoesNotUsePreReclockHistoryForFirstMasterGrid)
{
	CheckPredelayRepeatsOnAcceptedMasterGrid(512, 86.0, PredelayGridTransition::Reclock);
}

TEST(LoopTakeMidiTiming, FirstMasterRemovalRevokesAcceptedAnchorAfterReceiptIsDrained)
{
	CheckPredelayRepeatsOnAcceptedMasterGrid(512, 86.0, PredelayGridTransition::RemoveMaster);
}

static void CheckFirstMidiMasterBoundary(unsigned int configuredGrain, int stopAge,
	unsigned int publicationDelay, unsigned int replacement)
{
	auto station = MakeStation("midi-master");
	station->SetVisible(true);
	station->SetEnabled(true);
	station->SetAllowedMidiChannels({ 1 });
	auto clock = std::make_shared<Timer>();
	station->SetClock(clock);
	if (configuredGrain > 0u) clock->SetQuantisation(configuredGrain, Timer::QUANTISE_POWER);
	clock->Tick(70000u, 0u);
	station->BeginCaptureAudioBoundary(70000u, clock->SceneSamplePos(), clock->AbsoluteSamplePos());
	clock->Tick(11280u, 0u);
	station->BeginCaptureAudioBoundary(81280u, clock->SceneSamplePos(), clock->AbsoluteSamplePos());

	io::UserConfig cfg = {};
	const auto physicalLength = 164919u - 77732u;
	const auto expectedTiming = cfg.DeduceLoopTiming(physicalLength, 44100u);
	ASSERT_TRUE(expectedTiming.has_value());
	actions::TriggerAction start;
	start.ActionType = actions::TriggerAction::TRIGGER_REC_START;
	start.MidiSample = 77732u;
	start.MidiInputDevices = { "Keys" };
	start.SetUserConfig(cfg);
	const auto started = station->OnAction(start);
	ASSERT_TRUE(started.IsEaten);
	ASSERT_EQ(1u, station->GetLoopTakes().size());
	const auto take = station->GetLoopTakes().front();
	ASSERT_TRUE(take->RecordMidiEvent(
		MidiEvent::MakeNoteOn(95277u, 0u, 38u, 100u), "Keys", 95680u));

	clock->Tick(static_cast<unsigned int>(164919 + stopAge - 81280), 0u);
	station->BeginCaptureAudioBoundary(static_cast<std::uint32_t>(164919 + stopAge),
		clock->SceneSamplePos(), clock->AbsoluteSamplePos());
	actions::TriggerAction end;
	end.ActionType = actions::TriggerAction::TRIGGER_REC_END;
	end.TargetId = started.TargetId;
	end.SampleCount = 84928u; // The trigger block counter lags the press interval.
	end.MidiSample = 164919u;
	end.SetUserConfig(cfg);
	const auto ended = station->OnAction(end);
	ASSERT_TRUE(ended.IsEaten);
	ASSERT_EQ(16u, take->GetMidiLoops().size());
	const auto stream = FindRecordedMidiStream(take,"Keys",0u);
	ASSERT_NE(nullptr,stream);
	MidiEvent snare{};
	ASSERT_TRUE(stream->TryGetEvent(0u, snare));
	EXPECT_EQ(17545u, snare.sampleOffset);
	const auto expectedLength = static_cast<unsigned long>(expectedTiming->GrainSamps)
		* expectedTiming->LoopGrains;
	const auto completionBoundary = 77732u + expectedLength + 4410u;
	const auto stoppedBoundary = static_cast<unsigned int>(164919 + stopAge);
	const auto activationDelay = (std::max)(publicationDelay,
		completionBoundary > stoppedBoundary ? static_cast<unsigned int>(completionBoundary - stoppedBoundary) : 0u);
	EXPECT_EQ(0ul, clock->SeedSourceLength());
	MidiLoopCapturingOutputSink pendingOutput;
	take->ReadMidiBlock(static_cast<std::uint32_t>(clock->SceneSamplePos()), 64u, pendingOutput);
	EXPECT_TRUE(pendingOutput.events.empty());
	const auto pendingPhase = take->MidiPlayIndex();
	take->EndMultiPlay(activationDelay);
	EXPECT_EQ(pendingPhase, take->MidiPlayIndex());
	if (replacement == 1u) clock->Clear();
	if (replacement == 2u)
	{
		clock->SetQuantisation(5000u, Timer::QUANTISE_MULTIPLE);
		clock->SetSeedSourceLength(20000ul);
		clock->SetMasterLoopSampleOffset(1234ul);
	}
	if (replacement == 3u) take->CancelCapture();
	clock->Tick(activationDelay, 0u);
	const auto activationBoundary = stoppedBoundary + activationDelay;
	station->BeginCaptureAudioBoundary(activationBoundary, clock->SceneSamplePos(), clock->AbsoluteSamplePos());
	station->CompleteMidiIngressPump(activationBoundary);
	const auto priorClockPhase = clock->SampOffset();
	station->CommitChanges();
	station->ApplyFirstMasterRecordingAtAudioBoundary(*clock, activationBoundary);
	EXPECT_EQ(replacement == 0u, clock->RecordingSeedAnchorAtAudioBoundary().has_value());
	if (replacement == 3u)
	{
		EXPECT_EQ(0ul, clock->SeedSourceLength());
		EXPECT_EQ(pendingPhase, take->MidiPlayIndex());
		EXPECT_FALSE(clock->PendingRecordingSeedOnOwner());
		return;
	}
	EXPECT_FALSE(take->FirstMasterActivationPending());
	EXPECT_EQ(replacement == 0u ? expectedLength : (replacement == 2u ? 20000ul : 0ul),
		clock->SeedSourceLength());
	EXPECT_EQ(expectedLength, stream->LoopLengthSamps());
	auto expectedPhase = (static_cast<long long>(physicalLength) - expectedLength + stopAge + activationDelay)
		% static_cast<long long>(expectedLength);
	if (expectedPhase < 0) expectedPhase += expectedLength;
	EXPECT_EQ(static_cast<unsigned long>(expectedPhase), take->MidiPlayIndex());
	if (replacement == 0u) EXPECT_EQ(clock->SampOffset(), take->MidiPlayIndex());
	else EXPECT_EQ(priorClockPhase, clock->SampOffset());
	EXPECT_EQ(77732u, stream->AutomationGlobalSampleOrigin()
		+ static_cast<std::uint32_t>(take->MidiAnchorCorrection()));
	EXPECT_FALSE(clock->PendingRecordingSeedOnOwner());
	clock->Tick(64u, 0u);
	take->EndMultiPlay(64u);
	const auto advanced = clock->SampOffset();
	station->ApplyFirstMasterRecordingAtAudioBoundary(*clock, activationBoundary + 64u);
	EXPECT_EQ(advanced, clock->SampOffset());
	if (replacement == 0u) EXPECT_EQ(advanced, take->MidiPlayIndex());
}

TEST(LoopTakeMidiTiming, MidiOnlyMasterUsesPressIntervalAndStopPhase)
{
	for (const auto configuredGrain : { 0u, 2048u })
	for (const auto stopAge : { -55, 3017 })
	for (const auto publicationDelay : { 0u, 4096u, 200000u })
		CheckFirstMidiMasterBoundary(configuredGrain, stopAge, publicationDelay, 0u);
}

TEST(LoopTakeMidiTiming, FirstCaptureAfterLoadedEmptySessionUsesTriggerInterval)
{
	io::JamFile jam;
	jam.TransportInitialised = true;
	jam.MasterLengthSamps = 116968ul;
	jam.QuantiseSamps = 29242u;
	jam.AbsoluteSamplePos = 72817595u;
	io::JamFile::Station descriptor{};
	descriptor.Name = "Kontakt";
	descriptor.StationType = 0u;
	descriptor.AllowedMidiChannels = {1};
	jam.Stations.push_back(descriptor);
	auto rig = io::RigFile::FromStream(std::stringstream(io::RigFile::DefaultJson));
	ASSERT_TRUE(rig);
	rig->Triggers.clear();
	auto loaded = Scene::FromFile(SceneParams({ "" }, {}, { 640u, 480u }), jam, *rig, L"");
	ASSERT_TRUE(loaded);
	auto scene = *loaded;
	const auto stations = scene->SnapshotStations();
	ASSERT_EQ(1u, stations.size());
	const auto station = stations.front();
	constexpr std::uint32_t startSample = 304962u;
	constexpr std::uint32_t stopSample = 444068u;
	station->BeginCaptureAudioBoundary(startSample - 10000u, 0u, 0u);
	station->BeginCaptureAudioBoundary(startSample + 64u, 0u, 0u);
	station->ObservePhysicalMidiForRecording(
		MidiEvent::MakeNoteOn(startSample - 3793u + 80u, 0u, 36u, 100u), "Keys");
	actions::TriggerAction start;
	start.ActionType = actions::TriggerAction::TRIGGER_REC_START;
	start.MidiSample = startSample;
	start.PreDelayMs = 86.0;
	start.MidiInputDevices = { "Keys" };
	io::UserConfig config;
	config.Audio.SampleRate = 44100u;
	start.SetUserConfig(config);
	const auto started = station->OnAction(start);
	ASSERT_TRUE(started.IsEaten);
	station->BeginCaptureAudioBoundary(stopSample + 64u, 0u, 0u);
	auto stop = start;
	stop.ActionType = actions::TriggerAction::TRIGGER_REC_END;
	stop.TargetId = started.TargetId;
	stop.MidiSample = stopSample;
	stop.SampleCount = 136448u;
	ASSERT_TRUE(station->OnAction(stop).IsEaten);
	station->CompleteMidiIngressPump(startSample + 139104u + 4410u);
	const auto takes = station->GetLoopTakes();
	ASSERT_EQ(1u, takes.size());
	ASSERT_EQ(16u, takes.front()->GetMidiLoops().size());
	const auto stream = FindRecordedMidiStream(takes.front(),"Keys",0u);
	ASSERT_NE(nullptr,stream);
	EXPECT_EQ(139104ul, stream->LoopLengthSamps());
	EXPECT_EQ(0u, takes.front()->MidiQuantisationTransportStartSamps());
	MidiEvent note{};
	ASSERT_TRUE(stream->TryGetEvent(0u, note));
	EXPECT_EQ(80u, note.sampleOffset);
	scene->Shutdown();
}

TEST(LoopTakeMidiTiming, PositivePredelayFirstMasterPersistsFinalQuantisationOrigin)
{
	constexpr std::uint32_t trigger = 77732u;
	constexpr std::uint32_t rawLength = 87187u;
	constexpr std::uint32_t delay = 3793u;
	auto station = MakeStation("predelay-persisted-master");
	station->SetVisible(true);
	station->SetEnabled(true);
	station->SetAllowedMidiChannels({1u});
	station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	auto clock = std::make_shared<Timer>();
	clock->SetQuantisation(2048u, Timer::QUANTISE_POWER);
	station->SetClock(clock);
	clock->Tick(70000u, 0u);
	station->BeginCaptureAudioBoundary(70000u, clock->SceneSamplePos(), clock->AbsoluteSamplePos());
	clock->Tick(11280u, 0u);
	station->BeginCaptureAudioBoundary(81280u, clock->SceneSamplePos(), clock->AbsoluteSamplePos());
	// A kick arrives just after the compensated downbeat, before the late pedal.
	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(trigger - delay + 80u, 0u, 36u, 99u), "Keys");
	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOff(trigger - delay + 280u, 0u, 36u), "Keys");
	io::UserConfig config;
	config.Audio.SampleRate = 44100u;
	const auto inferred = config.DeduceLoopTiming(rawLength, 44100u);
	ASSERT_TRUE(inferred);
	const auto length = static_cast<std::uint32_t>(inferred->GrainSamps * inferred->LoopGrains);
	ASSERT_NE(2048u, inferred->GrainSamps);
	actions::TriggerAction start;
	start.ActionType = actions::TriggerAction::TRIGGER_REC_START;
	start.MidiSample = trigger;
	start.PreDelayMs = 86.0;
	start.MidiInputDevices = {"Keys"};
	start.SetUserConfig(config);
	const auto started = station->OnAction(start);
	ASSERT_TRUE(started.IsEaten);
	const auto take = station->GetLoopTakes().back();
	MidiQuantisationSettings provisional;
	provisional.Enabled = true;
	provisional.GrainSamps = 2048u;
	provisional.Fraction = MidiQuantisationFraction::Quarter;
	take->SetMidiQuantisation(provisional);
	actions::TriggerAction stop = start;
	stop.ActionType = actions::TriggerAction::TRIGGER_REC_END;
	stop.TargetId = started.TargetId;
	stop.MidiSample = trigger + rawLength;
	stop.SampleCount = rawLength;
	ASSERT_TRUE(station->OnAction(stop).IsEaten);
	station->CompleteMidiIngressPump(trigger + length + 4410u);
	ASSERT_FALSE(take->MidiTriggerCapturePending());
	station->CommitChanges();
	const auto boundary = trigger + length * 2u + 1234u;
	clock->Tick(boundary - 81280u, 0u);
	station->BeginCaptureAudioBoundary(boundary, clock->SceneSamplePos(), clock->AbsoluteSamplePos());
	station->ApplyFirstMasterRecordingAtAudioBoundary(*clock, boundary);
	ASSERT_FALSE(take->FirstMasterActivationPending());
	ASSERT_EQ(16u, take->GetMidiLoops().size());
	const auto loop = FindRecordedMidiStream(take,"Keys",0u);
	ASSERT_NE(nullptr,loop);
	ASSERT_TRUE(loop->IsQuantisationActive());
	MidiLoop::EditState original;
	ASSERT_TRUE(loop->SnapshotForEdit(original));
	ASSERT_EQ(2u, original.EventCount);
	EXPECT_EQ(80u, original.Events[0].sampleOffset);
	EXPECT_EQ(0u, original.QuantisationTransportStartSamps);
	EXPECT_EQ(take->MidiPlayIndex(), clock->AbsoluteSamplePos() % length);
	MidiEvent originalCooked;
	ASSERT_TRUE(loop->TryGetPlaybackEvent(0u, originalCooked));
	EXPECT_TRUE(originalCooked.IsNoteOn());
	EXPECT_EQ(0u, originalCooked.sampleOffset);
	LoopTake::MidiExportState saved;
	ASSERT_TRUE(take->SnapshotMidiForExport(saved));
	EXPECT_EQ(original.QuantisationTransportStartSamps, saved.QuantisationTransportStartSamps);
	EXPECT_EQ(original.QuantisationTransportStartSamps, take->MidiQuantisationTransportStartSamps());
	// Session MIDI state reconstructs the final grid without the trigger or rig.
	auto restored = MakeLoopTake("predelay-restored-master");
	restored->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	ASSERT_TRUE(restored->RestoreMidiFromExport(saved));
	const auto restoredLoop = FindRecordedMidiStream(restored,"Keys",0u);
	ASSERT_NE(nullptr,restoredLoop);
	MidiLoop::EditState reloaded;
	ASSERT_TRUE(restoredLoop->SnapshotForEdit(reloaded));
	EXPECT_EQ(original.QuantisationTransportStartSamps, reloaded.QuantisationTransportStartSamps);
	ASSERT_EQ(original.EventCount, reloaded.EventCount);
	for (std::size_t i = 0u; i < original.EventCount; ++i)
	{
		EXPECT_EQ(original.Events[i].sampleOffset, reloaded.Events[i].sampleOffset);
		MidiEvent before, after;
		ASSERT_TRUE(loop->TryGetPlaybackEvent(i, before));
		ASSERT_TRUE(restoredLoop->TryGetPlaybackEvent(i, after));
		EXPECT_EQ(before.sampleOffset, after.sampleOffset);
		EXPECT_EQ(before.status, after.status);
	}
	MidiLoopCapturingOutputSink before, after;
	take->ReadMidiBlock(boundary, length, before);
	restored->ReadMidiBlock(boundary, length, after);
	ASSERT_EQ(2u, before.events.size());
	ASSERT_EQ(before.events.size(), after.events.size());
	EXPECT_TRUE(before.events[0].event.IsNoteOn());
	EXPECT_EQ(trigger + length * 3u - delay, before.events[0].event.sampleOffset);
	for (std::size_t i = 0u; i < before.events.size(); ++i)
		EXPECT_EQ(before.events[i].event.sampleOffset, after.events[i].event.sampleOffset);
}

TEST(LoopTakeMidiTiming, PendingFirstMasterHonoursCancellationAndReplacement)
{
	for (const auto replacement : { 1u, 2u, 3u })
	for (const auto stopAge : { -55, 3017 })
	for (const auto publicationDelay : { 0u, 4096u, 200000u })
		CheckFirstMidiMasterBoundary(2048u, stopAge, publicationDelay, replacement);
}

TEST(LoopTakeMidiTiming, PendingMasterQuantisesNextCompletion)
{
	auto station = MakeStation("reserved-master");
	station->SetVisible(true);
	station->SetEnabled(true);
	station->SetAllowedMidiChannels({ 1 });
	auto clock = std::make_shared<Timer>();
	station->SetClock(clock);
	io::UserConfig cfg{};
	cfg.Audio.SampleRate = 44100u;
	station->BeginCaptureAudioBoundary(70000u, 70000u, 0u);
	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOff(70000u, 0u, 36u), "Keys");
	actions::TriggerAction start;
	start.ActionType = actions::TriggerAction::TRIGGER_REC_START;
	start.MidiSample = 77732u;
	start.PreDelayMs = 86.0;
	start.MidiInputDevices = { "Keys" };
	start.SetUserConfig(cfg);
	const auto first = station->OnAction(start);
	actions::TriggerAction end;
	end.ActionType = actions::TriggerAction::TRIGGER_REC_END;
	end.TargetId = first.TargetId;
	end.SampleCount = 84928u;
	end.MidiSample = 164919u;
	end.SetUserConfig(cfg);
	station->OnAction(end);
	station->CompleteMidiIngressPump(170000u);
	const auto reserved = clock->PendingRecordingSeedOnOwner();
	ASSERT_TRUE(reserved);
	EXPECT_EQ(77732u - 3793u, reserved->RecordOrigin);
	station->BeginCaptureAudioBoundary(170000u, 170000u, 0u);
	start.MidiSample = 170000u;
	const auto second = station->OnAction(start);
	const auto secondTake = station->GetLoopTakes().back();
	ASSERT_EQ(second.TargetId, secondTake->Id());
	EXPECT_EQ(170000u, secondTake->MidiRecordStartSample());
	ASSERT_TRUE(secondTake->CaptureTiming().ContentTransportOrigin);
	EXPECT_EQ(170000 - 77732, *secondTake->CaptureTiming().ContentTransportOrigin);
	end.TargetId = second.TargetId;
	end.SampleCount = 100000u;
	end.MidiSample = 300000u;
	station->OnAction(end);
	station->CompleteMidiIngressPump(310000u);
	Timer preview;
	preview.SetQuantisation(reserved->GrainSamps, reserved->Type);
	preview.SetSeedSourceLength(reserved->LengthSamps);
	EXPECT_EQ(std::get<0>(preview.QuantiseLength(end.SampleCount)),
		secondTake->GetMidiLoops().at(0u)->LoopLengthSamps());
	ASSERT_TRUE(clock->PendingRecordingSeedOnOwner());
	EXPECT_EQ(reserved->Version, clock->PendingRecordingSeedOnOwner()->Version);
	EXPECT_EQ(0ul, clock->SeedSourceLength());
	station->CommitChanges();
	station->ApplyFirstMasterRecordingAtAudioBoundary(*clock, 310000u);
	EXPECT_EQ(reserved->LengthSamps, clock->SeedSourceLength());
	EXPECT_FALSE(clock->PendingRecordingSeedOnOwner());
}

TEST(LoopTakeMidiTiming, FirstPlaybackStartsAtRecordedStartAfterAudioDelayCompensation)
{
	io::UserConfig cfg;
	cfg.Trigger.PreDelaySamps = 64u;

	const auto loopLength = 96000ul;
	const auto playPos = cfg.LoopPlayPos(0, loopLength, 128u);
	const auto endRecordSamps = cfg.EndRecordingSamps(0);

	auto take = MakeLoopTake();
	take->Record({}, "station", { 0u });
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), 0u));
	take->Play(playPos, loopLength, endRecordSamps);

	MidiLoopCapturingOutputSink sink;
	const auto firstBlockStart = 12345u;
	EXPECT_EQ(1u, take->ReadMidiBlock(firstBlockStart, 64u, sink));

	ASSERT_EQ(1u, sink.events.size());
	EXPECT_EQ(0u, sink.events[0].outputIndex);
	EXPECT_EQ(firstBlockStart, sink.events[0].event.sampleOffset);
	EXPECT_TRUE(sink.events[0].event.IsNoteOn());
}

TEST(LoopTakeMidiPlayback, MasterLevelScalesNoteVelocityOnly)
{
	auto take = MakeLoopTake();
	take->SetVisible(true);
	take->SetEnabled(true);
	take->Record({}, "station", { 0u }, {}, {}, 0u, 0u); // Explicit input sample ruler.
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), 0u));
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOff(10u, 0u, 60u, 64u), 10u));
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent{ 20u, 0xB0u, 1u, 100u, 0u }, 20u));
	take->Play(0u, 100u, 0u);

	actions::GuiAction masterAction;
	masterAction.ElementType = actions::GuiAction::ACTIONELEMENT_SLIDER;
	masterAction.Index = 0u;
	// Half fader travel is -24 dB; linear amplitude 0.5 is near unity travel.
	masterAction.Data = actions::GuiAction::GuiDouble(std::pow(10.0, -24.0 / 20.0));
	take->OnAction(masterAction);

	MidiLoopCapturingOutputSink sink;
	EXPECT_EQ(1u, take->ReadMidiBlock(0u, 32u, sink));
	ASSERT_EQ(3u, sink.events.size());
	for (const auto& captured : sink.events)
	{
		if (captured.event.IsNoteOn())
			EXPECT_EQ(50u, captured.event.data2);
		else if (captured.event.IsNoteOff())
			EXPECT_EQ(64u, captured.event.data2) << "off at " << captured.event.sampleOffset;
		else if (captured.event.MessageType() == 0xB0u)
			EXPECT_EQ(100u, captured.event.data2);
		else
			FAIL() << "Unexpected MIDI message type";
	}
}

// ── Slice 5: Quantised record-end ─────────────────────────────────────────────
//
// MidiLoop has no Timer dependency in its hot path, but record-end length
// snapping is driven by the surrounding orchestration. These tests pin down the
// expected behavior: callers compute the snapped length via Timer::QuantiseLength
// and pass that to EndRecord(); MidiLoop then plays back aligned to the snapped
// length, mirroring audio Loop semantics.

TEST(MidiLoop, EndRecordUsesQuantisedLengthFromTimer) {
    Timer t;
    t.SetQuantisation(1024u, Timer::QUANTISE_MULTIPLE);

    // Caller measured a "raw" record length that doesn't sit on the quantise grid.
    const unsigned long rawLength = 3100ul;
    const auto [snapped, drift] = t.QuantiseLength(rawLength);
    // 3100 closer to 3*1024=3072 than 4*1024=4096
    ASSERT_EQ(3072ul, snapped);
    ASSERT_EQ(28, drift);

    MidiLoop loop;
    loop.StartRecord();
    loop.RecordEvent(MidiEvent::MakeNoteOn(100u, 0, 60, 100));
    loop.RecordEvent(MidiEvent::MakeNoteOff(2000u, 0, 60));
    loop.EndRecord(static_cast<std::uint32_t>(snapped));

    ASSERT_EQ(3072u, loop.LoopLengthSamps());

    // Playback wraps at the snapped boundary, not at the raw record end.
    MidiLoopCapturingSink sink;
    loop.ReadBlock(0u, 3072u + 200u, sink);
    // Events: NoteOn@100, NoteOff@2000 (first pass), NoteOn@(3072+100)=3172 (second pass start).
    ASSERT_GE(sink.events.size(), 3u);
    ASSERT_EQ(100u, sink.events[0].sampleOffset);
    ASSERT_EQ(2000u, sink.events[1].sampleOffset);
    ASSERT_EQ(3172u, sink.events[2].sampleOffset);
}

TEST(MidiLoop, EndRecordWithPowerQuantisationSnapsToPowerOfTwo) {
    Timer t;
    t.SetQuantisation(1024u, Timer::QUANTISE_POWER);

    // Raw length sits between 2*1024 and 4*1024 — closer to 2*1024.
    const unsigned long rawLength = 2500ul;
    const auto [snapped, drift] = t.QuantiseLength(rawLength);
    ASSERT_EQ(2048ul, snapped);
    (void)drift;

    MidiLoop loop;
    loop.StartRecord();
    loop.RecordEvent(MidiEvent::MakeNoteOn(0u, 0, 60, 100));
    loop.RecordEvent(MidiEvent::MakeNoteOff(1024u, 0, 60));
    loop.EndRecord(static_cast<std::uint32_t>(snapped));

    ASSERT_EQ(2048u, loop.LoopLengthSamps());

    MidiLoopCapturingSink sink;
    loop.ReadBlock(0u, 2048u, sink);
    ASSERT_EQ(2u, sink.events.size());
    ASSERT_EQ(0u, sink.events[0].sampleOffset);
    ASSERT_EQ(1024u, sink.events[1].sampleOffset);
}

// ── Slice 6: Non-destructive per-LoopTake MIDI quantisation ───────────────────

TEST(MidiLoopQuantisation, PhaseShiftMovesPlaybackWithSnappingOffAndExactEvents)
{
	for (const bool enabled : {false, true})
	for (const bool exact : {false, true})
	for (const int phase : {-300, 200})
	{
		MidiLoop loop;
		const std::array source = {
			MidiEvent::MakeNoteOn(150u, 0u, 60u, 100u).WithFlags(exact ? MidiEvent::ExactTiming : 0u),
			MidiEvent::MakeNoteOff(450u, 0u, 60u).WithFlags(exact ? MidiEvent::ExactTiming : 0u),
			MidiEvent{500u, 0xb0u, 1u, 64u}};
		loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		MidiQuantisationSettings settings;
		settings.Enabled = enabled;
		settings.GrainSamps = 100u;
		settings.Fraction = MidiQuantisationFraction::Whole;
		settings.PhaseOffsetSamps = phase;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		MidiLoopCapturingSink sink;
		loop.ReadBlock(0u, 2000u, sink);
		std::vector<unsigned int> attacks;
		for (const auto& event : sink.events)
			if (event.IsNoteOn()) attacks.push_back(event.sampleOffset);
		ASSERT_EQ(2u, attacks.size());
		const auto start = enabled && !exact ? 200 : 150;
		EXPECT_EQ(static_cast<unsigned int>((start + phase + 1000) % 1000), attacks[0]);
		EXPECT_EQ(attacks[0] + 1000u, attacks[1]);
		const auto release = std::find_if(sink.events.begin(), sink.events.end(),
			[&](const auto& event) { return event.IsNoteOff() && event.sampleOffset > attacks[0]; });
		ASSERT_NE(sink.events.end(), release);
		EXPECT_EQ(attacks[0] + 300u, release->sampleOffset);
		const auto cc = std::find_if(sink.events.begin(), sink.events.end(),
			[](const auto& event) { return event.MessageType() == 0xb0u; });
		ASSERT_NE(sink.events.end(), cc);
		EXPECT_EQ(static_cast<unsigned int>(500 + phase), cc->sampleOffset);
		MidiEvent raw;
		ASSERT_TRUE(loop.TryGetEvent(0u, raw));
		EXPECT_EQ(150u, raw.sampleOffset);
		settings.PhaseOffsetSamps = 0;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		sink.Clear();
		loop.ReadBlock(2000u, 1000u, sink);
		const auto attack = std::find_if(sink.events.begin(), sink.events.end(),
			[](const auto& event) { return event.IsNoteOn(); });
		ASSERT_NE(sink.events.end(), attack);
		EXPECT_EQ(2000u + start, attack->sampleOffset);
	}
}

TEST(MidiLoopQuantisation, ShiftedEditorTargetsAndEditsUsePlaybackCoordinates)
{
	for (bool enabled : {false, true})
	for (int phase : {-500, -200, 200, 400, 500})
	{
		MidiLoop loop;
		loop.ReplaceRecordedEvents(nullptr, 0u, 1000u);
		MidiQuantisationSettings settings;
		settings.Enabled = enabled; settings.GrainSamps = 100u; settings.PhaseOffsetSamps = phase;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		MidiLoop::EditState edit;
		ASSERT_TRUE(loop.SnapshotForEdit(edit));
		ASSERT_TRUE(midi::MidiEditOperations::CreateExact(edit, 250u, 400u, 0u, 60u));
		ASSERT_EQ(2u, edit.EventCount);
		const auto rawOn = std::find_if(edit.Events.begin(), edit.Events.begin() + edit.EventCount,
			[](const auto& event) { return event.IsNoteOn(); });
		ASSERT_NE(edit.Events.begin() + edit.EventCount, rawOn);
		EXPECT_EQ(static_cast<unsigned int>((250 - phase + 1000) % 1000), rawOn->sampleOffset);
		auto targets = midi::MidiGridTargets::Build(edit);
		ASSERT_EQ(1u, targets.Notes.size());
		EXPECT_EQ(250u, targets.Notes[0].Start);
		EXPECT_EQ(400u, targets.Notes[0].End);
		ASSERT_TRUE(midi::MidiEditOperations::MoveOrTrim(edit, targets.Notes[0].On, 500u, 650u, 62u));
		ASSERT_TRUE(loop.PublishEdit(edit));
		MidiLoopCapturingSink sink;
		loop.ReadBlock(0u, 1000u, sink);
		ASSERT_EQ(2u, sink.events.size());
		EXPECT_EQ(500u, sink.events[0].sampleOffset);
		EXPECT_EQ(650u, sink.events[1].sampleOffset);
		EXPECT_EQ(62u, sink.events[0].data1);
	}
}

TEST(MidiLoopQuantisation, EnabledShiftsEmittedEventsToSnapGrid) {
	MidiLoop loop;
	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(160u, 0u, 60u, 100u));  // nearest 100-multiple = 200
	loop.RecordEvent(MidiEvent::MakeNoteOff(560u, 0u, 60u));       // shifted +40 -> 600
	loop.EndRecord(1000u);

	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.Fraction = MidiQuantisationFraction::Whole;
	settings.GrainSamps = 100u;
	loop.SetQuantisation(settings);
	ASSERT_TRUE(loop.IsQuantisationActive());

	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 1000u, sink);
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_EQ(200u, sink.events[0].sampleOffset);
	EXPECT_EQ(600u, sink.events[1].sampleOffset);
}

TEST(MidiLoopQuantisation, BaseGridActivatesWithoutConstructionGrain)
{
	MidiLoop loop;
	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.BaseIntervalSamps = 87168u;
	settings.BaseDivisions = 4u;
	ASSERT_TRUE(loop.SetQuantisation(settings));
	const std::array source = { MidiEvent::MakeNoteOn(0u, 0u, 36u, 95u),
		MidiEvent::MakeNoteOff(5107u, 0u, 36u),
		MidiEvent::MakeNoteOn(84246u, 0u, 36u, 88u),
		MidiEvent::MakeNoteOff(87167u, 0u, 36u) };
	loop.ReplaceRecordedEvents(source.data(), source.size(), 87168u);
	ASSERT_TRUE(loop.IsQuantisationActive());
	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 87168u, sink);
	ASSERT_EQ(4u, sink.events.size());
	EXPECT_EQ(0u, sink.events[0].sampleOffset);
	EXPECT_EQ(81720u, sink.events[2].sampleOffset);
	MidiEvent raw;
	ASSERT_TRUE(loop.TryGetEvent(2u, raw));
	EXPECT_EQ(84246u, raw.sampleOffset);
}

TEST(MidiLoopSeam, MergesOnlyOverlapsBetweenAdjacentSourceRepeats)
{
	for (const auto phase : { -50, 0, 50 })
	for (const auto block : { 2000u, 1000u, 64u })
	{
		MidiLoop loop;
		MidiQuantisationSettings settings;
		settings.Enabled = true;
		settings.GrainSamps = 1000u;
		settings.PhaseOffsetSamps = phase;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		const std::array source = { MidiEvent::MakeNoteOn(10u, 0u, 36u, 95u),
			MidiEvent::MakeNoteOff(110u, 0u, 36u, 64u),
			MidiEvent::MakeNoteOn(980u, 0u, 36u, 88u),
			MidiEvent::MakeNoteOff(1010u, 0u, 36u, 23u) };
		loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		MidiLoopCapturingSink sink;
		for (unsigned int cursor = 0; cursor < 2000u; cursor += block)
			loop.ReadBlock(cursor, (std::min)(block, 2000u - cursor), sink);
		std::vector<MidiEvent> attacks;
		for (const auto& event : sink.events) if (event.IsNoteOn()) attacks.push_back(event);
		ASSERT_EQ(2u, attacks.size());
		EXPECT_EQ(static_cast<unsigned int>((phase + 1000) % 1000), attacks[0].sampleOffset);
		EXPECT_EQ(attacks[0].sampleOffset + 1000u, attacks[1].sampleOffset);
		EXPECT_EQ(88u, attacks[0].data2);
		for (const auto& event : sink.events) if (event.IsNoteOff()) EXPECT_EQ(64u, event.data2);
	}
	for (bool quantised : { false, true })
	{
		MidiLoop loop;
		MidiQuantisationSettings settings;
		settings.Enabled = quantised;
		settings.GrainSamps = 100u;
		settings.Fraction = MidiQuantisationFraction::Whole;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		// Same-repeat overlap is a genuine retrigger. The tail only touches
		// the next head; neither case qualifies for a cross-repeat merge.
		const std::array source = { MidiEvent::MakeNoteOn(0u, 0u, 36u, 95u),
			MidiEvent::MakeNoteOn(100u, 0u, 36u, 96u),
			MidiEvent::MakeNoteOff(200u, 0u, 36u), MidiEvent::MakeNoteOff(300u, 0u, 36u),
			MidiEvent::MakeNoteOn(900u, 0u, 36u, 88u), MidiEvent::MakeNoteOff(1000u, 0u, 36u) };
		loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		MidiLoopCapturingSink sink;
		loop.ReadBlock(0u, 2000u, sink);
		EXPECT_EQ(6u, std::count_if(sink.events.begin(), sink.events.end(),
			[](const auto& event) { return event.IsNoteOn(); }));
	}
}

TEST(LoopTakeMidiTiming, FirstMasterMergesHeldKickAcrossRecordingSeam)
{
	for (bool quantised : { false, true })
	for (const auto block : { 261504u, 87168u, 64u })
	{
		auto take = MakeLoopTake();
		take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
		MidiQuantisationSettings settings;
		settings.Enabled = quantised;
		take->SetMidiQuantisation(settings);
		midi::MidiNoteSnapshot held;
		held.Set(0u, 36u, 95u);
		take->Record({}, "station", { 0u }, { "Keys" }, { { "Keys", held } }, 0u, 215304u);
		const std::array source = { MidiEvent::MakeNoteOff(5107u, 0u, 36u),
			MidiEvent::MakeNoteOn(17931u, 0u, 36u, 102u), MidiEvent::MakeNoteOff(26897u, 0u, 36u),
			MidiEvent::MakeNoteOn(51237u, 0u, 36u, 97u), MidiEvent::MakeNoteOff(59978u, 0u, 36u),
			MidiEvent::MakeNoteOn(73104u, 0u, 36u, 98u), MidiEvent::MakeNoteOff(79693u, 0u, 36u),
			MidiEvent::MakeNoteOn(84246u, 0u, 36u, 88u) };
		for (auto event : source)
		{
			event.sampleOffset += 215304u;
			ASSERT_TRUE(take->RecordMidiEvent(event, "Keys", event.sampleOffset));
		}
		take->SetMidiBaseGrid(87168u, 4u);
		take->Play(0u, 87168u, 0u);
		auto loop = take->GetMidiLoops().at(0u);
		MidiLoopCapturingSink sink;
		for (unsigned int cursor = 0; cursor < 261504u; cursor += block)
			loop->ReadBlock(cursor, (std::min)(block, 261504u - cursor), sink);
		EXPECT_EQ(13u, std::count_if(sink.events.begin(), sink.events.end(),
			[](const auto& event) { return event.IsNoteOn(); }));
		EXPECT_EQ(1u, std::count_if(sink.events.begin(), sink.events.end(),
			[](const auto& event) { return event.IsNoteOn() && event.data2 == 95u; }));
		EXPECT_EQ(3u, std::count_if(sink.events.begin(), sink.events.end(),
			[](const auto& event) { return event.IsNoteOn() && event.data2 == 88u; }));
	}
}

TEST(MidiLoopSeam, OppositeSidesMergeOnlyWhenTheyOverlap)
{
	for (bool quantised : { false, true })
	for (bool overlaps : { false, true })
	{
		MidiLoop loop;
		MidiQuantisationSettings settings;
		settings.Enabled = quantised;
		settings.GrainSamps = 1000u;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		const std::array source = { MidiEvent::MakeNoteOn(0u, 0u, 36u, 95u),
			MidiEvent::MakeNoteOff(100u, 0u, 36u), MidiEvent::MakeNoteOn(750u, 0u, 36u, 88u),
			MidiEvent::MakeNoteOff(overlaps ? 1050u : 1000u, 0u, 36u) };
		loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		MidiLoopCapturingSink sink;
		loop.ReadBlock(0u, 2000u, sink);
		EXPECT_EQ(overlaps ? 3u : 4u, std::count_if(sink.events.begin(), sink.events.end(),
			[](const auto& event) { return event.IsNoteOn(); }));
	}
}

TEST(MidiLoopSeam, WrappedUnmatchedTailAndZeroHeadEmitOneAttack)
{
	MidiLoop loop;
	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.GrainSamps = 1000u;
	ASSERT_TRUE(loop.SetQuantisation(settings));
	const std::array source = { MidiEvent::MakeNoteOn(0u, 0u, 36u, 95u),
		MidiEvent::MakeNoteOff(100u, 0u, 36u), MidiEvent::MakeNoteOn(980u, 0u, 36u, 88u) };
	loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 3000u, sink);
	ASSERT_EQ(6u, sink.events.size());
	for (unsigned int i = 0; i < 3; ++i)
	{
		EXPECT_TRUE(sink.events[2u * i].IsNoteOn());
		EXPECT_EQ(i * 1000u, sink.events[2u * i].sampleOffset);
		EXPECT_EQ(95u, sink.events[2u * i].data2); // Keep the initial source head.
		EXPECT_EQ(i * 1000u + 100u, sink.events[2u * i + 1u].sampleOffset);
	}
}

TEST(MidiLoopSeam, MergedLongNoteDoesNotSuppressSameRepeatRetrigger)
{
	MidiLoop loop;
	const std::array source = { MidiEvent::MakeNoteOn(0u, 0u, 36u, 95u).WithFlags(MidiEvent::ExactTiming),
		MidiEvent::MakeNoteOn(100u, 0u, 36u, 88u), MidiEvent::MakeNoteOff(200u, 0u, 36u),
		MidiEvent::MakeNoteOff(1100u, 0u, 36u).WithFlags(MidiEvent::ExactTiming) };
	loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 2000u, sink);
	EXPECT_EQ(2u, std::count_if(sink.events.begin(), sink.events.end(),
		[](const auto& event) { return event.IsNoteOn() && event.data2 == 88u; }));
}

TEST(MidiLoopQuantisation, DisabledRestoresOriginalTiming) {
	MidiLoop loop;
	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(140u, 0u, 60u, 100u));
	loop.RecordEvent(MidiEvent::MakeNoteOff(540u, 0u, 60u));
	loop.EndRecord(1000u);

	MidiQuantisationSettings on;
	on.Enabled = true;
	on.Fraction = MidiQuantisationFraction::Whole;
	on.GrainSamps = 100u;
	loop.SetQuantisation(on);

	MidiQuantisationSettings off;
	loop.SetQuantisation(off);
	EXPECT_FALSE(loop.IsQuantisationActive());

	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 1000u, sink);
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_EQ(140u, sink.events[0].sampleOffset);
	EXPECT_EQ(540u, sink.events[1].sampleOffset);
}

TEST(MidiLoopQuantisation, FractionAdjustmentRetargetsSnapGrid) {
	MidiLoop loop;
	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(70u, 0u, 60u, 100u));
	loop.RecordEvent(MidiEvent::MakeNoteOff(170u, 0u, 60u));
	loop.EndRecord(1000u);

	MidiQuantisationSettings s;
	s.Enabled = true;
	s.GrainSamps = 200u;
	s.Fraction = MidiQuantisationFraction::Whole; // step 200, 70 -> 0
	loop.SetQuantisation(s);

	MidiLoopCapturingSink wholeSink;
	loop.ReadBlock(0u, 1000u, wholeSink);
	ASSERT_EQ(2u, wholeSink.events.size());
	EXPECT_EQ(0u, wholeSink.events[0].sampleOffset);
	EXPECT_EQ(100u, wholeSink.events[1].sampleOffset);

	s.Fraction = MidiQuantisationFraction::Half; // step 100, 70 -> 100
	loop.SetQuantisation(s);

	MidiLoopCapturingSink halfSink;
	loop.ReadBlock(0u, 1000u, halfSink);
	ASSERT_EQ(2u, halfSink.events.size());
	EXPECT_EQ(100u, halfSink.events[0].sampleOffset);
	EXPECT_EQ(200u, halfSink.events[1].sampleOffset);
}

TEST(MidiLoopQuantisation, PreservesShiftedNoteDurationAcrossLoopBoundary) {
	MidiLoop loop;
	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(550u, 0u, 60u, 100u));
	loop.RecordEvent(MidiEvent::MakeNoteOff(990u, 0u, 60u));
	loop.EndRecord(1000u);

	MidiQuantisationSettings s;
	s.Enabled = true;
	s.Fraction = MidiQuantisationFraction::Whole;
	s.GrainSamps = 100u;
	loop.SetQuantisation(s);

	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 1100u, sink);
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_EQ(600u, sink.events[0].sampleOffset);
	EXPECT_EQ(1040u, sink.events[1].sampleOffset);
}

TEST(MidiLoopQuantisation, EmitsQuantisedSameBlockEventsInCanonicalOrder) {
	MidiLoop loop;
	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(120u, 0u, 60u, 100u));
	loop.RecordEvent(MidiEvent::MakeNoteOff(220u, 0u, 60u));
	loop.RecordEvent(MidiEvent::MakeNoteOn(200u, 0u, 60u, 100u));
	loop.RecordEvent(MidiEvent::MakeNoteOff(300u, 0u, 60u));
	loop.EndRecord(1000u);

	MidiQuantisationSettings s;
	s.Enabled = true;
	s.Fraction = MidiQuantisationFraction::Whole;
	s.GrainSamps = 100u;
	loop.SetQuantisation(s);

	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 1000u, sink);
	ASSERT_EQ(4u, sink.events.size());
	EXPECT_EQ(100u, sink.events[0].sampleOffset);
	EXPECT_TRUE(sink.events[0].IsNoteOn());
	EXPECT_EQ(200u, sink.events[1].sampleOffset);
	EXPECT_TRUE(sink.events[1].IsNoteOff());
	EXPECT_EQ(200u, sink.events[2].sampleOffset);
	EXPECT_TRUE(sink.events[2].IsNoteOn());
	EXPECT_EQ(300u, sink.events[3].sampleOffset);
	EXPECT_TRUE(sink.events[3].IsNoteOff());
}

TEST(MidiLoopQuantisation, ModelRebuildsWithQuantisedSpans) {
	MidiModelParams modelParams;
	modelParams.ModelScale = 1.0f;
	auto model = std::make_shared<MidiModel>(modelParams);

	MidiLoop loop;
	loop.AttachModel(model);
	loop.StartRecord();
	loop.RecordEvent(MidiEvent::MakeNoteOn(140u, 0u, 60u, 100u));
	loop.RecordEvent(MidiEvent::MakeNoteOff(540u, 0u, 60u));
	loop.EndRecord(1000u);

	ASSERT_TRUE(loop.UpdateModelFromEvents(1000u, true));
	EXPECT_EQ(1u, model->NoteInstanceCount());

	MidiQuantisationSettings s;
	s.Enabled = true;
	s.Fraction = MidiQuantisationFraction::Whole;
	s.GrainSamps = 100u;
	loop.SetQuantisation(s);

	// Settings change bumps the loop revision so the model rebuild reflects the
	// new placement on the next refresh.
	ASSERT_TRUE(loop.UpdateModelFromEvents(1000u, false));
	EXPECT_EQ(1u, model->NoteInstanceCount());
}

TEST(LoopTakeMidiQuantisation, SetMidiQuantisationPropagatesToMidiLoops) {
	auto take = MakeLoopTake();
	take->Record({}, "station", { 3u });

	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.Fraction = MidiQuantisationFraction::Quarter;
	settings.GrainSamps = 800u;
	take->SetMidiQuantisation(settings);

	const auto& applied = take->MidiQuantisation();
	EXPECT_TRUE(applied.Enabled);
	EXPECT_EQ(MidiQuantisationFraction::Quarter, applied.Fraction);
	EXPECT_EQ(800u, applied.GrainSamps);
}

TEST(LoopTakeMidiQuantisation, GlobalStateForcesResolvedEnabledAndMixedRestoresLocal) {
	auto take = MakeLoopTake("global-mode-take");
	auto station = MakeStation("global-mode-station");
	station->AddTake(take);

	MidiQuantisationSettings settings;
	settings.Enabled = false;
	settings.Fraction = MidiQuantisationFraction::Quarter;
	settings.GrainSamps = 480u;
	take->SetMidiQuantisation(settings);

	station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::All);
	EXPECT_TRUE(take->ResolvedMidiQuantisation().Enabled);

	station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Off);
	EXPECT_FALSE(take->ResolvedMidiQuantisation().Enabled);

	settings.Enabled = true;
	take->SetMidiQuantisation(settings);
	station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	EXPECT_TRUE(take->ResolvedMidiQuantisation().Enabled);
}

TEST(LoopTakeMidiQuantisation, LocalMidiQuantEditForwardsGuiActionToStationReceiver) {
	auto take = MakeLoopTake("local-edit-take");
	auto station = MakeStation("local-edit-station");
	auto receiver = std::make_shared<MidiLoopCapturingGuiReceiver>();
	station->SetReceiver(receiver);
	station->AddTake(take);
	station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);

	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.Fraction = MidiQuantisationFraction::Eighth;
	settings.GrainSamps = 960u;
	take->SetMidiQuantisationFromUserEdit(settings);

	ASSERT_FALSE(receiver->Actions.empty());
	EXPECT_EQ(actions::GuiAction::ACTIONELEMENT_MIDIQUANTISATION, receiver->Actions.back().ElementType);
}

TEST(LoopTakeMidiQuantisation, GuiActionTogglesQuantisation) {
	auto take = MakeLoopTake();
	take->Record({}, "station", { 3u });

	actions::GuiAction action;
	action.Index = 0u;
	action.ElementType = actions::GuiAction::ACTIONELEMENT_MIDIQUANTISATION;
	action.Data = actions::GuiAction::GuiIntArray{ { 1, static_cast<int>(MidiQuantisationFraction::Eighth), 1600 } };
	take->OnAction(action);

	const auto& applied = take->MidiQuantisation();
	EXPECT_TRUE(applied.Enabled);
	EXPECT_EQ(MidiQuantisationFraction::Eighth, applied.Fraction);
	EXPECT_EQ(1600u, applied.GrainSamps);
}

TEST(LoopTakeMidiQuantisation, TransportStartDoesNotBecomeUserPhaseOffset) {
	auto take = MakeLoopTake("take-phase-anchor");
	take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);

	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.Fraction = MidiQuantisationFraction::Whole;
	settings.GrainSamps = 100u;
	take->SetMidiQuantisation(settings);

	take->Record({}, "station", { 0u }, {}, {}, 250u);
	EXPECT_EQ(250u, take->MidiQuantisationTransportStartSamps());
	EXPECT_EQ(0, take->ResolvedMidiQuantisation().PhaseOffsetSamps);

	settings.PhaseOffsetSamps = 20;
	take->SetMidiQuantisation(settings);
	take->SetMidiQuantisationInheritedPhaseOffset(10);
	EXPECT_EQ(30, take->ResolvedMidiQuantisation().PhaseOffsetSamps);
}

TEST(LoopTakeMidiQuantisation, DifferentTakeStartsQuantiseToSharedTransportGrid) {
	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.Fraction = MidiQuantisationFraction::Whole;
	settings.GrainSamps = 100u;

	auto firstTake = MakeLoopTake("take-start-zero");
	firstTake->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	firstTake->SetMidiQuantisation(settings);
	firstTake->Record({}, "station", { 0u }, {}, {}, 0u);
	firstTake->EndMultiWrite(260u, true, Audible::AUDIOSOURCE_ADC);
	ASSERT_TRUE(firstTake->RecordMidiEvent(MidiEvent::MakeNoteOn(260u, 0u, 60u, 100u), 260u));
	firstTake->EndMultiWrite(100u, true, Audible::AUDIOSOURCE_ADC);
	ASSERT_TRUE(firstTake->RecordMidiEvent(MidiEvent::MakeNoteOff(360u, 0u, 60u), 360u));
	firstTake->Play(0u, 1000u, 0u);

	auto shiftedTake = MakeLoopTake("take-start-250");
	shiftedTake->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	shiftedTake->SetMidiQuantisation(settings);
	shiftedTake->Record({}, "station", { 0u }, {}, {}, 250u);
	shiftedTake->EndMultiWrite(10u, true, Audible::AUDIOSOURCE_ADC);
	ASSERT_TRUE(shiftedTake->RecordMidiEvent(MidiEvent::MakeNoteOn(260u, 0u, 60u, 100u), 260u));
	shiftedTake->EndMultiWrite(100u, true, Audible::AUDIOSOURCE_ADC);
	ASSERT_TRUE(shiftedTake->RecordMidiEvent(MidiEvent::MakeNoteOff(360u, 0u, 60u), 360u));
	shiftedTake->Play(0u, 1000u, 0u);

	MidiLoopCapturingOutputSink firstSink;
	EXPECT_EQ(1u, firstTake->ReadMidiBlock(0u, 500u, firstSink));
	ASSERT_EQ(2u, firstSink.events.size());
	EXPECT_EQ(300u, firstSink.events[0].event.sampleOffset);
	EXPECT_TRUE(firstSink.events[0].event.IsNoteOn());

	MidiLoopCapturingOutputSink shiftedSink;
	EXPECT_EQ(1u, shiftedTake->ReadMidiBlock(0u, 500u, shiftedSink));
	ASSERT_EQ(2u, shiftedSink.events.size());
	EXPECT_EQ(50u, shiftedSink.events[0].event.sampleOffset);
	EXPECT_TRUE(shiftedSink.events[0].event.IsNoteOn());

	EXPECT_EQ(300u,
		firstSink.events[0].event.sampleOffset
		+ static_cast<std::uint32_t>(firstTake->MidiQuantisationTransportStartSamps()));
	EXPECT_EQ(300u,
		shiftedSink.events[0].event.sampleOffset
		+ static_cast<std::uint32_t>(shiftedTake->MidiQuantisationTransportStartSamps()));
}

TEST(LoopTakeMidiQuantisation, CapturedStartAndCursorOverrideDelayedTriggerTiming) {
	auto take = MakeLoopTake("delayed-midi-start");
	take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.Fraction = MidiQuantisationFraction::Whole;
	settings.GrainSamps = 100u;
	take->SetMidiQuantisation(settings);

	// The structural trigger reported 250, but the first recorded audio block
	// began at 300. The take's MIDI sample positions use that captured boundary.
	take->Record({ 0u }, "station", { 0u }, {}, {}, 250u);
	take->CaptureMidiTransportStartAtAudioBoundary(300u);
	take->EndMultiWrite(60u, true, Audible::AUDIOSOURCE_ADC);
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(360u, 0u, 60u, 100u), 360u));
	take->EndMultiWrite(100u, true, Audible::AUDIOSOURCE_ADC);
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOff(460u, 0u, 60u), 460u));
	take->EndMultiWrite(40u, true, Audible::AUDIOSOURCE_ADC);

	// Trigger duration gives -100, while the captured playback cursor is 200.
	take->Play(700u, 1000u, 0u, -100);
	EXPECT_EQ(300u, take->MidiQuantisationTransportStartSamps());
	EXPECT_EQ(0, take->ResolvedMidiQuantisation().PhaseOffsetSamps);
	const auto visual = take->QuantisationVisual();
	ASSERT_TRUE(visual.has_value());
	EXPECT_NEAR(0.8, visual->LoopIndexFrac, 1.0e-6);
	EXPECT_TRUE(visual->UseAbsoluteLocalGrid);
	MidiLoopCapturingOutputSink sink;
	EXPECT_EQ(1u, take->ReadMidiBlock(0u, 950u, sink));
	const auto noteOn = std::find_if(sink.events.begin(), sink.events.end(),
		[](const auto& event) { return event.event.IsNoteOn(); });
	ASSERT_NE(sink.events.end(), noteOn);
	EXPECT_EQ(900u, noteOn->event.sampleOffset);
}

TEST(LoopTakeMidiQuantisation, RestoredMidiUsesDeferredJobAfterGlobalAllGrainPropagation) {
	constexpr std::uint32_t loopLengthSamps = 400u;
	constexpr std::uint32_t grainSamps = 100u;
	constexpr std::uint64_t transportStartSamps = 250u;
	constexpr unsigned long savedPlayIndex = 20ul;
	constexpr std::uint32_t outputBlockStart = 1000u;

	LoopTake::MidiExportState state;
	state.PlayIndex = savedPlayIndex;
	state.LoopLengthSamps = loopLengthSamps;
	state.Quantisation = { false, MidiQuantisationFraction::Whole, 0u, 0 };
	state.QuantisationTransportStartSamps = transportStartSamps;
	LoopTake::MidiStreamExport stream;
	stream.Channel = 0u;
	stream.Loop.LoopLengthSamps = loopLengthSamps;
	stream.Loop.EventCount = 2u;
	stream.Loop.Events[0] = MidiEvent::MakeNoteOn(35u, 0u, 60u, 100u);
	stream.Loop.Events[1] = MidiEvent::MakeNoteOff(55u, 0u, 60u);
	state.Streams.push_back(std::move(stream));

	auto take = MakeLoopTake("restored-deferred-midi");
	ASSERT_TRUE(take->RestoreMidiFromExport(state));
	EXPECT_EQ(0u, take->MidiQuantisation().GrainSamps);
	EXPECT_EQ(savedPlayIndex, take->MidiPlayIndex());

	auto station = MakeStation("restored-deferred-station");
	station->AddTake(take);
	Quantiser quantiser;
	quantiser.SetMidiGrain(grainSamps, "parsed local manifest", { station });
	station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::All);

	const auto jobs = take->CommitChanges();
	const auto job = std::find_if(jobs.begin(), jobs.end(), [](const actions::JobAction& candidate)
		{
			return candidate.JobActionType == actions::JobAction::JOB_UPDATEMIDIQUANTISATION;
		});
	ASSERT_NE(jobs.end(), job);
	auto receiver = job->Receiver.lock();
	ASSERT_TRUE(receiver);
	receiver->OnAction(*job);

	MidiLoopCapturingOutputSink sink;
	EXPECT_EQ(1u, take->ReadMidiBlock(outputBlockStart, 100u, sink));
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_TRUE(sink.events[0].event.IsNoteOn());
	EXPECT_EQ(1030u, sink.events[0].event.sampleOffset);
	EXPECT_EQ(300u, sink.events[0].event.sampleOffset - outputBlockStart
		+ static_cast<std::uint32_t>(savedPlayIndex)
		+ static_cast<std::uint32_t>(transportStartSamps));
	EXPECT_EQ(savedPlayIndex, take->MidiPlayIndex());
}

TEST(LoopTakeMidiQuantisation, LoadedTakesRestoreDistinctPersistedIds) {
	io::JamFile::Station savedStation;
	savedStation.Name = "loaded-midi-station";
	savedStation.LoopTakes.resize(2u);
	const auto dir = TestPaths::FixtureDirectory() / "jamma-loaded-take-id-test";
	std::filesystem::remove_all(dir);
	std::filesystem::create_directory(dir);
	for (std::size_t i = 0u; i < savedStation.LoopTakes.size(); ++i)
	{
		auto& savedTake = savedStation.LoopTakes[i];
		savedTake.Name = "loaded-take-" + std::to_string(i);
		savedTake.MidiPlayLength = 100u;
		auto sidecarPath = "loaded-take-" + std::to_string(i) + ".jammidi";
		savedTake.MidiStreams.push_back({ sidecarPath, 0u, "", 100u, 0u });
		io::NativeMidiSidecar::Stream sidecar;
		sidecar.LogicalLength = 100u;
		sidecar.Events.push_back({ 0u, 0x90u, 60u, 100u });
		std::ofstream stream(dir / sidecarPath, std::ios::binary);
		ASSERT_TRUE(stream);
		ASSERT_TRUE(io::NativeMidiSidecar::ToStream(sidecar, stream));
		stream.close();
	}

	StationParams params;
	params.Size = { 100, 100 };
	audio::MergeMixBehaviourParams merge;
	auto mixerParams = Station::GetMixerParams(params.Size, merge);
	auto restored = Station::FromFile(params, mixerParams, savedStation, dir.wstring());
	ASSERT_TRUE(restored.has_value());
	const auto& takes = restored.value()->GetLoopTakes();
	ASSERT_EQ(2u, takes.size());
	ASSERT_TRUE(takes[0]);
	ASSERT_TRUE(takes[1]);
	EXPECT_EQ("loaded-take-0", takes[0]->Id());
	EXPECT_EQ("loaded-take-1", takes[1]->Id());
	std::filesystem::remove_all(dir);
}

TEST(LoopTakeMidiQuantisation, StationPhaseOffsetsComposeForExistingAndNewTakes) {
	auto firstTake = MakeLoopTake("phase-take-a");
	auto secondTake = MakeLoopTake("phase-take-b");
	auto station = MakeStation("phase-station");

	station->SetGlobalPhaseOffsetSamps(100);
	station->SetStationPhaseOffsetSamps(25);
	station->AddTake(firstTake);
	EXPECT_EQ(125, firstTake->ResolvedMidiQuantisation().PhaseOffsetSamps);

	station->SetStationPhaseOffsetSamps(40);
	station->AddTake(secondTake);
	EXPECT_EQ(140, firstTake->ResolvedMidiQuantisation().PhaseOffsetSamps);
	EXPECT_EQ(140, secondTake->ResolvedMidiQuantisation().PhaseOffsetSamps);
}

TEST(LoopTakeMidiQuantisation, QuantisationGlobalPhasePropagatesAcrossStations) {
	auto firstTake = MakeLoopTake("global-phase-take-a");
	auto secondTake = MakeLoopTake("global-phase-take-b");
	auto firstStation = MakeStation("global-phase-station-a");
	auto secondStation = MakeStation("global-phase-station-b");
	firstStation->AddTake(firstTake);
	secondStation->AddTake(secondTake);
	secondStation->SetStationPhaseOffsetSamps(30);

	engine::Quantiser quantisation;
	quantisation.SetGlobalPhaseOffsetSamps(240, { firstStation, secondStation });

	EXPECT_EQ(240, firstTake->ResolvedMidiQuantisation().PhaseOffsetSamps);
	EXPECT_EQ(270, secondTake->ResolvedMidiQuantisation().PhaseOffsetSamps);
}

TEST(LoopTakeMidiQuantisation, ResolvedPhasePublicationComposesGlobalStationTakeAndTransport) {
	auto take = MakeLoopTake("published-phase-take");
	auto station = MakeStation("published-phase-station");
	station->SetGlobalPhaseOffsetSamps(100);
	station->SetStationPhaseOffsetSamps(25);
	station->AddTake(take);
	station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);

	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.Fraction = MidiQuantisationFraction::Whole;
	settings.GrainSamps = 100u;
	settings.PhaseOffsetSamps = 10;
	take->SetMidiQuantisation(settings);

	take->Record({}, station->Name(), { 0u }, {}, {}, 250u);
	EXPECT_EQ(135, take->ResolvedMidiQuantisation().PhaseOffsetSamps);
}

TEST(LoopTakeMidiQuantisation, QuantisationVisualPublishesResolvedPhase) {
	auto take = MakeLoopTake("visual-phase-take");
	take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);

	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.Fraction = MidiQuantisationFraction::Whole;
	settings.GrainSamps = 100u;
	settings.PhaseOffsetSamps = 12;
	take->SetMidiQuantisation(settings);
	take->SetMidiQuantisationInheritedPhaseOffset(30);
	AddRecordedLoopForVisual(take, "visual-station", 250u);

	auto visual = take->QuantisationVisual();
	ASSERT_TRUE(visual.has_value());
	EXPECT_EQ(42, visual->PhaseOffsetSamps);
	EXPECT_TRUE(visual->UseAbsoluteLocalGrid);
	EXPECT_EQ(100u, visual->GridIntervalSamps);
	EXPECT_EQ(100u, visual->GrainSamps);
	EXPECT_EQ(10u, visual->LoopGrains);
}

TEST(LoopTakeMidiQuantisation, ExportKeepsLocalTapBaseButExcludesLiveRemoteBeatGeometry) {
	auto take = MakeLoopTake("base-export");
	take->SetMidiBaseGrid(96000u, 12u);
	engine::LoopTake::MidiExportState exported;
	ASSERT_TRUE(take->SnapshotMidiForExport(exported));
	EXPECT_EQ(96000u, exported.BaseIntervalSamps);
	EXPECT_EQ(12u, exported.BaseDivisions);
	engine::RemoteTransportGeometry remote;
	remote.IntervalLengthSamps = 192000u;
	remote.Bpi = 8u;
	take->SetRemoteMidiQuantisationGrid(remote, 0);
	take->SetMidiBaseGrid(192000u, 24u);
	ASSERT_TRUE(take->SnapshotMidiForExport(exported));
	EXPECT_EQ(0u, exported.BaseIntervalSamps);
	EXPECT_EQ(0u, exported.BaseDivisions);
}

TEST(MidiLoopBuildApi, ReplaceRecordedEventsPreservesPlaybackTiming)
{
	MidiLoop loop;
	std::array<MidiEvent, 2u> events = {
		MidiEvent::MakeNoteOn(100u, 0u, 60u, 100u),
		MidiEvent::MakeNoteOff(200u, 0u, 60u)
	};

	loop.ReplaceRecordedEvents(events.data(), events.size(), 512u);

	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 512u, sink);
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_EQ(100u, sink.events[0].sampleOffset);
	EXPECT_EQ(200u, sink.events[1].sampleOffset);
}

TEST(MidiLoopBuildApi, ReplaceRecordedEventsUpdatesDroppedCountWhenCapacityExceeded)
{
	MidiLoop loop;
	std::vector<MidiEvent> events;
	events.reserve(MidiLoop::Capacity() + 2u);

	for (std::size_t i = 0u; i < MidiLoop::Capacity() + 2u; ++i)
		events.push_back(MidiEvent::MakeNoteOn(static_cast<std::uint32_t>(i), 0u, static_cast<std::uint8_t>(i & 0x7Fu), 100u));

	loop.ReplaceRecordedEvents(events.data(), events.size(), 1024u);

	EXPECT_EQ(MidiLoop::Capacity(), loop.EventCount());
	EXPECT_EQ(2u, loop.DroppedEventCount());
}

TEST(MidiLoopBuildApi, ReplaceRecordedEventsKeepsQuantisationAndModelFlow)
{
	MidiLoop loop;
	auto model = std::make_shared<MidiModel>(MidiModelParams{});
	loop.AttachModel(model);

	MidiQuantisationSettings quant;
	quant.Enabled = true;
	quant.Fraction = MidiQuantisationFraction::Whole;
	quant.GrainSamps = 100u;
	loop.SetQuantisation(quant);

	std::array<MidiEvent, 2u> events = {
		MidiEvent::MakeNoteOn(140u, 0u, 60u, 100u),
		MidiEvent::MakeNoteOff(540u, 0u, 60u)
	};

	loop.ReplaceRecordedEvents(events.data(), events.size(), 1000u);

	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 1000u, sink);
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_EQ(100u, sink.events[0].sampleOffset);
	EXPECT_EQ(500u, sink.events[1].sampleOffset);
	EXPECT_TRUE(loop.UpdateModelFromEvents(1000u, true));
	EXPECT_EQ(1u, model->NoteInstanceCount());
}

TEST(MidiLoopPersistence, RestoreKeepsRawSimultaneousEventOrderAndAutomationOrigin)
{
	MidiLoop::ExportState saved;
	saved.LoopLengthSamps = 512u;
	saved.AutomationGlobalSampleOrigin = 0xfffffff0u;
	saved.EventCount = 3u;
	// The order is significant for simultaneous events.  The restore path must
	// not apply ReplaceRecordedEvents' playback sort a second time.
	saved.Events[0] = MidiEvent::MakeNoteOn(64u, 2u, 61u, 90u);
	saved.Events[1] = MidiEvent{ 64u, 0xb2u, 7u, 100u, 0u };
	saved.Events[2] = MidiEvent::MakeNoteOff(64u, 2u, 61u);
	auto& lane = saved.AutomationLanes[0];
	lane.MatchKey = midi::AutomationMapping::MakeMatchKey(2u, 7u);
	lane.TargetParameterIndex = 19u;
	lane.PointCount = 2u;
	lane.Points[0] = { 0.25f, 0.1f };
	lane.Points[1] = { 0.75f, 0.9f };

	MidiLoop loop;
	ASSERT_TRUE(loop.RestoreFromExport(saved));
	MidiLoop::ExportState restored;
	ASSERT_TRUE(loop.SnapshotForExport(restored));
	EXPECT_EQ(saved.LoopLengthSamps, restored.LoopLengthSamps);
	EXPECT_EQ(saved.AutomationGlobalSampleOrigin, restored.AutomationGlobalSampleOrigin);
	ASSERT_EQ(saved.EventCount, restored.EventCount);
	for (std::size_t i = 0u; i < saved.EventCount; ++i)
	{
		EXPECT_EQ(saved.Events[i].sampleOffset, restored.Events[i].sampleOffset);
		EXPECT_EQ(saved.Events[i].status, restored.Events[i].status);
		EXPECT_EQ(saved.Events[i].data1, restored.Events[i].data1);
		EXPECT_EQ(saved.Events[i].data2, restored.Events[i].data2);
	}
	EXPECT_EQ(lane.MatchKey, restored.AutomationLanes[0].MatchKey);
	EXPECT_EQ(lane.TargetParameterIndex, restored.AutomationLanes[0].TargetParameterIndex);
	EXPECT_EQ(lane.PointCount, restored.AutomationLanes[0].PointCount);
	EXPECT_EQ(lane.Points[1], restored.AutomationLanes[0].Points[1]);
}

TEST(MidiLoopAutomation, PublishedOverwriteIsCoherentDuringAudioAndRenderReads)
{
	MidiLoop loop(1000.0f);
	loop.ReplaceRecordedEvents(nullptr, 0u, 1000u);
	loop.OverwriteAutomationWindow(0u, 0u, 1000u, 0.2f);
	std::atomic<unsigned int> readerReady{0u}, publishedEdit{0u}, readCount{0u};
	std::thread writer([&]
	{
		for (unsigned int edit = 0u; edit < 256u; ++edit)
		{
			while (readerReady.load(std::memory_order_acquire) < edit + 1u) std::this_thread::yield();
			loop.OverwriteAutomationWindow(0u, 0u, 1000u, (edit & 1u) ? 0.8f : 0.2f);
			publishedEdit.store(edit + 1u, std::memory_order_release);
			while (readCount.load(std::memory_order_acquire) < edit + 1u) std::this_thread::yield();
		}
	});
	bool coherent = true;
	unsigned int overlapReads = 0u;
	std::uint16_t cursor = 0u;
	std::array<std::pair<float, float>, 2u> points{};
	for (unsigned int read = 0u; read < 256u; ++read)
	{
		readerReady.store(read + 1u, std::memory_order_release);
		do
		{
			const auto currentCount = loop.SnapshotAutomationLanePoints(0u, points.data(), points.size());
			coherent &= currentCount == 1u && points[0].first == 0.0f
				&& (points[0].second == 0.2f || points[0].second == 0.8f);
			const auto currentValue = loop.GetAutomationValueAtCursor(0u, 0.5, cursor);
			coherent &= !currentValue || *currentValue == 0.2f || *currentValue == 0.8f;
			++overlapReads;
			std::this_thread::yield();
		} while (publishedEdit.load(std::memory_order_acquire) < read + 1u);
		const auto expected = (read & 1u) ? 0.8f : 0.2f;
		const auto count = loop.SnapshotAutomationLanePoints(0u, points.data(), points.size());
		coherent &= count == 1u && points[0].first == 0.0f && points[0].second == expected;
		const auto value = loop.GetAutomationValueAtCursor(0u, 0.5, cursor);
		coherent &= value && *value == expected;
		readCount.store(read + 1u, std::memory_order_release);
	}
	writer.join();
	loop.CollectAutomationPointSnapshots();
	EXPECT_GE(readCount.load(), 256u);
	EXPECT_GE(overlapReads, 256u);
	EXPECT_TRUE(coherent);
	const auto finalValue = loop.GetAutomationValueAtCursor(0u, 0.5, cursor);
	ASSERT_TRUE(finalValue);
	EXPECT_FLOAT_EQ(0.8f, *finalValue);
}

TEST(MidiLoopAutomation, RetiredPointsStayAliveUntilAudioBorrowEnds)
{
	MidiLoop loop(1000.0f);
	loop.ReplaceRecordedEvents(nullptr, 0u, 1000u);
	loop.SetAutomationValueAtFrac(0u, 0.25, 0.2f);
	auto borrowed = loop.GetLane(0u).PublishedPoints.borrow();
	ASSERT_TRUE(borrowed);
	ASSERT_EQ(1u, borrowed->PointCount);
	auto owned = loop.GetLane(0u).PublishedPoints.load();
	std::weak_ptr<const midi::AutomationLane::PointSet> oldPoints = owned;
	owned.reset();
	loop.OverwriteAutomationWindow(0u, 0u, 1000u, 0.8f);
	loop.CollectAutomationPointSnapshots();
	EXPECT_FLOAT_EQ(0.2f, borrowed->Points[0].second);
	EXPECT_FALSE(oldPoints.expired());
	borrowed.reset();
	loop.CollectAutomationPointSnapshots();
	EXPECT_TRUE(oldPoints.expired());
	std::uint16_t cursor = 0u;
	const auto finalValue = loop.GetAutomationValueAtCursor(0u, 0.5, cursor);
	ASSERT_TRUE(finalValue);
	EXPECT_FLOAT_EQ(0.8f, *finalValue);
}

TEST(LoopTakeMidiOverdub, OverdubCreatesMidiLoopsMatchingConfiguredChannelsAndDevices)
{
	auto take = MakeLoopTake("overdub-midi-setup");
	take->Overdub({}, "station", { 1u, 2u }, { "KeysA", "KeysB" });

	EXPECT_EQ(4u, take->GetMidiLoops().size());
	EXPECT_EQ(4u, take->MidiLoopChannels().size());
	EXPECT_EQ(4u, take->MidiLoopDevices().size());
}

TEST(LoopTakeMidiOverdub, RecordMidiEventIgnoredOutsidePunchWindowForOverdub)
{
	auto take = MakeLoopTake("overdub-ignore-outside-punch");
	take->Overdub({}, "station", { 3u }, { "Keys" });

	EXPECT_FALSE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 3u, 60u, 100u), "Keys", 0u));
	take->Play(0u, 128u, 0u);

	ASSERT_EQ(1u, take->GetMidiLoops().size());
	EXPECT_EQ(0u, take->GetMidiLoops()[0]->EventCount());
}

TEST(LoopTakeMidiOverdub, PunchInCapturesAlreadyHeldLiveNoteAtPunchStart)
{
	auto take = MakeLoopTake("overdub-held-note-punchin");
	take->Overdub({}, "station", { 3u }, { "Keys" });

	take->EndMultiWrite(100u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_FALSE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(100u, 3u, 60u, 100u), "Keys", 100u));
	take->PunchIn();
	take->EndMultiWrite(20u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOff(120u, 3u, 60u), "Keys", 120u));
	take->PunchOut();
	take->Play(0u, 200u, 0u);

	MidiEvent first{};
	MidiEvent second{};
	ASSERT_TRUE(take->GetMidiLoops()[0]->TryGetEvent(0u, first));
	ASSERT_TRUE(take->GetMidiLoops()[0]->TryGetEvent(1u, second));
	EXPECT_TRUE(first.IsNoteOn());
	EXPECT_EQ(100u, first.sampleOffset);
	EXPECT_TRUE(second.IsNoteOff());
	EXPECT_EQ(120u, second.sampleOffset);
}

TEST(LoopTakeMidiOverdub, PunchInDoesNotDuplicateMatchingSourceHeldNote)
{
	auto source = MakeLoopTake("source-midi-dedupe");
	source->Record({}, "station", { 3u }, { "Keys" });
	source->EndMultiWrite(100u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOn(10u, 3u, 60u, 100u), "Keys", 100u));
	EXPECT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOff(90u, 3u, 60u), "Keys", 100u));
	source->Play(0u, 100u, 0u);

	auto target = MakeLoopTake("target-midi-dedupe");
	target->Overdub({}, "station", { 3u }, { "Keys" }, source);

	target->EndMultiWrite(15u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_FALSE(target->RecordMidiEvent(MidiEvent::MakeNoteOn(15u, 3u, 60u, 100u), "Keys", 15u));
	target->EndMultiWrite(5u, true, Audible::AUDIOSOURCE_ADC);
	target->PunchIn();
	target->EndMultiWrite(20u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(target->RecordMidiEvent(MidiEvent::MakeNoteOff(40u, 3u, 60u), "Keys", 40u));
	target->PunchOut();
	target->Play(0u, 100u, 0u);

	ASSERT_EQ(4u, target->GetMidiLoops()[0]->EventCount());
	std::array<MidiEvent, 4u> events{};
	for (std::size_t i = 0u; i < events.size(); ++i)
		ASSERT_TRUE(target->GetMidiLoops()[0]->TryGetEvent(i, events[i]));

	EXPECT_TRUE(events[0].IsNoteOn());
	EXPECT_EQ(10u, events[0].sampleOffset);
	EXPECT_EQ(60u, events[0].data1);
	EXPECT_TRUE(events[1].IsNoteOff());
	EXPECT_EQ(40u, events[1].sampleOffset);
	EXPECT_EQ(60u, events[1].data1);
	EXPECT_TRUE(events[2].IsNoteOn());
	EXPECT_EQ(40u, events[2].sampleOffset);
	EXPECT_EQ(60u, events[2].data1);
	EXPECT_TRUE(events[3].IsNoteOff());
	EXPECT_EQ(90u, events[3].sampleOffset);
	EXPECT_EQ(60u, events[3].data1);
}

TEST(LoopTakeMidiOverdub, PunchOutClosesHeldLiveNoteAtPunchEnd)
{
	auto take = MakeLoopTake("overdub-held-note-punchout");
	take->Overdub({}, "station", { 3u }, { "Keys" });

	take->PunchIn();
	EXPECT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 3u, 60u, 100u), "Keys", 0u));
	take->EndMultiWrite(64u, true, Audible::AUDIOSOURCE_ADC);
	take->PunchOut();
	take->Play(0u, 128u, 0u);

	MidiEvent first{};
	MidiEvent second{};
	ASSERT_TRUE(take->GetMidiLoops()[0]->TryGetEvent(0u, first));
	ASSERT_TRUE(take->GetMidiLoops()[0]->TryGetEvent(1u, second));
	EXPECT_TRUE(first.IsNoteOn());
	EXPECT_EQ(0u, first.sampleOffset);
	EXPECT_TRUE(second.IsNoteOff());
	EXPECT_EQ(64u, second.sampleOffset);
}

TEST(LoopTakeMidiOverdub, MidiPunchCanOpenWithoutChangingAudioPunchState)
{
	auto take = MakeLoopTake("overdub-midi-only-punch");
	take->Overdub({ 0u }, "station", { 3u }, { "Keys" });

	take->EndMultiWrite(20u, true, Audible::AUDIOSOURCE_ADC);
	take->PunchIn(false, true);
	EXPECT_EQ(LoopTake::STATE_OVERDUBBING, take->TakeState());
	EXPECT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(20u, 3u, 60u, 100u), "Keys", 20u));
	take->EndMultiWrite(10u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOff(30u, 3u, 60u), "Keys", 30u));
	take->PunchOut(false, true);
	take->Play(0u, 64u, 0u);

	ASSERT_EQ(1u, take->GetMidiLoops().size());
	ASSERT_EQ(2u, take->GetMidiLoops()[0]->EventCount());
	MidiEvent first{};
	MidiEvent second{};
	ASSERT_TRUE(take->GetMidiLoops()[0]->TryGetEvent(0u, first));
	ASSERT_TRUE(take->GetMidiLoops()[0]->TryGetEvent(1u, second));
	EXPECT_EQ(20u, first.sampleOffset);
	EXPECT_TRUE(first.IsNoteOn());
	EXPECT_EQ(30u, second.sampleOffset);
	EXPECT_TRUE(second.IsNoteOff());
}

TEST(LoopTakeMidiOverdub, PreviewIncludesSourceAndLiveEventsWhileRecording)
{
	auto source = MakeLoopTake("source-midi-preview");
	source->Record({}, "station", { 3u }, { "" });
	source->EndMultiWrite(100u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOn(10u, 3u, 60u, 100u), "", 100u));
	EXPECT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOff(90u, 3u, 60u), "", 100u));
	source->Play(0u, 100u, 0u);

	auto target = MakeLoopTake("target-midi-preview");
	target->Overdub({}, "station", { 3u }, { "" }, source);
	target->EndMultiWrite(20u, true, Audible::AUDIOSOURCE_ADC);
	target->PunchIn();
	target->EndMultiWrite(5u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(target->RecordMidiEvent(MidiEvent::MakeNoteOn(25u, 3u, 62u, 100u), "", 25u));
	target->EndMultiWrite(5u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(target->RecordMidiEvent(MidiEvent::MakeNoteOff(30u, 3u, 62u), "", 30u));
	target->EndMultiWrite(10u, true, Audible::AUDIOSOURCE_ADC);

	actions::JobAction update;
	update.JobActionType = actions::JobAction::JOB_UPDATELOOPS;
	target->OnAction(update);

	ASSERT_EQ(1u, target->GetMidiLoops().size());
	ASSERT_EQ(MidiLoopState::Recording, target->GetMidiLoops()[0]->State());
	ASSERT_EQ(4u, target->GetMidiLoops()[0]->EventCount());

	std::array<MidiEvent, 4u> events{};
	for (std::size_t i = 0u; i < events.size(); ++i)
		ASSERT_TRUE(target->GetMidiLoops()[0]->TryGetEvent(i, events[i]));

	EXPECT_TRUE(events[0].IsNoteOn());
	EXPECT_EQ(10u, events[0].sampleOffset);
	EXPECT_TRUE(events[1].IsNoteOff());
	EXPECT_EQ(20u, events[1].sampleOffset);
	EXPECT_TRUE(events[2].IsNoteOn());
	EXPECT_EQ(25u, events[2].sampleOffset);
	EXPECT_TRUE(events[3].IsNoteOff());
	EXPECT_EQ(30u, events[3].sampleOffset);
}

TEST(LoopTakeMidiOverdub, ZeroLengthPunchDoesNotEmitHeldGhostNote)
{
	auto take = MakeLoopTake("overdub-zero-length-punch");
	take->Overdub({}, "station", { 3u }, { "Keys" });

	take->EndMultiWrite(100u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_FALSE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(100u, 3u, 60u, 100u), "Keys", 100u));
	take->PunchIn();
	take->PunchOut();
	take->Play(0u, 200u, 0u);

	ASSERT_EQ(0u, take->GetMidiLoops()[0]->EventCount());
}

TEST(LoopTakeMidiOverdub, PlayFinalizesCopiedSourceAndLivePunchEvents)
{
	auto source = MakeLoopTake("source-midi");
	source->Record({}, "station", { 3u }, { "" });
	source->EndMultiWrite(100u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOn(10u, 3u, 60u, 100u), "", 100u));
	EXPECT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOff(90u, 3u, 60u), "", 100u));
	source->Play(0u, 100u, 0u);

	auto target = MakeLoopTake("target-midi");
	target->Overdub({}, "station", { 3u }, { "" }, source);
	target->EndMultiWrite(20u, true, Audible::AUDIOSOURCE_ADC);
	target->PunchIn();
	target->EndMultiWrite(5u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(target->RecordMidiEvent(MidiEvent::MakeNoteOn(25u, 3u, 62u, 100u), "", 25u));
	target->EndMultiWrite(5u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(target->RecordMidiEvent(MidiEvent::MakeNoteOff(30u, 3u, 62u), "", 30u));
	target->EndMultiWrite(10u, true, Audible::AUDIOSOURCE_ADC);
	target->PunchOut();
	target->Play(0u, 100u, 0u);

	std::vector<MidiEvent> events;
	for (std::size_t i = 0u; i < target->GetMidiLoops()[0]->EventCount(); ++i)
	{
		MidiEvent ev{};
		if (target->GetMidiLoops()[0]->TryGetEvent(i, ev))
			events.push_back(ev);
	}

	ASSERT_EQ(6u, events.size());
	EXPECT_EQ(10u, events[0].sampleOffset);
	EXPECT_TRUE(events[0].IsNoteOn());
	EXPECT_EQ(20u, events[1].sampleOffset);
	EXPECT_TRUE(events[1].IsNoteOff());
	EXPECT_EQ(25u, events[2].sampleOffset);
	EXPECT_EQ(30u, events[3].sampleOffset);
	EXPECT_EQ(40u, events[4].sampleOffset);
	EXPECT_EQ(90u, events[5].sampleOffset);
}

TEST(LoopTakeMidiOverdub, PlayFinalizesPunchWindowRelativeToSourceLoopPhase)
{
	auto source = MakeLoopTake("source-midi-phase");
	source->Record({}, "station", { 3u }, { "" });
	source->EndMultiWrite(100u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOn(10u, 3u, 60u, 100u), "", 100u));
	EXPECT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOff(90u, 3u, 60u), "", 100u));
	source->Play(20u, 100u, 0u);

	auto target = MakeLoopTake("target-midi-phase");
	target->Overdub({}, "station", { 3u }, { "" }, source);
	target->PunchIn();
	target->EndMultiWrite(5u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(target->RecordMidiEvent(MidiEvent::MakeNoteOn(5u, 3u, 62u, 100u), "", 5u));
	target->EndMultiWrite(5u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(target->RecordMidiEvent(MidiEvent::MakeNoteOff(10u, 3u, 62u), "", 10u));
	target->PunchOut();
	target->Play(0u, 100u, 0u);

	std::vector<MidiEvent> events;
	for (std::size_t i = 0u; i < target->GetMidiLoops()[0]->EventCount(); ++i)
	{
		MidiEvent ev{};
		if (target->GetMidiLoops()[0]->TryGetEvent(i, ev))
			events.push_back(ev);
	}

	ASSERT_EQ(4u, events.size());
	EXPECT_EQ(5u, events[0].sampleOffset);
	EXPECT_TRUE(events[0].IsNoteOn());
	EXPECT_EQ(62u, events[0].data1);
	EXPECT_EQ(10u, events[1].sampleOffset);
	EXPECT_TRUE(events[1].IsNoteOff());
	EXPECT_EQ(62u, events[1].data1);
	EXPECT_EQ(10u, events[2].sampleOffset);
	EXPECT_TRUE(events[2].IsNoteOn());
	EXPECT_EQ(60u, events[2].data1);
	EXPECT_EQ(90u, events[3].sampleOffset);
	EXPECT_TRUE(events[3].IsNoteOff());
	EXPECT_EQ(60u, events[3].data1);
}

TEST(LoopTakeMidiOverdub, FirstPlaybackBlockAnchorsToTriggerTimeline)
{
	auto source = MakeLoopTake("source-midi-phase-start");
	source->Record({}, "station", { 3u }, { "" });
	source->EndMultiWrite(100u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOn(10u, 3u, 60u, 100u), "", 100u));
	EXPECT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOff(90u, 3u, 60u), "", 100u));
	source->Play(20u, 100u, 0u);

	auto target = MakeLoopTake("target-midi-phase-start");
	target->Overdub({}, "station", { 3u }, { "" }, source);
	target->PunchIn();
	target->EndMultiWrite(5u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(target->RecordMidiEvent(MidiEvent::MakeNoteOn(5u, 3u, 62u, 100u), "", 5u));
	target->EndMultiWrite(5u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(target->RecordMidiEvent(MidiEvent::MakeNoteOff(10u, 3u, 62u), "", 10u));
	target->PunchOut();
	target->Play(0u, 100u, 0u);

	MidiLoopCapturingOutputSink sink;
	const auto firstBlockStart = 5000u;
	EXPECT_EQ(1u, target->ReadMidiBlock(firstBlockStart, 10u, sink));

	ASSERT_EQ(1u, sink.events.size());
	EXPECT_EQ(firstBlockStart + 5u, sink.events[0].event.sampleOffset);
	EXPECT_TRUE(sink.events[0].event.IsNoteOn());
	EXPECT_EQ(62u, sink.events[0].event.data1);
}

TEST(LoopTakeMidiOverdub, OverdubWithoutSourceMidiStillRecordsLivePunchOnly)
{
	auto target = MakeLoopTake("target-midi-live-only");
	target->Overdub({}, "station", { 3u }, { "" });
	target->PunchIn();
	target->EndMultiWrite(5u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(target->RecordMidiEvent(MidiEvent::MakeNoteOn(5u, 3u, 62u, 100u), "", 5u));
	target->EndMultiWrite(5u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(target->RecordMidiEvent(MidiEvent::MakeNoteOff(10u, 3u, 62u), "", 10u));
	target->PunchOut();
	target->Play(0u, 64u, 0u);

	ASSERT_EQ(2u, target->GetMidiLoops()[0]->EventCount());
	MidiEvent first{};
	MidiEvent second{};
	ASSERT_TRUE(target->GetMidiLoops()[0]->TryGetEvent(0u, first));
	ASSERT_TRUE(target->GetMidiLoops()[0]->TryGetEvent(1u, second));
	EXPECT_EQ(5u, first.sampleOffset);
	EXPECT_EQ(10u, second.sampleOffset);
}

TEST(LoopTakeMidiOverdub, NoPunchDoubleLengthOverdubIgnoresSourceAudioPlayPos)
{
	auto source = MakeLoopTake("source-midi-nopunch-2x");
	source->Record({}, "station", { 3u }, { "" });
	source->EndMultiWrite(100u, true, Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOn(10u, 3u, 60u, 100u), "", 100u));
	EXPECT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOff(90u, 3u, 60u), "", 100u));
	// Non-zero audio playPos with zero MIDI error should not phase-shift copied MIDI.
	source->Play(520u, 100u, 0u, 0);

	auto target = MakeLoopTake("target-midi-nopunch-2x");
	target->Overdub({}, "station", { 3u }, { "" }, source);
	target->EndMultiWrite(200u, true, Audible::AUDIOSOURCE_ADC);
	target->Play(0u, 200u, 0u, 0);

	ASSERT_EQ(4u, target->GetMidiLoops()[0]->EventCount());
	std::array<MidiEvent, 4u> events{};
	for (std::size_t i = 0u; i < events.size(); ++i)
		ASSERT_TRUE(target->GetMidiLoops()[0]->TryGetEvent(i, events[i]));

	EXPECT_TRUE(events[0].IsNoteOn());
	EXPECT_EQ(10u, events[0].sampleOffset);
	EXPECT_TRUE(events[1].IsNoteOff());
	EXPECT_EQ(90u, events[1].sampleOffset);
	EXPECT_TRUE(events[2].IsNoteOn());
	EXPECT_EQ(110u, events[2].sampleOffset);
	EXPECT_TRUE(events[3].IsNoteOff());
	EXPECT_EQ(190u, events[3].sampleOffset);
}

TEST(LoopTakeMidiPlayback, MutedTakeDoesNotEmitMidiEvents)
{
	auto take = MakeLoopTake("muted-midi-take");
	take->Record({}, "station", { 0u }, { "" });
	EXPECT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "", 0u));
	take->Play(0u, 64u, 0u);
	take->Mute();

	MidiLoopCapturingOutputSink sink;
	EXPECT_EQ(1u, take->ReadMidiBlock(123u, 64u, sink));
	EXPECT_TRUE(sink.events.empty());
}

TEST(LoopTakeMidiVisualization, MultipleChannelsShareOneSelectionRing)
{
	auto take = MakeLoopTake();
	take->Record({}, "station", { 2u, 3u });
	ASSERT_EQ(2u, take->GetMidiLoops().size());
	auto first = take->GetMidiLoops()[0]->Model();
	auto second = take->GetMidiLoops()[1]->Model();
	ASSERT_NE(nullptr, first);
	ASSERT_NE(nullptr, second);

	const std::vector<midi::MidiNote> notes{ midi::MidiNote{ 0u, 240u, 2u, 60u, 100u } };
	first->UpdateModel(notes, 960u);
	second->UpdateModel(notes, 960u);
	EXPECT_EQ(2u, first->TotalInstanceCount());
	EXPECT_EQ(1u, second->TotalInstanceCount());
}

TEST(MidiLoopEdit, PublishesRawAndPlaybackTogetherAndRejectsStaleOrOverflow)
{
	MidiLoop loop;
	const std::array events{
		MidiEvent::MakeNoteOn(10u, 2u, 60u, 99u),
		MidiEvent::MakeNoteOff(20u, 2u, 60u),
		MidiEvent{ 15u, 0xB2u, 7u, 45u, 0u }
	};
	loop.ReplaceRecordedEvents(events.data(), events.size(), 100u);
	MidiLoop::EditState edit;
	ASSERT_TRUE(loop.SnapshotForEdit(edit));
	ASSERT_TRUE(midi::MidiEditOperations::Create(edit, 30u, 10u, 2u, 64u));
	ASSERT_TRUE(loop.PublishEdit(edit));
	EXPECT_EQ(5u, loop.EventCount());
	MidiEvent event{};
	ASSERT_TRUE(loop.TryGetEvent(1u, event));
	EXPECT_EQ(0xB2u, event.status);
	EXPECT_FALSE(loop.PublishEdit(edit));
	MidiLoop::EditState overflow;
	ASSERT_TRUE(loop.SnapshotForEdit(overflow));
	overflow.EventCount = MidiLoop::DefaultCapacity + 1u;
	EXPECT_FALSE(loop.PublishEdit(overflow));
	MidiLoop::ExportState exported;
	ASSERT_TRUE(loop.SnapshotForExport(exported));
	EXPECT_EQ(5u, exported.EventCount);
	EXPECT_EQ(0xB2u, exported.Events[1].status);
}

class MidiVoiceEditTestData
{
public:
	static std::size_t On(const MidiLoop::EditState& state, std::uint8_t pitch, std::uint8_t channel = 0u)
	{
		for (std::size_t i = 0u; i < state.EventCount; ++i)
			if (state.Events[i].IsNoteOn() && state.Events[i].data1 == pitch && state.Events[i].Channel() == channel) return i;
		return state.EventCount;
	}
	static std::unique_ptr<MidiLoop> Chord(MidiLoopCapturingSink& sink)
	{
		auto loop = std::make_unique<MidiLoop>();
		const std::array source{MidiEvent::MakeNoteOn(10u, 0u, 60u, 90u), MidiEvent::MakeNoteOn(10u, 0u, 64u, 80u),
			MidiEvent::MakeNoteOff(80u, 0u, 60u, 23u), MidiEvent::MakeNoteOff(90u, 0u, 64u)};
		loop->ReplaceRecordedEvents(source.data(), source.size(), 100u); loop->ReadBlock(0u, 31u, sink); sink.Clear(); return loop;
	}
	static std::size_t Count(const MidiLoopCapturingSink& sink, bool attack, unsigned int pitch)
	{
		return std::count_if(sink.events.begin(), sink.events.end(), [=](const auto& event) {
			return event.data1 == pitch && (attack ? event.IsNoteOn() : event.IsNoteOff()); });
	}
};

TEST(MidiLoopEdit, SkippedUnrelatedRevisionsPreserveActualChordAndDoNotChasePastInsert)
{
	MidiLoopCapturingSink sink; auto loop = MidiVoiceEditTestData::Chord(sink);
	auto edit = std::make_unique<MidiLoop::EditState>();
	ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	ASSERT_TRUE(midi::MidiEditOperations::Create(*edit, 50u, 10u, 0u, 72u)); ASSERT_TRUE(loop->PublishEdit(*edit));
	ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	ASSERT_TRUE(midi::MidiEditOperations::SetVelocity(*edit, MidiVoiceEditTestData::On(*edit, 72u), 110)); ASSERT_TRUE(loop->PublishEdit(*edit));
	ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	ASSERT_TRUE(midi::MidiEditOperations::RemoveNote(*edit, MidiVoiceEditTestData::On(*edit, 72u))); ASSERT_TRUE(loop->PublishEdit(*edit));
	ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	ASSERT_TRUE(midi::MidiEditOperations::Create(*edit, 20u, 5u, 0u, 75u)); ASSERT_TRUE(loop->PublishEdit(*edit));
	loop->ReadBlock(31u, 1u, sink); EXPECT_TRUE(sink.events.empty());
	EXPECT_TRUE(loop->HeldNotes().test(MidiLoop::NoteSlot(0u, 60u))); EXPECT_TRUE(loop->HeldNotes().test(MidiLoop::NoteSlot(0u, 64u)));
	loop->ReadBlock(32u, 68u, sink);
	EXPECT_EQ(1u, MidiVoiceEditTestData::Count(sink, false, 60u)); EXPECT_EQ(1u, MidiVoiceEditTestData::Count(sink, false, 64u));
	EXPECT_EQ(0u, MidiVoiceEditTestData::Count(sink, true, 75u));
	sink.Clear(); loop->ReadBlock(100u, 26u, sink); EXPECT_EQ(1u, MidiVoiceEditTestData::Count(sink, true, 75u));
}

TEST(MidiLoopEdit, SoundingTokenSurvivesBothCoveredEdgeTrimsAndVelocityButReleasesChangedOwnership)
{
	for (unsigned int change = 0u; change < 10u; ++change)
	{
		SCOPED_TRACE(::testing::Message() << "change " << change);
		MidiLoopCapturingSink sink; auto loop = MidiVoiceEditTestData::Chord(sink);
		auto edit = std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*edit));
		const auto on = MidiVoiceEditTestData::On(*edit, 60u); const auto token = edit->Tokens[on]; ASSERT_NE(0u, token);
		if (change < 7u)
		{
			const auto start = change == 0u ? 0u : change == 2u || change == 6u ? 20u : change == 5u ? 50u : 10u;
			const auto end = change == 1u ? 95u : change == 3u ? 60u : change == 4u ? 25u : change == 5u ? 90u : 80u;
			ASSERT_TRUE(midi::MidiEditOperations::MoveOrTrim(*edit, on, start, end, change == 6u ? 61u : 60u));
		}
		if (change == 7u) ASSERT_TRUE(midi::MidiEditOperations::SetVelocity(*edit, on, 120));
		if (change == 8u)
			for (std::size_t i = 0u; i < edit->EventCount; ++i)
				if (edit->Events[i].data1 == 60u) edit->Events[i].status = static_cast<std::uint8_t>((edit->Events[i].status & 0xf0u) | 1u);
		if (change == 9u) ASSERT_TRUE(midi::MidiEditOperations::RemoveNote(*edit, on));
		ASSERT_TRUE(loop->PublishEdit(*edit)); loop->ReadBlock(31u, 1u, sink);
		const bool retained = change < 4u || change == 7u;
		EXPECT_EQ(retained ? 0u : 1u, MidiVoiceEditTestData::Count(sink, false, 60u));
		EXPECT_EQ(0u, MidiVoiceEditTestData::Count(sink, false, 64u));
		EXPECT_EQ(0u, MidiVoiceEditTestData::Count(sink, true, 60u)); EXPECT_EQ(0u, MidiVoiceEditTestData::Count(sink, true, 61u));
		if (change != 9u)
		{
			ASSERT_TRUE(loop->SnapshotForEdit(*edit));
			const auto changed = MidiVoiceEditTestData::On(*edit, change == 6u ? 61u : 60u, change == 8u ? 1u : 0u);
			ASSERT_LT(changed, edit->EventCount); EXPECT_EQ(token, edit->Tokens[changed]);
		}
		sink.Clear(); loop->ReadBlock(32u, 68u, sink); EXPECT_TRUE(loop->HeldNotes().none());
		if (change == 1u)
		{
			const auto release = std::find_if(sink.events.begin(), sink.events.end(), [](const auto& e) { return e.IsNoteOff() && e.data1 == 60u; });
			ASSERT_NE(sink.events.end(), release); EXPECT_EQ(95u, release->sampleOffset); EXPECT_EQ(23u, release->data2);
		}
	}
}

TEST(MidiLoopEdit, QuantisedStartExtensionAndExactTimingConversionKeepCoveredVoice)
{
	auto loop = std::make_unique<MidiLoop>();
	const std::array source{MidiEvent::MakeNoteOn(11u, 0u, 60u, 90u), MidiEvent::MakeNoteOff(91u, 0u, 60u)};
	loop->ReplaceRecordedEvents(source.data(), source.size(), 100u);
	MidiQuantisationSettings grid; grid.Enabled = true; grid.GrainSamps = 20u; grid.Fraction = MidiQuantisationFraction::Whole;
	ASSERT_TRUE(loop->SetQuantisation(grid)); MidiLoopCapturingSink sink; loop->ReadBlock(20u, 20u, sink); ASSERT_EQ(1u, sink.events.size()); sink.Clear();
	auto edit = std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	const auto token = edit->Tokens[0];
	ASSERT_TRUE(midi::MidiEditOperations::MoveOrTrim(*edit, 0u, 5u, 95u, 60u));
	for (std::size_t i = 0u; i < edit->EventCount; ++i) edit->Events[i].flags |= MidiEvent::ExactTiming;
	ASSERT_TRUE(loop->PublishEdit(*edit)); loop->ReadBlock(40u, 1u, sink); EXPECT_TRUE(sink.events.empty());
	ASSERT_TRUE(loop->SnapshotForEdit(*edit)); EXPECT_EQ(token, edit->Tokens[MidiVoiceEditTestData::On(*edit, 60u)]);
	loop->ReadBlock(41u, 55u, sink); ASSERT_EQ(1u, sink.events.size()); EXPECT_TRUE(sink.events[0].IsNoteOff()); EXPECT_EQ(95u, sink.events[0].sampleOffset);
}

TEST(MidiLoopEdit, SamePitchRepeatIdentityAndExactPairingSurviveOtherNoteInsertion)
{
	auto loop = std::make_unique<MidiLoop>();
	const std::array source{MidiEvent::MakeNoteOn(10u, 0u, 60u, 90u), MidiEvent::MakeNoteOn(10u, 1u, 60u, 80u),
		MidiEvent::MakeNoteOff(40u, 0u, 60u), MidiEvent::MakeNoteOn(60u, 0u, 60u, 70u).WithFlags(MidiEvent::ExactTiming),
		MidiEvent::MakeNoteOff(90u, 0u, 60u).WithFlags(MidiEvent::ExactTiming), MidiEvent::MakeNoteOff(95u, 1u, 60u)};
	loop->ReplaceRecordedEvents(source.data(), source.size(), 100u); MidiLoopCapturingSink sink; loop->ReadBlock(0u, 31u, sink); sink.Clear();
	auto edit = std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	ASSERT_TRUE(midi::MidiEditOperations::Create(*edit, 0u, 5u, 0u, 50u)); ASSERT_TRUE(loop->PublishEdit(*edit));
	loop->ReadBlock(31u, 1u, sink); EXPECT_TRUE(sink.events.empty());
	loop->ReadBlock(32u, 68u, sink);
	EXPECT_EQ(3u, MidiVoiceEditTestData::Count(sink, false, 60u)); EXPECT_EQ(1u, MidiVoiceEditTestData::Count(sink, true, 60u));
	EXPECT_TRUE(loop->HeldNotes().none());
}

TEST(MidiLoopEdit, SelectiveDeletePreservesPedalAndRejectedReleaseRetryAcrossLaterEdits)
{
	class RejectRelease : public MidiLoopCapturingSink
	{
	public:
		bool Reject = true;
		bool TryOnEvent(const MidiEvent& event) noexcept override
		{ if (Reject && event.IsNoteOff() && event.data1 == 60u) return false; OnEvent(event); return true; }
	};
	auto loop = std::make_unique<MidiLoop>();
	const std::array source{MidiEvent{5u, 0xb0u, 64u, 127u}, MidiEvent::MakeNoteOn(10u, 0u, 60u, 90u),
		MidiEvent::MakeNoteOn(10u, 0u, 67u, 80u), MidiEvent::MakeNoteOff(80u, 0u, 60u, 23u),
		MidiEvent::MakeNoteOff(90u, 0u, 67u), MidiEvent{95u, 0xb0u, 64u, 0u}};
	loop->ReplaceRecordedEvents(source.data(), source.size(), 100u); RejectRelease sink; loop->ReadBlock(0u, 31u, sink); sink.Clear();
	auto edit = std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	ASSERT_TRUE(midi::MidiEditOperations::MoveOrTrim(*edit, MidiVoiceEditTestData::On(*edit, 60u), 10u, 25u, 60u));
	ASSERT_TRUE(loop->PublishEdit(*edit)); loop->ReadBlock(31u, 1u, sink); EXPECT_TRUE(sink.events.empty());
	ASSERT_TRUE(loop->SnapshotForEdit(*edit)); ASSERT_TRUE(midi::MidiEditOperations::Create(*edit, 0u, 5u, 0u, 74u));
	ASSERT_TRUE(loop->PublishEdit(*edit)); loop->ReadBlock(32u, 1u, sink); EXPECT_TRUE(sink.events.empty());
	sink.Reject = false; loop->ReadBlock(33u, 1u, sink); ASSERT_EQ(1u, sink.events.size());
	EXPECT_TRUE(sink.events[0].IsNoteOff()); EXPECT_EQ(60u, sink.events[0].data1); EXPECT_EQ(23u, sink.events[0].data2);
	EXPECT_TRUE(loop->HeldNotes().test(MidiLoop::NoteSlot(0u, 67u)));
	EXPECT_EQ(0u, std::count_if(sink.events.begin(), sink.events.end(), [](const auto& e) { return e.MessageType() == 0xb0u; }));
	loop->ReadBlock(34u, 62u, sink); EXPECT_TRUE(loop->HeldNotes().none());
	EXPECT_EQ(1u, std::count_if(sink.events.begin(), sink.events.end(), [](const auto& e) { return e.MessageType() == 0xb0u && e.data2 == 0u; }));
}

TEST(MidiLoopEdit, CircularVoiceRemapsRootsWithoutReattackAndRecoveryEpochSurvivesSkippedEdit)
{
	for (const bool destructive : {false, true})
	{
		auto loop = std::make_unique<MidiLoop>();
		const std::array source{MidiEvent::MakeNoteOff(20u, 0u, 60u).WithFlags(MidiEvent::TriggerSeamEndpoint),
			MidiEvent::MakeNoteOn(80u, 0u, 60u, 90u).WithFlags(MidiEvent::TriggerSeamEndpoint)};
		loop->ReplaceRecordedEvents(source.data(), source.size(), 100u); MidiLoopCapturingSink sink;
		loop->ReadBlock(80u, 16u, sink); ASSERT_EQ(1u, sink.events.size()); sink.Clear();
		if (destructive) loop->ReplaceRecordedEvents(source.data(), source.size(), 100u);
		auto edit = std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*edit));
		ASSERT_TRUE(midi::MidiEditOperations::Create(*edit, 0u, 5u, 0u, 50u)); ASSERT_TRUE(loop->PublishEdit(*edit));
		loop->ReadBlock(96u, 1u, sink); EXPECT_EQ(destructive ? 1u : 0u, MidiVoiceEditTestData::Count(sink, false, 60u));
		EXPECT_EQ(0u, MidiVoiceEditTestData::Count(sink, true, 60u));
		sink.Clear(); loop->ReadBlock(97u, 24u, sink); EXPECT_EQ(destructive ? 0u : 1u, MidiVoiceEditTestData::Count(sink, false, 60u));
	}
}

TEST(MidiLoopEdit, FullLoopContinuationSurvivesOrdinaryEditAndExplicitCleanupStillReleases)
{
	auto loop = std::make_unique<MidiLoop>();
	const std::array source{MidiEvent::MakeNoteOn(0u, 0u, 60u, 95u).WithFlags(MidiEvent::ExactTiming),
		MidiEvent::MakeNoteOff(1100u, 0u, 60u).WithFlags(MidiEvent::ExactTiming)};
	loop->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	MidiLoopCapturingSink sink; loop->ReadBlock(0u, 31u, sink); ASSERT_EQ(1u, sink.events.size()); sink.Clear();
	auto edit = std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	ASSERT_TRUE(midi::MidiEditOperations::Create(*edit, 200u, 50u, 0u, 72u)); ASSERT_TRUE(loop->PublishEdit(*edit));
	loop->ReadBlock(31u, 2000u, sink);
	EXPECT_EQ(0u, MidiVoiceEditTestData::Count(sink, true, 60u)); EXPECT_EQ(0u, MidiVoiceEditTestData::Count(sink, false, 60u));
	sink.Clear(); loop->FlushPlaybackHeldNotes(2031u, sink);
	EXPECT_EQ(1u, MidiVoiceEditTestData::Count(sink, false, 60u)); EXPECT_TRUE(loop->HeldNotes().none());
}

TEST(MidiLoopEdit, AmbiguousSamePitchOwnershipRecoversOnlyAffectedSlotAndRejectsInvalidTokenImage)
{
	auto loop = std::make_unique<MidiLoop>();
	const std::array source{MidiEvent::MakeNoteOn(10u, 0u, 60u, 90u), MidiEvent::MakeNoteOn(10u, 0u, 64u, 80u),
		MidiEvent::MakeNoteOn(20u, 0u, 60u, 95u), MidiEvent::MakeNoteOff(80u, 0u, 60u),
		MidiEvent::MakeNoteOff(90u, 0u, 60u), MidiEvent::MakeNoteOff(95u, 0u, 64u)};
	loop->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	MidiLoopCapturingSink sink; loop->ReadBlock(0u, 31u, sink); sink.Clear();
	auto edit = std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	const auto revision = edit->Revision; const auto valid = edit->Tokens[1]; edit->Tokens[1] = edit->Tokens[0];
	EXPECT_FALSE(loop->PublishEdit(*edit)); EXPECT_EQ(revision, loop->Revision());
	edit->Tokens[1] = std::numeric_limits<MidiLoop::VoiceToken>::max(); EXPECT_FALSE(loop->PublishEdit(*edit));
	edit->Tokens[1] = valid; ASSERT_TRUE(midi::MidiEditOperations::Create(*edit, 200u, 10u, 0u, 72u)); ASSERT_TRUE(loop->PublishEdit(*edit));
	loop->ReadBlock(31u, 1u, sink);
	EXPECT_EQ(1u, MidiVoiceEditTestData::Count(sink, false, 60u)); EXPECT_EQ(0u, MidiVoiceEditTestData::Count(sink, false, 64u));
	EXPECT_EQ(0u, MidiVoiceEditTestData::Count(sink, true, 60u));
}

TEST(MidiLoopEdit, AcceptedUndoRedoTokensSurviveSkippedRevisionsAndCoveredStartExtension)
{
	auto take = MakeLoopTake("voice-token-history");
	take->Record({}, "station", {0u}, {"source"}); take->Play(0u, 100u, 0u);
	auto loop = take->GetMidiLoops().at(0u);
	const std::array source{MidiEvent::MakeNoteOn(10u, 0u, 60u, 90u), MidiEvent::MakeNoteOn(10u, 0u, 64u, 80u),
		MidiEvent::MakeNoteOff(80u, 0u, 60u), MidiEvent::MakeNoteOff(90u, 0u, 64u)};
	loop->ReplaceRecordedEvents(source.data(), source.size(), 100u);
	MidiLoopCapturingSink sink; loop->ReadBlock(0u, 31u, sink); sink.Clear();
	auto before = std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*before));
	auto after = std::make_unique<MidiLoop::EditState>(*before);
	ASSERT_TRUE(midi::MidiEditOperations::MoveOrTrim(*after, MidiVoiceEditTestData::On(*after, 60u), 0u, 95u, 60u));
	ASSERT_TRUE(midi::MidiEditOperations::Create(*after, 40u, 10u, 0u, 72u));
	std::uint64_t accepted = 0u; ASSERT_TRUE(take->PublishMidiEdit(loop, *after, &accepted, after.get()));
	const auto addedToken = after->Tokens[MidiVoiceEditTestData::On(*after, 72u)]; ASSERT_NE(0u, addedToken);
	actions::ActionUndoHistory history; auto cursor = std::make_shared<actions::MidiEditRevisionCursor>();
	history.Add(std::make_shared<actions::MidiLoopEditUndo>(take, loop, *before, *after, accepted, cursor));
	ASSERT_TRUE(history.Undo()); ASSERT_TRUE(history.Redo()); // Callback skips both intermediate images.
	auto current = std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*current));
	EXPECT_EQ(addedToken, current->Tokens[MidiVoiceEditTestData::On(*current, 72u)]);
	EXPECT_EQ(before->Tokens[MidiVoiceEditTestData::On(*before, 60u)], current->Tokens[MidiVoiceEditTestData::On(*current, 60u)]);
	loop->ReadBlock(31u, 1u, sink); EXPECT_TRUE(sink.events.empty());
	ASSERT_TRUE(history.Undo()); loop->ReadBlock(32u, 1u, sink); EXPECT_TRUE(sink.events.empty());
	ASSERT_TRUE(history.Redo()); loop->ReadBlock(33u, 63u, sink);
	EXPECT_EQ(1u, MidiVoiceEditTestData::Count(sink, true, 72u));
	EXPECT_EQ(0u, MidiVoiceEditTestData::Count(sink, true, 60u));
	EXPECT_EQ(1u, MidiVoiceEditTestData::Count(sink, false, 60u));
	EXPECT_EQ(1u, MidiVoiceEditTestData::Count(sink, false, 64u));
}

TEST(MidiLoopEdit, CanceledPreparedGridDoesNotBecomeAnOrdinaryEditRecovery)
{
	MidiLoopCapturingSink sink; auto loop = MidiVoiceEditTestData::Chord(sink);
	MidiQuantisationSettings grid; grid.Enabled = true; grid.GrainSamps = 20u;
	const auto activeRevision = loop->Revision();
	ASSERT_TRUE(loop->PrepareQuantisation(grid, 0u)); loop->CancelPreparedQuantisationOnOwner();
	EXPECT_FALSE(loop->PreparedQuantisationReadyAtAudioBoundary());
	auto edit = std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	ASSERT_TRUE(midi::MidiEditOperations::SetVelocity(*edit, MidiVoiceEditTestData::On(*edit, 60u), 110));
	std::uint64_t accepted = 0u; ASSERT_TRUE(loop->PublishEdit(*edit, nullptr, &accepted));
	EXPECT_GT(accepted, activeRevision + 1u); EXPECT_EQ(accepted, loop->Revision());
	EXPECT_FALSE(loop->PublishEdit(*edit)); // Old active/edit handle cannot alias a reused canceled revision.
	EXPECT_FALSE(loop->TryClaimPreparedQuantisationAtAudioBoundary());
	loop->ReadBlock(31u, 1u, sink); EXPECT_TRUE(sink.events.empty());
	ASSERT_TRUE(loop->PrepareQuantisation(grid, 0u)); loop->CancelPreparedQuantisationOnOwner();
	EXPECT_FALSE(loop->TryClaimPreparedQuantisationAtAudioBoundary());
}

TEST(MidiLoopEdit, QuantisationKeepsRawSourceAndReleasesDeletedSoundingNote)
{
	MidiLoop loop;
	const std::array events{
		MidiEvent::MakeNoteOn(11u, 0u, 60u, 90u),
		MidiEvent::MakeNoteOff(90u, 0u, 60u)
	};
	loop.ReplaceRecordedEvents(events.data(), events.size(), 100u);
	MidiQuantisationSettings quant;
	quant.Enabled = true;
	quant.GrainSamps = 20u;
	quant.Fraction = MidiQuantisationFraction::Whole;
	loop.SetQuantisation(quant);
	MidiEvent raw{};
	MidiEvent playback{};
	ASSERT_TRUE(loop.TryGetEvent(0u, raw));
	ASSERT_TRUE(loop.TryGetPlaybackEvent(0u, playback));
	EXPECT_EQ(11u, raw.sampleOffset);
	EXPECT_EQ(20u, playback.sampleOffset);
	MidiLoopCapturingSink sink;
	loop.ReadBlock(20u, 1u, sink);
	ASSERT_TRUE(loop.HeldNotes().test(MidiLoop::NoteSlot(0u, 60u)));
	MidiLoop::EditState edit;
	ASSERT_TRUE(loop.SnapshotForEdit(edit));
	edit.EventCount = 0u;
	ASSERT_TRUE(loop.PublishEdit(edit));
	sink.Clear();
	loop.ReadBlock(21u, 1u, sink);
	ASSERT_EQ(1u, sink.events.size());
	EXPECT_TRUE(sink.events[0].IsNoteOff());
	EXPECT_EQ(21u, sink.events[0].sampleOffset);
	EXPECT_TRUE(loop.HeldNotes().none());
	MidiLoop::ExportState exported;
	ASSERT_TRUE(loop.SnapshotForExport(exported));
	EXPECT_EQ(0u, exported.EventCount);
}

TEST(MidiLoopEdit, FinalCellReleasesAndRetriggersAcrossWrapSeam)
{
	MidiLoop loop;
	loop.ReplaceRecordedEvents(nullptr, 0u, 16u);
	MidiLoop::EditState edit;
	ASSERT_TRUE(loop.SnapshotForEdit(edit));
	ASSERT_TRUE(midi::MidiEditOperations::Create(edit, 15u, 1u, 1u, 72u));
	ASSERT_EQ(1u, edit.EventCount);
	ASSERT_TRUE(loop.PublishEdit(edit));
	MidiLoopCapturingSink sink;
	loop.ReadBlock(15u, 34u, sink);
	ASSERT_EQ(6u, sink.events.size());
	EXPECT_TRUE(sink.events[1].IsNoteOff());
	EXPECT_EQ(16u, sink.events[1].sampleOffset);
	EXPECT_EQ(31u, sink.events[2].sampleOffset);
	EXPECT_EQ(32u, sink.events[3].sampleOffset);
	EXPECT_EQ(47u, sink.events[4].sampleOffset);
	EXPECT_TRUE(sink.events[0].IsNoteOn());
	EXPECT_EQ(15u, sink.events[0].sampleOffset);
	EXPECT_EQ(48u, sink.events[5].sampleOffset);
	EXPECT_TRUE(loop.HeldNotes().none());
}

TEST(MidiLoopEdit, RejectsChangedNonNoteWithoutPublishing)
{
	MidiLoop loop;
	const std::array events{ MidiEvent{ 5u, 0xB0u, 7u, 42u, 0u } };
	loop.ReplaceRecordedEvents(events.data(), events.size(), 16u);
	MidiLoop::EditState edit;
	ASSERT_TRUE(loop.SnapshotForEdit(edit));
	edit.Events[0].data2 = 99u;
	EXPECT_FALSE(loop.PublishEdit(edit));
	MidiEvent original{};
	ASSERT_TRUE(loop.TryGetEvent(0u, original));
	EXPECT_EQ(42u, original.data2);
}

TEST(MidiLoopEdit, QuantisedCellSplitPreservesAdjacentCoverage)
{
	MidiLoop loop;
	const std::array events{
		MidiEvent::MakeNoteOn(7u, 1u, 60u, 87u),
		MidiEvent::MakeNoteOff(67u, 1u, 60u)
	};
	loop.ReplaceRecordedEvents(events.data(), events.size(), 100u);
	MidiQuantisationSettings quant;
	quant.Enabled = true;
	quant.Fraction = MidiQuantisationFraction::Whole;
	quant.RemoteIntervalSamps = 100u;
	quant.RemoteBpi = 5u;
	quant.RemoteOriginSamps = 7;
	ASSERT_TRUE(loop.SetQuantisation(quant));
	MidiLoop::EditState edit;
	ASSERT_TRUE(loop.SnapshotForEdit(edit));
	ASSERT_TRUE(midi::MidiEditOperations::SetCell(edit, 27u, 47u, 60u, 1u,
		false, quant, 0u));
	ASSERT_TRUE(loop.PublishEdit(edit));
	std::array<MidiEvent, 4u> playback{};
	for (std::size_t i = 0u; i < playback.size(); ++i)
		ASSERT_TRUE(loop.TryGetPlaybackEvent(i, playback[i]));
	const auto spans = midi::MidiNote::ExtractSpans(playback.data(), playback.size(), 100u);
	ASSERT_EQ(2u, spans.size());
	EXPECT_EQ(7u, spans[0].StartSample);
	EXPECT_EQ(20u, spans[0].DurationSamples);
	EXPECT_EQ(47u, spans[1].StartSample);
	EXPECT_EQ(20u, spans[1].DurationSamples);
}

TEST(MidiLoopEdit, QuantisedAddRejectsNonBoundaryWithPhaseOffset)
{
	MidiLoop::EditState edit;
	edit.LoopLengthSamps = 100u;
	MidiQuantisationSettings quant;
	quant.Enabled = true;
	quant.GrainSamps = 20u;
	quant.Fraction = MidiQuantisationFraction::Whole;
	quant.PhaseOffsetSamps = 3;
	EXPECT_FALSE(midi::MidiEditOperations::SetCell(edit, 20u, 40u,
		60u, 0u, true, quant, 0u));
	EXPECT_EQ(0u, edit.EventCount);
	EXPECT_TRUE(midi::MidiEditOperations::SetCell(edit, 23u, 43u,
		60u, 0u, true, quant, 0u));
}

TEST(MidiLoopEdit, QuantisedAddInvertsLargePhaseOffset)
{
	MidiLoop loop;
	loop.ReplaceRecordedEvents(nullptr, 0u, 100u);
	MidiQuantisationSettings quant;
	quant.Enabled = true;
	quant.GrainSamps = 20u;
	quant.Fraction = MidiQuantisationFraction::Whole;
	quant.PhaseOffsetSamps = 12;
	ASSERT_TRUE(loop.SetQuantisation(quant));
	MidiLoop::EditState edit;
	ASSERT_TRUE(loop.SnapshotForEdit(edit));
	EXPECT_FALSE(midi::MidiEditOperations::SetCell(edit, 0u, 12u,
		60u, 0u, true, quant, 0u));
	EXPECT_EQ(0u, edit.EventCount);
	ASSERT_TRUE(midi::MidiEditOperations::SetCell(edit, 12u, 32u,
		60u, 0u, true, quant, 0u));
	ASSERT_TRUE(loop.PublishEdit(edit));
	MidiEvent raw{}, displayed{};
	ASSERT_TRUE(loop.TryGetEvent(0u, raw));
	ASSERT_TRUE(loop.TryGetPlaybackEvent(0u, displayed));
	EXPECT_EQ(0u, raw.sampleOffset);
	EXPECT_EQ(12u, displayed.sampleOffset);
}

TEST(MidiLoopEdit, QuantisedFinalCellReleasesAcrossSeamWhenShifted)
{
	MidiLoop loop;
	loop.ReplaceRecordedEvents(nullptr, 0u, 100u);
	MidiQuantisationSettings quant;
	quant.Enabled = true;
	quant.GrainSamps = 20u;
	quant.Fraction = MidiQuantisationFraction::Whole;
	quant.PhaseOffsetSamps = 12;
	ASSERT_TRUE(loop.SetQuantisation(quant));
	MidiLoop::EditState edit;
	ASSERT_TRUE(loop.SnapshotForEdit(edit));
	ASSERT_TRUE(midi::MidiEditOperations::SetCell(edit, 92u, 100u,
		60u, 0u, true, quant, 0u));
	ASSERT_TRUE(loop.PublishEdit(edit));
	MidiEvent raw{}, displayed{};
	ASSERT_TRUE(loop.TryGetEvent(0u, raw));
	ASSERT_TRUE(loop.TryGetPlaybackEvent(1u, displayed));
	EXPECT_EQ(80u, raw.sampleOffset);
	EXPECT_EQ(92u, displayed.sampleOffset);
	MidiLoopCapturingSink sink;
	loop.ReadBlock(92u, 221u, sink);
	ASSERT_EQ(6u, sink.events.size());
	EXPECT_EQ(92u, sink.events[0].sampleOffset);
	EXPECT_TRUE(loop.HeldNotes().none());
	MidiLoop::EditState erase;
	ASSERT_TRUE(loop.SnapshotForEdit(erase));
	ASSERT_TRUE(midi::MidiEditOperations::SetCell(erase, 92u, 100u,
		60u, 0u, false, quant, 0u));
	ASSERT_TRUE(loop.PublishEdit(erase));
	EXPECT_EQ(0u, loop.EventCount());
	sink.Clear();
	loop.ReadBlock(313u, 1u, sink);
	EXPECT_TRUE(sink.events.empty());
	EXPECT_TRUE(loop.HeldNotes().none());
}

TEST(MidiLoopEdit, PreservesFinalisedCaptureTail)
{
	MidiLoop loop;
	loop.StartRecord();
	ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(10u, 0u, 60u, 90u)));
	ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOff(120u, 0u, 60u)));
	loop.EndRecord(100u);
	MidiLoop::EditState edit;
	ASSERT_TRUE(loop.SnapshotForEdit(edit));
	ASSERT_TRUE(midi::MidiEditOperations::Create(edit, 30u, 10u, 0u, 64u));
	ASSERT_TRUE(loop.PublishEdit(edit));
	EXPECT_EQ(4u, loop.EventCount());
	MidiEvent tail{};
	ASSERT_TRUE(loop.TryGetEvent(3u, tail));
	EXPECT_EQ(120u, tail.sampleOffset);
	MidiLoop::ExportState exported;
	ASSERT_TRUE(loop.SnapshotForExport(exported));
	EXPECT_EQ(3u, exported.EventCount);
}

TEST(MidiLoopEdit, CallbackKeepsOneImmutableRevisionAcrossPublication)
{
	MidiLoop loop;
	const std::array events{
		MidiEvent::MakeNoteOn(10u, 0u, 60u, 90u),
		MidiEvent::MakeNoteOff(20u, 0u, 60u)
	};
	loop.ReplaceRecordedEvents(events.data(), events.size(), 100u);
	class PublishingSink final : public IMidiSink
	{
	public:
		MidiLoop& Loop;
		std::array<MidiEvent, 4u> Events{};
		std::size_t Count = 0u;
		bool Published = false;
		explicit PublishingSink(MidiLoop& loop) : Loop(loop) {}
		void OnEvent(const MidiEvent& event) noexcept override
		{
			Events[Count++] = event;
			if (Published) return;
			MidiLoop::EditState edit;
			Published = Loop.SnapshotForEdit(edit)
				&& midi::MidiEditOperations::MoveOrTrim(edit, 0u, 10u, 30u, 60u)
				&& Loop.PublishEdit(edit);
		}
	} sink(loop);
	loop.ReadBlock(0u, 40u, sink);
	ASSERT_TRUE(sink.Published);
	ASSERT_EQ(2u, sink.Count);
	EXPECT_EQ(20u, sink.Events[1].sampleOffset);
	MidiLoopCapturingSink later;
	loop.ReadBlock(100u, 40u, later);
	ASSERT_EQ(2u, later.events.size());
	EXPECT_EQ(130u, later.events[1].sampleOffset);
}

TEST(MidiLoopEdit, DitchFlushUsesLastSampleInsideBlock)
{
	MidiLoop loop;
	const std::array events{ MidiEvent::MakeNoteOn(10u, 0u, 60u, 90u) };
	loop.ReplaceRecordedEvents(events.data(), events.size(), 100u);
	class DitchSink final : public IMidiSink
	{
	public:
		MidiLoop& Loop;
		std::array<MidiEvent, 2u> Events{};
		std::size_t Count = 0u;
		explicit DitchSink(MidiLoop& loop) : Loop(loop) {}
		void OnEvent(const MidiEvent& event) noexcept override
		{
			Events[Count++] = event;
			if (event.IsNoteOn()) Loop.RequestHeldFlush();
		}
	} sink(loop);
	loop.ReadBlock(10u, 10u, sink);
	ASSERT_EQ(2u, sink.Count);
	EXPECT_TRUE(sink.Events[1].IsNoteOff());
	EXPECT_EQ(19u, sink.Events[1].sampleOffset);
}

TEST(MidiLoopEdit, DitchFlushRequestDoesNotTruncateLaterNote)
{
	MidiLoop loop;
	const std::array events{
		MidiEvent::MakeNoteOn(10u, 0u, 60u, 90u),
		MidiEvent::MakeNoteOn(30u, 0u, 62u, 90u),
		MidiEvent::MakeNoteOff(70u, 0u, 62u)
	};
	loop.ReplaceRecordedEvents(events.data(), events.size(), 100u);
	MidiLoopCapturingSink sink;
	loop.RequestHeldFlush();
	loop.ReadBlock(10u, 10u, sink);
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_TRUE(sink.events[0].IsNoteOn());
	EXPECT_TRUE(sink.events[1].IsNoteOff());
	EXPECT_EQ(19u, sink.events[1].sampleOffset);

	sink.Clear();
	loop.ReadBlock(30u, 10u, sink);
	ASSERT_EQ(1u, sink.events.size());
	EXPECT_TRUE(sink.events[0].IsNoteOn());
	EXPECT_EQ(30u, sink.events[0].sampleOffset);
	loop.ReadBlock(40u, 10u, sink);
	EXPECT_EQ(1u, sink.events.size());
	EXPECT_TRUE(loop.HeldNotes().test(MidiLoop::NoteSlot(0u, 62u)));
	loop.ReadBlock(70u, 1u, sink);
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_TRUE(sink.events[1].IsNoteOff());
	EXPECT_EQ(70u, sink.events[1].sampleOffset);
}

TEST(MidiLoopEdit, SnapshotPoolRejectsAndRetriesWithoutReusingActiveReader)
{
	MidiLoop loop;
	const std::array events{
		MidiEvent::MakeNoteOn(10u, 0u, 60u, 90u),
		MidiEvent::MakeNoteOff(20u, 0u, 60u)
	};
	loop.ReplaceRecordedEvents(events.data(), events.size(), 100u);
	class PoolSink final : public IMidiSink
	{
	public:
		MidiLoop& Loop;
		std::array<MidiEvent, 2u> Events{};
		std::size_t Count = 0u;
		std::array<bool, 3u> Results{};
		explicit PoolSink(MidiLoop& loop) : Loop(loop) {}
		void OnEvent(const MidiEvent& event) noexcept override
		{
			Events[Count++] = event;
			if (Count != 1u) return;
			for (std::uint32_t i = 0u; i < Results.size(); ++i)
			{
				MidiQuantisationSettings settings;
				settings.Enabled = true;
				settings.GrainSamps = 20u + i;
				settings.Fraction = MidiQuantisationFraction::Whole;
				Results[i] = Loop.SetQuantisation(settings);
			}
		}
	} sink(loop);
	loop.ReadBlock(0u, 40u, sink);
	EXPECT_EQ((std::array<bool, 3u>{ true, true, false }), sink.Results);
	ASSERT_EQ(2u, sink.Count);
	EXPECT_EQ(20u, sink.Events[1].sampleOffset);
	MidiQuantisationSettings retry;
	retry.Enabled = true;
	retry.GrainSamps = 22u;
	retry.Fraction = MidiQuantisationFraction::Whole;
	EXPECT_TRUE(loop.SetQuantisation(retry));
}

TEST(MidiLoopEdit, CompletionWaitsForReaderBeforeReplacingSource)
{
	MidiLoop loop;
	const std::array original{
		MidiEvent::MakeNoteOn(10u, 0u, 60u, 90u),
		MidiEvent::MakeNoteOff(20u, 0u, 60u)
	};
	loop.ReplaceRecordedEvents(original.data(), original.size(), 100u);
	std::atomic<bool> readerEntered{ false };
	std::atomic<bool> releaseReader{ false };
	class HoldingSink final : public IMidiSink
	{
	public:
		std::atomic<bool>& Entered;
		std::atomic<bool>& Release;
		HoldingSink(std::atomic<bool>& entered, std::atomic<bool>& release)
			: Entered(entered), Release(release) {}
		void OnEvent(const MidiEvent&) noexcept override
		{
			Entered.store(true, std::memory_order_release);
			while (!Release.load(std::memory_order_acquire))
				std::this_thread::yield();
		}
	} sink(readerEntered, releaseReader);
	std::thread reader([&] { loop.ReadBlock(0u, 40u, sink); });
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	while (!readerEntered.load(std::memory_order_acquire)
		&& std::chrono::steady_clock::now() < deadline)
		std::this_thread::yield();
	const bool entered = readerEntered.load(std::memory_order_acquire);
	if (entered)
	{
		MidiQuantisationSettings settings;
		settings.Enabled = true;
		settings.Fraction = MidiQuantisationFraction::Whole;
		settings.GrainSamps = 20u;
		EXPECT_TRUE(loop.SetQuantisation(settings));
		settings.GrainSamps = 25u;
		EXPECT_TRUE(loop.SetQuantisation(settings));

		const std::array replacement{
			MidiEvent::MakeNoteOn(30u, 0u, 64u, 90u),
			MidiEvent::MakeNoteOff(60u, 0u, 64u)
		};
		const auto beforeRevision = loop.Revision();
		std::atomic<bool> completionStarted{ false };
		std::atomic<bool> completionFinished{ false };
		std::thread completion([&]
		{
			completionStarted.store(true, std::memory_order_release);
			loop.ReplaceRecordedEvents(replacement.data(), replacement.size(), 100u);
			completionFinished.store(true, std::memory_order_release);
		});
		while (!completionStarted.load(std::memory_order_acquire))
			std::this_thread::yield();
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		EXPECT_FALSE(completionFinished.load(std::memory_order_acquire));
		EXPECT_EQ(beforeRevision, loop.Revision());
		MidiEvent source{};
		EXPECT_TRUE(loop.TryGetEvent(0u, source));
		EXPECT_EQ(60u, source.data1);
		releaseReader.store(true, std::memory_order_release);
		reader.join();
		completion.join();
		EXPECT_TRUE(completionFinished.load(std::memory_order_acquire));
		EXPECT_EQ(beforeRevision + 1u, loop.Revision());
		EXPECT_TRUE(loop.TryGetEvent(0u, source));
		EXPECT_EQ(64u, source.data1);
		EXPECT_TRUE(loop.TryGetPlaybackEvent(0u, source));
		EXPECT_EQ(64u, source.data1);

		// Record finalisation uses the same bounded publication contract.
		readerEntered.store(false, std::memory_order_release);
		releaseReader.store(false, std::memory_order_release);
		reader = std::thread([&] { loop.ReadBlock(0u, 40u, sink); });
		const auto secondDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
		while (!readerEntered.load(std::memory_order_acquire)
			&& std::chrono::steady_clock::now() < secondDeadline)
			std::this_thread::yield();
		const bool secondEntered = readerEntered.load(std::memory_order_acquire);
		if (secondEntered)
		{
			bool poolExhausted = false;
			for (std::uint32_t grain = 20u; grain < 25u; ++grain)
			{
				settings.GrainSamps = grain;
				if (!loop.SetQuantisation(settings))
				{
					poolExhausted = true;
					break;
				}
			}
			EXPECT_TRUE(poolExhausted);
			loop.StartRecord();
			EXPECT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(40u, 0u, 67u, 90u)));
			EXPECT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOff(80u, 0u, 67u)));
			const auto recordRevision = loop.Revision();
			completionStarted.store(false, std::memory_order_release);
			completionFinished.store(false, std::memory_order_release);
			completion = std::thread([&]
			{
				completionStarted.store(true, std::memory_order_release);
				loop.EndRecord(100u);
				completionFinished.store(true, std::memory_order_release);
			});
			while (!completionStarted.load(std::memory_order_acquire))
				std::this_thread::yield();
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			EXPECT_FALSE(completionFinished.load(std::memory_order_acquire));
			EXPECT_EQ(MidiLoopState::Recording, loop.State());
			EXPECT_EQ(0u, loop.CompletedLengthForEditor());
			EXPECT_EQ(recordRevision, loop.Revision());
		}
		releaseReader.store(true, std::memory_order_release);
		reader.join();
		if (secondEntered)
		{
			completion.join();
			EXPECT_EQ(MidiLoopState::Playing, loop.State());
			EXPECT_EQ(100u, loop.CompletedLengthForEditor());
			EXPECT_EQ(67u, loop.TryGetPlaybackEvent(0u, source) ? source.data1 : 0u);
		}
		else
			ADD_FAILURE() << "Second playback reader did not enter the test sink";
	}
	else
	{
		releaseReader.store(true, std::memory_order_release);
		reader.join();
		FAIL() << "Playback reader did not enter the test sink";
	}
}

TEST(MidiLoopEdit, ZeroLengthCompletionClearsPriorPlayback)
{
	MidiLoop loop;
	const std::array events{ MidiEvent::MakeNoteOn(10u, 0u, 60u, 90u) };
	loop.ReplaceRecordedEvents(events.data(), events.size(), 100u);
	loop.ReplaceRecordedEvents(nullptr, 0u, 0u);
	EXPECT_EQ(0u, loop.EventCount());
	EXPECT_EQ(0u, loop.LoopLengthSamps());
	EXPECT_EQ(0u, loop.CompletedLengthForEditor());
	MidiLoopCapturingSink sink;
	loop.ReadBlock(10u, 1u, sink);
	EXPECT_TRUE(sink.events.empty());
}

TEST(MidiLoopEdit, FinalCellNeedsOnlyOneFreeEventSlot)
{
	MidiLoop::EditState edit;
	edit.LoopLengthSamps = 100u;
	edit.EventCount = MidiLoop::DefaultCapacity - 1u;
	EXPECT_TRUE(midi::MidiEditOperations::Create(edit, 99u, 1u, 0u, 60u));
	EXPECT_EQ(MidiLoop::DefaultCapacity, edit.EventCount);
	EXPECT_FALSE(midi::MidiEditOperations::Create(edit, 98u, 1u, 0u, 61u));
}

TEST(MidiLoopEdit, TwoGestureUndoRedoFollowsMonotonicRevisions)
{
	auto take = MakeLoopTake("two-gesture-midi-edit");
	take->Record({}, "station", { 0u }, { "" });
	take->Play(0u, 100u, 0u);
	auto loop = take->GetMidiLoops().at(0u);
	actions::ActionUndoHistory history;
	auto cursor = std::make_shared<actions::MidiEditRevisionCursor>();
	for (std::uint8_t pitch : { 60u, 64u })
	{
		MidiLoop::EditState before;
		ASSERT_TRUE(loop->SnapshotForEdit(before));
		auto after = before;
		ASSERT_TRUE(midi::MidiEditOperations::Create(after, pitch, 10u, 0u, pitch));
		std::uint64_t accepted = 0u;
		ASSERT_TRUE(take->PublishMidiEdit(loop, after, &accepted));
		history.Add(std::make_shared<actions::MidiLoopEditUndo>(take, loop,
			before, after, accepted, cursor));
	}
	ASSERT_EQ(4u, loop->EventCount());
	EXPECT_TRUE(history.Undo());
	EXPECT_TRUE(history.Undo());
	EXPECT_EQ(0u, loop->EventCount());
	EXPECT_TRUE(history.Redo());
	EXPECT_TRUE(history.Redo());
	EXPECT_EQ(4u, loop->EventCount());
}

TEST(MidiLoopEdit, EntirePaintGesturePublishesOnceAndUndoRedoPreservesExactTiming)
{
	auto take = MakeLoopTake("paint-midi-edit");
	take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	take->Record({}, "station", {0u}, {""});
	take->Play(0u, 100u, 0u);
	auto settings = take->ResolvedMidiQuantisation();
	settings.Enabled = true; settings.GrainSamps = 10u;
	settings.Fraction = MidiQuantisationFraction::Whole; settings.PhaseOffsetSamps = 1;
	take->SetMidiQuantisation(settings);
	auto loop = take->GetMidiLoops().at(0u);
	// Apply the job-side quantisation publication before taking the UI snapshot.
	ASSERT_TRUE(loop->SetQuantisation(take->ResolvedMidiQuantisation(), take->MidiQuantisationTransportStartSamps()));
	MidiLoop::EditState before;
	ASSERT_TRUE(loop->SnapshotForEdit(before));
	midi::MidiGridGesture paint;
	ASSERT_TRUE(paint.Begin(before, {0u, 60u, 0.0}, 0u));
	ASSERT_EQ(midi::MidiGridGesture::Kind::Paint, paint.Mode());
	ASSERT_TRUE(paint.Update({35u, 60u, 0.35}));
	EXPECT_EQ(0u, loop->EventCount()); EXPECT_EQ(before.Revision, loop->Revision());
	std::uint64_t accepted = 0;
	ASSERT_TRUE(take->PublishMidiEdit(loop, paint.Working(), &accepted));
	EXPECT_EQ(before.Revision + 1u, accepted);
	actions::ActionUndoHistory history;
	auto cursor = std::make_shared<actions::MidiEditRevisionCursor>();
	history.Add(std::make_shared<actions::MidiLoopEditUndo>(take, loop, before,
		paint.Working(), accepted, cursor));
	ASSERT_TRUE(history.Undo()); EXPECT_EQ(0u, loop->EventCount());
	EXPECT_FALSE(history.Undo()); // Whole paint is exactly one undo entry.
	ASSERT_TRUE(history.Redo());
	MidiLoop::EditState after;
	ASSERT_TRUE(loop->SnapshotForEdit(after));
	EXPECT_EQ(paint.Working().EventCount, after.EventCount);
	for (std::size_t i = 0; i < after.EventCount; ++i)
	{
		EXPECT_EQ(paint.Working().Events[i].sampleOffset, after.Events[i].sampleOffset);
		EXPECT_TRUE(after.Events[i].HasExactTiming());
		EXPECT_EQ(paint.Working().Events[i].flags, after.Events[i].flags);
	}
	midi::MidiGridGesture erase;
	ASSERT_TRUE(erase.Begin(after, {0u, 60u, 0.0}, 0u));
	ASSERT_TRUE(erase.Update({35u, 60u, 0.35}));
	ASSERT_TRUE(take->PublishMidiEdit(loop, erase.Working()));
	EXPECT_EQ(0u, loop->EventCount());
	EXPECT_FALSE(take->PublishMidiEdit(loop, after)); // stale publication
}

TEST(MidiLoopEdit, PartialDisplayedCellPaintPreservesCapturedNoteDespiteRawOverlap)
{
	MidiLoop loop;
	const std::array events{MidiEvent::MakeNoteOn(12u, 2u, 60u, 87u),
		MidiEvent::MakeNoteOff(28u, 2u, 60u)};
	loop.ReplaceRecordedEvents(events.data(), events.size(), 100u);
	MidiQuantisationSettings settings;
	settings.Enabled = true; settings.GrainSamps = 10u; settings.Fraction = MidiQuantisationFraction::Whole;
	ASSERT_TRUE(loop.SetQuantisation(settings));
	MidiLoop::EditState before;
	ASSERT_TRUE(loop.SnapshotForEdit(before));
	midi::MidiGridGesture add;
	ASSERT_TRUE(add.Begin(before, {27u, 60u, 0.27}, 2u));
	ASSERT_TRUE(loop.PublishEdit(add.Working()));
	std::vector<MidiEvent> playback(loop.EventCount());
	for (std::size_t i = 0; i < playback.size(); ++i) ASSERT_TRUE(loop.TryGetPlaybackEvent(i, playback[i]));
	const auto rendered = midi::MidiNote::ExtractSpans(playback.data(), playback.size(), 100u);
	ASSERT_EQ(2u, rendered.size());
	EXPECT_EQ(10u, rendered[0].StartSample); EXPECT_EQ(16u, rendered[0].DurationSamples);
	EXPECT_EQ(87u, rendered[0].Velocity);
	EXPECT_EQ(26u, rendered[1].StartSample); EXPECT_EQ(4u, rendered[1].DurationSamples);
	MidiLoop::ExportState exported;
	ASSERT_TRUE(loop.SnapshotForExport(exported));
	EXPECT_EQ(4u, exported.EventCount);
}

TEST(MidiLoopEdit, VelocityAndSnappedMoveEachPublishOneUndoableRevision)
{
	auto take = MakeLoopTake("pointer-midi-edit");
	take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	take->Record({}, "station", {0u}, {""});
	take->Play(0u, 100u, 0u);
	auto settings = take->ResolvedMidiQuantisation();
	settings.Enabled = true; settings.GrainSamps = 10u;
	settings.Fraction = MidiQuantisationFraction::Whole;
	take->SetMidiQuantisation(settings);
	auto loop = take->GetMidiLoops().at(0u);
	const std::array events{MidiEvent::MakeNoteOn(10u, 2u, 60u, 80u),
		MidiEvent::MakeNoteOff(30u, 2u, 60u)};
	loop->ReplaceRecordedEvents(events.data(), events.size(), 100u);
	ASSERT_TRUE(loop->SetQuantisation(take->ResolvedMidiQuantisation(), take->MidiQuantisationTransportStartSamps()));
	auto cursor = std::make_shared<actions::MidiEditRevisionCursor>();
	for (bool velocity : {true, false})
	{
		actions::ActionUndoHistory history;
		MidiLoop::EditState before;
		ASSERT_TRUE(loop->SnapshotForEdit(before));
		midi::MidiGridGesture gesture;
		ASSERT_TRUE(velocity ? gesture.BeginVelocity(before, {15u, 60u, 0.15})
			: gesture.BeginSnappedMove(before, {15u, 60u, 0.15}));
		ASSERT_TRUE(velocity ? gesture.UpdateRelative(40.0) : gesture.Update({45u, 64u, 0.45}));
		EXPECT_EQ(before.Revision, loop->Revision());
		std::uint64_t accepted = 0u;
		ASSERT_TRUE(take->PublishMidiEdit(loop, gesture.Working(), &accepted));
		EXPECT_EQ(before.Revision + 1u, accepted);
		history.Add(std::make_shared<actions::MidiLoopEditUndo>(take, loop,
			before, gesture.Working(), accepted, cursor));
		ASSERT_TRUE(history.Undo());
		EXPECT_FALSE(history.Undo());
		MidiLoop::EditState restored;
		ASSERT_TRUE(loop->SnapshotForEdit(restored));
		ASSERT_EQ(before.EventCount, restored.EventCount);
		for (std::size_t i = 0; i < before.EventCount; ++i)
		{
			EXPECT_EQ(before.Events[i].sampleOffset, restored.Events[i].sampleOffset);
			EXPECT_EQ(before.Events[i].data1, restored.Events[i].data1);
			EXPECT_EQ(before.Events[i].data2, restored.Events[i].data2);
			EXPECT_EQ(before.Events[i].flags, restored.Events[i].flags);
		}
		ASSERT_TRUE(history.Redo());
		EXPECT_FALSE(history.Redo());
	}
	MidiEvent on;
	ASSERT_TRUE(loop->TryGetEvent(0u, on));
	EXPECT_EQ(40u, on.sampleOffset);
	EXPECT_EQ(64u, on.data1);
	EXPECT_GT(on.data2, 80u);
}

class MidiPointerEditorTest : public testing::Test
{
protected:
	void SetUp() override
	{
		station = MakeStation("pointer-editor");
		station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
		take = MakeLoopTake("pointer-editor-take");
		take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
		take->Record({}, "station", {0u, 1u}, {"", ""});
		take->Play(0u, 100u, 0u);
		auto settings = take->ResolvedMidiQuantisation();
		settings.Enabled = true; settings.GrainSamps = 10u;
		settings.Fraction = MidiQuantisationFraction::Whole;
		take->SetMidiQuantisation(settings);
		loop = take->GetMidiLoops().at(0u);
		const std::array events{MidiEvent::MakeNoteOn(10u, 0u, 60u, 80u), MidiEvent::MakeNoteOff(30u, 0u, 60u)};
		loop->ReplaceRecordedEvents(events.data(), events.size(), 100u);
		ASSERT_TRUE(loop->SetQuantisation(take->ResolvedMidiQuantisation(), take->MidiQuantisationTransportStartSamps()));
		station->AddTake(take);
		stations.push_back(station);
		station->SetModelPosition({0,0,0}); station->SetModelScale(1);
		take->SetModelPosition({0,0,0}); take->SetModelScale(1);
		ASSERT_TRUE(loop->Model());
		loop->Model()->SetModelPosition({0,0,0}); loop->Model()->SetModelScale(1);
		loop->Model()->UpdateModel({midi::MidiNote{10u, 20u, 0u, 60u, 80u, 0u}}, 100u);
		take->Select(); loop->Model()->Select();
		vp = glm::ortho(-70.0f, 70.0f, -70.0f, 70.0f, 1.0f, 1000.0f)
			* glm::lookAt(glm::vec3(0,400,0), glm::vec3(0), glm::vec3(0,0,-1));
		editor = std::make_unique<midi::LoopGridEditor>(midi::LoopGridEditor::Host{
			camera, history, mutex, stations, [this] { return hovered; }, [this](float) { return vp; }, {},
			[this](int button, utils::Position2d) { relativeButton = button; return allowRelative; },
			[this](int) { relativeButton = -1; ++endCount; }}, utils::Size2d{800u,800u});
		ASSERT_TRUE(editor->Open(take, nullptr, loop));
		for (int frame = 0; frame < 10; ++frame)
		{ camera.TickBackgroundDrag(0.05f); editor->Tick(0.05f); }
		ASSERT_TRUE(editor->IsReady());
		loop->Model()->SetEditorPitchRange(48,24);
	}
	utils::Position2d Pixel(double u, int pitch)
	{
		const auto v = (pitch + 0.5 - loop->Model()->EditorBottomPitch()) / loop->Model()->EditorVisibleRows();
		return *graphics::LoopGridProjection::Project(vp, glm::mat4(1.0f),
			{static_cast<float>((u-0.5)*100), 2.0f, static_cast<float>((0.5-v)*78)},800,800);
	}
	void Button(int index, bool down, utils::Position2d pixel, unsigned int buttons, bool control=false, bool alt=false)
	{
		TouchAction action;
		action.Index=index; action.State=down ? TouchAction::TOUCH_DOWN : TouchAction::TOUCH_UP;
		action.Position=pixel; action.MouseButtonsDown=buttons;
		action.Modifiers=static_cast<base::Action::Modifiers>((control ? base::Action::MODIFIER_CTRL : 0) | (alt ? base::Action::MODIFIER_ALT : 0));
		editor->OnAction(action);
	}
	void Relative(int dx, int dy, unsigned int buttons)
	{
		TouchMoveAction move; move.IsRelative=true; move.RelativeDelta={dx,dy};
		move.MouseButtonsDown=buttons; editor->OnAction(move);
	}
	std::shared_ptr<Station> station;
	std::shared_ptr<LoopTake> take;
	std::shared_ptr<MidiLoop> loop;
	std::shared_ptr<base::GuiElement> hovered;
	std::vector<std::shared_ptr<Station>> stations;
	graphics::Camera camera{graphics::CameraParams(base::MoveableParams(),0u)};
	actions::ActionUndoHistory history;
	std::mutex mutex;
	glm::mat4 vp{1};
	std::unique_ptr<midi::LoopGridEditor> editor;
	int relativeButton=-1, endCount=0;
	bool allowRelative=true;
};

TEST_F(MidiPointerEditorTest, AltEdgeStationarySystemKeyReleaseSnapsContinuesAndCreatesOneUndo)
{
	auto key = [&](bool down) { actions::KeyAction action; action.KeyChar=18u; action.IsSystem=true;
		action.KeyActionType=down ? actions::KeyAction::KEY_DOWN : actions::KeyAction::KEY_UP;
		action.Modifiers=down ? base::Action::MODIFIER_ALT : base::Action::MODIFIER_NONE; editor->OnAction(action); };
	auto move = [&](double at, bool alt) { TouchMoveAction action; action.Position=Pixel(at,60); action.MouseButtonsDown=1u;
		action.Modifiers=alt ? base::Action::MODIFIER_ALT : base::Action::MODIFIER_NONE; editor->OnAction(action); };
	const auto revision=loop->Revision(); const auto before=std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*before));
	key(true); move(0.30,true); editor->Tick(0.0f); EXPECT_EQ(midi::LoopGridGeometry::EditHandle::Right,editor->EditHandle());
	Button(0,true,Pixel(0.30,60),1u,false,true); ASSERT_TRUE(editor->OwnsPointer()); EXPECT_FALSE(editor->IsOrbitDragging());
	move(0.37,true); EXPECT_EQ(revision,loop->Revision()); key(false); EXPECT_EQ(revision,loop->Revision());
	key(true); move(0.39,true); key(false); move(0.48,false); Button(0,false,Pixel(0.48,60),0u);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(revision+1u,loop->Revision());
	midi::MidiLoop::EditState edited; ASSERT_TRUE(loop->SnapshotForEdit(edited));
	const auto projected=midi::MidiGridTargets::Build(edited); ASSERT_EQ(1u,projected.Notes.size());
	EXPECT_EQ(10u,projected.Notes[0].Start); EXPECT_EQ(50u,projected.Notes[0].End);
	EXPECT_TRUE(edited.Events[0].HasExactTiming()); EXPECT_TRUE(edited.Events[1].HasExactTiming());
	EXPECT_EQ(before->Tokens[0],edited.Tokens[0]); ASSERT_TRUE(history.Undo()); EXPECT_FALSE(history.Undo()); ASSERT_TRUE(history.Redo()); EXPECT_FALSE(history.Redo());
}

TEST_F(MidiPointerEditorTest, AltEdgeMouseUpCommitsFreeBeforeLaterModifierReleaseAndNoMotionIsNoop)
{
	actions::KeyAction key; key.KeyChar=18u; key.IsSystem=true; key.KeyActionType=actions::KeyAction::KEY_DOWN; key.Modifiers=base::Action::MODIFIER_ALT; editor->OnAction(key);
	const auto revision=loop->Revision(); Button(0,true,Pixel(0.10,60),1u,false,true); Button(0,false,Pixel(0.10,60),0u,false,true);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
	Button(0,true,Pixel(0.30,60),1u,false,true); ASSERT_TRUE(editor->OwnsPointer());
	TouchMoveAction move; move.Position=Pixel(0.37,60); move.MouseButtonsDown=1u; move.Modifiers=base::Action::MODIFIER_ALT; editor->OnAction(move);
	Button(0,false,move.Position,0u,false,true); const auto accepted=loop->Revision(); EXPECT_EQ(revision+1u,accepted);
	midi::MidiLoop::EditState edited; ASSERT_TRUE(loop->SnapshotForEdit(edited));
	const auto end=edited.Events[1].sampleOffset; EXPECT_GE(end,36u); EXPECT_LE(end,38u); EXPECT_NE(40u,end);
	key.KeyActionType=actions::KeyAction::KEY_UP; key.Modifiers=base::Action::MODIFIER_NONE; editor->OnAction(key);
	EXPECT_EQ(accepted,loop->Revision()); ASSERT_TRUE(history.Undo()); EXPECT_FALSE(history.Undo());
}

TEST_F(MidiPointerEditorTest, AltWrappedHeadLightsAndCapturesSameRightEdge)
{
	const std::array events{MidiEvent::MakeNoteOff(20u,0u,60u).WithFlags(MidiEvent::ExactTiming | MidiEvent::TriggerSeamEndpoint),
		MidiEvent::MakeNoteOn(80u,0u,60u,80u).WithFlags(MidiEvent::ExactTiming | MidiEvent::TriggerSeamEndpoint)};
	loop->ReplaceRecordedEvents(events.data(),events.size(),100u); ASSERT_TRUE(loop->UpdateModelFromEvents(100u,true));
	actions::KeyAction key; key.KeyChar=18u; key.IsSystem=true; key.KeyActionType=actions::KeyAction::KEY_DOWN; key.Modifiers=base::Action::MODIFIER_ALT; editor->OnAction(key);
	TouchMoveAction move; move.Position=Pixel(0.20,60); move.Modifiers=base::Action::MODIFIER_ALT; editor->OnAction(move); editor->Tick(0.0f);
	EXPECT_EQ(midi::LoopGridGeometry::EditHandle::Right,editor->EditHandle());
	Button(0,true,move.Position,1u,false,true); ASSERT_TRUE(editor->OwnsPointer()); EXPECT_EQ(midi::LoopGridGeometry::EditHandle::Right,editor->EditHandle());
	editor->CancelInput(); EXPECT_FALSE(history.Undo());
}

TEST_F(MidiPointerEditorTest, AltWithControlKeepsSnappedMoveAndShiftDoesNotAdmitEdge)
{
	const auto revision=loop->Revision(); Button(0,true,Pixel(0.15,60),1u,true,true);
	ASSERT_TRUE(editor->OwnsPointer()); EXPECT_EQ(midi::LoopGridGeometry::EditHandle::Move,editor->EditHandle()); editor->CancelInput();
	TouchAction down; down.Index=0; down.State=TouchAction::TOUCH_DOWN; down.Position=Pixel(0.30,60); down.MouseButtonsDown=1u;
	down.Modifiers=static_cast<base::Action::Modifiers>(base::Action::MODIFIER_ALT | base::Action::MODIFIER_SHIFT); editor->OnAction(down);
	EXPECT_EQ(midi::LoopGridGeometry::EditHandle::None,editor->EditHandle()); editor->CancelInput();
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
}

TEST_F(MidiPointerEditorTest, AltEdgeCancellationAndInvalidAdmissionNeverPaintOrPublish)
{
	for (auto cancellation = 0u; cancellation < 3u; ++cancellation)
	{
		SCOPED_TRACE(cancellation);
		for (auto frame=0u; frame<20u; ++frame) { camera.TickBackgroundDrag(0.05f); editor->Tick(0.05f); }
		ASSERT_TRUE(editor->IsReady());
		const auto revision=loop->Revision(); Button(0,true,Pixel(0.30,60),1u,false,true); ASSERT_TRUE(editor->OwnsPointer());
		TouchMoveAction move; move.Position=Pixel(0.37,60); move.MouseButtonsDown=1u; move.Modifiers=base::Action::MODIFIER_ALT; editor->OnAction(move);
		if (cancellation == 0u) editor->CancelInput();
		else if (cancellation == 1u) editor->SetSize({900u,800u});
		else { move.MouseButtonsDown=0u; editor->OnAction(move); }
		EXPECT_FALSE(editor->OwnsPointer()); Button(0,false,move.Position,0u,false,true);
		EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo()); editor->SetSize({800u,800u});
	}
	for (auto frame=0u; frame<20u; ++frame) { camera.TickBackgroundDrag(0.05f); editor->Tick(0.05f); }
	ASSERT_TRUE(editor->IsReady());
	const auto revision=loop->Revision(); Button(0,true,Pixel(0.70,65),1u,false,true); Button(0,false,Pixel(0.70,65),0u,false,true);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_FALSE(editor->IsOrbitDragging()); EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
}

TEST(MidiLoopEdit, AcceptedAltStartTrimKeepsSoundingVoiceAndExactGeometryThroughUndoAndRestore)
{
	auto take=MakeLoopTake("alt-continuity"); take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	take->Record({},"station",{0u},{"source"}); take->Play(0u,100u,0u);
	auto grid=take->ResolvedMidiQuantisation(); grid.Enabled=true; grid.GrainSamps=10u; grid.Fraction=MidiQuantisationFraction::Whole; take->SetMidiQuantisation(grid);
	auto loop=take->GetMidiLoops().front(); const std::array events{MidiEvent::MakeNoteOn(11u,0u,60u,83u),MidiEvent::MakeNoteOff(31u,0u,60u,23u)};
	loop->ReplaceRecordedEvents(events.data(),events.size(),100u); ASSERT_TRUE(loop->SetQuantisation(take->ResolvedMidiQuantisation(),take->MidiQuantisationTransportStartSamps()));
	MidiLoopCapturingSink sink; loop->ReadBlock(0u,21u,sink); ASSERT_EQ(1u,sink.events.size()); sink.Clear();
	auto before=std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*before)); midi::MidiGridGesture gesture;
	ASSERT_TRUE(gesture.BeginEdge(*before,{10u,60u},2.0)); ASSERT_TRUE(gesture.Finish({3u,60u}));
	auto accepted=std::make_unique<MidiLoop::EditState>(); std::uint64_t revision=0u;
	ASSERT_TRUE(take->PublishMidiEdit(loop,gesture.Working(),&revision,accepted.get()));
	actions::ActionUndoHistory history; auto cursor=std::make_shared<actions::MidiEditRevisionCursor>();
	history.Add(std::make_shared<actions::MidiLoopEditUndo>(take,loop,*before,*accepted,revision,cursor));
	ASSERT_TRUE(history.Undo()); ASSERT_TRUE(history.Redo()); EXPECT_EQ(before->Tokens[0],accepted->Tokens[0]);
	loop->ReadBlock(21u,9u,sink); EXPECT_TRUE(sink.events.empty()); loop->ReadBlock(30u,1u,sink);
	ASSERT_EQ(1u,sink.events.size()); EXPECT_TRUE(sink.events[0].IsNoteOff()); EXPECT_EQ(23u,sink.events[0].data2);
	auto saved=std::make_unique<MidiLoop::ExportState>(); ASSERT_TRUE(loop->SnapshotForExport(*saved));
	auto restored=std::make_unique<MidiLoop>();
	// Export stores loop overrides; the destination take supplies the inherited ruler.
	ASSERT_TRUE(restored->SetQuantisation(loop->Quantisation(),before->QuantisationTransportStartSamps));
	ASSERT_TRUE(restored->RestoreFromExport(*saved));
	auto state=std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(restored->SnapshotForEdit(*state));
	const auto targets=midi::MidiGridTargets::Build(*state); ASSERT_EQ(1u,targets.Notes.size()); EXPECT_EQ(3u,targets.Notes[0].Start); EXPECT_EQ(30u,targets.Notes[0].End);
	EXPECT_TRUE(state->Quantisation.Enabled); EXPECT_TRUE(state->Events[0].HasExactTiming()); EXPECT_TRUE(state->Events[1].HasExactTiming());
	sink.Clear(); restored->ReadBlock(0u,31u,sink); ASSERT_EQ(2u,sink.events.size()); EXPECT_EQ(3u,sink.events[0].sampleOffset); EXPECT_EQ(30u,sink.events[1].sampleOffset);
}

TEST_F(MidiPointerEditorTest, MultipleSelectedMidiStreamsRequireHoverDisambiguation)
{
	const auto second = take->GetMidiLoops().at(1u);
	second->Model()->Select();
	std::shared_ptr<LoopTake> candidateTake;
	std::shared_ptr<engine::Loop> audioLoop;
	std::shared_ptr<MidiLoop> midiLoop;

	EXPECT_FALSE(editor->FindCandidate(candidateTake, audioLoop, midiLoop));

	hovered = second->Model();
	ASSERT_TRUE(editor->FindCandidate(candidateTake, audioLoop, midiLoop));
	EXPECT_EQ(take, candidateTake);
	EXPECT_EQ(nullptr, audioLoop);
	EXPECT_EQ(second, midiLoop);
}

TEST_F(MidiPointerEditorTest, SoleSelectedNonFirstMidiStreamKeepsItsIdentity)
{
	const auto second = take->GetMidiLoops().at(1u);
	for (const auto& stream : take->GetMidiLoops()) stream->Model()->DeSelect();
	second->Model()->Select();
	std::shared_ptr<LoopTake> candidateTake;
	std::shared_ptr<engine::Loop> audioLoop;
	std::shared_ptr<MidiLoop> midiLoop;

	ASSERT_TRUE(editor->FindCandidate(candidateTake, audioLoop, midiLoop));
	EXPECT_EQ(take, candidateTake);
	EXPECT_EQ(nullptr, audioLoop);
	EXPECT_EQ(second, midiLoop);
}

TEST_F(MidiPointerEditorTest, NumericChannelControlCommitsTypedChannel)
{
	const auto second = take->GetMidiLoops().at(1u);
	const std::array events{MidiEvent::MakeNoteOn(10u, 1u, 67u, 80u), MidiEvent::MakeNoteOff(30u, 1u, 67u)};
	second->ReplaceRecordedEvents(events.data(), events.size(), 100u);
	editor->UpdateUi(vp);
	const auto anchor = editor->ChannelControlPosition();
	const utils::Position2d pixel{anchor.X + 16, anchor.Y + 16};
	Button(0,true,pixel,1u); Button(0,false,pixel,0u);
	for (const auto key : {36u, 46u, 50u, 13u}) // Home, Delete, 2, Enter.
	{
		actions::KeyAction action;
		action.KeyChar = key; action.KeyActionType = actions::KeyAction::KEY_DOWN;
		editor->OnAction(action);
	}
	EXPECT_EQ(second, editor->TargetMidiLoop());
}

TEST_F(MidiPointerEditorTest, ChannelSelectionCancelsGestureAndCreatesOnSelectedChannel)
{
	const auto first = loop;
	const auto second = take->GetMidiLoops().at(1u);
	const std::array events{MidiEvent::MakeNoteOn(10u, 1u, 67u, 80u), MidiEvent::MakeNoteOff(30u, 1u, 67u)};
	second->ReplaceRecordedEvents(events.data(), events.size(), 100u);
	ASSERT_TRUE(second->SetQuantisation(take->ResolvedMidiQuantisation(), take->MidiQuantisationTransportStartSamps()));
	second->Model()->SetModelPosition({0,0,0}); second->Model()->SetModelScale(1);
	const auto revision = first->Revision();
	Button(2,true,Pixel(0.15,60),4u);
	ASSERT_TRUE(editor->OwnsPointer());
	Relative(0,40,4u);
	ASSERT_TRUE(editor->SelectMidiChannel(2u));
	EXPECT_FALSE(editor->OwnsPointer());
	EXPECT_EQ(revision, first->Revision());
	EXPECT_FALSE(history.Undo());
	EXPECT_EQ(second, editor->TargetMidiLoop());
	EXPECT_FALSE(editor->SelectMidiChannel(3u));
	EXPECT_FALSE(editor->SelectMidiChannel(0u));
	EXPECT_FALSE(editor->SelectMidiChannel(17u));
	EXPECT_EQ(second, editor->TargetMidiLoop());
	loop = second;
	for (int frame = 0; frame < 10; ++frame)
	{ camera.TickBackgroundDrag(0.05f); editor->Tick(0.05f); }
	loop->Model()->SetEditorPitchRange(48,24);
	const auto pixel = Pixel(0.55,65);
	Button(0,true,pixel,1u); Button(0,false,pixel,0u);
	MidiLoop::EditState edited;
	ASSERT_TRUE(second->SnapshotForEdit(edited));
	ASSERT_EQ(4u, edited.EventCount);
	for (std::size_t i = 0; i < edited.EventCount; ++i) EXPECT_EQ(1u, edited.Events[i].Channel());
	EXPECT_EQ(revision, first->Revision());
	ASSERT_TRUE(history.Undo());
	ASSERT_TRUE(second->SnapshotForEdit(edited)); EXPECT_EQ(2u, edited.EventCount);
	ASSERT_TRUE(history.Redo());
	ASSERT_TRUE(editor->SelectMidiChannel(1u));
	EXPECT_EQ(first, editor->TargetMidiLoop());
}

TEST_F(MidiPointerEditorTest, RightNoteOwnsReleaseAndModifierChangesCannotSwitchMode)
{
	const auto pixel=Pixel(0.15,60);
	const auto revision=loop->Revision();
	Button(2,true,pixel,4u,true);
	ASSERT_TRUE(editor->OwnsPointer()); EXPECT_EQ(2,relativeButton);
	EXPECT_EQ(1,loop->Model()->EditorHeldInstance());
	EXPECT_EQ(80,loop->Model()->EditorPreviewVelocity());
	Relative(500,40,4u);
	EXPECT_EQ(90,loop->Model()->EditorPreviewVelocity());
	Button(0,true,Pixel(0.7,65),5u);
	Button(0,false,Pixel(0.7,65),4u);
	EXPECT_TRUE(editor->OwnsPointer()); EXPECT_EQ(revision,loop->Revision());
	Button(2,false,pixel,0u);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	EXPECT_EQ(revision+1u,loop->Revision());
	MidiEvent on; ASSERT_TRUE(loop->TryGetEvent(0u,on)); EXPECT_EQ(90u,on.data2);
	EXPECT_EQ(10u,on.sampleOffset); EXPECT_EQ(60u,on.data1);
	EXPECT_EQ(-1,loop->Model()->EditorHeldInstance());
	EXPECT_TRUE(history.Undo()); EXPECT_FALSE(history.Undo()); EXPECT_TRUE(history.Redo());
}

TEST_F(MidiPointerEditorTest, RightEmptyViewAndControlEmptyNeverPublish)
{
	const auto pixel=Pixel(0.7,65);
	const auto revision=loop->Revision();
	Button(2,true,pixel,4u);
	ASSERT_TRUE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	TouchMoveAction move; move.Position={pixel.X,pixel.Y+24}; move.MouseButtonsDown=4u;
	editor->OnAction(move);
	EXPECT_EQ(24,loop->Model()->EditorVisibleRows());
	EXPECT_EQ(47,loop->Model()->EditorBottomPitch());
	move.Position.X += 16; editor->OnAction(move);
	EXPECT_EQ(26,loop->Model()->EditorVisibleRows());
	EXPECT_EQ(45,loop->Model()->EditorBottomPitch());
	Button(0,true,pixel,5u,true); Button(0,false,pixel,4u,true);
	EXPECT_TRUE(editor->OwnsPointer());
	Button(2,false,pixel,0u);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
	Button(0,true,pixel,1u,true);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	Button(0,false,pixel,0u,true); EXPECT_EQ(revision,loop->Revision());
}

TEST_F(MidiPointerEditorTest, FailedAnchorAndCaptureLossLeaveSourceAndUndoUnchanged)
{
	const auto pixel=Pixel(0.15,60); const auto revision=loop->Revision();
	allowRelative=false; Button(2,true,pixel,4u);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(revision,loop->Revision());
	allowRelative=true; Button(2,true,pixel,4u); Relative(0,40,4u);
	editor->CancelInput();
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	EXPECT_EQ(-1,loop->Model()->EditorHeldInstance());
	Button(2,false,pixel,0u); EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
	take->CancelCapture();
	editor->Tick(0.0f);
	EXPECT_FALSE(editor->IsOpen());
	EXPECT_FALSE(editor->OwnsPointer());
}

TEST_F(MidiPointerEditorTest, ControlMoveReplacesOnReleaseAndUndoRestoresBothNotes)
{
	MidiLoop::EditState source;
	ASSERT_TRUE(loop->SnapshotForEdit(source));
	ASSERT_TRUE(midi::MidiEditOperations::Create(source, 40u, 20u, 0u, 64u));
	ASSERT_TRUE(take->PublishMidiEdit(loop, source));
	loop->Model()->UpdateModel(midi::MidiNote::ExtractSpans(source.Events.data(),
		source.EventCount, source.LoopLengthSamps), source.LoopLengthSamps);
	const auto revision = loop->Revision();
	const auto note = Pixel(0.15,60), destination = Pixel(0.45,64);
	Button(0,true,note,1u,true);
	TouchMoveAction move; move.Position=destination; move.MouseButtonsDown=1u;
	editor->OnAction(move);
	EXPECT_TRUE(editor->OwnsPointer()); EXPECT_EQ(revision,loop->Revision());
	Button(0,false,destination,0u);
	MidiLoop::EditState moved;
	ASSERT_TRUE(loop->SnapshotForEdit(moved)); ASSERT_EQ(2u,moved.EventCount);
	EXPECT_EQ(40u,moved.Events[0].sampleOffset); EXPECT_EQ(64u,moved.Events[0].data1);
	EXPECT_EQ(80u,moved.Events[0].data2);
	ASSERT_TRUE(history.Undo());
	ASSERT_TRUE(loop->SnapshotForEdit(moved)); EXPECT_EQ(4u,moved.EventCount);
	EXPECT_EQ(10u,moved.Events[0].sampleOffset); EXPECT_EQ(60u,moved.Events[0].data1);
	ASSERT_TRUE(history.Redo());
	ASSERT_TRUE(loop->SnapshotForEdit(moved)); EXPECT_EQ(2u,moved.EventCount);
}

TEST_F(MidiPointerEditorTest, ControlMoveReleasedOutsideGridDoesNotPublish)
{
	const auto revision = loop->Revision();
	Button(0,true,Pixel(0.15,60),1u,true);
	TouchMoveAction move; move.Position=Pixel(0.45,64); move.MouseButtonsDown=1u;
	editor->OnAction(move);
	move.Position={-100,-100}; editor->OnAction(move);
	EXPECT_TRUE(editor->OwnsPointer());
	Button(0,false,move.Position,0u);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
}

TEST_F(MidiPointerEditorTest, ControlNoteMovesAbsolutelyWhilePlainLeftStillPaints)
{
	const auto note=Pixel(0.15,60), destination=Pixel(0.45,64);
	Button(0,true,note,1u,true);
	ASSERT_TRUE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	TouchMoveAction move; move.Position=destination; move.MouseButtonsDown=1u;
	editor->OnAction(move); Button(0,false,destination,0u);
	MidiEvent on; ASSERT_TRUE(loop->TryGetEvent(0u,on));
	EXPECT_EQ(40u,on.sampleOffset); EXPECT_EQ(64u,on.data1); EXPECT_EQ(80u,on.data2);
	ASSERT_TRUE(history.Undo());
	const auto empty=Pixel(0.75,66);
	Button(0,true,empty,1u); Button(0,false,empty,0u);
	EXPECT_EQ(4u,loop->EventCount());
}

TEST_F(MidiPointerEditorTest, NoteClickAndReturnToStartingVelocityAreNoOps)
{
	const auto pixel=Pixel(0.15,60); const auto revision=loop->Revision();
	Button(2,true,pixel,4u); Button(2,false,pixel,0u);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
	Button(2,true,pixel,4u); Relative(0,40,4u); Relative(0,-40,4u);
	Button(2,false,pixel,0u);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
}

TEST_F(MidiPointerEditorTest, ModelReplacementAndResizeCancelCapturedEdit)
{
	const auto pixel=Pixel(0.15,60); const auto revision=loop->Revision();
	Button(2,true,pixel,4u); Relative(0,40,4u);
	loop->Model()->UpdateModel({midi::MidiNote{10u,20u,0u,60u,80u,0u}},100u);
	Button(2,false,pixel,0u);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(editor->OwnsPointer());
	Button(2,true,pixel,4u); Relative(0,40,4u);
	editor->SetSize({640u,480u});
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
	station->SetMembershipRemoving(true);
	editor->Tick(0.0f);
	EXPECT_FALSE(editor->IsOpen());
	EXPECT_FALSE(editor->OwnsPointer());
}

TEST_F(MidiPointerEditorTest, ControlNoteWithoutGridRejectsInsteadOfPainting)
{
	auto q=take->ResolvedMidiQuantisation(); q.Enabled=false; take->SetMidiQuantisation(q);
	ASSERT_TRUE(loop->SetQuantisation(take->ResolvedMidiQuantisation(),take->MidiQuantisationTransportStartSamps()));
	const auto revision=loop->Revision(); const auto count=loop->EventCount();
	const auto pixel=Pixel(0.15,60);
	Button(0,true,pixel,1u,true); Button(0,false,pixel,0u);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	EXPECT_EQ(count,loop->EventCount()); EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
}

TEST_F(MidiPointerEditorTest, StaleDisplayedInstanceCannotCaptureDifferentSourceNote)
{
	const std::array replacement{MidiEvent::MakeNoteOn(10u,0u,60u,100u), MidiEvent::MakeNoteOff(30u,0u,60u)};
	loop->ReplaceRecordedEvents(replacement.data(),replacement.size(),100u);
	const auto revision=loop->Revision();
	Button(2,true,Pixel(0.15,60),4u);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	Relative(0,40,4u); Button(2,false,Pixel(0.15,60),0u);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
}

TEST(MidiLoopQuantisation, LoopOverridesComposeOnceAndPreserveSiblings)
{
	MidiLoop first;
	MidiLoop sibling;
	MidiQuantisationSettings inherited;
	inherited.Enabled = true;
	inherited.GrainSamps = 480;
	inherited.Fraction = MidiQuantisationFraction::Quarter;
	inherited.PhaseOffsetSamps = 20;
	ASSERT_TRUE(first.SetQuantisation(inherited));
	ASSERT_TRUE(sibling.SetQuantisation(inherited));
	MidiLoop::QuantisationOverride override;
	override.Enabled = false;
	override.Fraction = MidiQuantisationFraction::Third;
	override.PhaseOffsetSamps = -7;
	ASSERT_TRUE(first.SetLoopQuantisationOverride(override));
	EXPECT_FALSE(first.Quantisation().Enabled);
	EXPECT_EQ(MidiQuantisationFraction::Third, first.Quantisation().Fraction);
	EXPECT_EQ(13, first.Quantisation().PhaseOffsetSamps);
	ASSERT_TRUE(first.SetQuantisation(inherited));
	EXPECT_EQ(13, first.Quantisation().PhaseOffsetSamps);
	EXPECT_EQ(inherited, sibling.Quantisation());
	ASSERT_TRUE(first.SetLoopQuantisationOverride({}));
	EXPECT_EQ(inherited, first.Quantisation());
}

TEST(MidiLoopQuantisation, ExportRestoresOptionalOverrideAndRawEvents)
{
	MidiLoop source;
	source.StartRecord();
	ASSERT_TRUE(source.RecordEvent(MidiEvent::MakeNoteOn(31u, 0u, 60u, 100u)));
	source.EndRecord(480u);
	MidiLoop::QuantisationOverride override;
	override.Fraction = MidiQuantisationFraction::Third;
	override.PhaseOffsetSamps = -9;
	ASSERT_TRUE(source.SetLoopQuantisationOverride(override));
	auto state = std::make_unique<MidiLoop::ExportState>();
	ASSERT_TRUE(source.SnapshotForExport(*state));
	MidiLoop restored;
	ASSERT_TRUE(restored.RestoreFromExport(*state));
	EXPECT_EQ(override.Fraction, restored.GetLoopQuantisationOverride().Fraction);
	EXPECT_EQ(override.PhaseOffsetSamps, restored.GetLoopQuantisationOverride().PhaseOffsetSamps);
	EXPECT_FALSE(restored.GetLoopQuantisationOverride().Enabled.has_value());
	MidiEvent event;
	ASSERT_TRUE(restored.TryGetEvent(0u, event));
	EXPECT_EQ(31u, event.sampleOffset);
}


TEST(MidiLoopEdit, GridResolutionRoundTripRetainsSourceAndUndoRedo)
{
	auto take = MakeLoopTake("resolution-history");
	take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	take->Record({}, "station", { 0u }, { "" });
	take->Play(0u, 100u, 0u);
	auto loop = take->GetMidiLoops().at(0u);
	auto original = take->ResolvedMidiQuantisation();
	original.Enabled = true;
	original.GrainSamps = 100u;
	original.Fraction = MidiQuantisationFraction::Quarter;
	take->SetMidiQuantisation(original);
	ASSERT_TRUE(loop->SetQuantisation(take->ResolvedMidiQuantisation(), take->MidiQuantisationTransportStartSamps()));
	MidiLoop::EditState before;
	ASSERT_TRUE(loop->SnapshotForEdit(before));
	auto after = before;
	ASSERT_TRUE(midi::MidiEditOperations::Create(after, 37u, 19u, 0u, 60u));
	std::uint64_t accepted = 0u;
	ASSERT_TRUE(take->PublishMidiEdit(loop, after, &accepted));
	actions::ActionUndoHistory history;
	auto cursor = std::make_shared<actions::MidiEditRevisionCursor>();
	history.Add(std::make_shared<actions::MidiLoopEditUndo>(take, loop, before, after, accepted, cursor));
	MidiLoop::EditState edited;
	ASSERT_TRUE(loop->SnapshotForEdit(edited));
	auto coarse = original;
	coarse.Fraction = MidiQuantisationFraction::Whole;
	take->SetMidiQuantisation(coarse);
	ASSERT_TRUE(loop->SetQuantisation(take->ResolvedMidiQuantisation(), take->MidiQuantisationTransportStartSamps()));
	MidiLoop::EditState changed;
	ASSERT_TRUE(loop->SnapshotForEdit(changed));
	EXPECT_EQ(edited.SourceRevision, changed.SourceRevision);
	EXPECT_NE(edited.Revision, changed.Revision);
	EXPECT_EQ(37u, changed.Events[0].sampleOffset);
	EXPECT_FALSE(loop->PublishEdit(edited)); // An old active gesture still cannot commit.
	ASSERT_TRUE(history.Undo());
	EXPECT_EQ(0u, loop->EventCount());
	EXPECT_EQ(coarse, loop->Quantisation());
	ASSERT_TRUE(history.Redo());
	take->SetMidiQuantisation(original);
	ASSERT_TRUE(loop->SetQuantisation(take->ResolvedMidiQuantisation(), take->MidiQuantisationTransportStartSamps()));
	ASSERT_TRUE(loop->SnapshotForEdit(changed));
	EXPECT_EQ(edited.EventCount, changed.EventCount);
	for (std::size_t i = 0u; i < edited.EventCount; ++i)
	{
		EXPECT_EQ(edited.Events[i].sampleOffset, changed.Events[i].sampleOffset);
		EXPECT_EQ(edited.Events[i].status, changed.Events[i].status);
		EXPECT_EQ(edited.Events[i].data1, changed.Events[i].data1);
	}
}

TEST(MidiLoopEdit, PendingTakeGridRejectsGestureBeforePublication)
{
	auto take = MakeLoopTake("pending-grid");
	take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	take->Record({}, "station", { 0u }, { "" });
	take->Play(0u, 100u, 0u);
	auto loop = take->GetMidiLoops().at(0u);
	MidiLoop::EditState gesture;
	ASSERT_TRUE(loop->SnapshotForEdit(gesture));
	ASSERT_TRUE(midi::MidiEditOperations::Create(gesture, 37u, 19u, 0u, 60u));
	auto changed = take->MidiQuantisation();
	changed.Enabled = true;
	changed.GrainSamps = 100u;
	take->SetMidiQuantisation(changed); // Job has not republished this grid yet.
	EXPECT_FALSE(take->PublishMidiEdit(loop, gesture));
	EXPECT_EQ(0u, loop->EventCount());
}

TEST(MidiLoopQuantisation, GlobalOffAndAllTakePrecedenceOverLocalEnabledOverride)
{
	MidiLoop loop;
	MidiQuantisationSettings inherited;
	inherited.Enabled = true;
	MidiLoop::QuantisationOverride override;
	override.Enabled = true;
	ASSERT_TRUE(loop.SetLoopQuantisationOverride(override));
	ASSERT_TRUE(loop.SetQuantisation(inherited, 0u, false));
	EXPECT_FALSE(loop.Quantisation().Enabled);
	ASSERT_TRUE(loop.SetLoopQuantisationOverride(override));
	EXPECT_FALSE(loop.Quantisation().Enabled);
	override.Enabled = false;
	ASSERT_TRUE(loop.SetLoopQuantisationOverride(override));
	ASSERT_TRUE(loop.SetQuantisation(inherited, 0u, true));
	EXPECT_TRUE(loop.Quantisation().Enabled);
	ASSERT_TRUE(loop.SetQuantisation(inherited));
	EXPECT_FALSE(loop.Quantisation().Enabled);
}

TEST(MidiLoopEdit, UndoRejectsAnotherSourceWriterEvenWithIdenticalEvents)
{
	auto take = MakeLoopTake("source-epoch-guard");
	take->Record({}, "station", { 0u }, { "" });
	take->Play(0u, 100u, 0u);
	auto loop = take->GetMidiLoops().at(0u);
	MidiLoop::EditState before;
	ASSERT_TRUE(loop->SnapshotForEdit(before));
	auto after = before;
	ASSERT_TRUE(midi::MidiEditOperations::Create(after, 30u, 10u, 0u, 60u));
	std::uint64_t accepted = 0u;
	ASSERT_TRUE(take->PublishMidiEdit(loop, after, &accepted));
	auto cursor = std::make_shared<actions::MidiEditRevisionCursor>();
	actions::MidiLoopEditUndo undo(take, loop, before, after, accepted, cursor);
	MidiLoop::EditState external;
	ASSERT_TRUE(loop->SnapshotForEdit(external));
	ASSERT_TRUE(take->PublishMidiEdit(loop, external));
	EXPECT_FALSE(undo.Undo());
	EXPECT_EQ(2u, loop->EventCount());
}

// Compare the same timeline with a crossing block, an exact seam boundary,
// and short blocks on either side. Quantisation must carry source attribution
// even when it wraps the tail attack ahead of the paired head attack.
TEST(MidiLoopSeam, TimelineIndependentOfBlockPartitionAndHeadOffset)
{
	for (bool quantised : { false, true })
	for (unsigned int head : { 0u, 20u, 250u })
	for (unsigned int block : { 3000u, 1000u, 73u })
	{
		MidiLoop loop(static_cast<float>(constants::DefaultSampleRate), 0u); // Exercise legacy exact-seam classification.
		MidiQuantisationSettings settings;
		settings.Enabled = quantised;
		settings.GrainSamps = 100u;
		settings.Fraction = MidiQuantisationFraction::Quarter;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		const auto release = head + 100u;
		const std::array source = { MidiEvent::MakeNoteOn(head, 0, 60, 80),
			MidiEvent::MakeNoteOff(release, 0, 60), MidiEvent::MakeNoteOn(950u, 0, 60, 113) };
		loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		MidiLoopCapturingSink sink;
		for (unsigned int cursor = 0u; cursor < 3000u; cursor += block)
			loop.ReadBlock(cursor, std::min(block, 3000u - cursor), sink);
		ASSERT_EQ(head == 0u ? 7u : 11u, sink.events.size());
		const auto playedHead = quantised && head == 20u ? 25u : head;
		const auto playedRelease = playedHead + 100u;
		const std::vector<unsigned int> times = head == 0u
			? std::vector<unsigned int>{ 0u, playedRelease, 950u, 1000u + playedRelease, 1950u, 2000u + playedRelease, 2950u }
			: std::vector<unsigned int>{ playedHead, playedRelease, 950u, 1000u, 1000u + playedHead, 1000u + playedRelease, 1950u, 2000u, 2000u + playedHead, 2000u + playedRelease, 2950u };
		for (std::size_t i = 0; i < times.size(); ++i) EXPECT_EQ(times[i], sink.events[i].sampleOffset);
		EXPECT_EQ(113u, sink.events[2].data2);
		EXPECT_TRUE(loop.HeldNotes().test(MidiLoop::NoteSlot(0, 60)));
	}
}

TEST(MidiLoopSeam, QuantisedWrappedAttackKeepsUnmatchedClassification)
{
	MidiLoop loop;
	loop.SetSampleRate(1000.0f, 30u); // The head at 250 is outside the 30 ms window.
	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.GrainSamps = 1000u;
	settings.Fraction = MidiQuantisationFraction::Quarter;
	ASSERT_TRUE(loop.SetQuantisation(settings));
	const std::array source = { MidiEvent::MakeNoteOn(260u, 0, 60, 80),
		MidiEvent::MakeNoteOff(360u, 0, 60), MidiEvent::MakeNoteOn(980u, 0, 60, 113) };
	loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 2000u, sink);
	ASSERT_EQ(8u, sink.events.size());
	const std::array times = {0u,20u,250u,350u,1000u,1020u,1250u,1350u};
	for (std::size_t i=0; i<times.size(); ++i) EXPECT_EQ(times[i],sink.events[i].sampleOffset);
	EXPECT_EQ(113u, sink.events[0].data2);
}

TEST(MidiLoopSeam, SameIterationSuppressionAndSlotIndependence)
{
	MidiLoop loop;
	// Different timing classes cannot pair; isolated unmatched attacks must
	// not suppress other articulations. Velocity-zero NoteOn still releases.
	const std::array source = { MidiEvent::MakeNoteOn(10u, 0, 60, 111),
		MidiEvent::MakeNoteOn(20u, 0, 60, 90).WithFlags(MidiEvent::ExactTiming),
		MidiEvent::MakeNoteOn(30u, 1, 60, 80), MidiEvent::MakeNoteOn(40u, 0, 61, 70),
		MidiEvent::MakeNoteOn(50u, 0, 60, 0).WithFlags(MidiEvent::ExactTiming),
		MidiEvent::MakeNoteOn(60u, 0, 60, 100) };
	loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 3000u, sink);
	ASSERT_EQ(24u, sink.events.size());
	EXPECT_EQ(10u, sink.events[0].sampleOffset);
	EXPECT_EQ(111u, sink.events[0].data2);
	EXPECT_EQ(20u, sink.events[1].sampleOffset);
	EXPECT_EQ(30u, sink.events[2].sampleOffset);
	EXPECT_EQ(40u, sink.events[3].sampleOffset);
	EXPECT_TRUE(sink.events[4].IsNoteOff());
	EXPECT_EQ(60u, sink.events[5].sampleOffset);
	EXPECT_EQ(1050u, sink.events[13].sampleOffset);
	EXPECT_EQ(1060u, sink.events[14].sampleOffset);
	EXPECT_EQ(2050u, sink.events[22].sampleOffset);
	EXPECT_EQ(2060u, sink.events[23].sampleOffset);
}

TEST(MidiLoopSeam, RetainedReleaseMakesAttackPairedAndSeamFlushesBothPaths)
{
	for (bool quantised : { false, true })
	for (unsigned int block : { 2000u, 1000u })
	{
		MidiLoop loop;
		MidiQuantisationSettings settings;
		settings.Enabled = quantised;
		settings.GrainSamps = 100u;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		const std::array source = { MidiEvent::MakeNoteOn(950u, 0, 60, 90),
			MidiEvent::MakeNoteOff(1050u, 0, 60) };
		loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		MidiLoopCapturingSink sink;
		loop.ReadBlock(0u, block, sink);
		if (block == 1000u) loop.ReadBlock(1000u, 1000u, sink);
		ASSERT_EQ(3u, sink.events.size());
		EXPECT_EQ(950u, sink.events[0].sampleOffset);
		EXPECT_TRUE(sink.events[1].IsNoteOff());
		EXPECT_EQ(1000u, sink.events[1].sampleOffset);
		EXPECT_EQ(1950u, sink.events[2].sampleOffset);
	}
}

TEST(MidiLoopSeam, FifoPairingLeavesOnlyLaterAttackUnmatched)
{
	MidiLoop loop(static_cast<float>(constants::DefaultSampleRate), 0u); // Exercise legacy exact-seam classification.
	const std::array source = { MidiEvent::MakeNoteOn(10u, 0, 60, 80),
		MidiEvent::MakeNoteOn(20u, 0, 60, 90), MidiEvent::MakeNoteOff(30u, 0, 60),
		MidiEvent::MakeNoteOn(40u, 0, 60, 100) };
	loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 2000u, sink);
	ASSERT_EQ(9u, sink.events.size());
	EXPECT_EQ(20u, sink.events[1].sampleOffset);
	EXPECT_EQ(40u, sink.events[3].sampleOffset);
	EXPECT_TRUE(sink.events[4].IsNoteOff());
	EXPECT_EQ(1000u, sink.events[4].sampleOffset);
	EXPECT_EQ(1010u, sink.events[5].sampleOffset);
	EXPECT_EQ(1020u, sink.events[6].sampleOffset);
	EXPECT_EQ(1030u, sink.events[7].sampleOffset);
	EXPECT_EQ(1040u, sink.events[8].sampleOffset);
}

TEST(MidiLoopSeam, UnmatchedSurvivesSaveLoadAndManyIterations)
{
	MidiLoop original;
	const auto attack = MidiEvent::MakeNoteOn(800u, 3, 64, 123).WithFlags(MidiEvent::ExactTiming);
	original.ReplaceRecordedEvents(&attack, 1u, 1000u);
	MidiLoop::ExportState saved;
	ASSERT_TRUE(original.SnapshotForExport(saved));
	io::NativeMidiSidecar::Stream asset;
	asset.LogicalLength = saved.LoopLengthSamps;
	for (std::size_t i = 0u; i < saved.EventCount; ++i)
	{
		const auto& event = saved.Events[i];
		asset.Events.push_back({ event.sampleOffset, event.status, event.data1, event.data2, event.flags });
	}
	std::stringstream bytes(std::ios::in | std::ios::out | std::ios::binary);
	ASSERT_TRUE(io::NativeMidiSidecar::ToStream(asset, bytes));
	bytes.seekg(0);
	const auto loaded = io::NativeMidiSidecar::FromStream(bytes);
	ASSERT_TRUE(loaded);
	saved.EventCount = loaded->Events.size();
	for (std::size_t i = 0u; i < saved.EventCount; ++i)
	{
		const auto& event = loaded->Events[i];
		saved.Events[i] = { event.SampleOffset, event.Status, event.Data1, event.Data2, event.Flags };
	}
	MidiLoop restored;
	ASSERT_TRUE(restored.RestoreFromExport(saved));
	MidiLoopCapturingSink sink;
	restored.ReadBlock(0u, 1000u, sink);
	restored.ReadBlock(1000u, 9000u, sink);
	ASSERT_EQ(19u, sink.events.size());
	for (unsigned int repeat = 0u; repeat < 9u; ++repeat)
	{
		EXPECT_EQ(800u + repeat * 1000u, sink.events[2u * repeat].sampleOffset);
		EXPECT_TRUE(sink.events[2u * repeat].IsNoteOn());
		EXPECT_EQ((repeat + 1u) * 1000u, sink.events[2u * repeat + 1u].sampleOffset);
		EXPECT_TRUE(sink.events[2u * repeat + 1u].IsNoteOff());
	}
	EXPECT_EQ(800u, sink.events[0].sampleOffset);
	EXPECT_EQ(123u, sink.events[0].data2);
	EXPECT_EQ(MidiEvent::ExactTiming, sink.events[0].flags);
}

TEST(MidiLoopSeam, FullFlushesClearContinuation)
{
	for (unsigned int path = 0u; path < 6u; ++path)
	{
		MidiLoop loop;
		const auto attack = MidiEvent::MakeNoteOn(10u, 0, 60, 100);
		loop.ReplaceRecordedEvents(&attack, 1u, 1000u);
		MidiLoopCapturingSink sink;
		loop.ReadBlock(0u, 1000u, sink);
		ASSERT_EQ(1u, sink.events.size());
		sink.Clear();
		if (path == 0u) loop.FlushPlaybackHeldNotes(1000u, sink);
		if (path == 1u) { loop.RequestHeldFlush(); loop.ReadBlock(1000u, 1u, sink); }
		if (path == 2u) { loop.Reset(); loop.ReadBlock(1000u, 1u, sink); }
		if (path == 3u) { loop.ReplaceRecordedEvents(nullptr, 0u, 1000u); loop.ReadBlock(1000u, 1u, sink); }
		if (path == 4u) { MidiQuantisationSettings settings; settings.Enabled = true; settings.GrainSamps = 40u;
			ASSERT_TRUE(loop.SetQuantisation(settings)); loop.ReadBlock(1000u, 1u, sink); }
		if (path == 5u) { MidiLoop::EditState state; ASSERT_TRUE(loop.SnapshotForEdit(state));
			state.Events[0].data2 = 99u; ASSERT_TRUE(loop.PublishEdit(state)); loop.ReadBlock(1000u, 1u, sink); }
		ASSERT_EQ(1u, sink.events.size());
		EXPECT_TRUE(sink.events[0].IsNoteOff());
		EXPECT_TRUE(loop.HeldNotes().none());
		if (path == 2u || path == 3u) loop.ReplaceRecordedEvents(&attack, 1u, 1000u);
		sink.Clear();
		loop.ReadBlock(1001u, 20u, sink);
		ASSERT_EQ(1u, sink.events.size());
		EXPECT_TRUE(sink.events[0].IsNoteOn());
	}
}

TEST(MidiLoopSeam, SeamReleasesPairedAndIsolatedUnmatchedHeldSlots)
{
	for (unsigned int block : { 1500u, 1000u })
	{
		MidiLoop loop;
		const std::array source = { MidiEvent::MakeNoteOn(800u, 0, 60, 100),
			MidiEvent::MakeNoteOn(850u, 1, 60, 90), MidiEvent::MakeNoteOff(1100u, 1, 60) };
		loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		MidiLoopCapturingSink sink;
		loop.ReadBlock(0u, block, sink);
		if (block == 1000u) loop.ReadBlock(1000u, 500u, sink);
		ASSERT_EQ(4u, sink.events.size());
		EXPECT_TRUE(sink.events[2].IsNoteOff());
		EXPECT_EQ(1000u, sink.events[2].sampleOffset);
		EXPECT_EQ(0u, sink.events[2].Channel());
		EXPECT_TRUE(sink.events[3].IsNoteOff());
		EXPECT_EQ(1u, sink.events[3].Channel());
		EXPECT_FALSE(loop.HeldNotes().test(MidiLoop::NoteSlot(0, 60)));
		EXPECT_FALSE(loop.HeldNotes().test(MidiLoop::NoteSlot(1, 60)));
	}
}

TEST(MidiLoopSeam, RecordingAndOverdubCompletionPublishUnmatchedClassification)
{
	for (bool overdub : { false, true })
	for (bool quantised : { false, true })
	{
		MidiLoop loop(static_cast<float>(constants::DefaultSampleRate), 0u); // Exercise legacy exact-seam classification.
		MidiQuantisationSettings settings;
		settings.Enabled = quantised;
		settings.GrainSamps = 100u;
		settings.Fraction = MidiQuantisationFraction::Quarter;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		loop.StartRecord();
		const std::array source = { MidiEvent::MakeNoteOn(20u, 0, 60, 80),
			MidiEvent::MakeNoteOff(120u, 0, 60), MidiEvent::MakeNoteOn(950u, 0, 60, 113) };
		for (const auto& event : source)
			ASSERT_TRUE(overdub ? loop.AppendEventForBuild(event) : loop.RecordEvent(event));
		if (overdub) loop.FinalizeOverdubBase(1000u);
		else loop.EndRecord(1000u);
		MidiLoopCapturingSink sink;
		loop.ReadBlock(0u, 2000u, sink);
		ASSERT_EQ(7u, sink.events.size());
		const auto head = quantised ? 25u : 20u;
		const auto release = head + 100u;
		EXPECT_EQ(head, sink.events[0].sampleOffset);
		EXPECT_EQ(release, sink.events[1].sampleOffset);
		EXPECT_EQ(950u, sink.events[2].sampleOffset);
		EXPECT_EQ(113u, sink.events[2].data2);
		EXPECT_TRUE(sink.events[3].IsNoteOff());
		EXPECT_EQ(1000u, sink.events[3].sampleOffset);
		EXPECT_EQ(1000u + head, sink.events[4].sampleOffset);
		EXPECT_EQ(1000u + release, sink.events[5].sampleOffset);
		EXPECT_EQ(1950u, sink.events[6].sampleOffset);
		EXPECT_TRUE(loop.HeldNotes().test(MidiLoop::NoteSlot(0u, 60u)));
	}
}

TEST(MidiLoopSeam, NonemptyReplacementFlushesContinuationAndPublishesNewPairing)
{
	MidiLoop loop;
	const auto oldAttack = MidiEvent::MakeNoteOn(950u, 0u, 60u, 113u);
	loop.ReplaceRecordedEvents(&oldAttack, 1u, 1000u);
	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 1000u, sink);
	ASSERT_EQ(1u, sink.events.size());
	EXPECT_TRUE(loop.HeldNotes().test(MidiLoop::NoteSlot(0u, 60u)));

	const std::array replacement = { MidiEvent::MakeNoteOn(20u, 0u, 60u, 80u),
		MidiEvent::MakeNoteOff(100u, 0u, 60u) };
	loop.ReplaceRecordedEvents(replacement.data(), replacement.size(), 1000u);
	sink.Clear();
	loop.ReadBlock(1000u, 1200u, sink);
	ASSERT_EQ(5u, sink.events.size());
	EXPECT_TRUE(sink.events[0].IsNoteOff());
	EXPECT_EQ(1000u, sink.events[0].sampleOffset);
	EXPECT_TRUE(sink.events[1].IsNoteOn());
	EXPECT_EQ(1020u, sink.events[1].sampleOffset);
	EXPECT_EQ(80u, sink.events[1].data2);
	EXPECT_EQ(1100u, sink.events[2].sampleOffset);
	EXPECT_EQ(2020u, sink.events[3].sampleOffset);
	EXPECT_EQ(2100u, sink.events[4].sampleOffset);
	EXPECT_TRUE(loop.HeldNotes().none());
}

TEST(MidiLoopSeam, PaintedWrappedCellReleasesAtDisplayedEndWithoutSeamRetrigger)
{
	for (const bool remote : { false, true })
	for (const auto length : { 400u, 403u })
	for (const auto blockSize : { 1u, 17u, 1000u })
	{
		MidiLoop loop;
		loop.ReplaceRecordedEvents(nullptr, 0u, length);
		MidiQuantisationSettings settings;
		settings.Enabled = true;
		settings.GrainSamps = 100u;
		settings.Fraction = MidiQuantisationFraction::Quarter;
		if (remote)
		{
			settings.RemoteIntervalSamps = 100u;
			settings.RemoteBpi = 1u;
		}
		ASSERT_TRUE(loop.SetQuantisation(settings, 13u));
		MidiLoop::EditState edit;
		ASSERT_TRUE(loop.SnapshotForEdit(edit));
		midi::MidiGridGesture gesture;
		ASSERT_TRUE(gesture.Begin(edit, { length - 1u, 60u }, 0u));
		ASSERT_EQ(1u, gesture.Preview().size());
		const auto start = gesture.Preview()[0].Start;
		const auto end = gesture.Preview()[0].End;
		ASSERT_GT(end, length);
		ASSERT_TRUE(loop.PublishEdit(gesture.Working()));
		MidiLoopCapturingSink sink;
		for (auto sample = 0u; sample < 3u * length; sample += blockSize)
			loop.ReadBlock(sample, std::min(blockSize, 3u * length - sample), sink);
				// The first circular release has no voice; each later release ends its
		// own tail before the next repeat's attack.
		ASSERT_EQ(5u, sink.events.size());
		EXPECT_TRUE(sink.events[0].IsNoteOn());
		EXPECT_EQ(start,sink.events[0].sampleOffset);
		for (auto repeat = 1u; repeat < 3u; ++repeat)
		{
			EXPECT_TRUE(sink.events[2u * repeat - 1u].IsNoteOff());
			EXPECT_EQ(repeat * length + end - length, sink.events[2u * repeat - 1u].sampleOffset);
			EXPECT_TRUE(sink.events[2u * repeat].IsNoteOn());
			EXPECT_EQ(repeat * length + start, sink.events[2u * repeat].sampleOffset);
		}
	}
}

TEST(MidiLoopSeam, PaintedWrappedCellMergesRecordedHeadAndKeepsItsRelease)
{
	MidiLoop loop;
	const std::array recorded = { MidiEvent::MakeNoteOn(0u, 0u, 60u, 80u),
		MidiEvent::MakeNoteOff(12u, 0u, 60u) };
	loop.ReplaceRecordedEvents(recorded.data(), recorded.size(), 400u);
	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.GrainSamps = 100u;
	settings.Fraction = MidiQuantisationFraction::Quarter;
	ASSERT_TRUE(loop.SetQuantisation(settings, 13u));
	MidiLoop::EditState edit;
	ASSERT_TRUE(loop.SnapshotForEdit(edit));
	midi::MidiGridGesture gesture;
	ASSERT_TRUE(gesture.Begin(edit, { 399u, 60u }, 0u));
	ASSERT_TRUE(loop.PublishEdit(gesture.Working()));
	// Keep the captured head at its physical time. The painted circular
	// endpoints must remain exact when quantisation is toggled off too.
	settings.Enabled = false;
	ASSERT_TRUE(loop.SetQuantisation(settings, 13u));
	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 1200u, sink);
	ASSERT_EQ(7u, sink.events.size());
	const std::array times = { 0u, 12u, 387u, 412u, 787u, 812u, 1187u };
	for (std::size_t i = 0u; i < times.size(); ++i)
	{
		EXPECT_EQ(times[i], sink.events[i].sampleOffset);
		EXPECT_EQ(i % 2u == 0u, sink.events[i].IsNoteOn());
	}
}

TEST(MidiLoopSeam, EditedNoteEndingAtSeamDoesNotMergeNonoverlappingHead)
{
	MidiLoop loop;
	const std::array paired = { MidiEvent::MakeNoteOn(20u, 0u, 60u, 80u),
		MidiEvent::MakeNoteOff(100u, 0u, 60u) };
	loop.ReplaceRecordedEvents(paired.data(), paired.size(), 1000u);
	MidiLoop::EditState edit;
	ASSERT_TRUE(loop.SnapshotForEdit(edit));
	ASSERT_TRUE(midi::MidiEditOperations::Create(edit, 950u, 50u, 0u, 60u, 113u));
	ASSERT_EQ(3u, edit.EventCount); // A seam-ending editor note has no source NoteOff.
	ASSERT_TRUE(loop.PublishEdit(edit));
	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 2000u, sink);
	ASSERT_EQ(7u, sink.events.size());
	const std::array times = { 20u, 100u, 950u, 1000u, 1020u, 1100u, 1950u };
	for (std::size_t i = 0u; i < times.size(); ++i)
		EXPECT_EQ(times[i], sink.events[i].sampleOffset);
	EXPECT_EQ(113u, sink.events[2].data2);
	EXPECT_TRUE(loop.HeldNotes().test(MidiLoop::NoteSlot(0u, 60u)));
}

TEST(LoopTakeMidiPlayback, MutingAndCancellationFullyReleaseUnmatchedContinuation)
{
	for (bool cancel : { false, true })
	{
		auto take = MakeLoopTake(cancel ? "cancel-continuation" : "mute-continuation");
		take->Record({}, "station", { 0u }, { "" });
		take->Play(0u, 1000u, 0u);
		const auto loop = take->GetMidiLoops().at(0u);
		const auto unmatched = MidiEvent::MakeNoteOn(10u, 0u, 60u, 113u);
		loop->ReplaceRecordedEvents(&unmatched, 1u, 1000u);
		MidiLoopCapturingOutputSink sink;
		ASSERT_EQ(1u, take->ReadMidiBlock(0u, 1000u, sink));
		ASSERT_EQ(1u, sink.events.size());
		EXPECT_TRUE(sink.events[0].event.IsNoteOn());
		EXPECT_EQ(10u, sink.events[0].event.sampleOffset);
		EXPECT_TRUE(loop->HeldNotes().test(MidiLoop::NoteSlot(0u, 60u)));

		if (cancel) take->CancelCapture();
		else take->Mute();
		sink.events.clear();
		ASSERT_EQ(1u, take->ReadMidiBlock(1000u, 64u, sink));
		ASSERT_EQ(1u, sink.events.size());
		EXPECT_TRUE(sink.events[0].event.IsNoteOff());
		EXPECT_EQ(1000u, sink.events[0].event.sampleOffset);
		EXPECT_TRUE(loop->HeldNotes().none());

		if (!cancel) take->UnMute();
		sink.events.clear();
		ASSERT_EQ(1u, take->ReadMidiBlock(1100u, 64u, sink));
		if (cancel) EXPECT_TRUE(sink.events.empty());
		else
		{
			ASSERT_EQ(1u, sink.events.size());
			EXPECT_TRUE(sink.events[0].event.IsNoteOn());
			EXPECT_EQ(1110u, sink.events[0].event.sampleOffset);
			EXPECT_EQ(113u, sink.events[0].event.data2);
		}
	}
}

TEST(MidiLoopSeam, ScaledZeroAttackDoesNotStartContinuation)
{
	for (float level : { 0.0f, 0.001f })
	{
		MidiLoop loop;
		const auto attack = MidiEvent::MakeNoteOn(10u, 0u, 60u, 100u);
		loop.ReplaceRecordedEvents(&attack, 1u, 1000u);
		MidiLoopCapturingOutputSink output;
		midi::MidiIndexedOutputSink quiet(output, 0u, 0u, 0u, level);
		loop.ReadBlock(0u, 1000u, quiet);
		EXPECT_TRUE(output.events.empty());
		EXPECT_TRUE(loop.HeldNotes().none());

		midi::MidiIndexedOutputSink audible(output, 0u, 1000u, 1000u, 1.0f);
		loop.ReadBlock(1000u, 1000u, audible);
		ASSERT_EQ(1u, output.events.size());
		EXPECT_EQ(1010u, output.events[0].event.sampleOffset);
		EXPECT_EQ(100u, output.events[0].event.data2);
		EXPECT_TRUE(loop.HeldNotes().test(MidiLoop::NoteSlot(0u, 60u)));
	}
}

TEST(MidiLoopRelocation, ChasesPairedNotesAtDestinationWithoutDuplicatingEndpoints)
{
	for (unsigned int block : { 1u, 40u })
	{
		MidiLoop loop;
		const std::array source = { MidiEvent::MakeNoteOn(20u, 0u, 60u, 80u),
			MidiEvent::MakeNoteOff(100u, 0u, 60u) };
		loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		MidiLoopCapturingSink sink;
		loop.RequestRelocationChase();
		loop.ReadBlock(1050u, block, sink);
		ASSERT_EQ(1u, sink.events.size());
		EXPECT_TRUE(sink.events[0].IsNoteOn());
		EXPECT_EQ(1050u, sink.events[0].sampleOffset);
		EXPECT_EQ(80u, sink.events[0].data2);
		EXPECT_TRUE(loop.HeldNotes().test(MidiLoop::NoteSlot(0u, 60u)));
		sink.Clear();
		loop.ReadBlock(1100u, 1u, sink);
		ASSERT_EQ(1u, sink.events.size());
		EXPECT_TRUE(sink.events[0].IsNoteOff());
		EXPECT_TRUE(loop.HeldNotes().none());
		loop.RequestRelocationChase();
		sink.Clear();
		loop.ReadBlock(2020u, 1u, sink); // Exact attack position is emitted once.
		ASSERT_EQ(1u, sink.events.size());
		EXPECT_TRUE(sink.events[0].IsNoteOn());
		EXPECT_EQ(2020u, sink.events[0].sampleOffset);
	}
}

TEST(MidiLoopRelocation, TailContinuationChasesAcrossBothSeekDirections)
{
	for (bool quantised : { false, true })
	{
		MidiLoop loop;
		MidiQuantisationSettings settings;
		settings.Enabled = quantised;
		settings.GrainSamps = 100u;
		settings.Fraction = MidiQuantisationFraction::Quarter;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		const std::array source = { MidiEvent::MakeNoteOn(0u, 0u, 60u, 80u),
			MidiEvent::MakeNoteOff(120u, 0u, 60u),
			MidiEvent::MakeNoteOn(950u, 0u, 60u, 113u) };
		loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		MidiLoopCapturingSink sink;
		loop.ReadBlock(0u, 960u, sink);
		ASSERT_EQ(3u, sink.events.size());
		EXPECT_EQ(950u, sink.events[2].sampleOffset);
		sink.Clear();
		loop.RequestRelocationChase();
		loop.ReadBlock(1050u, 100u, sink); // Forward seek into the carried tail.
		ASSERT_EQ(3u, sink.events.size());
		EXPECT_TRUE(sink.events[0].IsNoteOff());
		EXPECT_EQ(1050u, sink.events[0].sampleOffset);
		EXPECT_TRUE(sink.events[1].IsNoteOn());
		EXPECT_EQ(1050u, sink.events[1].sampleOffset);
		EXPECT_EQ(113u, sink.events[1].data2);
		EXPECT_EQ(1120u, sink.events[2].sampleOffset);
		sink.Clear();
		loop.RequestRelocationChase();
		loop.ReadBlock(1970u, 80u, sink); // Backward phase seek into the tail.
		ASSERT_EQ(1u, sink.events.size());
		EXPECT_TRUE(sink.events[0].IsNoteOn());
		EXPECT_EQ(1970u, sink.events[0].sampleOffset);
		EXPECT_EQ(113u, sink.events[0].data2);
		EXPECT_TRUE(loop.HeldNotes().test(MidiLoop::NoteSlot(0u, 60u)));
	}
}

TEST(MidiLoopRelocation, UnreleasedNoteChasesAndRetainsOriginalVelocity)
{
	MidiLoop loop;
	const auto attack = MidiEvent::MakeNoteOn(950u, 3u, 64u, 123u).WithFlags(MidiEvent::ExactTiming);
	loop.ReplaceRecordedEvents(&attack, 1u, 1000u);
	MidiLoopCapturingSink sink;
	loop.RequestRelocationChase();
	loop.ReadBlock(1100u, 1u, sink); // No isolated tail carries into the head.
	EXPECT_TRUE(sink.events.empty());
	loop.RequestRelocationChase();
	loop.ReadBlock(1970u, 1u, sink); // Seeking inside the tail still chases it.
	ASSERT_EQ(1u, sink.events.size());
	EXPECT_EQ(1970u, sink.events[0].sampleOffset);
	EXPECT_EQ(123u, sink.events[0].data2);
	EXPECT_EQ(MidiEvent::ExactTiming, sink.events[0].flags);
	EXPECT_TRUE(loop.HeldNotes().test(MidiLoop::NoteSlot(3u, 64u)));
}

TEST(LoopTakeMidiTiming, UserOffsetChasesWhileAutomaticCorrectionOnlyMovesPhase)
{
	auto take = MakeLoopTake("explicit-midi-relocation");
	take->Record({}, "station", { 0u }, { "" });
	take->Play(0u, 1000u, 0u);
	const std::array source = { MidiEvent::MakeNoteOn(20u, 0u, 60u, 80u),
		MidiEvent::MakeNoteOff(100u, 0u, 60u) };
	auto loop = take->GetMidiLoops().at(0u);
	loop->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	take->SetLocalTransportOffsetSamps(50);
	MidiLoopCapturingOutputSink sink;
	ASSERT_EQ(1u, take->ReadMidiBlock(500u, 40u, sink));
	ASSERT_EQ(1u, sink.events.size());
	EXPECT_EQ(500u, sink.events[0].event.sampleOffset);
	EXPECT_EQ(80u, sink.events[0].event.data2);
	EXPECT_TRUE(loop->HeldNotes().test(MidiLoop::NoteSlot(0u, 60u)));

	take->CaptureMappedSourceAnchors(1000);
	take->RestoreMappedSourceCoordinate(1010); // Routine mapped progress preserves the voice.
	EXPECT_EQ(60ul, take->MidiPlayIndex());
	take->ApplyAcceptedTimingCorrection(10, 1u); // Small discipline: preserve the voice.
	sink.events.clear();
	ASSERT_EQ(1u, take->ReadMidiBlock(600u, 10u, sink));
	EXPECT_TRUE(sink.events.empty());
	take->ApplyAcceptedTimingCorrection(20, 2u, true); // Explicit remote replacement.
	sink.events.clear();
	ASSERT_EQ(1u, take->ReadMidiBlock(700u, 10u, sink));
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_TRUE(sink.events[0].event.IsNoteOff());
	EXPECT_TRUE(sink.events[1].event.IsNoteOn());
	EXPECT_EQ(700u, sink.events[0].event.sampleOffset);
	EXPECT_EQ(700u, sink.events[1].event.sampleOffset);
}

TEST(MidiLoopRelocation, RejectedChasedAttackRetriesWithoutRetriggering)
{
	MidiLoop loop;
	const std::array source = { MidiEvent::MakeNoteOn(20u, 0u, 60u, 80u),
		MidiEvent::MakeNoteOff(100u, 0u, 60u) };
	loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	MidiLoopRejectingSink sink;
	sink.RejectAttacks = 1u;
	loop.RequestRelocationChase();
	loop.ReadBlock(1050u, 10u, sink);
	EXPECT_TRUE(sink.events.empty());
	EXPECT_TRUE(loop.HeldNotes().none());
	loop.ReadBlock(1060u, 10u, sink);
	ASSERT_EQ(1u, sink.events.size());
	EXPECT_EQ(1060u, sink.events[0].sampleOffset);
	EXPECT_TRUE(loop.HeldNotes().test(MidiLoop::NoteSlot(0u, 60u)));
	loop.ReadBlock(1070u, 10u, sink);
	EXPECT_EQ(1u, sink.events.size());
	loop.ReadBlock(1100u, 1u, sink);
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_TRUE(sink.events[1].IsNoteOff());
	EXPECT_TRUE(loop.HeldNotes().none());
}

TEST(MidiLoopQuantisation, PreparedMasterGridStaysInactiveUntilBoundary)
{
	MidiLoop loop;
	MidiQuantisationSettings oldGrid;
	oldGrid.Enabled = true;
	oldGrid.GrainSamps = 100u;
	oldGrid.Fraction = MidiQuantisationFraction::Quarter;
	ASSERT_TRUE(loop.SetQuantisation(oldGrid));
	const auto attack = MidiEvent::MakeNoteOn(37u, 0u, 60u, 100u);
	loop.ReplaceRecordedEvents(&attack, 1u, 1000u);
	MidiEvent event{};
	ASSERT_TRUE(loop.TryGetPlaybackEvent(0u, event));
	ASSERT_EQ(25u, event.sampleOffset);
	const auto oldRevision = loop.Revision();
	auto newGrid = oldGrid;
	newGrid.GrainSamps = 200u;
	ASSERT_TRUE(loop.PrepareQuantisation(newGrid, 0u));
	EXPECT_EQ(oldRevision, loop.Revision()); // Only the active snapshot is public before commit.
	EXPECT_TRUE(loop.PreparedQuantisationReadyAtAudioBoundary());
	ASSERT_TRUE(loop.TryGetPlaybackEvent(0u, event));
	EXPECT_EQ(25u, event.sampleOffset);
	loop.ActivatePreparedQuantisationAtAudioBoundary();
	ASSERT_TRUE(loop.TryGetPlaybackEvent(1u, event)); // Circular release at 13 precedes onset 50.
	EXPECT_EQ(50u, event.sampleOffset);
}

TEST(MidiLoopQuantisation, SourceMutationInvalidatesPreparedMasterGrid)
{
	for (unsigned int mutation = 0u; mutation < 3u; ++mutation)
	{
		MidiLoop loop;
		MidiQuantisationSettings oldGrid;
		oldGrid.Enabled = true;
		oldGrid.GrainSamps = 100u;
		oldGrid.Fraction = MidiQuantisationFraction::Quarter;
		ASSERT_TRUE(loop.SetQuantisation(oldGrid));
		const auto original = MidiEvent::MakeNoteOn(37u, 0u, 60u, 100u);
		loop.ReplaceRecordedEvents(&original, 1u, 1000u);
		auto nextGrid = oldGrid;
		nextGrid.GrainSamps = 200u;
		ASSERT_TRUE(loop.PrepareQuantisation(nextGrid, 0u));
		if (mutation == 0u)
		{
			const auto replacement = MidiEvent::MakeNoteOn(80u, 0u, 61u, 90u);
			loop.ReplaceRecordedEvents(&replacement, 1u, 1000u);
			EXPECT_FALSE(loop.PreparedQuantisationReadyAtAudioBoundary());
		}
		else if (mutation == 1u)
		{
			loop.Reset();
		}
		else
		{
			loop.StartRecord();
			ASSERT_TRUE(loop.RecordEvent(MidiEvent::MakeNoteOn(80u, 0u, 61u, 90u)));
			loop.EndRecord(1000u);
			EXPECT_FALSE(loop.PreparedQuantisationReadyAtAudioBoundary());
		}
		loop.ActivatePreparedQuantisationAtAudioBoundary();
		MidiEvent event{};
		if (mutation == 1u)
			EXPECT_FALSE(loop.TryGetPlaybackEvent(0u, event));
		else
		{
			ASSERT_TRUE(loop.TryGetPlaybackEvent(0u, event));
			EXPECT_EQ(61u, event.data1);
		}
	}
}

TEST(LoopTakeMidiTiming, MasterPromotionReplacesFirstMasterBaseGrid)
{
	auto take = MakeLoopTake();
	take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.GrainSamps = 250u;
	settings.Fraction = MidiQuantisationFraction::Whole;
	take->SetMidiQuantisation(settings);
	take->SetMidiBaseGrid(1000u, 4u);
	take->Record({}, "station", {0u});
	take->RecordMidiEvent(MidiEvent::MakeNoteOn(170u, 0u, 60u, 100u), 170u);
	take->RecordMidiEvent(MidiEvent::MakeNoteOff(200u, 0u, 60u), 200u);
	take->Play(0u, 1000u, 0u);
	ASSERT_TRUE(take->PrepareLocalMasterQuantisation(500u, 0u));
	ASSERT_TRUE(take->TryClaimPreparedMidiQuantisationAtAudioBoundary());
	take->ActivatePreparedMidiQuantisationAtAudioBoundary();
	take->ReleasePreparedMidiQuantisationClaimAtAudioBoundary();
	take->CompleteLocalMasterQuantisationOnOwner();
	EXPECT_EQ(500u, take->ResolvedMidiQuantisation().GridInterval() /
	 take->ResolvedMidiQuantisation().GridDivisions());
	auto loop = take->GetMidiLoops().at(0u);
	MidiLoopCapturingSink sink;
	loop->ReadBlock(0u,1000u,sink);
	auto on = std::find_if(sink.events.begin(),sink.events.end(),[](const auto& e){return e.IsNoteOn();});
	ASSERT_NE(on,sink.events.end());
	EXPECT_EQ(0u,on->sampleOffset);
}

TEST(MidiLoopSeam, ContinuousExactNotePreservesInteriorRetrigger)
{
	MidiLoop loop;
	const std::array events = {
	 MidiEvent::MakeNoteOn(0u,0u,36u,95u).WithFlags(MidiEvent::ExactTiming),
	 MidiEvent::MakeNoteOn(50u,0u,36u,88u), MidiEvent::MakeNoteOff(200u,0u,36u),
	 MidiEvent::MakeNoteOff(1100u,0u,36u).WithFlags(MidiEvent::ExactTiming)};
	loop.ReplaceRecordedEvents(events.data(),events.size(),1000u);
	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u,2000u,sink);
	EXPECT_EQ(2u,std::count_if(sink.events.begin(),sink.events.end(),[](const auto& e){return e.IsNoteOn() && e.data2==88u;}));
}

TEST(LoopTakeMidiTiming, CancelledPromotionAllowsLaterQuantisationUpdates)
{
	auto take = MakeLoopTake();
	take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	take->Record({}, "station", {0u});
	take->RecordMidiEvent(MidiEvent::MakeNoteOn(170u,0u,60u,100u),170u);
	take->RecordMidiEvent(MidiEvent::MakeNoteOff(200u,0u,60u),200u);
	take->Play(0u,1000u,0u);
	ASSERT_TRUE(take->PrepareLocalMasterQuantisation(500u,0u));
	take->CancelLocalMasterQuantisationOnOwner();
	EXPECT_FALSE(take->GetMidiLoops()[0]->PreparedQuantisationReadyAtAudioBoundary());
	MidiQuantisationSettings settings;
	settings.Enabled = true;
	settings.GrainSamps = 100u;
	settings.Fraction = MidiQuantisationFraction::Whole;
	take->SetMidiQuantisation(settings);
	actions::JobAction update;
	update.JobActionType=actions::JobAction::JOB_UPDATEMIDIQUANTISATION;
	update.MidiLoops=take->GetMidiLoops();
	take->OnAction(update);
	EXPECT_TRUE(take->GetMidiLoops()[0]->IsQuantisationActive());
	EXPECT_EQ(100u,take->GetMidiLoops()[0]->Quantisation().GrainSamps);
}

TEST(MidiLoopSeam, DistinctLongSameRepeatAttacksSurvive)
{
	for (const auto blockSize : { 64u, 1000u, 2000u })
	for (const bool republish : { false, true })
	{
	MidiLoop loop;
	const std::array source = {
		MidiEvent::MakeNoteOn(0u, 0u, 36u, 95u).WithFlags(MidiEvent::ExactTiming),
		MidiEvent::MakeNoteOn(50u, 0u, 36u, 88u),
		MidiEvent::MakeNoteOff(1100u, 0u, 36u).WithFlags(MidiEvent::ExactTiming),
		MidiEvent::MakeNoteOff(1200u, 0u, 36u) };
	loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	MidiLoopCapturingSink sink;
	for (unsigned int at = 0u; at < 2000u; at += blockSize)
		loop.ReadBlock(at, (std::min)(blockSize, 2000u - at), sink);
	EXPECT_EQ(2u, std::count_if(sink.events.begin(), sink.events.end(),
		[](const auto& event) { return event.IsNoteOn() && event.data2 == 88u; }));
	sink.Clear();
	if (republish) loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	loop.RequestRelocationChase();
	loop.ReadBlock(2025u, 50u, sink);
	EXPECT_EQ(1u, std::count_if(sink.events.begin(), sink.events.end(),
		[](const auto& event) { return event.IsNoteOn() && event.data2 == 88u; }));
	}
}

TEST(MidiLoopPlayback, RejectedReleasePreservesItsVelocity)
{
	class RejectFirstReleaseSink : public MidiLoopCapturingSink
	{
	public:
		bool RejectRelease = true;
		bool TryOnEvent(const MidiEvent& event) noexcept override
		{
			if (event.IsNoteOff() && RejectRelease)
			{
				RejectRelease = false;
				return false;
			}
			OnEvent(event);
			return true;
		}
	};
	for (const auto releaseSample : { 10u, 999u })
	{
	MidiLoop loop;
	const std::array source = { MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u),
		MidiEvent::MakeNoteOff(releaseSample, 0u, 60u, 23u) };
	loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	RejectFirstReleaseSink sink;
	loop.ReadBlock(0u, releaseSample + 1u, sink);
	loop.ReadBlock(releaseSample + 1u, 10u, sink);
	const auto release = std::find_if(sink.events.begin(), sink.events.end(),
		[](const auto& event) { return event.IsNoteOff(); });
	ASSERT_NE(sink.events.end(), release);
	EXPECT_EQ(23u, release->data2);
	}
}

TEST(MidiLoopSeam, TrimmedIsolatedNoteEndsAtSeamAndRetriggers)
{
	for (const bool quantised : { false, true })
	for (const auto blockSize : { 1u, 17u, 1000u, 3000u })
	{
		MidiLoop loop;
		const std::array source = { MidiEvent::MakeNoteOn(750u, 0u, 60u, 100u),
			MidiEvent::MakeNoteOff(900u, 0u, 60u) };
		loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		MidiQuantisationSettings settings;
		settings.Enabled = quantised;
		settings.GrainSamps = 100u;
		settings.Fraction = MidiQuantisationFraction::Quarter;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		MidiLoop::EditState edit;
		ASSERT_TRUE(loop.SnapshotForEdit(edit));
		ASSERT_TRUE(midi::MidiEditOperations::MoveOrTrim(edit, 0u, 750u, 1000u, 60u));
		ASSERT_TRUE(loop.PublishEdit(edit));
		MidiLoopCapturingSink sink;
		for (unsigned int cursor = 0u; cursor < 3001u; cursor += blockSize)
			loop.ReadBlock(cursor, std::min(blockSize, 3001u - cursor), sink);
		ASSERT_EQ(6u, sink.events.size());
		for (unsigned int repeat = 0u; repeat < 3u; ++repeat)
		{
			EXPECT_TRUE(sink.events[2u * repeat].IsNoteOn());
			EXPECT_EQ(750u + repeat * 1000u, sink.events[2u * repeat].sampleOffset);
			EXPECT_TRUE(sink.events[2u * repeat + 1u].IsNoteOff());
			EXPECT_EQ((repeat + 1u) * 1000u, sink.events[2u * repeat + 1u].sampleOffset);
		}
		EXPECT_TRUE(loop.HeldNotes().none());
	}
}

TEST(MidiLoopSeam, NonzeroHeadMergesOnlyWhenTailReachesIt)
{
	for (const bool quantised : { false, true })
	for (const bool overlaps : { false, true })
	for (const auto window : {0u, 200u})
	for (const auto blockSize : { 1u, 73u, 2000u })
	{
		MidiLoop loop(1000.0f, window); // One sample per ms makes the finite-tail case explicit.
		MidiQuantisationSettings settings;
		settings.Enabled = quantised;
		settings.GrainSamps = 100u;
		settings.Fraction = MidiQuantisationFraction::Quarter;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		const std::array source = { MidiEvent::MakeNoteOn(20u, 0u, 36u, 95u),
			MidiEvent::MakeNoteOff(120u, 0u, 36u),
			MidiEvent::MakeNoteOn(900u, 0u, 36u, 88u),
			MidiEvent::MakeNoteOff(overlaps ? 1030u : 1010u, 0u, 36u) };
		loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		MidiLoopCapturingSink sink;
		for (unsigned int cursor = 0u; cursor < 2000u; cursor += blockSize)
			loop.ReadBlock(cursor, std::min(blockSize, 2000u - cursor), sink);
		EXPECT_EQ(overlaps ? 3u : 4u, std::count_if(sink.events.begin(), sink.events.end(),
			[](const auto& event) { return event.IsNoteOn(); }));
		EXPECT_EQ(overlaps ? 1u : 2u, std::count_if(sink.events.begin(), sink.events.end(),
			[](const auto& event) { return event.IsNoteOn() && event.data2 == 95u; }));
		if (!overlaps)
		{
			// A real finite release cannot use held-tail proximity. Its
			// unmerged capture suffix stops at the seam, with either window.
			EXPECT_EQ(1u, std::count_if(sink.events.begin(), sink.events.end(),
				[](const auto& event) { return event.IsNoteOff() && event.sampleOffset == 1000u; }));
			EXPECT_EQ(0u, std::count_if(sink.events.begin(), sink.events.end(),
				[](const auto& event) { return event.IsNoteOff() && event.sampleOffset == 1010u; }));
		}
	}
}

TEST(LoopTakeMidiTiming, NoteHeldThroughoutCaptureHasExplicitFullLoopEndpoints)
{
	for (const bool quantised : { false, true })
	for (const auto rotation : { -20ll, 0ll, 20ll })
	for (const bool triggerCapture : { false, true })
	for (const bool lateRelease : {false,true})
	{
		SCOPED_TRACE(::testing::Message() << "quantised=" << quantised
			<< " rotation=" << rotation << " trigger=" << triggerCapture);
		auto take = MakeLoopTake();
		take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
		MidiQuantisationSettings settings;
		settings.Enabled = quantised;
		take->SetMidiQuantisation(settings);
		constexpr auto trigger = 10000u;
		constexpr auto length = 1000u;
		if (triggerCapture)
			take->ConfigureTriggerCapture({trigger, rotation, 2000u, 0u, 0u});
		midi::MidiNoteSnapshot held;
		held.Set(0u, 60u, 93u);
		take->Record({}, "station", {0u}, {"Keys"}, {{"Keys", held}}, 0u, trigger);
		if (lateRelease) take->RecordMidiEvent(MidiEvent::MakeNoteOff(0u,0u,60u),trigger+length+5u);
		take->SetMidiBaseGrid(length, 4u);
		take->Play(0u, length, 0u);
		if (triggerCapture) take->CompleteMidiIngressPump(trigger + 2u * length);
		auto loop = take->GetMidiLoops().at(0u);
		MidiLoop::ExportState saved;
		ASSERT_TRUE(loop->SnapshotForExport(saved));
		ASSERT_EQ(2u, saved.EventCount);
		EXPECT_TRUE(saved.Events[0].IsNoteOn());
		EXPECT_EQ(0u, saved.Events[0].sampleOffset);
		EXPECT_EQ(93u, saved.Events[0].data2);
		EXPECT_TRUE(saved.Events[1].IsNoteOff());
		EXPECT_EQ(length - 1u, saved.Events[1].sampleOffset);
		MidiLoopCapturingSink sink;
		loop->ReadBlock(0u, 3u * length, sink);
		ASSERT_EQ(6u, sink.events.size());
		for (unsigned int repeat = 0u; repeat < 3u; ++repeat)
		{
			EXPECT_TRUE(sink.events[2u * repeat].IsNoteOn());
			EXPECT_EQ(repeat * length, sink.events[2u * repeat].sampleOffset);
			EXPECT_TRUE(sink.events[2u * repeat + 1u].IsNoteOff());
			EXPECT_EQ((repeat + 1u) * length - 1u, sink.events[2u * repeat + 1u].sampleOffset);
		}
		EXPECT_TRUE(loop->HeldNotes().none());
	}
}

TEST(MidiLoopSeam, DefaultWindowIncludes200MillisecondsAndRejectsLaterHeads)
{
	EXPECT_EQ(200u, io::UserConfig{}.Loop.MidiSeamMergeWindowMs);
	for (const auto head : {199u, 200u, 201u})
	for (const bool synthetic : {false, true})
	{
		MidiLoop loop(1000.0f);
		std::vector<MidiEvent> source = {MidiEvent::MakeNoteOn(head, 0u, 60u, 91u),
			MidiEvent::MakeNoteOff(600u, 0u, 60u), MidiEvent::MakeNoteOn(900u, 0u, 60u, 88u)};
		if (synthetic) source.push_back(MidiEvent::MakeNoteOff(999u, 0u, 60u).WithFlags(MidiEvent::BoundaryHeld));
		loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		MidiLoopCapturingSink sink;
		loop.ReadBlock(0u, 3000u, sink);
		EXPECT_EQ(head <= 200u ? 1u : 3u, std::count_if(sink.events.begin(), sink.events.end(),
			[](const auto& event) { return event.IsNoteOn() && event.data2 == 91u; }));
	}
}

TEST(MidiLoopSeam, LargerWindowSurvivesConstructionAndRateRefresh)
{
	MidiLoop loop(1000.0f, 500u);
	const std::array source = {MidiEvent::MakeNoteOn(500u, 0u, 60u, 91u),
		MidiEvent::MakeNoteOff(600u, 0u, 60u), MidiEvent::MakeNoteOn(900u, 0u, 60u, 88u)};
	loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 3000u, sink);
	EXPECT_EQ(1u, std::count_if(sink.events.begin(), sink.events.end(),
		[](const auto& event) { return event.IsNoteOn() && event.data2 == 91u; }));
	loop.SetSampleRate(2000.0f);
	MidiLoop::EditState edit;
	ASSERT_TRUE(loop.SnapshotForEdit(edit));
	EXPECT_EQ(1000u, edit.SeamMergeWindowSamps);
	loop.SetSampleRate(48000.0f, (std::numeric_limits<unsigned int>::max)());
	ASSERT_TRUE(loop.SnapshotForEdit(edit));
	EXPECT_EQ((std::numeric_limits<std::uint32_t>::max)(), edit.SeamMergeWindowSamps);
}

TEST(MidiLoopSeam, SlightlyLateHeadSuppressesOnlyItsBoundaryDuplicate)
{
	for (const bool quantised : {false, true})
	for (const bool synthetic : {false, true})
	for (const auto head : {0u, 29u, 30u, 31u})
	for (const auto block : {1u, 73u, 3000u})
	{
		SCOPED_TRACE(::testing::Message() << quantised << ":" << synthetic << ":" << head << ":" << block);
		MidiLoop loop;
		loop.SetSampleRate(1000.0f, 30u);
		MidiQuantisationSettings settings;
		settings.Enabled = quantised;
		settings.GrainSamps = 4u;
		settings.Fraction = MidiQuantisationFraction::Quarter;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		std::vector<MidiEvent> source = {MidiEvent::MakeNoteOn(head,0u,36u,95u),
			MidiEvent::MakeNoteOff(100u,0u,36u), MidiEvent::MakeNoteOn(500u,0u,36u,77u),
			MidiEvent::MakeNoteOff(600u,0u,36u), MidiEvent::MakeNoteOn(900u,0u,36u,88u)};
		if (synthetic) source.push_back(MidiEvent::MakeNoteOff(999u,0u,36u).WithFlags(4u));
		loop.ReplaceRecordedEvents(source.data(),source.size(),1000u);
		MidiLoopCapturingSink sink;
		for (auto at=0u; at<3000u; at+=block) loop.ReadBlock(at,std::min(block,3000u-at),sink);
		EXPECT_EQ(head<=30u ? 1u : 3u, std::count_if(sink.events.begin(),sink.events.end(),
			[](const auto& e){return e.IsNoteOn() && e.data2==95u;}));
		EXPECT_EQ(3u,std::count_if(sink.events.begin(),sink.events.end(),
			[](const auto& e){return e.IsNoteOn() && e.data2==77u;}));
		EXPECT_EQ(1u,std::count_if(sink.events.begin(),sink.events.end(),
			[](const auto& e){return e.IsNoteOff() && e.sampleOffset==1100u;}));
	}
}

TEST(MidiLoopSeam, QuantisedLateNoteKeepsItsOwnShortDuration)
{
	for (const bool orphan : {false,true})
	for (const auto orphanAt : {10u,200u})
	{
		MidiLoop loop;
		MidiQuantisationSettings settings;
		settings.Enabled=true; settings.GrainSamps=1000u; settings.Fraction=MidiQuantisationFraction::Quarter;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		std::vector<MidiEvent> source;
		if(orphan) source.push_back(MidiEvent::MakeNoteOff(orphanAt,0u,60u));
		source.push_back(MidiEvent::MakeNoteOn(980u,0u,60u,100u));
		if(!orphan) source.push_back(MidiEvent::MakeNoteOff(990u,0u,60u));
		loop.ReplaceRecordedEvents(source.data(),source.size(),1000u);
		MidiLoopCapturingSink sink;
		loop.ReadBlock(0u,1000u,sink);
		ASSERT_GE(sink.events.size(),2u);
		EXPECT_TRUE(sink.events[0].IsNoteOn()); EXPECT_EQ(0u,sink.events[0].sampleOffset);
		EXPECT_TRUE(sink.events[1].IsNoteOff()); EXPECT_EQ(orphan?20u:10u,sink.events[1].sampleOffset);
		MidiLoop::EditState edit; ASSERT_TRUE(loop.SnapshotForEdit(edit));
		const auto targets=midi::MidiGridTargets::Build(edit);
		ASSERT_EQ(1u,targets.Notes.size());
		EXPECT_EQ(0u,targets.Notes[0].Start); EXPECT_EQ(orphan?20u:10u,targets.Notes[0].End);
	}
}

TEST(MidiLoopSeam, ProximityRequiresPhysicalHoldAndCompatibleRealHead)
{
	for (const auto window : {0u,30u})
	for (const bool realRelease : {false,true})
	for (const bool wrongChannel : {false,true})
	{
		MidiLoop loop(1000.0f, window);
		const std::array source={MidiEvent::MakeNoteOn(20u,wrongChannel?1u:0u,60u,91u),
			MidiEvent::MakeNoteOff(100u,wrongChannel?1u:0u,60u),
			MidiEvent::MakeNoteOn(900u,0u,60u,88u),
			MidiEvent::MakeNoteOff(999u,0u,60u).WithFlags(realRelease?0u:MidiEvent::BoundaryHeld)};
		loop.ReplaceRecordedEvents(source.data(),source.size(),1000u);
		MidiLoopCapturingSink sink; loop.ReadBlock(0u,2000u,sink);
		const bool match=window && !realRelease && !wrongChannel;
		EXPECT_EQ(match?1u:2u,std::count_if(sink.events.begin(),sink.events.end(),
			[](const auto& e){return e.IsNoteOn() && e.data2==91u;}));
	}
}

TEST(MidiLoopSeam, WindowChangeAndSampleRateRebuildExistingPlayback)
{
	MidiLoop loop(1000.0f, 0u);
	const std::array source={MidiEvent::MakeNoteOn(31u,0u,60u,91u),MidiEvent::MakeNoteOff(100u,0u,60u),
		MidiEvent::MakeNoteOn(900u,0u,60u,88u)};
	loop.ReplaceRecordedEvents(source.data(),source.size(),1000u);
	MidiLoopCapturingSink sink; loop.ReadBlock(0u,950u,sink);
	loop.SetSampleRate(2000.0f, 30u);
	loop.ReadBlock(950u,1050u,sink);
	EXPECT_EQ(1u,std::count_if(sink.events.begin(),sink.events.end(),
		[](const auto& e){return e.IsNoteOn() && e.sampleOffset==1031u;})); // Rebuild flushes and starts a new lifecycle.
	EXPECT_TRUE(std::any_of(sink.events.begin(),sink.events.end(),
		[](const auto& e){return e.IsNoteOff() && e.sampleOffset==950u;}));
	MidiLoop::EditState edit; ASSERT_TRUE(loop.SnapshotForEdit(edit)); EXPECT_EQ(60u,edit.SeamMergeWindowSamps);
}

TEST(MidiLoopSeam, NativeRestoreKeepsFullLoopAndBoundaryHeldLifetimes)
{
	for (const bool full : {false,true})
	{
		MidiLoop original; original.SetSampleRate(1000.0f);
		std::vector<MidiEvent> source;
		if (full) source={MidiEvent::MakeNoteOn(0u,0u,60u,91u).WithFlags(MidiEvent::ExactTiming),
			MidiEvent::MakeNoteOff(999u,0u,60u).WithFlags(MidiEvent::ExactTiming)};
		else source={MidiEvent::MakeNoteOn(20u,0u,60u,91u),MidiEvent::MakeNoteOff(100u,0u,60u),
			MidiEvent::MakeNoteOn(900u,0u,60u,88u),MidiEvent::MakeNoteOff(999u,0u,60u).WithFlags(MidiEvent::BoundaryHeld)};
		original.ReplaceRecordedEvents(source.data(),source.size(),1000u);
		MidiLoop::ExportState saved; ASSERT_TRUE(original.SnapshotForExport(saved));
		io::NativeMidiSidecar::Stream asset; asset.LogicalLength=1000u;
		for (std::size_t i=0;i<saved.EventCount;++i)
		{
			const auto& e=saved.Events[i]; asset.Events.push_back({e.sampleOffset,e.status,e.data1,e.data2,e.flags});
		}
		std::stringstream bytes; ASSERT_TRUE(io::NativeMidiSidecar::ToStream(asset,bytes));
		const auto loaded=io::NativeMidiSidecar::FromStream(bytes); ASSERT_TRUE(loaded);
		for (std::size_t i=0;i<saved.EventCount;++i)
		{
			const auto& e=loaded->Events[i]; saved.Events[i]={e.SampleOffset,e.Status,e.Data1,e.Data2,e.Flags};
		}
		MidiLoop restored; restored.SetSampleRate(1000.0f); ASSERT_TRUE(restored.RestoreFromExport(saved));
		MidiLoopCapturingSink before,after;
		original.ReadBlock(0u,3000u,before); restored.ReadBlock(0u,3000u,after);
		ASSERT_EQ(before.events.size(),after.events.size());
		for (std::size_t i=0;i<before.events.size();++i)
		{
			EXPECT_EQ(before.events[i].sampleOffset,after.events[i].sampleOffset);
			EXPECT_EQ(before.events[i].status,after.events[i].status);
		}
		EXPECT_EQ(full?3u:1u,std::count_if(after.events.begin(),after.events.end(),
			[](const auto& e){return e.IsNoteOn() && e.data2==91u;}));
	}
}

TEST(MidiLoopSeam, GridChangesReleaseSoundingContinuationBeforeNewProjection)
{
	for (const bool enabled : {false,true})
	{
		MidiLoop loop; loop.SetSampleRate(1000.0f);
		const std::array source={MidiEvent::MakeNoteOn(20u,0u,60u,91u),MidiEvent::MakeNoteOff(100u,0u,60u),
			MidiEvent::MakeNoteOn(900u,0u,60u,88u),MidiEvent::MakeNoteOff(999u,0u,60u).WithFlags(MidiEvent::BoundaryHeld)};
		loop.ReplaceRecordedEvents(source.data(),source.size(),1000u);
		MidiLoopCapturingSink sink; loop.ReadBlock(0u,950u,sink);
		MidiQuantisationSettings grid; grid.Enabled=enabled; grid.GrainSamps=4u;
		ASSERT_TRUE(loop.SetQuantisation(grid)); loop.ReadBlock(950u,1151u,sink);
		EXPECT_TRUE(loop.HeldNotes().none());
		EXPECT_EQ(1u,std::count_if(sink.events.begin(),sink.events.end(),
			[](const auto& e){return e.IsNoteOff() && e.sampleOffset==950u;}));
		EXPECT_EQ(std::count_if(sink.events.begin(),sink.events.end(),[](const auto& e){return e.IsNoteOn();}),
			std::count_if(sink.events.begin(),sink.events.end(),[](const auto& e){return e.IsNoteOff();}));
	}
}

TEST(LoopTakeMidiTiming, NewStreamsResolveSeamWindowAtActiveRate)
{
	auto take=MakeLoopTake(); take->SetSampleRate(48000.0f, 30u);
	take->Record({},"station",{0u});
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u,0u,60u,100u),0u));
	take->Play(0u,10000u,0u);
	MidiLoop::EditState edit; ASSERT_TRUE(take->GetMidiLoops()[0]->SnapshotForEdit(edit));
	EXPECT_EQ(1440u,edit.SeamMergeWindowSamps);
	take->SetSampleRate(48000.0f, 0u); ASSERT_TRUE(take->GetMidiLoops()[0]->SnapshotForEdit(edit));
	EXPECT_EQ(0u,edit.SeamMergeWindowSamps);
}

TEST(LoopTakeMidiTiming, AdoptedAndNewTakesInheritPlaybackFormatAndRetainWindowOnRateChange)
{
	auto station = MakeStation();
	station->SetSampleRate(48000.0f, 500u);
	auto adopted = MakeLoopTake("adopted");
	adopted->Record({}, "station", {0u});
	ASSERT_TRUE(adopted->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), 0u));
	adopted->Play(0u, 10000u, 0u);
	LoopTake::MidiExportState saved;
	ASSERT_TRUE(adopted->SnapshotMidiForExport(saved));
	auto restored = MakeLoopTake("restored");
	ASSERT_TRUE(restored->RestoreMidiFromExport(saved));
	station->AddTake(adopted);
	station->AddTake(restored);
	auto fresh = station->AddTake();
	fresh->Record({}, "station", {0u});
	ASSERT_TRUE(fresh->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), 0u));
	fresh->Play(0u, 10000u, 0u);

	for (const auto& take : {adopted, restored, fresh})
	{
		EXPECT_EQ(48000.0f, take->GetSampleRate());
		MidiLoop::EditState edit;
		ASSERT_TRUE(take->GetMidiLoops()[0]->SnapshotForEdit(edit));
		EXPECT_EQ(24000u, edit.SeamMergeWindowSamps);
	}
	station->SetSampleRate(96000.0f);
	for (const auto& take : {adopted, restored, fresh})
	{
		MidiLoop::EditState edit;
		ASSERT_TRUE(take->GetMidiLoops()[0]->SnapshotForEdit(edit));
		EXPECT_EQ(48000u, edit.SeamMergeWindowSamps);
	}
}

TEST(MidiLoopSeam, SyntheticClosureKeepsProvenanceThroughCaptureRotation)
{
	for (const auto rotation : {-20ll,0ll,20ll})
	{
		MidiLoop loop(1000.0f, 30u); loop.StartRecord();
		for (const auto& e : {MidiEvent::MakeNoteOn(20u,0u,60u,91u), MidiEvent::MakeNoteOff(100u,0u,60u),
			MidiEvent::MakeNoteOn(900u,0u,60u,88u),MidiEvent::MakeNoteOff(999u,0u,60u).WithFlags(MidiEvent::BoundaryHeld)})
			ASSERT_TRUE(loop.RecordEvent(e));
		ASSERT_TRUE(loop.NormalizeTriggerCapture(1000u,rotation)); loop.EndRecord(1000u);
		MidiLoop::ExportState saved; ASSERT_TRUE(loop.SnapshotForExport(saved));
		EXPECT_EQ(1u,std::count_if(saved.Events.begin(),saved.Events.begin()+saved.EventCount,
			[](const auto& e){return e.IsNoteOff() && (e.flags & MidiEvent::BoundaryHeld);}));
		MidiLoopCapturingSink sink; loop.ReadBlock(0u,2200u,sink);
		EXPECT_EQ(rotation<=0?1u:3u,std::count_if(sink.events.begin(),sink.events.end(),
			[](const auto& e){return e.IsNoteOn() && e.data2==91u;}));
		EXPECT_TRUE(loop.HeldNotes().none());
	}
}

TEST(MidiLoopSeam, AuthoredUnmatchedTailReleasesBeforeZeroHead)
{
	MidiLoop loop;
	const std::array source={MidiEvent::MakeNoteOn(0u,0u,60u,91u).WithFlags(MidiEvent::ExactTiming),
		MidiEvent::MakeNoteOff(100u,0u,60u).WithFlags(MidiEvent::ExactTiming),
		MidiEvent::MakeNoteOn(900u,0u,60u,88u).WithFlags(MidiEvent::ExactTiming)};
	loop.ReplaceRecordedEvents(source.data(),source.size(),1000u);
	MidiLoopCapturingSink sink; loop.ReadBlock(0u,2000u,sink);
	EXPECT_EQ(2u,std::count_if(sink.events.begin(),sink.events.end(),
		[](const auto& e){return e.IsNoteOn() && e.data2==91u;}));
	const auto at=std::find_if(sink.events.begin(),sink.events.end(),[](const auto& e){return e.sampleOffset==1000u;});
	ASSERT_NE(sink.events.end(),at); EXPECT_TRUE(at->IsNoteOff());
	ASSERT_NE(sink.events.end(),at+1); EXPECT_TRUE((at+1)->IsNoteOn());
}

TEST(MidiLoopSeam, OrphanReleaseCannotSplitNearbyHeldBoundaryContinuation)
{
	for (const bool synthetic : {false, true})
	for (const bool quantised : {false, true})
	for (const auto block : {1u, 73u, 1000u, 3000u})
	{
		MidiLoop loop(1000.0f);
		MidiQuantisationSettings settings;
		settings.Enabled = quantised;
		settings.GrainSamps = 4u;
		settings.Fraction = MidiQuantisationFraction::Quarter;
		ASSERT_TRUE(loop.SetQuantisation(settings));
		std::vector<MidiEvent> source = {MidiEvent::MakeNoteOff(10u, 0u, 36u),
			MidiEvent::MakeNoteOn(20u, 0u, 36u, 95u), MidiEvent::MakeNoteOff(100u, 0u, 36u),
			MidiEvent::MakeNoteOn(900u, 0u, 36u, 88u)};
		if (synthetic) source.push_back(MidiEvent::MakeNoteOff(999u, 0u, 36u).WithFlags(MidiEvent::BoundaryHeld));
		loop.ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		MidiLoopCapturingSink sink;
		for (auto at = 0u; at < 3000u; at += block)
			loop.ReadBlock(at, std::min(block, 3000u - at), sink);
		EXPECT_EQ(1u, std::count_if(sink.events.begin(), sink.events.end(),
			[](const auto& event) { return event.IsNoteOn() && event.data2 == 95u; }));
		for (const auto repeat : {1u, 2u})
		{
			EXPECT_EQ(0u, std::count_if(sink.events.begin(), sink.events.end(), [repeat](const auto& event) {
				return event.sampleOffset == repeat * 1000u + 10u || event.sampleOffset == repeat * 1000u + 20u;
			}));
			EXPECT_EQ(1u, std::count_if(sink.events.begin(), sink.events.end(), [repeat](const auto& event) {
				return event.IsNoteOff() && event.sampleOffset == repeat * 1000u + 100u;
			}));
		}
	}
}

TEST(LoopTakeMidiTiming, RetainedStationMuteFlushesExternalOutputRetriesAndAdvancesPhaseWithoutPastAttackChase)
{
	class RejectFirstOff final : public MidiLoopCapturingOutputSink
	{
	public:
		bool TryOnEvent(unsigned int index,const MidiEvent& event) noexcept override
		{ if (Reject && event.IsNoteOff()) { Reject=false; return false; } OnEvent(index,event); return true; }
		bool Reject=true;
	};
	auto station=MakeStation(); auto take=MakeLoopTake("station-external"); station->AddTake(take);
	take->Record({},"station",{0u},{"source"}); take->Play(0u,200u,0u);
	const std::array source{MidiEvent{0u,0xb0u,64u,127u},MidiEvent::MakeNoteOn(10u,0u,60u,90u),MidiEvent::MakeNoteOn(100u,0u,67u,80u),
		MidiEvent::MakeNoteOff(120u,0u,67u),MidiEvent::MakeNoteOff(180u,0u,60u,23u),MidiEvent{190u,0xb0u,64u,0u}};
	take->GetMidiLoops().front()->ReplaceRecordedEvents(source.data(),source.size(),200u); station->CommitChanges(); RejectFirstOff sink;
	take->ReadMidiBlock(0u,32u,sink); take->EndMultiPlay(32u); ASSERT_EQ(2u,sink.events.size()); station->SetRetainedMuted(true);
	take->ReadMidiBlock(32u,16u,sink); take->EndMultiPlay(16u); take->ReadMidiBlock(48u,16u,sink); take->EndMultiPlay(16u);
	EXPECT_EQ(64u,take->MidiPlayIndex()); EXPECT_EQ(1,std::count_if(sink.events.begin(),sink.events.end(),[](const auto& e){return e.event.IsNoteOff();}));
	EXPECT_EQ(1,std::count_if(sink.events.begin(),sink.events.end(),[](const auto& e){return e.event.MessageType()==0xb0u && e.event.data1==64u && e.event.data2==0u;}));
	station->SetRetainedMuted(false); take->ReadMidiBlock(64u,64u,sink);
	EXPECT_EQ(1,std::count_if(sink.events.begin(),sink.events.end(),[](const auto& e){return e.event.IsNoteOn() && e.event.data1==60u;}));
	EXPECT_EQ(1,std::count_if(sink.events.begin(),sink.events.end(),[](const auto& e){return e.event.IsNoteOn() && e.event.data1==67u;}));
}
