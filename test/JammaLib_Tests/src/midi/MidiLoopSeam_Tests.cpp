#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <sstream>
#include <vector>

#include "gtest/gtest.h"
#include "MidiTestSinks.h"
#include "io/NativeMidiSidecar.h"
#include "io/UserConfig.h"
#include "midi/MidiEditOperations.h"
#include "midi/MidiEvent.h"
#include "midi/MidiGridGesture.h"
#include "midi/MidiGridTargets.h"
#include "midi/MidiIndexedOutputSink.h"
#include "midi/MidiLoop.h"
#include "midi/MidiQuantisation.h"

using midi::MidiEvent;
using midi::MidiLoop;
using midi::MidiQuantisationFraction;
using midi::MidiQuantisationSettings;
using test::MidiLoopCapturingSink;
using test::MidiLoopCapturingOutputSink;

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
		const auto projected = loop.ProjectPlaybackEvents();
		ASSERT_FALSE(projected.empty());
		EXPECT_TRUE(std::ranges::all_of(projected, [](const auto& e) { return e.sampleOffset <= 1000; }));
		if (phase == 0)
		{
			ASSERT_EQ(2u, projected.size());
			EXPECT_TRUE(projected.front().IsNoteOn());
			EXPECT_EQ(88u, projected.front().data2);
			EXPECT_EQ(0u, projected.front().sampleOffset);
			EXPECT_TRUE(projected.back().IsNoteOff());
			EXPECT_EQ(64u, projected.back().data2);
		}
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
