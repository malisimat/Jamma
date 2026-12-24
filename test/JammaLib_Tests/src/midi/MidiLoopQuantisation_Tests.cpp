#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "../../TestPaths.h"
#include "../engine/EngineTestBuilders.h"
#include "MidiTestSinks.h"
#include "engine/LoopTake.h"
#include "engine/Quantiser.h"
#include "engine/Station.h"
#include "graphics/MidiModel.h"
#include "io/NativeMidiSidecar.h"
#include "midi/MidiEditOperations.h"
#include "midi/MidiEvent.h"
#include "midi/MidiGridTargets.h"
#include "midi/MidiLoop.h"
#include "midi/MidiQuantisation.h"

using engine::LoopTake;
using engine::Quantiser;
using midi::MidiEvent;
using midi::MidiLoop;
using graphics::MidiModel;
using graphics::MidiModelParams;
using midi::MidiQuantisationFraction;
using midi::MidiQuantisationSettings;
using engine::Station;
using engine::StationParams;
using base::Audible;
using test::MakeLoopTake;
using test::MakeTestStation;
using test::MidiLoopCapturingSink;
using test::MidiLoopCapturingOutputSink;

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
	auto station = MakeTestStation("global-mode-station");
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
	auto station = MakeTestStation("local-edit-station");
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

	auto station = MakeTestStation("restored-deferred-station");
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
	auto station = MakeTestStation("phase-station");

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
	auto firstStation = MakeTestStation("global-phase-station-a");
	auto secondStation = MakeTestStation("global-phase-station-b");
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
	auto station = MakeTestStation("published-phase-station");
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
	take->Record({ 0u }, "visual-station", {}, {}, {}, 250u);
	take->EndMultiWrite(1000u, true, Audible::AUDIOSOURCE_ADC);
	take->Play(0u, 1000u, 0u);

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
