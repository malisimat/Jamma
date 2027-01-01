#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "../engine/EngineTestBuilders.h"
#include "MidiTestSinks.h"
#include "engine/Station.h"
#include "graphics/MidiModel.h"
#include "midi/MidiEvent.h"
#include "midi/MidiLoop.h"
#include "midi/MidiArp.h"
#include "midi/MidiQuantisation.h"
#include "utils/Timer.h"

using midi::MidiEvent;
using midi::MidiLoop;
using midi::MidiLoopState;
using graphics::MidiModel;
using graphics::MidiModelParams;
using midi::MidiQuantisationFraction;
using midi::MidiQuantisationSettings;
using engine::Station;
using utils::Timer;
using base::Audible;
using test::MakeLoopTake;
using test::MidiLoopCapturingSink;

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
	const auto& lane = loop.GetLane(0u);
	for (unsigned int read = 0u; read < 256u; ++read)
	{
		readerReady.store(read + 1u, std::memory_order_release);
		do
		{
			const auto points = lane.PublishedPoints.load();
			coherent &= points && points->PointCount == 1u && points->Points[0].first == 0.0f
				&& (points->Points[0].second == 0.2f || points->Points[0].second == 0.8f);
			const auto currentValue = lane.ValueAtCursor(0.5, cursor);
			coherent &= !currentValue || *currentValue == 0.2f || *currentValue == 0.8f;
			++overlapReads;
			std::this_thread::yield();
		} while (publishedEdit.load(std::memory_order_acquire) < read + 1u);
		const auto expected = (read & 1u) ? 0.8f : 0.2f;
		const auto points = lane.PublishedPoints.load();
		coherent &= points && points->PointCount == 1u && points->Points[0].first == 0.0f
			&& points->Points[0].second == expected;
		const auto value = lane.ValueAtCursor(0.5, cursor);
		coherent &= value && *value == expected;
		readCount.store(read + 1u, std::memory_order_release);
	}
	writer.join();
	loop.CollectAutomationPointSnapshots();
	EXPECT_GE(readCount.load(), 256u);
	EXPECT_GE(overlapReads, 256u);
	EXPECT_TRUE(coherent);
	const auto finalValue = lane.ValueAtCursor(0.5, cursor);
	ASSERT_TRUE(finalValue);
	EXPECT_FLOAT_EQ(0.8f, *finalValue);
}

TEST(MidiLoopAutomation, ExhaustedBorrowDiffersFromAnEmptyLane)
{
	midi::AutomationLane lane;
	std::uint16_t cursor = 4u;
	lane.Edit(0.25f, 0.8f, 1000.0f, 1000u);

	std::array<decltype(lane.PublishedPoints.borrow()), 8u> leases;
	for (auto& lease : leases)
	{
		lease = lane.PublishedPoints.borrow();
		ASSERT_TRUE(lease);
	}
	EXPECT_FALSE(lane.ValueAtCursor(0.5, cursor));
	EXPECT_EQ(4u, cursor);

	ASSERT_TRUE(lane.ClearPoints());
	const auto value = lane.ValueAtCursor(0.5, cursor);
	ASSERT_TRUE(value);
	EXPECT_FLOAT_EQ(0.0f, *value);
	EXPECT_EQ(4u, cursor);
}

TEST(MidiLoopAutomation, RetiredPointsStayAliveUntilAudioBorrowEnds)
{
	MidiLoop loop(1000.0f);
	loop.ReplaceRecordedEvents(nullptr, 0u, 1000u);
	loop.SetAutomationValueAtFrac(0u, 0.25, 0.2f);
	const auto& lane = loop.GetLane(0u);
	auto borrowed = lane.PublishedPoints.borrow();
	ASSERT_TRUE(borrowed);
	ASSERT_EQ(1u, borrowed->PointCount);
	auto owned = lane.PublishedPoints.load();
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
	const auto finalValue = lane.ValueAtCursor(0.5, cursor);
	ASSERT_TRUE(finalValue);
	EXPECT_FLOAT_EQ(0.8f, *finalValue);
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

TEST(MidiLoop, ArpGridTogglesRanksWithoutMovingRestsOrHeldShapes) {
	midi::ArpLesson lesson;
	lesson.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 53));
	EXPECT_FALSE(lesson.ToggleCell(1, 1));
	lesson.Accept(MidiEvent::MakeNoteOff(0, 0, 60));
	ASSERT_TRUE(lesson.ToggleCell(0, 11));
	EXPECT_EQ(1025, lesson.Draft.Steps[0].Mask);
	EXPECT_EQ(53, lesson.Draft.Steps[0].Velocity[0]);
	EXPECT_TRUE(lesson.ToggleCell(0, 11));
	EXPECT_EQ(0, lesson.Draft.Steps[0].Velocity[10]);
	EXPECT_TRUE(lesson.ToggleCell(31, 2));
	EXPECT_FALSE(lesson.ToggleCell(32, 1));
	EXPECT_FALSE(lesson.ToggleCell(0, 12));
	ASSERT_TRUE(lesson.Finish().Valid());
	EXPECT_EQ(32u, lesson.Draft.Count);
	EXPECT_EQ(0, lesson.Draft.Steps[30].Mask);
	EXPECT_EQ(80, lesson.Draft.Steps[31].Velocity[1]);
	EXPECT_TRUE(lesson.ToggleCell(31, 0));
	EXPECT_EQ(32u, lesson.Draft.Count);
	EXPECT_EQ(0, lesson.Draft.Steps[31].Mask);
	EXPECT_TRUE(lesson.Finish().Valid());
}

TEST(MidiLoop, ArpLessonGroupsPhysicalKeysAndRemembersStrongestFinger) {
	midi::ArpLesson lesson;
	for (unsigned i = 0; i < 11; ++i) {
		lesson.Accept(MidiEvent::MakeNoteOn(0, 1, 60 + i, 1));
		lesson.Accept(MidiEvent::MakeNoteOn(0, 2, 72 + i, 127));
		lesson.Accept(MidiEvent::MakeNoteOn(0, 2, 72 + i, 20));
		lesson.Accept(MidiEvent::MakeNoteOn(0, 2, 72 + i, 0));
		EXPECT_EQ(1u, lesson.Fingers[i]);
	}
	ASSERT_EQ(1u, lesson.Finish().Count);
	for (auto v : lesson.Pending.Velocity) EXPECT_EQ(127, v);
	lesson.Accept(MidiEvent::MakeNoteOn(0, 0, 71, 100));
	EXPECT_TRUE(lesson.Invalid());
	lesson.Undo();
	for (unsigned i = 0; i < 11; ++i) lesson.Accept(MidiEvent::MakeNoteOff(0, 1, 60 + i));
	lesson.Accept(MidiEvent::MakeNoteOff(0, 0, 71));
	EXPECT_EQ(0u, lesson.Draft.Count);
	for (unsigned i = 0; i < 33; ++i) {
		lesson.Accept(MidiEvent::MakeNoteOn(0, 0, 71, 55));
		lesson.Accept(MidiEvent::MakeNoteOff(0, 0, 71));
	}
	EXPECT_EQ(32u, lesson.Draft.Count);
	EXPECT_FALSE(lesson.Finish().Valid());
	lesson.Undo();
	lesson.Accept(MidiEvent::MakeNoteOn(0, 3, 60, 1));
	EXPECT_EQ(1, lesson.Finish().Steps[31].Velocity[0]);
	EXPECT_TRUE(lesson.Finish().Valid());
}

TEST(LiveArp, StarterGrowsWithHeldChordAndRepeatsSmallerChordsInOctaves)
{
	midi::LiveArp player;
	player.Set(midi::LiveArpSettings::Rising("Keys"));
	const auto revision = player.InputRevision("Keys", 0);
	test::MidiLoopCapturingOutputSink sink;
	player.Begin({0, 400}, 0, 1, sink);
	auto strike = [&](unsigned char pitch, unsigned char velocity) {
		ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, pitch, velocity), revision, sink));
	};
	auto pattern = [&] { return player.Settings()->ResolvedPattern(); };
	EXPECT_EQ(60, pattern().Steps[0].Velocity[0]);
	strike(72, 113);
	strike(72, 41);
	EXPECT_EQ(1u, pattern().Count);
	EXPECT_EQ(113, pattern().Steps[0].Velocity[0]);
	strike(60, 34);
	EXPECT_EQ(2u, pattern().Count);
	strike(64, 82);
	strike(67, 95);
	EXPECT_EQ(4u, pattern().Count);
	EXPECT_EQ(34, pattern().Steps[0].Velocity[0]);
	EXPECT_EQ(82, pattern().Steps[1].Velocity[1]);
	for (int pitch : {67, 72})
		ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOff(0, 0, pitch), revision, sink));
	player.Advance(225, sink);
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOff(225, 0, 60), revision, sink));
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(230, 0, 60, 100), revision, sink));
	player.End(400, sink);
	ASSERT_EQ(8u, sink.events.size());
	EXPECT_EQ(225u, sink.events[5].event.sampleOffset);
	const auto captured = player.Capture(*player.Settings(), 0, 400);
	ASSERT_EQ(4u, captured.Count);
	MidiQuantisationSettings grid;
	grid.GrainSamps = 400;
	std::vector<midi::ArpCompiler::Voice> voices;
	ASSERT_TRUE(midi::ArpCompiler::Compile(captured, grid, 400, 0, {
		{MidiEvent::MakeNoteOn(0, 0, 60, 90), 1}, {MidiEvent::MakeNoteOn(0, 0, 64, 90), 2},
		{MidiEvent::MakeNoteOff(225, 0, 60), 1}, {MidiEvent::MakeNoteOn(230, 0, 60, 90), 3}
	}, voices));
	ASSERT_EQ(4u, voices.size());
	EXPECT_EQ(25u, voices[2].Duration);
	const int pitches[]{60, 64, 72, 76};
	const int velocities[]{34, 82, 95, 113};
	for (unsigned i = 0; i < 4; ++i)
	{
		EXPECT_EQ(pitches[i], sink.events[i*2].event.data1);
		EXPECT_EQ(velocities[i], sink.events[i*2].event.data2);
		EXPECT_EQ(pitches[i], voices[i].Attack.data1);
		EXPECT_EQ(velocities[i], voices[i].Attack.data2);
	}
}

TEST(LiveArp, FirstFullReleaseLocksLengthAndVelocitiesBeforeALouderChord)
{
	midi::LiveArp player;
	player.Set(midi::LiveArpSettings::Rising("Keys"));
	const auto revision = player.InputRevision("Keys", 0);
	test::MidiLoopCapturingOutputSink sink;
	player.Begin({0, 400}, 0, 1, sink);
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 38), revision, sink));
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, 64, 52), revision, sink));
	player.End(200, sink);
	const auto first = player.Settings()->ResolvedPattern();
	ASSERT_EQ(2u, first.Count);

	player.Begin({.5, 400}, 200, 1, sink);
	for (int pitch : {60, 64})
		ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOff(200, 0, pitch), revision, sink));
	for (int pitch : {60, 64, 67, 72})
		ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(200, 0, pitch, 127), revision, sink));
	sink.events.clear();
	player.End(600, sink);
	EXPECT_EQ(first, player.Settings()->ResolvedPattern());
	ASSERT_EQ(8u, sink.events.size());
	for (unsigned i = 0; i < 4; ++i)
	{
		EXPECT_EQ(i % 2 ? 64 : 60, sink.events[2*i].event.data1);
		EXPECT_EQ(i % 2 ? 52 : 38, sink.events[2*i].event.data2);
	}
}

TEST(LiveArp, SustainDoesNotExtendFirstPhysicalChord)
{
	midi::LiveArp player;
	player.Set(midi::LiveArpSettings::Rising("Keys"));
	const auto revision = player.InputRevision("Keys", 0);
	test::MidiLoopCapturingOutputSink sink;
	player.Begin({0, 400}, 0, 1, sink);
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 42), revision, sink));
	ASSERT_TRUE(player.Accept({1, 0xb0, 64, 127}, revision, sink));
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOff(2, 0, 60), revision, sink));
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(3, 0, 64, 120), revision, sink));
	player.End(100, sink);
	const auto pattern = player.Settings()->ResolvedPattern();
	EXPECT_EQ(1u, pattern.Count);
	EXPECT_EQ(42, pattern.Steps[0].Velocity[0]);
}

TEST(LiveArp, StarterStopsAtGridWidthAndKeepsRanksAboveTheDisplayRows)
{
	midi::LiveArp player;
	player.Set(midi::LiveArpSettings::Rising("Keys"));
	test::MidiLoopCapturingOutputSink sink;
	player.Begin({0, 400}, 0, 1, sink);
	for (unsigned char pitch = 40; pitch < 75; ++pitch)
		ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, pitch, pitch), player.InputRevision("Keys", 0), sink));
	player.End(3200, sink);
	const auto pattern = player.Settings()->ResolvedPattern();
	ASSERT_TRUE(pattern.Valid());
	ASSERT_EQ(32u, pattern.Count);
	ASSERT_EQ(64u, sink.events.size());
	for (unsigned i = 0; i < pattern.Count; ++i)
	{
		EXPECT_EQ(40 + i, sink.events[i*2].event.data1);
		EXPECT_EQ(40 + i, sink.events[i*2].event.data2);
	}
}

TEST(LiveArp, ManualEditStopsStarterVelocityLearning)
{
	midi::LiveArp player;
	player.Set(midi::LiveArpSettings::Rising("Keys"));
	const auto revision = player.InputRevision("Keys", 0);
	test::MidiLoopCapturingOutputSink sink;
	player.Begin({0, 400}, 0, 0xffff, sink);
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 49), revision, sink));
	player.End(50, sink);
	auto settings = *player.Settings();
	settings.Pattern = settings.ResolvedPattern();
	settings.Pattern.Steps[0].Velocity[0] = 90;
	player.Set(settings);
	player.Begin({.125, 400}, 50, 0xffff, sink);
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(50, 0, 67, 120), revision, sink));
	player.End(200, sink);
	EXPECT_EQ(settings.Pattern, player.Settings()->ResolvedPattern());
	ASSERT_GE(sink.events.size(), 3u);
	EXPECT_EQ(90, sink.events[2].event.data2);
}

TEST(LiveArp, RetriggersOnTheGridAfterPedalUpAndMatchesRecordedPlayback)
{
	midi::LiveArp player;
	player.Set(midi::LiveArpSettings::Rising("Keys"));
	const auto revision = player.InputRevision("Keys", 2);
	ASSERT_NE(0u, revision);
	EXPECT_EQ(0u, player.InputRevision("Other", 2));
	test::MidiLoopCapturingOutputSink sink;
	player.Begin({0, 400}, 0, 0xffff, sink);
	std::vector<midi::ArpCompiler::Input> input{
		{MidiEvent::MakeNoteOn(30, 2, 60, 127), 1}, {MidiEvent::MakeNoteOn(37, 2, 64, 48), 2},
		{{55, 0xb2, 64, 127}, 0}, {MidiEvent::MakeNoteOff(160, 2, 60), 1},
		{MidiEvent::MakeNoteOff(180, 2, 64), 2}, {{221, 0xb2, 64, 0}, 0},
		{MidiEvent::MakeNoteOn(230, 2, 72, 80), 3}, {MidiEvent::MakeNoteOff(360, 2, 72), 3}
	};
	for (const auto& item : input)
	{
		player.Advance(item.Event.sampleOffset, sink);
		ASSERT_TRUE(player.Accept(item.Event, revision, sink));
	}
	player.Advance(400, sink);
	ASSERT_EQ(6u, sink.events.size());
	EXPECT_EQ(100u, sink.events[0].event.sampleOffset);
	EXPECT_EQ(60, sink.events[0].event.data1);
	EXPECT_EQ(175u, sink.events[1].event.sampleOffset);
	EXPECT_EQ(64, sink.events[2].event.data1);
	EXPECT_EQ(221u, sink.events[3].event.sampleOffset);
	EXPECT_EQ(300u, sink.events[4].event.sampleOffset);
	EXPECT_EQ(72, sink.events[4].event.data1);
	MidiQuantisationSettings grid;
	grid.GrainSamps = 400;
	std::vector<midi::ArpCompiler::Voice> voices;
	ASSERT_TRUE(midi::ArpCompiler::Compile(player.Settings()->ResolvedPattern(), grid, 400, 0, input, voices));
	ASSERT_EQ(3u, voices.size());
	for (unsigned i = 0; i < 3; ++i)
	{
		EXPECT_EQ(voices[i].Attack.sampleOffset, sink.events[i*2].event.sampleOffset);
		EXPECT_EQ(voices[i].Attack.data1, sink.events[i*2].event.data1);
		EXPECT_EQ(i == 1 ? 48 : 127, sink.events[i*2].event.data2);
		EXPECT_EQ(voices[i].Attack.data2, sink.events[i*2].event.data2);
		EXPECT_EQ(voices[i].Attack.sampleOffset + voices[i].Duration, sink.events[i*2+1].event.sampleOffset);
	}
}

TEST(LiveArp, CapturePreservesPhraseWhileTransportSetsGridAndDisarmReleasesAcrossBlocks)
{
	midi::LiveArp player;
	auto settings = midi::LiveArpSettings::Rising("Keys");
	settings.Channel = 1;
	player.Set(settings);
	test::MidiLoopCapturingOutputSink sink;
	player.Begin({0, 400}, 0, 1, sink);
	EXPECT_EQ(0u, player.InputRevision("Keys", 1));
	for (const auto pitch : {60, 64, 67})
		ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, pitch, 100), player.InputRevision("Keys", 0), sink));
	player.End(45, sink);
	auto copy = player.Capture(*player.Settings(), 0, 45);
	EXPECT_EQ(1u, copy.StartStep);
	EXPECT_EQ(0u, copy.FirstCellDelay);
	MidiQuantisationSettings grid;
	grid.GrainSamps = 400;
	std::vector<midi::ArpCompiler::Voice> voices;
	ASSERT_TRUE(midi::ArpCompiler::Compile(copy, grid, 140, 0, {
		{MidiEvent::MakeNoteOn(0, 0, 60, 90), 1}, {MidiEvent::MakeNoteOn(0, 0, 64, 90), 2}
	}, voices, 45));
	ASSERT_EQ(1u, voices.size());
	EXPECT_EQ(64, voices.front().Attack.data1);
	EXPECT_EQ(55u, voices.front().Attack.sampleOffset);
	player.Begin({45.0/400, 400}, 45, 1, sink);
	player.Advance(110, sink);
	ASSERT_EQ(3u, sink.events.size());
	EXPECT_EQ(64, sink.events[2].event.data1);
	player.Clear();
	player.Begin({110.0/400, 400}, 110, 1, sink);
	player.Advance(500, sink);
	ASSERT_EQ(4u, sink.events.size());
	EXPECT_TRUE(sink.events[3].event.IsNoteOff());
	EXPECT_EQ(110u, sink.events[3].event.sampleOffset);
}

TEST(MidiLoop, ArpIndividualGateClickCreatesThenCyclesAndResets)
{
	midi::ArpLesson lesson;
	ASSERT_TRUE(lesson.ToggleCell(0, 2, true));
	auto& step = lesson.Draft.Steps[0];
	EXPECT_EQ(2u, step.Mask);
	EXPECT_EQ(75u, step.GateAt(1, lesson.Draft.Gate));
	EXPECT_FALSE(step.HasOverrides());
	for (unsigned gate : {100, 25, 50, 75, 100})
	{
		ASSERT_TRUE(lesson.ToggleCell(0, 2, true));
		EXPECT_TRUE(lesson.Draft.Valid());
		EXPECT_EQ(gate, step.Gate[1]);
		EXPECT_EQ(80, step.Velocity[1]);
	}
	lesson.Draft.CycleGate();
	EXPECT_FALSE(lesson.Draft.HasOverrides());
	EXPECT_EQ(100u, step.GateAt(1, lesson.Draft.Gate));
	ASSERT_TRUE(lesson.ToggleCell(0, 2, true));
	ASSERT_TRUE(lesson.ToggleCell(0, 2));
	EXPECT_FALSE(step.HasOverrides());
	EXPECT_EQ(0u, step.Mask);
}

TEST(LiveArp, FoldedRanksChooseOneLongestGateInBothOrders)
{
	for (bool reverse : {false, true})
	{
		midi::LiveArp player;
		auto settings = midi::LiveArpSettings::Rising("Keys");
		auto& step = settings.Pattern.Steps[0];
		step = {3, {80, 110}, {25, 100}};
		if (reverse) std::swap(step.Gate[0], step.Gate[1]);
		player.Set(settings);
		test::MidiLoopCapturingOutputSink sink;
		player.Begin({0, 400}, 0, 1, sink);
		const auto note = MidiEvent::MakeNoteOn(0, 0, 120, 90);
		ASSERT_TRUE(player.Accept(note, player.InputRevision("Keys", 0), sink));
		player.End(101, sink);
		ASSERT_EQ(3u, sink.events.size());
		EXPECT_EQ(100u, sink.events[1].event.sampleOffset);
		MidiQuantisationSettings grid;
		grid.GrainSamps = 400;
		std::vector<midi::ArpCompiler::Voice> voices;
		ASSERT_TRUE(midi::ArpCompiler::Compile(settings.Pattern, grid, 100, 0, {{note, 1}}, voices));
		ASSERT_EQ(1u, voices.size());
		EXPECT_EQ(100u, voices.front().Duration);
		EXPECT_EQ(voices.front().Attack.data2, sink.events.front().event.data2);
	}
}

TEST(MidiLoop, ControllerAtRecoveryCursorPrecedesReconstructedAttackOnce)
{
	auto loop = std::make_unique<MidiLoop>(48000.f, 0);
	const std::array notes{MidiEvent::MakeNoteOn(0, 0, 60, 80),
		MidiEvent{100, 0xe0, 0, 72}, MidiEvent::MakeNoteOff(7000, 0, 60)};
	loop->ReplaceRecordedEvents(notes.data(), notes.size(), 8000);
	MidiQuantisationSettings grid;
	grid.GrainSamps = 4000;
	ASSERT_TRUE(loop->SetQuantisation(grid));
	ASSERT_TRUE(loop->SetArp(midi::ArpPattern::Rising(1)));
	MidiLoopCapturingSink sink;
	loop->ReadBlock(100, 10, sink);
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_EQ(0xe0, sink.events[0].status);
	EXPECT_TRUE(sink.events[1].IsNoteOn());
}

TEST(MidiLoop, DryVelocityEditPreservesGeneratedPulse)
{
	auto loop = std::make_unique<MidiLoop>(48000.f, 0);
	const std::array notes{MidiEvent::MakeNoteOn(0, 0, 60, 80), MidiEvent::MakeNoteOff(7000, 0, 60)};
	loop->ReplaceRecordedEvents(notes.data(), notes.size(), 8000);
	MidiQuantisationSettings grid;
	grid.GrainSamps = 4000;
	ASSERT_TRUE(loop->SetQuantisation(grid));
	ASSERT_TRUE(loop->SetArp(midi::ArpPattern::Rising(1)));
	MidiLoopCapturingSink sink;
	loop->ReadBlock(0, 100, sink);
	ASSERT_EQ(1u, sink.events.size());
	MidiLoop::EditState edit;
	ASSERT_TRUE(loop->SnapshotForEdit(edit));
	edit.Events[0].data2 = 99;
	ASSERT_TRUE(loop->PublishEdit(edit));
	loop->ReadBlock(100, 700, sink);
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_TRUE(sink.events.back().IsNoteOff());
	EXPECT_EQ(750u, sink.events.back().sampleOffset);

	loop->ReadBlock(800, 300, sink);
	ASSERT_TRUE(sink.events.back().IsNoteOn());
	auto phrase = *loop->Arp();
	phrase.Steps[0].Velocity[0] = 105;
	ASSERT_TRUE(loop->SetArp(phrase));
	loop->ReadBlock(1100, 950, sink);
	ASSERT_EQ(5u, sink.events.size());
	EXPECT_EQ(1750u, sink.events[3].sampleOffset);
	EXPECT_TRUE(sink.events[3].IsNoteOff());
	EXPECT_EQ(105, sink.events[4].data2);
}

TEST(LiveArp, StackedStrikesReleaseSeparatelyAndMatchCompiledPlayback)
{
	midi::LiveArp player;
	auto settings = midi::LiveArpSettings::Rising("Keys");
	settings.Pattern.Count = 1;
	settings.Pattern.Steps[0] = {15, {80, 90, 100, 110}, {25, 50, 0, 100}};
	ASSERT_TRUE(settings.Pattern.Valid());
	player.Set(settings);
	test::MidiLoopCapturingOutputSink sink;
	player.Begin({0, 400}, 0, 1, sink);
	std::vector<midi::ArpCompiler::Input> source;
	for (std::uint8_t pitch : {60, 62, 64, 67})
	{
		const auto on = MidiEvent::MakeNoteOn(0, 0, pitch, 90);
		source.push_back({on, pitch});
		ASSERT_TRUE(player.Accept(on, player.InputRevision("Keys", 0), sink));
	}
	player.End(60, sink);
	player.Begin({.15, 400}, 60, 1, sink);
	player.End(101, sink);
	ASSERT_GE(sink.events.size(), 8u);
	MidiQuantisationSettings grid;
	grid.GrainSamps = 400;
	std::vector<midi::ArpCompiler::Voice> voices;
	ASSERT_TRUE(midi::ArpCompiler::Compile(settings.Pattern, grid, 100, 0, source, voices));
	ASSERT_EQ(4u, voices.size());
	for (unsigned i = 0; i < 4; ++i)
	{
		const auto& off = sink.events[4+i].event;
		ASSERT_TRUE(off.IsNoteOff());
		EXPECT_EQ(voices[i].Attack.data1, off.data1);
		EXPECT_EQ((i+1)*25, off.sampleOffset);
		EXPECT_EQ(voices[i].Duration, off.sampleOffset);
	}
}

TEST(LiveArp, GateEditsKeepHeldChordsAndSeparateKeyboardReleases)
{
	midi::LiveArp player;
	auto settings = midi::LiveArpSettings::Rising("Keys");
	settings.Devices.push_back("Pads");
	settings.ReplacePattern(midi::ArpPattern::Rising(3));
	player.Set(settings);
	test::MidiLoopCapturingOutputSink sink;
	unsigned pads = 0;
	const auto revision = player.InputRevision("Pads", 0, &pads);
	ASSERT_EQ(1u, pads);
	player.Begin({0, 400}, 0, 1, sink);
	for (int pitch : {60, 64, 67})
		ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, pitch, 90), revision, sink));
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 90), revision, sink, pads));
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, 64, 90), revision, sink, pads));
	player.End(10, sink);
	settings.Pattern.Gate = 25;
	player.Set(settings);
	ASSERT_EQ(revision, player.InputRevision("Keys", 0));
	player.Begin({.025, 400}, 10, 1, sink);
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOff(10, 0, 60), revision, sink));
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(10, 0, 60, 90), revision, sink));
	player.End(110, sink);
	ASSERT_EQ(5u, sink.events.size());
	EXPECT_TRUE(sink.events[0].event.IsNoteOn());
	EXPECT_TRUE(sink.events[1].event.IsNoteOn());
	EXPECT_TRUE(sink.events[2].event.IsNoteOff());
	EXPECT_EQ(25u, sink.events[2].event.sampleOffset);
	EXPECT_EQ(64, sink.events[3].event.data1);
	EXPECT_EQ(64, sink.events[4].event.data1);
	settings.Pattern.Gate = 100;
	player.Set(settings);
	player.Begin({.275, 400}, 110, 1, sink);
	player.End(205, sink);
	ASSERT_EQ(8u, sink.events.size());
	EXPECT_TRUE(sink.events[5].event.IsNoteOff());
	EXPECT_EQ(200u, sink.events[5].event.sampleOffset);
	EXPECT_EQ(67, sink.events[6].event.data1);
	EXPECT_EQ(72, sink.events[7].event.data1);
}

TEST(LiveArp, FirstPlayableCellRepeatsHeldRankAfterRestOrBypass)
{
	midi::LiveArp player;
	auto settings = midi::LiveArpSettings::Rising("Keys");
	settings.Pattern.Enabled = false;
	player.Set(settings);
	test::MidiLoopCapturingOutputSink sink, direct;
	const auto revision = player.InputRevision("Keys", 0);
	ASSERT_NE(0u, revision);
	player.Begin({0, 400}, 0, 1, sink, &direct);
	for (int pitch : {60, 64, 67})
		EXPECT_FALSE(player.Accept(MidiEvent::MakeNoteOn(0, 0, pitch, 90), revision, sink));
	player.End(50, sink);
	settings.Pattern.Enabled = true;
	player.Set(settings);
	player.Begin({.125, 400}, 50, 1, sink, &direct);
	player.End(120, sink);
	ASSERT_EQ(3u, direct.events.size());
	for (const auto& e : direct.events) EXPECT_TRUE(e.event.IsNoteOff());
	ASSERT_EQ(1u, sink.events.size());
	EXPECT_EQ(60, sink.events.front().event.data1);
	EXPECT_EQ(100u, sink.events.front().event.sampleOffset);

	// The editor publishes an all-rest grid as an empty live pattern.
	settings.Pattern = {};
	player.Set(settings);
	player.Begin({.3, 400}, 120, 1, sink, &direct);
	player.End(250, sink);
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_TRUE(sink.events.back().event.IsNoteOff());
	settings.Pattern.Count = 1;
	settings.Pattern.Steps[0] = midi::ArpPattern::Rising(2).Steps[1];
	player.Set(settings);
	player.Begin({.625, 400}, 250, 1, sink, &direct);
	player.End(410, sink);
	ASSERT_EQ(5u, sink.events.size());
	EXPECT_EQ(3u, direct.events.size());
	EXPECT_EQ(64, sink.events[2].event.data1);
	EXPECT_EQ(300u, sink.events[2].event.sampleOffset);
	EXPECT_TRUE(sink.events[3].event.IsNoteOff());
	EXPECT_EQ(64, sink.events[4].event.data1);
	EXPECT_EQ(400u, sink.events[4].event.sampleOffset);
}

TEST(LiveArp, IndependentKeyboardsCaptureTheirOwnPhaseDuringGateEdit)
{
	midi::LiveArp player;
	auto settings = midi::LiveArpSettings::Rising("Keys");
	settings.Devices.push_back("Pads");
	settings.ReplacePattern(midi::ArpPattern::Rising(3));
	player.Set(settings);
	test::MidiLoopCapturingOutputSink sink;
	unsigned pads = 0;
	const auto revision = player.InputRevision("Pads", 0, &pads);
	player.Begin({0, 400}, 0, 1, sink);
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 90), revision, sink));
	player.Advance(40, sink);
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(40, 0, 67, 90), revision, sink, pads));
	player.End(120, sink);
	ASSERT_EQ(4u, sink.events.size());
	EXPECT_EQ(72, sink.events[2].event.data1);
	EXPECT_EQ(67, sink.events[3].event.data1);
	settings.Pattern.Gate = 50;
	player.Set(settings);
	const auto armed = player.Settings();
	EXPECT_EQ(2u, player.Capture(*armed, 0, 120, "Keys").StartStep);
	EXPECT_EQ(1u, player.Capture(*armed, 0, 120, "Pads").StartStep);
	settings.Pattern = {};
	player.Set(settings);
	EXPECT_EQ(revision, player.InputRevision("Keys", 0));
	player.Begin({.3, 400}, 120, 1, sink);
	player.End(400, sink);
	ASSERT_EQ(6u, sink.events.size());
	EXPECT_TRUE(sink.events.back().event.IsNoteOff());
}

TEST(LiveArp, ReaderExhaustionRetainsBlockLeaseAndFailsClosedOnIngress)
{
	midi::LiveArp player;
	player.Set(midi::LiveArpSettings::Rising("Keys"));
	test::MidiLoopCapturingOutputSink sink;
	const auto stamp = player.InputRevision("Keys", 0);
	player.Begin({0, 400}, 0, 1, sink);
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 100), stamp, sink));
	player.End(40, sink);
	ASSERT_EQ(1u, sink.events.size());
	std::vector<decltype(player.BorrowSettings())> leases;
	for (unsigned i = 0; i < 16; ++i)
	{
		auto lease = player.BorrowSettings();
		if (!lease.ReadSucceeded()) break;
		leases.push_back(std::move(lease));
	}
	ASSERT_FALSE(player.BorrowSettings().ReadSucceeded());
	player.Begin({.1, 400}, 40, 1, sink);
	player.End(120, sink);
	ASSERT_EQ(3u, sink.events.size());
	EXPECT_EQ(75u, sink.events[1].event.sampleOffset);
	EXPECT_EQ(100u, sink.events.back().event.sampleOffset);
	EXPECT_NE(0u, player.InputRevision("Keys", 0));
	leases.clear();
	EXPECT_NE(stamp, player.InputRevision("Keys", 0));
	player.Begin({.3, 400}, 120, 1, sink);
	player.End(300, sink);
	ASSERT_EQ(4u, sink.events.size());
	EXPECT_TRUE(sink.events.back().event.IsNoteOff());
	player.Clear();
	EXPECT_EQ(0u, player.InputRevision("Keys", 0));
}

TEST(LiveArp, DenseLiveFanoutBoundsAttacksWithoutStrandingReleases)
{
	midi::LiveArp player;
	auto settings = midi::LiveArpSettings::Rising("Keys");
	settings.Devices.push_back("Pads");
	auto pattern = midi::ArpPattern::Rising(1);
	pattern.Steps[0].Mask = 2047;
	pattern.Steps[0].Velocity.fill(80);
	settings.ReplacePattern(pattern);
	player.Set(settings);
	test::MidiLoopCapturingOutputSink sink;
	player.Begin({0, 400}, 0, 65535, sink);
	for (const auto& name : settings.Devices)
		for (std::uint8_t ch = 0; ch < 16; ++ch)
		{
			unsigned id = 0;
			const auto stamp = player.InputRevision(name, ch, &id);
			ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, ch, 24, 90), stamp, sink, id));
		}
	player.End(400, sink);
	EXPECT_TRUE(player.ConsumeOverload());
	EXPECT_EQ(192, std::count_if(sink.events.begin(), sink.events.end(), [](const auto& e) { return e.event.IsNoteOn(); }));
	EXPECT_TRUE(sink.events.back().event.IsNoteOff());
	sink.events.clear();
	player.Silence();
	player.Begin({1, 400}, 400, 65535, sink);
	player.End(500, sink);
	EXPECT_TRUE(sink.events.empty());
}

TEST(LiveArp, RateRampCrossingsAndGatesAreIndependentOfBlockSize)
{
	for (double target : { 1., 2. })
	{
		std::vector<unsigned> reference;
		for (unsigned frames : { 4096u, 256u })
		{
			audio::PlaybackRate rate;
			ASSERT_TRUE(rate.Configure(48000));
			ASSERT_TRUE(rate.Jump(3. - target));
			ASSERT_TRUE(rate.SetTarget(target, 1));
			midi::LiveArp player;
			auto settings = midi::LiveArpSettings::Rising("Keys");
			settings.Pattern.Gate = 50;
			player.Set(settings);
			test::MidiLoopCapturingOutputSink sink;
			double source = 1000.;
			for (unsigned start = 0; start < 8192; start += frames)
			{
				const auto block = rate.DescribeBlock(frames);
				player.Begin({ source / 24000., 24000. / block.RateAt(0), &block }, start, 1, sink);
				if (!start) ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 100),
					player.InputRevision("Keys", 0), sink));
				player.End(start + frames, sink);
				source += block.Advance(frames);
				ASSERT_TRUE(rate.Commit(block));
			}
			std::vector<unsigned> edges;
			for (const auto& entry : sink.events) edges.push_back(entry.event.sampleOffset);
			ASSERT_GE(edges.size(), 2u);
			if (target == 2.) EXPECT_NEAR(2739., edges.front(), 1.);
			else EXPECT_GT(edges.front(), 4096u);
			if (reference.empty()) reference = edges;
			else EXPECT_EQ(reference, edges);
		}
	}
}

TEST(LiveArp, DelayedStartUsesEarlierChordDespiteRetriggerAndTempoChange)
{
	midi::LiveArp player;
	auto settings = midi::LiveArpSettings::Rising("Keys");
	settings.ReplacePattern(midi::ArpPattern::Rising(3));
	player.Set(settings);
	test::MidiLoopCapturingOutputSink sink;
	const auto revision = player.InputRevision("Keys", 0);
	player.Begin({0, 400}, 0, 1, sink);
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 100), revision, sink));
	player.Advance(120, sink);
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOff(120, 0, 60), revision, sink));
	ASSERT_TRUE(player.Accept(MidiEvent::MakeNoteOn(160, 0, 65, 100), revision, sink));
	player.End(200, sink);
	player.Begin({.5, 200}, 200, 1, sink);
	player.End(270, sink);
	EXPECT_EQ(1u, player.Capture(*player.Settings(), 0, 100).StartStep);
	EXPECT_EQ(0u, player.Capture(*player.Settings(), 0, 200).StartStep);
	EXPECT_EQ(1u, player.Capture(*player.Settings(), 0, 250).StartStep);
}

TEST(LiveArp, FractionalGridCaptureRejectsStaleSettingsAndQueuedAttacks)
{
	midi::LiveArp player;
	auto settings = midi::LiveArpSettings::Rising("Keys");
	settings.ReplacePattern(midi::ArpPattern::Rising(3));
	player.Set(settings);
	test::MidiLoopCapturingOutputSink sink;
	const auto revision = player.InputRevision("Keys", 0);
	player.Begin({0, 42}, 0, 1, sink);
	const auto note = MidiEvent::MakeNoteOn(0, 0, 60, 100);
	ASSERT_TRUE(player.Accept(note, revision, sink));
	player.End(15, sink);
	const auto copy = player.Capture(*player.Settings(), 0, 11);
	EXPECT_EQ(1u, copy.StartStep);
	EXPECT_EQ(0u, copy.FirstCellDelay);
	settings.Fraction = MidiQuantisationFraction::Third;
	player.Set(settings);
	EXPECT_EQ(0u, player.Capture(*player.Settings(), 0, 11).StartStep);
	const auto queued = player.InputRevision("Keys", 0);
	player.Silence();
	player.Begin({0, 42}, 42, 1, sink);
	sink.events.clear();
	EXPECT_TRUE(player.Accept(note, queued, sink));
	player.End(100, sink);
	EXPECT_TRUE(sink.events.empty());
}

TEST(MidiLoop, ArpRoundsMasterThirdsBeforeTranslatingIntoALaterTake)
{
	auto loop = std::make_unique<MidiLoop>(44100.f, 0);
	const MidiEvent notes[]{MidiEvent::MakeNoteOn(0, 0, 60, 90), MidiEvent::MakeNoteOff(9999, 0, 60)};
	loop->ReplaceRecordedEvents(notes, 2, 10000);
	MidiQuantisationSettings grid;
	grid.GrainSamps = 10000;
	grid.Fraction = MidiQuantisationFraction::Third;
	grid.PhaseOffsetSamps = -5;
	ASSERT_TRUE(loop->SetQuantisation(grid, 100010));
	auto phrase = midi::LiveArpSettings::Rising("Keys").Pattern;
	phrase.Count = 1;
	ASSERT_TRUE(loop->SetArp(phrase));
	std::vector<unsigned> ticks;
	for (const auto& event : loop->ProjectPlaybackEvents())
		if (event.IsNoteOn()) ticks.push_back(event.sampleOffset);
	// Master ticks 103333, 106667, 110000 minus the take start and five samples of SHFT.
	EXPECT_EQ((std::vector<unsigned>{3318, 6652, 9985}), ticks);
}

TEST(MidiLoop, ArpKeepsPhysicalOrderOfPedalAndKeyUpOnTheSameSample)
{
	auto phrase = midi::ArpPattern::Rising(1);
	phrase.Gate = 100;
	MidiQuantisationSettings grid;
	grid.GrainSamps = 400;
	for (bool pedalFirst : {false, true})
	{
		const midi::ArpCompiler::Input off{MidiEvent::MakeNoteOff(20, 0, 60), 1};
		const midi::ArpCompiler::Input pedal{{20, 0xb0, 64, 81}, 0};
		std::vector<midi::ArpCompiler::Voice> voices;
		ASSERT_TRUE(midi::ArpCompiler::Compile(phrase, grid, 100, 0, {
			{MidiEvent::MakeNoteOn(0, 0, 60, 90), 1}, pedalFirst ? pedal : off,
			pedalFirst ? off : pedal, {{90, 0xb0, 64, 15}, 0}
		}, voices));
		ASSERT_EQ(1u, voices.size());
		EXPECT_EQ(pedalFirst ? 90u : 20u, voices.front().Duration);
	}
}

TEST(MidiLoop, ArpChordChangeBeforeFirstCellResetsAnInheritedStep)
{
	auto phrase = midi::ArpPattern::Rising(3);
	phrase.StartStep = 2;
	MidiQuantisationSettings grid;
	grid.GrainSamps = 400;
	std::vector<midi::ArpCompiler::Voice> voices;
	ASSERT_TRUE(midi::ArpCompiler::Compile(phrase, grid, 100, 0, {
		{MidiEvent::MakeNoteOn(0, 0, 60, 90), 1}, {MidiEvent::MakeNoteOff(15, 0, 60), 1},
		{MidiEvent::MakeNoteOn(30, 0, 65, 90), 2}, {MidiEvent::MakeNoteOff(90, 0, 65), 2}
	}, voices, 50));
	ASSERT_EQ(1u, voices.size());
	EXPECT_EQ(65, voices.front().Attack.data1);
	EXPECT_EQ(50u, voices.front().Attack.sampleOffset);
}

TEST(MidiLoop, ArpRetriggerCannotSnapALateKeyBackToThePreviousCell)
{
	auto loop = std::make_unique<MidiLoop>(44100.f, 0);
	const MidiEvent notes[]{MidiEvent::MakeNoteOn(12, 0, 60, 90), MidiEvent::MakeNoteOff(193, 0, 60)};
	loop->ReplaceRecordedEvents(notes, 2, 400);
	MidiQuantisationSettings grid;
	grid.GrainSamps = 400;
	grid.Enabled = true;
	ASSERT_TRUE(loop->SetQuantisation(grid));
	ASSERT_TRUE(loop->SetArp(midi::ArpPattern::Rising(3)));
	const auto played = loop->ProjectPlaybackEvents();
	ASSERT_EQ(2u, played.size());
	EXPECT_EQ(100u, played.front().sampleOffset);
	ASSERT_TRUE(loop->SetArp(std::nullopt));
	const auto dry = loop->ProjectPlaybackEvents();
	ASSERT_FALSE(dry.empty());
	EXPECT_EQ(0u, dry.front().sampleOffset);
}

TEST(MidiLoop, ArpSamplesDistinctVoicingAndClipsAtPedalUp) {
	midi::ArpLesson lesson;
	lesson.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 40));
	lesson.Accept(MidiEvent::MakeNoteOn(0, 0, 62, 110));
	MidiQuantisationSettings grid;
	grid.GrainSamps = 100;
	grid.Fraction = MidiQuantisationFraction::Half;
	using Compiler = midi::ArpCompiler;
	std::vector<Compiler::Voice> voices;
	ASSERT_TRUE(Compiler::Compile(lesson.Finish(), grid, 150, 0, {
		{MidiEvent::MakeNoteOn(0, 2, 72, 70), 1}, {MidiEvent::MakeNoteOn(0, 2, 64, 70), 2},
		{{10, 0xb2, 64, 127}, 0}, {MidiEvent::MakeNoteOff(20, 2, 64), 2},
		{MidiEvent::MakeNoteOn(50, 2, 67, 50), 3}, {{75, 0xb2, 64, 0}, 0},
		{MidiEvent::MakeNoteOff(90, 2, 67), 3}, {MidiEvent::MakeNoteOff(120, 2, 72), 1}
	}, voices));
	ASSERT_EQ(6u, voices.size());
	EXPECT_EQ(64, voices[0].Attack.data1);
	EXPECT_EQ(38u, voices[0].Duration);
	EXPECT_EQ(76, voices[1].Attack.data1);
	EXPECT_EQ(25u, voices[2].Duration);
	EXPECT_EQ(40, voices[2].Attack.data2);
	EXPECT_EQ(50u, voices[3].Attack.sampleOffset);
	EXPECT_EQ(72, voices[3].Attack.data1);
	EXPECT_EQ(110, voices[3].Attack.data2);
	EXPECT_EQ(100u, voices[4].Attack.sampleOffset);
	EXPECT_EQ(20u, voices[4].Duration);
	EXPECT_EQ(96, voices[5].Attack.data1);
	EXPECT_EQ(20u, voices[5].Duration);
}

TEST(MidiLoop, ArpRepeatsAcrossChordsAndRetriggersAtWrapWithoutEditingDryNotes) {
	auto loop = std::make_unique<MidiLoop>(44100.f, 0);
	std::vector<MidiEvent> raw;
	for (unsigned bar = 0; bar < 2; ++bar)
		for (auto pitch : {60, 64, 67}) {
			raw.push_back(MidiEvent::MakeNoteOn(bar * 8000, 1, pitch + bar, 87));
			raw.push_back(MidiEvent::MakeNoteOff((bar + 1) * 8000, 1, pitch + bar));
		}
	loop->ReplaceRecordedEvents(raw.data(), raw.size(), 16000);
	MidiQuantisationSettings grid;
	grid.GrainSamps = 2000;
	grid.Fraction = MidiQuantisationFraction::Half;
	ASSERT_TRUE(loop->SetQuantisation(grid));
	midi::ArpLesson lesson;
	for (auto key : {60, 62, 61, 71, 60}) {
		lesson.Accept(MidiEvent::MakeNoteOn(0, 0, key, key == 62 ? 110 : 40));
		lesson.Accept(MidiEvent::MakeNoteOff(0, 0, key));
	}
	auto pattern = lesson.Finish();
	pattern.Gate = 100;
	ASSERT_TRUE(loop->SetArp(pattern));
	const auto projected = loop->ProjectPlaybackEvents();
	MidiLoopCapturingSink sink;
	loop->ReadBlock(0, 32001, sink);
	ASSERT_EQ(26u, projected.size());
	ASSERT_EQ(53u, sink.events.size());
	for (unsigned lap = 0; lap < 2; ++lap)
		for (unsigned i = 0; i < projected.size(); ++i) {
			const auto& e = sink.events[lap * projected.size() + i];
			EXPECT_EQ(lap * 16000 + projected[i].sampleOffset, e.sampleOffset);
			EXPECT_EQ(projected[i].status, e.status);
			if (!e.IsNoteOn()) continue;
			const auto k = (e.sampleOffset % 16000) / 1000;
			EXPECT_NE(3u, k % 5);
			EXPECT_EQ(((k >= 8) + std::array{60, 67, 64, 0, 60}.at(k % 5)), e.data1);
			EXPECT_EQ(k % 5 == 1 ? 110 : 40, e.data2);
		}
	sink.Clear();
	loop->RequestRelocationChase();
	loop->ReadBlock(1100, 1, sink);
	ASSERT_FALSE(sink.events.empty());
	EXPECT_EQ(110, sink.events.back().data2);
	pattern.Enabled = false;
	ASSERT_TRUE(loop->SetArp(pattern));
	sink.Clear();
	loop->ReadBlock(1101, 1, sink);
	ASSERT_EQ(4u, sink.events.size());
	EXPECT_TRUE(sink.events.front().IsNoteOff());
	EXPECT_EQ(87, sink.events.back().data2);
	EXPECT_EQ(raw.size(), loop->EventCount());
	pattern.Gate = 50;
	ASSERT_TRUE(loop->SetArp(pattern));
	auto edit = std::make_unique<MidiLoop::EditState>();
	ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	edit->Events[0].data2 = 100;
	ASSERT_TRUE(loop->PublishEdit(*edit));
	sink.Clear();
	loop->ReadBlock(1102, 1, sink);
	EXPECT_TRUE(sink.events.empty());
}

TEST(MidiLoop, ArpDeliveryPinsGridAndRejectsDenseOrExhaustedPublication) {
	auto loop = std::make_unique<MidiLoop>(44100.f, 0);
	const std::array raw{MidiEvent::MakeNoteOn(0, 0, 60, 80), MidiEvent::MakeNoteOff(7999, 0, 60)};
	loop->ReplaceRecordedEvents(raw.data(), raw.size(), 8000);
	MidiQuantisationSettings grid;
	grid.GrainSamps = 2000;
	grid.Fraction = MidiQuantisationFraction::Half;
	ASSERT_TRUE(loop->SetQuantisation(grid));
	MidiLoop::QuantisationOverride overrides;
	overrides.Fraction = MidiQuantisationFraction::Whole;
	ASSERT_TRUE(loop->SetLoopQuantisationOverride(overrides));
	grid.Fraction = MidiQuantisationFraction::Quarter;
	ASSERT_TRUE(loop->SetQuantisation(grid));
	midi::ArpLesson lesson;
	lesson.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 99));
	ASSERT_TRUE(loop->SetArp(lesson.Finish()));
	const auto prior = loop->Revision();
	grid.GrainSamps = 16;
	EXPECT_FALSE(loop->SetQuantisation(grid));
	EXPECT_TRUE(loop->ArpTooDense());
	EXPECT_EQ(prior, loop->Revision());
	auto bypass = lesson.Finish();
	bypass.Enabled = false;
	ASSERT_TRUE(loop->SetArp(bypass));
	EXPECT_FALSE(loop->SetArp(lesson.Finish()));
	EXPECT_TRUE(loop->ArpTooDense());
	grid.GrainSamps = 2000;
	ASSERT_TRUE(loop->SetQuantisation(grid));
	ASSERT_TRUE(loop->SetArp(lesson.Finish()));
	grid.GrainSamps = 16;
	EXPECT_FALSE(loop->SetQuantisation(grid));

	loop->BeginDeliveryBlock();
	grid.GrainSamps = 4000;
	EXPECT_TRUE(loop->SetQuantisation(grid));
	grid.Fraction = MidiQuantisationFraction::Third;
	EXPECT_TRUE(loop->SetQuantisation(grid));
	EXPECT_FALSE(loop->SetArp({}));
	MidiLoopCapturingSink sink;
	loop->ReadBlock(0, 501, sink);
	loop->EndDeliveryBlock();
	ASSERT_EQ(3u, sink.events.size());
	EXPECT_EQ(500u, sink.events.back().sampleOffset);
	ASSERT_TRUE(loop->SetArp({}));
	sink.Clear();
	loop->ReadBlock(501, 1, sink);
	ASSERT_EQ(2u, sink.events.size());
	EXPECT_TRUE(sink.events.front().IsNoteOff());
	EXPECT_EQ(80, sink.events.back().data2);

	loop->StartRecord();
	grid.GrainSamps = 16;
	ASSERT_TRUE(loop->SetQuantisation(grid));
	loop->InheritArp(lesson.Finish());
	loop->ReplaceRecordedEvents(raw.data(), raw.size(), 8000);
	ASSERT_TRUE(loop->SetQuantisation(grid));
	EXPECT_TRUE(loop->ArpTooDense());
	EXPECT_EQ(80, loop->ProjectPlaybackEvents().front().data2);
}

TEST(MidiLoop, DenseRetriggerCompletionFallsBackToSnappedDryNotesAndPreservesRaw)
{
	auto loop = std::make_unique<MidiLoop>(48000.f, 0);
	loop->StartRecord();
	MidiQuantisationSettings grid;
	grid.Enabled = true;
	grid.GrainSamps = 4000;
	ASSERT_TRUE(loop->SetQuantisation(grid));
	loop->InheritArp(midi::ArpPattern::Rising(1));
	const std::array notes{MidiEvent::MakeNoteOn(200, 0, 60, 80), MidiEvent::MakeNoteOff(4999200, 0, 60)};
	loop->ReplaceRecordedEvents(notes.data(), notes.size(), 5000000);
	ASSERT_TRUE(loop->ArpTooDense());
	const auto playback = loop->ProjectPlaybackEvents();
	ASSERT_FALSE(playback.empty());
	EXPECT_EQ(0u, playback.front().sampleOffset);
	MidiEvent raw{};
	ASSERT_TRUE(loop->TryGetEvent(0, raw));
	EXPECT_EQ(200u, raw.sampleOffset);
}

TEST(MidiLoop, ArpShiftedReleaseAtZeroDoesNotResurrectThePreviousLap) {
	auto loop = std::make_unique<MidiLoop>(44100.f, 0);
	const std::array raw{MidiEvent::MakeNoteOn(6000, 0, 60, 80), MidiEvent::MakeNoteOff(7000, 0, 60)};
	loop->ReplaceRecordedEvents(raw.data(), raw.size(), 8000);
	MidiQuantisationSettings grid;
	grid.GrainSamps = 2000;
	grid.Fraction = MidiQuantisationFraction::Half;
	grid.PhaseOffsetSamps = 1000;
	ASSERT_TRUE(loop->SetQuantisation(grid));
	midi::ArpLesson lesson;
	lesson.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 99));
	ASSERT_TRUE(loop->SetArp(lesson.Finish()));
	const auto projected = loop->ProjectPlaybackEvents();
	ASSERT_EQ(2u, projected.size());
	EXPECT_EQ(7000u, projected.front().sampleOffset);
	EXPECT_EQ(7750u, projected.back().sampleOffset);

	grid.PhaseOffsetSamps = 0;
	ASSERT_TRUE(loop->SetQuantisation(grid));
	const std::array tail{MidiEvent{0, 0xb0, 64, 127}, MidiEvent{2000, 0xb0, 64, 0},
		MidiEvent::MakeNoteOn(6000, 0, 60, 80)};
	loop->ReplaceRecordedEvents(tail.data(), tail.size(), 8000);
	const auto clipped = loop->ProjectPlaybackEvents();
	ASSERT_EQ(4u, clipped.size());
	EXPECT_EQ(6000u, clipped.front().sampleOffset);
}

TEST(MidiLoop, ArpBypassChasesPedalTailsEvenAfterSkippedDryPublication) {
	auto loop = std::make_unique<MidiLoop>(44100.f, 0);
	const std::array raw{MidiEvent::MakeNoteOn(0, 0, 60, 80), MidiEvent{100, 0xb0, 64, 127},
		MidiEvent::MakeNoteOff(200, 0, 60), MidiEvent{500, 0xb0, 64, 0}};
	loop->ReplaceRecordedEvents(raw.data(), raw.size(), 8000);
	MidiQuantisationSettings grid;
	grid.GrainSamps = 2000;
	grid.Fraction = MidiQuantisationFraction::Half;
	ASSERT_TRUE(loop->SetQuantisation(grid));
	midi::ArpLesson lesson;
	lesson.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 99));
	ASSERT_TRUE(loop->SetArp(lesson.Finish()));
	MidiLoopCapturingSink sink;
	loop->ReadBlock(0, 300, sink);
	ASSERT_TRUE(loop->SetArp({}));
	auto edit = std::make_unique<MidiLoop::EditState>();
	ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	edit->Events[0].data2 = 70;
	ASSERT_TRUE(loop->PublishEdit(*edit));
	sink.Clear();
	loop->ReadBlock(300, 201, sink);
	ASSERT_EQ(5u, sink.events.size());
	EXPECT_TRUE(sink.events[0].IsNoteOff());
	EXPECT_EQ(64, sink.events[1].data1);
	EXPECT_EQ(127, sink.events[1].data2);
	EXPECT_EQ(70, sink.events[2].data2);
	EXPECT_TRUE(sink.events[3].IsNoteOff());
	EXPECT_EQ(300u, sink.events[3].sampleOffset);
	EXPECT_EQ(500u, sink.events[4].sampleOffset);
	EXPECT_EQ(0, sink.events[4].data2);
}
