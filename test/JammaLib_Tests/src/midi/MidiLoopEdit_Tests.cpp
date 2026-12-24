#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <thread>
#include <vector>

#include "gtest/gtest.h"
#include "../engine/EngineTestBuilders.h"
#include "MidiTestSinks.h"
#include "actions/ActionUndoHistory.h"
#include "midi/MidiEditOperations.h"
#include "midi/MidiEvent.h"
#include "midi/MidiGridGesture.h"
#include "midi/MidiGridTargets.h"
#include "midi/MidiLoop.h"
#include "midi/MidiLoopEditUndo.h"
#include "midi/MidiQuantisation.h"

using midi::IMidiSink;
using midi::MidiEvent;
using midi::MidiLoop;
using midi::MidiLoopState;
using midi::MidiQuantisationFraction;
using midi::MidiQuantisationSettings;
using test::MakeLoopTake;
using test::MidiLoopCapturingSink;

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
