#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <sstream>
#include <vector>

#include "gtest/gtest.h"
#include "../engine/EngineTestBuilders.h"
#include "MidiTestSinks.h"
#include "engine/LoopTake.h"
#include "graphics/MidiModel.h"
#include "io/NativeMidiSidecar.h"
#include "midi/MidiEditOperations.h"
#include "midi/MidiEvent.h"
#include "midi/MidiGridTargets.h"
#include "midi/MidiLoop.h"
#include "midi/MidiOverdub.h"
#include "midi/MidiQuantisation.h"

using engine::LoopTake;
using midi::MidiEvent;
using midi::MidiLoop;
using midi::MidiLoopState;
using graphics::MidiModel;
using graphics::MidiModelParams;
using midi::MidiQuantisationFraction;
using midi::MidiQuantisationSettings;
using base::Audible;
using test::MakeLoopTake;
using test::MidiLoopCapturingSink;
using test::MidiLoopCapturingOutputSink;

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
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(100u, 3u, 64u, 90u), "Keys", 100u));
	take->PunchOut();
	take->Play(0u, 200u, 0u);

	ASSERT_EQ(0u, take->GetMidiLoops()[0]->EventCount());
	EXPECT_FALSE(take->ArpStreams().at(0).Attack);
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
	EXPECT_EQ(25u, target->ArpStreams().at(0).Attack);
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

TEST(MidiLoopTriggerCapture, PedalSurvivesSidecarWrapAndRelocationWithExactValue)
{
	MidiLoop source;
	source.StartRecord();
	ASSERT_TRUE(source.RecordEvent({5u, 0xb1u, 64u, 38u}));
	ASSERT_TRUE(source.RecordEvent({80u, 0xb1u, 64u, 81u}));
	ASSERT_TRUE(source.NormalizeTriggerCapture(100u, 2));
	source.EndRecord(100u);
	MidiLoop::ExportState saved;
	ASSERT_TRUE(source.SnapshotForExport(saved));
	io::NativeMidiSidecar::Stream asset;
	asset.LogicalLength = 100u;
	for (const auto& e : source.ProjectPlaybackEvents())
		asset.Events.push_back({e.sampleOffset, e.status, e.data1, e.data2, e.flags});
	std::stringstream bytes(std::ios::in | std::ios::out | std::ios::binary);
	ASSERT_TRUE(io::NativeMidiSidecar::ToStream(asset, bytes));
	bytes.seekg(0);
	const auto loaded = io::NativeMidiSidecar::FromStream(bytes);
	ASSERT_TRUE(loaded);
	ASSERT_EQ(2u, loaded->Events.size());
	for (std::size_t i = 0; i < 2u; ++i)
	{
		const auto& e = loaded->Events[i];
		saved.Events[i] = {e.SampleOffset, e.Status, e.Data1, e.Data2, e.Flags};
	}
	MidiLoop loop;
	ASSERT_TRUE(loop.RestoreFromExport(saved));
	MidiLoopCapturingSink sink;
	loop.ReadBlock(0u, 105u, sink);
	ASSERT_EQ(3u, sink.events.size());
	EXPECT_EQ(81u, sink.events[0].data2);
	EXPECT_EQ(7u, sink.events[1].sampleOffset);
	EXPECT_EQ(38u, sink.events[1].data2);
	EXPECT_EQ(82u, sink.events[2].sampleOffset);
	loop.ReadBlock(105u, 5u, sink);
	ASSERT_EQ(4u, sink.events.size());
	EXPECT_EQ(38u, sink.events.back().data2);
	loop.RequestRelocationChase();
	loop.ReadBlock(90u, 1u, sink);
	ASSERT_EQ(5u, sink.events.size());
	EXPECT_EQ(81u, sink.events.back().data2);
	loop.FlushPlaybackHeldNotes(91u, sink);
	ASSERT_EQ(6u, sink.events.size());
	EXPECT_EQ(0u, sink.events.back().data2);
}

TEST(MidiLoopTriggerCapture, ControllerStaysBetweenSameSampleKeyEdges)
{
	MidiLoop loop;
	const std::array events{MidiEvent::MakeNoteOn(1u, 0u, 60u, 90u),
		MidiEvent::MakeNoteOn(5u, 0u, 62u, 92u), MidiEvent{5u, 0xb0u, 64u, 91u},
		MidiEvent::MakeNoteOff(5u, 0u, 60u), MidiEvent::MakeNoteOff(9u, 0u, 62u)};
	loop.ReplaceRecordedEvents(events.data(), events.size(), 100u);
	MidiLoop::ExportState saved;
	ASSERT_TRUE(loop.SnapshotForExport(saved));
	ASSERT_EQ(events.size(), saved.EventCount);
	for (std::size_t i = 0; i < events.size(); ++i) EXPECT_EQ(events[i].status, saved.Events[i].status);
}

TEST(MidiOverdubSession, ReplacesOnlyWindowAndRestoresBothPedalsAtPunchEdges)
{
	MidiLoop source;
	const std::array events{MidiEvent{2u, 0xb2u, 64u, 88u}, MidiEvent{24u, 0xb2u, 7u, 9u},
		MidiEvent{29u, 0xb2u, 64u, 102u}, MidiEvent{70u, 0xb2u, 64u, 20u}};
	source.ReplaceRecordedEvents(events.data(), events.size(), 100u);
	midi::MidiOverdubSession session;
	session.Begin(1u);
	session.SetSource(0u, source, 100u, 0u);
	ASSERT_TRUE(session.AppendLiveEvent(0u, {10u, 0xb2u, 64u, 79u}, true));
	session.OpenPunch(20u);
	ASSERT_TRUE(session.AppendLiveEvent(0u, {25u, 0xb2u, 74u, 44u}, true));
	session.ClosePunch(50u);
	ASSERT_TRUE(session.AppendLiveEvent(0u, {49u, 0xb2u, 64u, 91u}, true));
	ASSERT_TRUE(session.AppendLiveEvent(0u, {50u, 0xb2u, 64u, 0u}, true));
	const auto merged = session.Merge(0u, 100u, false);
	const std::array values{88u, 79u, 44u, 91u, 102u, 20u};
	const std::array times{2u, 20u, 25u, 49u, 50u, 70u};
	ASSERT_EQ(values.size(), merged.size());
	for (std::size_t i = 0; i < values.size(); ++i)
	{
		EXPECT_EQ(values[i], merged[i].data2);
		EXPECT_EQ(times[i], merged[i].sampleOffset);
	}
}

TEST(MidiOverdubSession, RebasedSourcePreservesControllerAfterSameSampleRelease)
{
	MidiLoop source;
	const std::array events{MidiEvent::MakeNoteOn(10u, 2u, 60u, 90u),
		MidiEvent::MakeNoteOff(50u, 2u, 60u), MidiEvent{50u, 0xb2u, 64u, 95u}};
	source.ReplaceRecordedEvents(events.data(), events.size(), 100u);
	midi::MidiOverdubSession session;
	session.Begin(1u);
	session.SetSource(0u, source, 100u, 5u);
	const auto merged = session.Merge(0u, 200u, false);
	ASSERT_EQ(6u, merged.size());
	for (auto index : {1u, 4u})
	{
		EXPECT_TRUE(merged[index].IsNoteOff());
		EXPECT_TRUE(merged[index + 1u].IsSustain());
		EXPECT_EQ(merged[index].sampleOffset, merged[index + 1u].sampleOffset);
	}
}

TEST(MidiOverdubSession, RejectsControllerOverflowAtAppendAndRepeatedSourceMerge)
{
	midi::MidiOverdubSession session;
	session.Begin(1u);
	session.OpenPunch(0u);
	const MidiEvent control{1u, 0xb0u, 11u, 23u};
	for (auto i = 0u; i < MidiLoop::Capacity(); ++i)
		ASSERT_TRUE(session.AppendLiveEvent(0u, control, true));
	EXPECT_FALSE(session.Overflowed());
	EXPECT_FALSE(session.AppendLiveEvent(0u, control, true));
	EXPECT_TRUE(session.Overflowed());
	session.Begin(1u);
	MidiLoop source;
	source.ReplaceRecordedEvents(&control, 1u, 10u);
	session.SetSource(0u, source, 10u, 0u);
	EXPECT_EQ(MidiLoop::Capacity(), session.Merge(0u, 40960u, false).size());
	EXPECT_FALSE(session.Overflowed());
	session.Merge(0u, 40970u, false);
	EXPECT_TRUE(session.Overflowed());
}
