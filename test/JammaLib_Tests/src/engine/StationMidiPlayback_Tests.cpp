#include "StationMidiInstrumentTestSupport.h"

#include <atomic>
#include <cmath>
#include "graphics/MidiModel.h"
#include "gui/GuiSlider.h"
#include "audio/PlaybackDelay.h"
#include "audio/PlaybackRate.h"
#include "midi/MidiDelivery.h"
#include "midi/MidiIndexedOutputSink.h"
#include "midi/MidiLoop.h"
#include "vst/ReservedMidiEvents.h"

using actions::TriggerAction;
using namespace test::station_midi;

TEST(StationMidiInstrument, SourceLossDitchRetriesRemovedTargetsPlaybackHeldRelease)
{
    auto station = MakeStation("removed-playback-source-loss");
    auto plugin = AddPlugin(station, L"fake-removed-playback-loss.dll");
    AllowAllMidiChannels(station);
    auto take = MakeMidiTake("removed-held-target");
    take->Record({}, station->Name(), { 0u }, { "lost" });
    ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 67u, 100u), "lost", 0u));
    ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "lost", 0u));
    take->Play(0u, 1000u, 0u);
    station->AddTake(take);
    auto healthy = MakeMidiTake("late-healthy-owner");
    healthy->Record({}, station->Name(), { 0u }, { "healthy" });
    ASSERT_TRUE(healthy->RecordMidiEvent(MidiEvent::MakeNoteOn(128u, 0u, 60u, 100u), "healthy", 0u));
    healthy->Play(0u, 10000u, 0u);
    station->AddTake(healthy);
    station->CommitChanges();
    RenderStationBlock(station, 0u);
    ASSERT_FALSE(plugin->Events.empty());
    plugin->Events.clear();
    unsigned int queued = 0u;
    while (queued < 10000u && station->TryEnqueueSyntheticLiveMidi(
        MidiEvent::MakeNoteOn(0u, 0u, 30u, 100u))) ++queued;
    ASSERT_GT(queued, 0u);
    ASSERT_LT(queued, 10000u);
    TriggerAction ditch;
    ditch.ActionType = TriggerAction::TRIGGER_DITCH;
    ditch.TargetId = take->Id();
    ditch.IsSourceLossCancellation = true;
    EXPECT_EQ(actions::DitchDisposition::Removed, station->OnAction(ditch).DitchResult);
    station->CommitChanges();
    ASSERT_EQ(1u, station->GetLoopTakeSnapshot().size());
    unsigned int releases = 0u;
    // The healthy owner starts after cancellation, while the release is queued.
    for (unsigned int block = 1u; block <= (queued + 63u) / 64u + 2u; ++block)
    {
        station->FlushPendingLostLiveMidiNotes();
        RenderStationBlock(station, block * 128u);
        for (const auto& event : plugin->Events)
        {
            if (event.IsNoteOff() && event.data1 == 67u) ++releases;
            EXPECT_FALSE(event.IsNoteOff() && event.data1 == 60u);
        }
        plugin->Events.clear();
    }
    EXPECT_EQ(1u, releases);
}

TEST(StationMidiInstrument, SourceLossPlaybackReleasePreservesHealthyOwnershipAcrossPublication)
{
    for (const bool healthyPlayback : { false, true })
    {
        SCOPED_TRACE(healthyPlayback ? "playback" : "live");
        auto station = MakeStation("overlapping-playback-loss");
        auto plugin = AddPlugin(station, L"fake-overlap.dll");
        AllowAllMidiChannels(station);
        auto cancelled = MakeMidiTake("cancelled");
        cancelled->Record({}, station->Name(), { 0u }, { "lost" });
        ASSERT_TRUE(cancelled->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "lost", 0u));
        ASSERT_TRUE(cancelled->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 61u, 100u), "lost", 0u));
        cancelled->Play(0u, 1000u, 0u);
        station->AddTake(cancelled);
        if (healthyPlayback)
        {
            auto healthy = MakeMidiTake("healthy");
            healthy->Record({}, station->Name(), { 0u }, { "healthy" });
            ASSERT_TRUE(healthy->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "healthy", 0u));
            healthy->Play(0u, 1000u, 0u);
            station->AddTake(healthy);
        }
        else
        {
            const auto on = MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u);
            station->ObservePhysicalMidiForRecording(on, "healthy");
            ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(on));
        }
        const auto lostLive = MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u);
        station->ObservePhysicalMidiForRecording(lostLive, "lost");
        ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(lostLive));
        station->CommitChanges();
        RenderStationBlock(station, 0u, 64u);
        plugin->Events.clear();
        TriggerAction ditch;
        ditch.ActionType = TriggerAction::TRIGGER_DITCH;
        ditch.TargetId = cancelled->Id();
        ditch.IsSourceLossCancellation = true;
        ASSERT_EQ(actions::DitchDisposition::Removed, station->OnAction(ditch).DitchResult);
        station->FlushLiveHeldMidiNotesForDevice("lost");
        // Exercise the old published take list as well as its replacement.
        RenderStationBlock(station, 64u, 64u);
        station->CommitChanges();
        RenderStationBlock(station, 128u, 64u);
        station->FlushPendingLostLiveMidiNotes();
        RenderStationBlock(station, 192u, 64u);
        ASSERT_EQ(1u, plugin->Events.size());
        EXPECT_TRUE(plugin->Events[0].IsNoteOff());
        EXPECT_EQ(61u, plugin->Events[0].data1);
    }
}

TEST(StationMidiInstrument, SourceLossPlaybackReleaseUsesItsDestination)
{
    for (const bool rerouteWhileHeld : { false, true })
    {
        SCOPED_TRACE(rerouteWhileHeld ? "rerouted held note" : "original route");
        auto station = MakeStation("routed-playback-loss");
        auto livePlugin = AddPlugin(station, L"fake-live-destination.dll");
        auto playbackPlugin = AddPlugin(station, L"fake-playback-destination.dll");
        AllowAllMidiChannels(station);
        ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{playbackPlugin->StateId()}}, station->RackRevision()));
        ASSERT_TRUE(station->SetMidiChannelRoute(1u, {{livePlugin->StateId()}}, station->RackRevision()));
        auto take = MakeMidiTake("routed-cancelled");
        take->Record({}, station->Name(), { 0u }, { "lost" });
        ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "lost", 0u));
        take->Play(0u, 1000u, 0u);
        station->AddTake(take);
        station->CommitChanges();
        const auto on = MidiEvent::MakeNoteOn(0u, rerouteWhileHeld ? 0u : 1u, 60u, 100u);
        station->ObservePhysicalMidiForRecording(on, "healthy");
        ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(on));
        RenderStationBlock(station, 0u, 64u);
        ASSERT_EQ(rerouteWhileHeld ? 0u : 1u, livePlugin->Events.size());
        ASSERT_EQ(rerouteWhileHeld ? 2u : 1u, playbackPlugin->Events.size());
        livePlugin->Events.clear();
        playbackPlugin->Events.clear();
        if (rerouteWhileHeld)
        {
            ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{livePlugin->StateId()}}, station->RackRevision()));
            const auto off = MidiEvent::MakeNoteOff(64u, 0u, 60u);
            station->ObservePhysicalMidiForRecording(off, "healthy");
            ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(off));
            RenderStationBlock(station, 64u, 64u);
            ASSERT_EQ(1u, playbackPlugin->Events.size());
            EXPECT_TRUE(playbackPlugin->Events[0].IsNoteOff());
            EXPECT_EQ(60u, playbackPlugin->Events[0].data1);
            station->AcknowledgeAudioBoundary();
            station->ReleaseRetiredAudioStates();
            livePlugin->Events.clear();
            playbackPlugin->Events.clear();
        }
        TriggerAction ditch;
        ditch.ActionType = TriggerAction::TRIGGER_DITCH;
        ditch.TargetId = take->Id();
        ditch.IsSourceLossCancellation = true;
        ASSERT_EQ(actions::DitchDisposition::Removed, station->OnAction(ditch).DitchResult);
        RenderStationBlock(station, 64u, 64u);
        station->CommitChanges();
        RenderStationBlock(station, 128u, 64u);
        EXPECT_TRUE(livePlugin->Events.empty());
        if (rerouteWhileHeld)
            EXPECT_TRUE(playbackPlugin->Events.empty()); // Old voice was released at reroute.
        else
        {
            ASSERT_EQ(1u, playbackPlugin->Events.size());
            EXPECT_TRUE(playbackPlugin->Events[0].IsNoteOff());
            EXPECT_EQ(60u, playbackPlugin->Events[0].data1);
        }
    }
}

TEST(StationMidiInstrument, ManyHeldReleasesRetryAcrossBoundedPluginBlocks)
{
	auto station = MakeStation("many-release-recovery");
	auto plugin = AddPlugin(station, L"fake-many-release.dll");
	plugin->MaxAcceptedPerBlock = 256u;
	auto take = MakeMidiTake("many-release-take");
	take->Record({}, station->Name(), { 0u }, { "Keys" });
	take->Play(0u, 1024u, 0u);
	std::vector<MidiEvent> attacks;
	for (unsigned int i = 0u; i < 300u; ++i)
		attacks.push_back(MidiEvent::MakeNoteOn(i < 150u ? 0u : 128u,
			static_cast<std::uint8_t>(i / 128u), static_cast<std::uint8_t>(i % 128u), 100u));
	auto loop = take->GetMidiLoops().at(0u);
	loop->ReplaceRecordedEvents(attacks.data(), attacks.size(), 1024u);
	station->AddTake(take);
	station->CommitChanges();
	RenderStationBlock(station, 0u);
	RenderStationBlock(station, 128u);
	ASSERT_EQ(300u, std::count_if(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
		[](const MidiEvent& event) { return event.IsNoteOn(); }));

	take->Mute();
	RenderStationBlock(station, 256u);
	EXPECT_TRUE(loop->HeldNotes().none());
	EXPECT_EQ(256u, std::count_if(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
		[](const MidiEvent& event) { return event.IsNoteOff(); }));
	RenderStationBlock(station, 384u);
	EXPECT_EQ(300u, std::count_if(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
		[](const MidiEvent& event) { return event.IsNoteOff(); }));
}

TEST(StationMidiInstrument, PartialFanoutAcceptanceRetainsTheAudibleLoopNote)
{
	auto station = MakeStation("partial-acceptance");
	auto rejected = AddPlugin(station, L"fake-rejected.dll");
	auto accepted = AddPlugin(station, L"fake-accepted.dll");
	rejected->MaxAcceptedPerBlock = 0u;
	auto take = MakeMidiTake("partial-acceptance-take");
	station->AddTake(take);
	station->CommitChanges();
	take->Record({}, station->Name(), { 0u }, { "Keys" });
	take->Play(0u, 256u, 0u);
	const auto attack = MidiEvent::MakeNoteOn(10u, 0u, 60u, 113u);
	auto loop = take->GetMidiLoops().at(0u);
	loop->ReplaceRecordedEvents(&attack, 1u, 256u);
	ASSERT_TRUE(station->SetMidiChannelRoute(0u, {}, station->RackRevision()));
	RenderStationBlock(station, 0u);
	EXPECT_TRUE(rejected->ProcessedEvents.empty());
	ASSERT_EQ(1u, accepted->ProcessedEvents.size());
	EXPECT_TRUE(accepted->ProcessedEvents[0].IsNoteOn());
	EXPECT_TRUE(loop->HeldNotes().test(midi::MidiLoop::NoteSlot(0u, 60u)));
	RenderStationBlock(station, 128u);
	RenderStationBlock(station, 256u);
	EXPECT_EQ(2u, std::count_if(accepted->ProcessedEvents.begin(), accepted->ProcessedEvents.end(),
		[](const MidiEvent& event) { return event.IsNoteOn(); }));
	ASSERT_EQ(3u, accepted->ProcessedEvents.size());
	EXPECT_TRUE(accepted->ProcessedEvents[1].IsNoteOff());
	EXPECT_EQ(256u, accepted->ProcessedEvents[1].sampleOffset);
	EXPECT_TRUE(accepted->ProcessedEvents[2].IsNoteOn());
	EXPECT_EQ(266u, accepted->ProcessedEvents[2].sampleOffset);
}

TEST(StationMidiInstrument, RepeatedSkippedBlocksKeepExactPendingPedalLift)
{
	auto station = MakeStation("skipped-pedal");
	auto plugin = AddPlugin(station, L"fake-skipped-pedal.dll");
	AllowAllMidiChannels(station);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent{0u, 0xb0u, 64u, 87u}));
	RenderStationBlock(station, 0u);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent{128u, 0xb0u, 64u, 29u}));
	for (auto sample : {128u, 256u})
	{
		plugin->SkipNextProcess = true;
		RenderStationBlock(station, sample);
		ASSERT_EQ(1u, plugin->ProcessedEvents.size());
	}
	RenderStationBlock(station, 384u);
	RenderStationBlock(station, 512u);
	ASSERT_EQ(2u, plugin->ProcessedEvents.size());
	EXPECT_TRUE(plugin->ProcessedEvents.back().IsSustain());
	EXPECT_EQ(29u, plugin->ProcessedEvents.back().data2);
}

TEST(StationMidiInstrument, SkippedPluginBlockFlushesContinuationAndDropsStaleController)
{
	auto station = MakeStation("skipped-editor-block");
	auto plugin = AddPlugin(station, L"fake-skipped-editor.dll");
	auto take = MakeMidiTake("skipped-editor-take");
	take->Record({}, station->Name(), { 0u }, { "Keys" });
	take->Play(0u, 256u, 0u);
	const std::array source = { MidiEvent::MakeNoteOn(10u, 0u, 60u, 113u),
		MidiEvent{ 20u, 0xB0u, 74u, 99u, 0u } };
	auto loop = take->GetMidiLoops().at(0u);
	loop->ReplaceRecordedEvents(source.data(), source.size(), 256u);
	station->AddTake(take);
	station->CommitChanges();
	plugin->SkipNextProcess = true;
	RenderStationBlock(station, 0u);
	EXPECT_TRUE(plugin->ProcessedEvents.empty());
	RenderStationBlock(station, 128u);
	EXPECT_TRUE(loop->HeldNotes().none());
	EXPECT_EQ(0u, std::count_if(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
		[](const MidiEvent& event) { return event.MessageType() == 0xB0u; }));
	RenderStationBlock(station, 256u);
	const auto on = std::find_if(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
		[](const MidiEvent& event) { return event.IsNoteOn(); });
	ASSERT_NE(plugin->ProcessedEvents.end(), on);
	EXPECT_EQ(266u, on->sampleOffset);
	const auto cc = std::find_if(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
		[](const MidiEvent& event) { return event.MessageType() == 0xB0u; });
	ASSERT_NE(plugin->ProcessedEvents.end(), cc);
	EXPECT_EQ(276u, cc->sampleOffset);
}

TEST(StationMidiInstrument, RecordedMidiIsDelayedWhileLiveInputIsImmediate)
{
	auto station = MakeStation("recorded-delay-live-immediate");
	auto plugin = AddPlugin(station, L"fake-recorded-delay.dll");
	AllowAllMidiChannels(station);
	auto take = MakeMidiTake("recorded-delay");
	take->Record({}, station->Name(), { 0u }, { "source" });
	take->Play(0u, 1000u, 0u);
	const std::array events{ MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u),
		MidiEvent::MakeNoteOff(64u, 0u, 60u) };
	take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(events.data(), events.size(), 1000u);
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(8u, 0u, 62u, 100u)));
	RenderStationBlock(station, 0u);
	ASSERT_EQ(1u, plugin->ProcessedEvents.size());
	EXPECT_EQ(62u, plugin->ProcessedEvents[0].data1);
	EXPECT_EQ(8u, plugin->ProcessedEvents[0].sampleOffset);
	ASSERT_EQ(1u, plugin->RealtimeFlags.size());
	EXPECT_TRUE(plugin->RealtimeFlags[0]);
	RenderStationBlock(station, 128u);
	EXPECT_EQ(1u, plugin->ProcessedEvents.size());
	RenderStationBlock(station, 256u);
	ASSERT_EQ(3u, plugin->ProcessedEvents.size());
	EXPECT_EQ(60u, plugin->ProcessedEvents[1].data1);
	EXPECT_EQ(256u, plugin->ProcessedEvents[1].sampleOffset);
	EXPECT_TRUE(plugin->ProcessedEvents[2].IsNoteOff());
	EXPECT_EQ(320u, plugin->ProcessedEvents[2].sampleOffset);
	EXPECT_FALSE(plugin->RealtimeFlags[1]);
	EXPECT_FALSE(plugin->RealtimeFlags[2]);
}

TEST(StationMidiInstrument, AuditionRetiresOnlyTheExcludedRouteAndChasesStillHeldNotesOnReturn)
{
	auto station = MakeStation("audition");
	auto plugin = AddPlugin(station, L"fake-audition.dll");
	auto take = MakeMidiTake("siblings");
	take->Record({}, station->Name(), {0u}, {"first", "second"});
	take->Play(0u, 1600u, 0u);
	const auto& streams = take->GetMidiLoops();
	ASSERT_EQ(2u, streams.size());
	const std::array first{MidiEvent{0u, 0xb0u, 64u, 127u}, MidiEvent::MakeNoteOn(8u, 0u, 60u, 100u),
		MidiEvent::MakeNoteOn(16u, 0u, 65u, 100u), MidiEvent::MakeNoteOn(320u, 0u, 67u, 100u),
		MidiEvent::MakeNoteOff(336u, 0u, 67u), MidiEvent{430u, 0xb0u, 64u, 0u},
		MidiEvent::MakeNoteOn(440u, 0u, 68u, 100u), MidiEvent::MakeNoteOff(470u, 0u, 65u),
		MidiEvent::MakeNoteOff(512u, 0u, 68u), MidiEvent::MakeNoteOff(840u, 0u, 60u)};
	const std::array second{MidiEvent::MakeNoteOn(16u, 0u, 65u, 100u), MidiEvent::MakeNoteOn(320u, 0u, 62u, 100u),
		MidiEvent{400u, 0x90u, 62u, 0u}, MidiEvent::MakeNoteOff(480u, 0u, 65u)};
	streams[0]->ReplaceRecordedEvents(first.data(), first.size(), 1600u);
	streams[1]->ReplaceRecordedEvents(second.data(), second.size(), 1600u);
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	for (auto sample : {0u, 128u, 256u}) RenderStationBlock(station, sample);
	auto& events = plugin->ProcessedEvents;
	ASSERT_EQ(4u, events.size());
	events.clear();
	streams[0]->AuditionExcludedAudio = true;
	plugin->MaxAcceptedPerBlock = 1u; // Pedal up accepted, note-off needs retry.
	RenderStationBlock(station, 384u);
	ASSERT_EQ(1u, events.size());
	EXPECT_EQ(0xb0u, events[0].MessageType());
	EXPECT_EQ(64u, events[0].data1);
	EXPECT_EQ(0u, events[0].data2);
	streams[0]->AuditionExcludedAudio = false;
	plugin->MaxAcceptedPerBlock = 100u;
	for (auto sample : {512u, 640u, 768u, 896u, 1024u}) RenderStationBlock(station, sample);
	// 67 was fully buffered and cancelled. 65 still had a sibling owner.
	ASSERT_EQ(8u, events.size());
	const auto check = [&](unsigned index, unsigned sample, unsigned pitch, bool attack) {
		EXPECT_EQ(sample, events[index].sampleOffset);
		EXPECT_EQ(pitch, events[index].data1);
		EXPECT_TRUE(attack ? events[index].IsNoteOn() : events[index].IsNoteOff());
	};
	check(1, 512, 60, false);
	check(2, 576, 62, true);
	check(3, 656, 62, false);
	check(4, 736, 65, false);
	// Reconstruct the physical pedal value before the delayed attack.
	EXPECT_TRUE(events[5].IsSustain());
	EXPECT_EQ(0u, events[5].data2);
	EXPECT_EQ(768u, events[5].sampleOffset);
	check(6, 768, 60, true);
	check(7, 1096, 60, false);
}

TEST(StationMidiInstrument, AuditionReturnsToSustainedArpWithOneControllerAndNoSiblingRetrigger)
{
	auto station = MakeStation("arp-audition");
	auto plugin = AddPlugin(station, L"arp-audition.dll");
	auto take = MakeMidiTake("phrase");
	take->Record({}, station->Name(), {0u}, {"one", "two"});
	take->Play(0u, 4096u, 0u);
	auto grid = take->MidiQuantisation();
	grid.GrainSamps = 1024;
	grid.Fraction = midi::MidiQuantisationFraction::Whole;
	grid.Enabled = false;
	take->SetMidiQuantisation(grid);
	ASSERT_TRUE(take->FinishMidiRestore()); // Publish the pending grid before compiling the phrase.
	auto lead = take->GetMidiLoops().at(0);
	const std::array source{MidiEvent::MakeNoteOn(0, 0, 60, 90), MidiEvent{12, 0xb0, 64, 88},
		MidiEvent::MakeNoteOff(32, 0, 60), MidiEvent{256, 0xb0, 74, 59}, MidiEvent{600, 0xb0, 64, 17}};
	lead->ReplaceRecordedEvents(source.data(), source.size(), 4096);
	ASSERT_TRUE(lead->SetArp(midi::ArpPattern::Rising(1)));
	const std::array sibling{MidiEvent::MakeNoteOn(0, 0, 67, 75), MidiEvent::MakeNoteOff(700, 0, 67)};
	take->GetMidiLoops().at(1)->ReplaceRecordedEvents(sibling.data(), sibling.size(), 4096);
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(64u));
	RenderStationBlock(station, 0);
	auto& events = plugin->ProcessedEvents;
	ASSERT_EQ(2, std::ranges::count_if(events, [](const auto& event) { return event.IsNoteOn(); }));
	std::erase_if(events, [](const auto& event) { return event.IsControlChange(); });
	lead->AuditionExcludedAudio = true;
	RenderStationBlock(station, 128);
	ASSERT_EQ(3u, events.size());
	EXPECT_TRUE(events[2].IsNoteOff());
	EXPECT_EQ(60, events[2].data1);
	lead->AuditionExcludedAudio = false;
	for (auto at : {256u, 384u, 512u, 640u, 768u}) RenderStationBlock(station, at);
	ASSERT_EQ(7u, events.size());
	EXPECT_EQ(320u, events[3].sampleOffset);
	EXPECT_EQ(74, events[3].data1);
	EXPECT_EQ(59, events[3].data2);
	EXPECT_TRUE(events[4].IsNoteOn());
	EXPECT_EQ(60, events[4].data1);
	EXPECT_EQ(320u, events[4].sampleOffset);
	EXPECT_TRUE(events[5].IsNoteOff());
	EXPECT_EQ(60, events[5].data1);
	EXPECT_EQ(664u, events[5].sampleOffset);
	EXPECT_TRUE(events[6].IsNoteOff());
	EXPECT_EQ(67, events[6].data1);
	EXPECT_EQ(764u, events[6].sampleOffset);
}

TEST(StationMidiInstrument, AuditionRestoresPedalOnlyTailAfterExcludedArpBypass)
{
	for (const auto boundary : {0, 23, 110})
	{
		const auto lift = boundary == 23 ? 256u : 300u;
		auto station = MakeStation("bypass");
		auto plugin = AddPlugin(station, L"bypass.dll");
		auto take = MakeMidiTake("pedal");
		take->Record({}, station->Name(), {0u}, {"Keys"});
		take->Play(0u, 1024u, 0u);
		auto grid = take->MidiQuantisation();
		grid.GrainSamps = 1024;
		grid.Enabled = false;
		take->SetMidiQuantisation(grid);
		ASSERT_TRUE(take->FinishMidiRestore()); // Publish the pending grid before compiling the phrase.
		auto stream = take->GetMidiLoops().front();
		std::vector<MidiEvent> source{MidiEvent{0, 0xb0, 64, 93}, MidiEvent::MakeNoteOn(8, 0, 60, 100),
			MidiEvent::MakeNoteOff(60, 0, 60)};
		if (boundary == 110) source.push_back({256, 0xb0, 64, 110});
		source.push_back({lift, 0xb0, 64, 23});
		stream->ReplaceRecordedEvents(source.data(), source.size(), 1024);
		ASSERT_TRUE(stream->SetArp(midi::ArpPattern::Rising(1)));
		station->AddTake(take);
		station->CommitChanges();
		RenderStationBlock(station, 0);
		stream->AuditionExcludedAudio = true;
		ASSERT_TRUE(stream->SetArp(std::nullopt));
		RenderStationBlock(station, 128);
		auto& events = plugin->ProcessedEvents;
		events.clear();
		stream->AuditionExcludedAudio = false;
		RenderStationBlock(station, 256);
		ASSERT_EQ(lift == 256u ? 1u : 4u, events.size());
		if (lift > 256u)
		{
			EXPECT_TRUE(events[0].IsSustain());
			EXPECT_EQ(boundary == 110 ? 110 : 93, events[0].data2);
			EXPECT_TRUE(events[1].IsNoteOn());
			EXPECT_TRUE(events[2].IsNoteOff());
			EXPECT_EQ(256u, events[2].sampleOffset);
		}
		EXPECT_EQ(lift, events.back().sampleOffset);
		EXPECT_EQ(23, events.back().data2);
	}
}

TEST(StationMidiInstrument, AuditionReturnChasesExactPedalBeforeHeldAttackAndRespectsBoundaryLift)
{
	for (const auto lift : {256u, 300u})
	{
		auto station = MakeStation("audition-pedal");
		auto plugin = AddPlugin(station, L"audition-pedal.dll");
		auto take = MakeMidiTake("recorded");
		take->Record({}, station->Name(), {0u}, {"Keys"});
		take->Play(0u, 1024u, 0u);
		auto stream = take->GetMidiLoops().at(0);
		const std::array source{MidiEvent{0u, 0xb0u, 64u, 93u}, MidiEvent::MakeNoteOn(8u, 0u, 60u, 100u),
			MidiEvent{lift, 0xb0u, 64u, 23u}, MidiEvent::MakeNoteOff(340u, 0u, 60u)};
		stream->ReplaceRecordedEvents(source.data(), source.size(), 1024u);
		station->AddTake(take);
		station->CommitChanges();
		RenderStationBlock(station, 0u);
		stream->AuditionExcludedAudio = true;
		RenderStationBlock(station, 128u);
		auto& events = plugin->ProcessedEvents;
		events.clear();
		stream->AuditionExcludedAudio = false;
		RenderStationBlock(station, 256u);
		const auto midGesture = lift > 256u;
		ASSERT_EQ(midGesture ? 4u : 3u, events.size());
		if (midGesture)
		{
			EXPECT_TRUE(events.front().IsSustain());
			EXPECT_EQ(93u, events.front().data2);
		}
		EXPECT_EQ(1, std::ranges::count_if(events, [](const auto& event) { return event.IsNoteOn(); }));
		EXPECT_EQ(1, std::ranges::count_if(events, [lift](const auto& event) {
			return event.IsSustain() && event.data2 == 23u && event.sampleOffset == lift;
		}));
		EXPECT_TRUE(events.back().IsNoteOff());
	}
}

TEST(StationMidiInstrument, DisconnectingChannelCableCancelsDelayedMidiAndPreservesOtherOwners)
{
	for (const auto disconnectSample : {128u, 384u})
		for (const bool survivingOwners : {false, true})
		{
			SCOPED_TRACE(disconnectSample);
			SCOPED_TRACE(survivingOwners);
			auto station = MakeStation("disconnect-delayed-channel");
			auto pluginA = AddPlugin(station, L"fake-disconnected-channel.dll");
			auto pluginB = AddPlugin(station, L"fake-surviving-channel.dll");
			AllowAllMidiChannels(station);
			auto take = MakeMidiTake("disconnected-channel-take");
			take->Record({}, station->Name(), {0u}, {"source"});
			take->Play(0u, 1000u, 0u);
			const std::array events{
				MidiEvent{0u, 0xb0u, 64u, 127u}, MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u),
				MidiEvent{0u, 0xb1u, 64u, 127u}, MidiEvent::MakeNoteOn(0u, 1u, 62u, 100u),
				MidiEvent{128u, 0xb0u, 64u, 0u}, MidiEvent::MakeNoteOff(512u, 0u, 60u),
				MidiEvent{512u, 0xb1u, 64u, 0u}, MidiEvent::MakeNoteOff(512u, 1u, 62u)};
			take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(events.data(), events.size(), 1000u);
			station->AddTake(take);
			if (survivingOwners)
			{
				auto explicitTake = MakeMidiTake("surviving-channel-owner");
				explicitTake->Record({}, station->Name(), {0u}, {"source"});
				explicitTake->Play(0u, 1000u, 0u);
				const std::array explicitEvents{
					MidiEvent{0u, 0xb0u, 64u, 127u}, MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u),
					MidiEvent{640u, 0xb0u, 64u, 0u}, MidiEvent::MakeNoteOff(640u, 0u, 60u)};
				explicitTake->GetMidiLoops().at(0u)->ReplaceRecordedEvents(
					explicitEvents.data(), explicitEvents.size(), 1000u);
				station->AddTake(explicitTake);
			}
			station->CommitChanges();
			std::vector<std::string> targets{pluginA->StateId()};
			if (survivingOwners) targets.push_back(pluginB->StateId());
			ASSERT_TRUE(station->SetMidiChannelRoute(0u, {targets}, station->RackRevision()));
			ASSERT_TRUE(station->SetMidiChannelRoute(1u, {{pluginA->StateId()}}, station->RackRevision()));
			ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
			ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 1u, 64u, 100u)));
			ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi({0u, 0xb1u, 64u, 127u}));
			for (auto sample = 0u; sample < disconnectSample; sample += 128u)
				RenderStationBlock(station, sample);
			// At 128 the channel-zero pedal-down is still queued; at 384 it is audible.
			targets = {pluginB->StateId()};
			ASSERT_TRUE(station->SetMidiChannelRoute(0u, {targets}, station->RackRevision()));
			for (auto sample = disconnectSample; sample <= 640u; sample += 128u)
				RenderStationBlock(station, sample);
			auto count = [](const auto& plugin, std::uint8_t status, std::uint8_t data1, std::uint8_t data2) {
				return std::count_if(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
					[=](const MidiEvent& event) { return event.status == status && event.data1 == data1 && event.data2 == data2; });
			};
			const auto attacks = (disconnectSample == 384u ? (survivingOwners ? 2 : 1) : 0);
			EXPECT_EQ(attacks, count(pluginA, 0x90u, 60u, 100u));
			EXPECT_EQ(attacks, count(pluginA, 0xb0u, 64u, 127u));
			const auto releases = disconnectSample == 384u ? 1 : 0;
			EXPECT_EQ(releases, count(pluginA, 0x80u, 60u, 0u));
			EXPECT_EQ(releases, count(pluginA, 0xb0u, 64u, 0u));
			EXPECT_EQ(1, count(pluginA, 0x91u, 62u, 100u));
			EXPECT_EQ(1, count(pluginA, 0x91u, 64u, 100u));
			EXPECT_EQ(0, count(pluginA, 0x81u, 62u, 0u));
			EXPECT_EQ(0, count(pluginA, 0x81u, 64u, 0u));
			EXPECT_EQ(0, count(pluginA, 0xb1u, 64u, 0u));
			EXPECT_EQ(survivingOwners ? 2 : 0, count(pluginB, 0x90u, 60u, 100u));
			EXPECT_EQ(0, count(pluginB, 0x80u, 60u, 0u));
			EXPECT_EQ(0, count(pluginB, 0xb0u, 64u, 0u));
			ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOff(768u, 1u, 64u)));
			ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi({768u, 0xb1u, 64u, 0u}));
			RenderStationBlock(station, 768u);
			RenderStationBlock(station, 896u);
			EXPECT_EQ(1, count(pluginA, 0x81u, 62u, 0u));
			EXPECT_EQ(1, count(pluginA, 0x81u, 64u, 0u));
			EXPECT_EQ(1, count(pluginA, 0xb1u, 64u, 0u));
			EXPECT_EQ(releases, count(pluginA, 0x80u, 60u, 0u));
			EXPECT_EQ(releases, count(pluginA, 0xb0u, 64u, 0u));
			EXPECT_EQ(survivingOwners ? 1 : 0, count(pluginB, 0x80u, 60u, 0u));
			EXPECT_EQ(survivingOwners ? 1 : 0, count(pluginB, 0xb0u, 64u, 0u));
		}
}

TEST(StationMidiInstrument, MutingCancelsFutureRecordedAttackBeforeDelivery)
{
	auto station = MakeStation("cancel-future-recorded");
	auto plugin = AddPlugin(station, L"fake-future-cancel.dll");
	auto take = MakeMidiTake("future-cancel");
	take->Record({}, station->Name(), { 0u }, { "source" });
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "source", 0u));
	take->Play(0u, 1000u, 0u);
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	RenderStationBlock(station, 0u);
	EXPECT_TRUE(plugin->ProcessedEvents.empty());
	ASSERT_TRUE(take->Mute());
	RenderStationBlock(station, 128u);
	RenderStationBlock(station, 256u);
	EXPECT_TRUE(std::none_of(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
		[](const MidiEvent& event) { return event.IsNoteOn() && event.data1 == 60u; }));
}

TEST(PlaybackDelay, PreservesImpulseOffsetAcrossBlockSplitsAndClear)
{
	audio::PlaybackDelay delay;
	ASSERT_TRUE(delay.Configure(5u));
	std::array<float, 3u> first{ 1.0f, 0.0f, 0.0f };
	std::array<float, 4u> second{};
	delay.Process(first.data(), static_cast<unsigned int>(first.size()));
	delay.Process(second.data(), static_cast<unsigned int>(second.size()));
	EXPECT_EQ(0.0f, first[0]);
	EXPECT_EQ(0.0f, first[1]);
	EXPECT_EQ(1.0f, second[2]);
	std::array<float, 3u> beforeClear{ 2.0f, 0.0f, 0.0f };
	delay.Process(beforeClear.data(), static_cast<unsigned int>(beforeClear.size()));
	delay.Clear();
	std::array<float, 6u> afterClear{};
	delay.Process(afterClear.data(), static_cast<unsigned int>(afterClear.size()));
	EXPECT_TRUE(std::all_of(afterClear.begin(), afterClear.end(),
		[](float value) { return value == 0.0f; }));
}

TEST(StationMidiInstrument, RecordedRouteDelayUsesDestinationSuffixLatency)
{
	for (const auto routeIndex : { 0u, 1u })
	{
		auto station = MakeStation("suffix-route-" + std::to_string(routeIndex));
		auto first = AddPlugin(station, L"fake-first-suffix.dll");
		auto second = AddPlugin(station, L"fake-second-suffix.dll");
		first->LatencySamps = 64;
		second->LatencySamps = 0;
		auto take = MakeMidiTake("suffix-take");
		take->Record({}, station->Name(), { 0u }, { "source" });
		ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "source", 0u));
		take->Play(0u, 1000u, 0u);
		station->AddTake(take);
		ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{(routeIndex == 0u ? first : second)->StateId()}}, station->RackRevision()));
		station->CommitChanges();
		ASSERT_EQ(64u, station->RecordedPlaybackLatencySamps());
		ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(128u));
		RenderStationBlock(station, 0u, 64u);
		EXPECT_TRUE(first->ProcessedEvents.empty());
		EXPECT_TRUE(second->ProcessedEvents.empty());
		RenderStationBlock(station, 64u, 64u);
		if (routeIndex == 0u)
		{
			ASSERT_EQ(1u, first->ProcessedEvents.size());
			EXPECT_EQ(64u, first->ProcessedEvents[0].sampleOffset);
			EXPECT_TRUE(second->ProcessedEvents.empty());
		}
		else
		{
			EXPECT_TRUE(first->ProcessedEvents.empty());
			EXPECT_TRUE(second->ProcessedEvents.empty());
		}
		RenderStationBlock(station, 128u, 64u);
		if (routeIndex == 1u)
		{
			ASSERT_EQ(1u, second->ProcessedEvents.size());
			EXPECT_EQ(128u, second->ProcessedEvents[0].sampleOffset);
			EXPECT_TRUE(first->ProcessedEvents.empty());
		}
	}
}

TEST(PlaybackDelay, RepeatedLatencyChangesRetainAtMostTwoProcessors)
{
	audio::PlaybackDelay delay;
	for (auto latency = 1u; latency <= 64u; ++latency)
	{
		ASSERT_TRUE(delay.Configure(latency));
		std::array<float, audio::PlaybackDelay::TransitionSamps> silence{};
		delay.Process(silence.data(), static_cast<unsigned int>(silence.size()));
		EXPECT_LE(delay.PublishedProcessorCount(), 2u);
	}
	ASSERT_TRUE(delay.Configure(64u));
	EXPECT_EQ(1u, delay.PublishedProcessorCount());
	EXPECT_EQ(64u, delay.ConfiguredDelaySamps());
}

TEST(StationMidiInstrument, RenderedRecordedImpulsesAlignAcrossUnequalPluginLatency)
{
	std::array<std::vector<float>, 2u> rendered;
	for (auto path = 0u; path < 2u; ++path)
	{
		auto station = MakeStation("rendered-f2-" + std::to_string(path));
		auto plugin = AddPlugin(station, L"fake-rendered-latency.dll");
		plugin->RenderMidiImpulses = true;
		plugin->RenderAudioDelay = path == 0u;
		plugin->LatencySamps = path == 0u ? 64 : 0;
		auto take = MakeMidiTake("rendered-note");
		take->Record({}, station->Name(), { 0u }, { "source" });
		ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "source", 0u));
		take->Play(0u, 1000u, 0u);
		station->AddTake(take);
		station->CommitChanges();
		ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(64u));
		for (auto block = 0u; block < 3u; ++block)
		{
			const auto samples = RenderStationAudioBlock(station, block * 64u, 64u);
			rendered[path].insert(rendered[path].end(), samples.begin(), samples.end());
		}
	}
	ASSERT_EQ(192u, rendered[0].size());
	ASSERT_EQ(rendered[0].size(), rendered[1].size());
	for (auto sample = 0u; sample < rendered[0].size(); ++sample)
	{
		if (sample == 64u)
		{
			EXPECT_GT(rendered[0][sample], 0.0f);
			EXPECT_GT(rendered[1][sample], 0.0f);
		}
		else
		{
			EXPECT_NEAR(0.0f, rendered[0][sample], 1.0e-5f);
			EXPECT_NEAR(0.0f, rendered[1][sample], 1.0e-5f);
		}
	}
}

TEST(StationMidiInstrument, LatencyChangeCancelsOldFutureAttackAndAllowsNextIteration)
{
	auto station = MakeStation("latency-epoch-cancel");
	auto plugin = AddPlugin(station, L"fake-latency-epoch.dll");
	auto take = MakeMidiTake("latency-epoch-take");
	take->Record({}, station->Name(), { 0u }, { "source" });
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "source", 0u));
	take->Play(0u, 1000u, 0u);
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	RenderStationBlock(station, 0u);
	EXPECT_TRUE(plugin->ProcessedEvents.empty());
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(0u));
	for (auto block = 128u; block <= 896u; block += 128u)
		RenderStationBlock(station, block);
	unsigned int attacks = 0u;
	for (const auto& event : plugin->ProcessedEvents)
		if (event.IsNoteOn() && event.data1 == 60u)
		{
			++attacks;
			EXPECT_EQ(1000u, event.sampleOffset);
		}
	EXPECT_EQ(1u, attacks);
}

TEST(StationMidiInstrument, FullyQueuedShortNoteIsCancelledBeforeDelivery)
{
	enum class Change { Mute, Cancel, Replace, Reset, StartRecord, Relocate };
	for (const auto change : { Change::Mute, Change::Cancel, Change::Replace,
		Change::Reset, Change::StartRecord, Change::Relocate })
	{
		SCOPED_TRACE(static_cast<int>(change));
		auto station = MakeStation("short-queue-cancel");
		auto plugin = AddPlugin(station, L"fake-short-queue.dll");
		auto take = MakeMidiTake("short-queue");
		take->Record({}, station->Name(), { 0u }, { "source" });
		take->Play(0u, 1000u, 0u);
		const std::array source{ MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u),
			MidiEvent::MakeNoteOff(64u, 0u, 60u) };
		auto loop = take->GetMidiLoops().at(0u);
		loop->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		station->AddTake(take);
		station->CommitChanges();
		ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
		RenderStationBlock(station, 0u);
		ASSERT_TRUE(plugin->ProcessedEvents.empty());
		switch (change)
		{
		case Change::Mute: ASSERT_TRUE(take->Mute()); break;
		case Change::Cancel: take->CancelCapture(false); break;
		case Change::Replace:
		{
			const auto replacement = MidiEvent::MakeNoteOn(500u, 0u, 62u, 100u);
			loop->ReplaceRecordedEvents(&replacement, 1u, 1000u);
			break;
		}
		case Change::Reset: loop->Reset(); break;
		case Change::StartRecord: loop->StartRecord(); break;
		case Change::Relocate: loop->RequestRelocationChase(); break;
		}
		RenderStationBlock(station, 128u);
		RenderStationBlock(station, 256u);
		EXPECT_TRUE(std::none_of(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
			[](const MidiEvent& event) { return event.IsNoteOn() && event.data1 == 60u; }));
	}
}

TEST(StationMidiInstrument, RerouteAndBypassCancelFullyQueuedShortNote)
{
	for (const bool bypass : { false, true })
	{
		SCOPED_TRACE(bypass);
		auto station = MakeStation("queue-route-bypass");
		auto oldPlugin = AddPlugin(station, L"fake-old-route.dll");
		auto newPlugin = AddPlugin(station, L"fake-new-route.dll");
		auto take = MakeMidiTake("route-queued");
		take->Record({}, station->Name(), { 0u }, { "source" });
		take->Play(0u, 1000u, 0u);
		const std::array source{ MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u),
			MidiEvent::MakeNoteOff(64u, 0u, 60u) };
		take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		station->AddTake(take);
		ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{oldPlugin->StateId()}}, station->RackRevision()));
		station->CommitChanges();
		ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
		RenderStationBlock(station, 0u);
		ASSERT_TRUE(oldPlugin->ProcessedEvents.empty());
		if (bypass) oldPlugin->SetBypassed(true);
		else
		{
			ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{newPlugin->StateId()}}, station->RackRevision()));
			station->CommitChanges();
		}
		RenderStationBlock(station, 128u);
		if (bypass) oldPlugin->SetBypassed(false);
		RenderStationBlock(station, 256u);
		EXPECT_TRUE(std::none_of(oldPlugin->ProcessedEvents.begin(), oldPlugin->ProcessedEvents.end(),
			[](const MidiEvent& event) { return event.IsNoteOn() && event.data1 == 60u; }));
		EXPECT_TRUE(newPlugin->ProcessedEvents.empty());
	}
}

TEST(StationMidiInstrument, RecordedLatencyChangePreservesHeldLiveVoice)
{
	auto station = MakeStation("live-epoch");
	auto plugin = AddPlugin(station, L"fake-live-epoch.dll");
	AllowAllMidiChannels(station);
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 0u, 67u, 100u)));
	RenderStationBlock(station, 0u);
	ASSERT_EQ(1u, plugin->ProcessedEvents.size());
	ASSERT_TRUE(plugin->ProcessedEvents[0].IsNoteOn());
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(0u));
	RenderStationBlock(station, 128u);
	ASSERT_EQ(1u, plugin->ProcessedEvents.size());
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOff(256u, 0u, 67u)));
	RenderStationBlock(station, 256u);
	ASSERT_EQ(2u, plugin->ProcessedEvents.size());
	EXPECT_TRUE(plugin->ProcessedEvents[1].IsNoteOff());
}

TEST(StationMidiInstrument, RejectedDelayedAttackDoesNotFlushAnotherTake)
{
	auto station = MakeStation("targeted-delayed-rejection");
	auto plugin = AddPlugin(station, L"fake-targeted-rejection.dll");
	for (const auto note : { 60u, 62u })
	{
		auto take = MakeMidiTake("targeted-" + std::to_string(note));
		take->Record({}, station->Name(), { 0u }, { "source" });
		take->Play(0u, 1000u, 0u);
		const auto attack = MidiEvent::MakeNoteOn(note == 60u ? 0u : 128u,
			0u, static_cast<std::uint8_t>(note), 100u);
		take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(&attack, 1u, 1000u);
		station->AddTake(take);
	}
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	RenderStationBlock(station, 0u);
	RenderStationBlock(station, 128u);
	RenderStationBlock(station, 256u);
	ASSERT_EQ(1u, plugin->ProcessedEvents.size());
	ASSERT_TRUE(plugin->ProcessedEvents[0].IsNoteOn());
	EXPECT_EQ(60u, plugin->ProcessedEvents[0].data1);
	plugin->MaxAcceptedPerBlock = 0u;
	RenderStationBlock(station, 384u); // The second take's delayed attack is rejected.
	plugin->MaxAcceptedPerBlock = static_cast<std::size_t>(-1);
	RenderStationBlock(station, 512u);
	EXPECT_EQ(0u, std::count_if(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
		[](const MidiEvent& event) { return event.IsNoteOff() && event.data1 == 60u; }));
}

TEST(StationMidiInstrument, RemovedDestinationCancelsQueuedShortNoteAndReclaimsPlugin)
{
	auto station = MakeStation("retired-delayed-plugin");
	auto plugin = AddPlugin(station, L"fake-retired-delayed.dll");
	auto take = MakeMidiTake("retired-delayed-take");
	take->Record({}, station->Name(), { 0u }, { "source" });
	take->Play(0u, 1000u, 0u);
	const std::array source{ MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u),
		MidiEvent::MakeNoteOff(64u, 0u, 60u) };
	take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	RenderStationBlock(station, 0u);
	ASSERT_TRUE(plugin->ProcessedEvents.empty());
	JobAction unload;
	unload.JobActionType = JobAction::JOB_UNLOADVST;
	unload.VstIndex = 0u;
	unload.VstIdentity = plugin->StateId();
	ASSERT_TRUE(station->StageVstJob(unload));
	station->OnAction(unload);
	station->CommitChanges();
	RenderStationBlock(station, 128u); // Retired destination queue is discarded even with no active chain.
	station->AcknowledgeAudioBoundary();
	station->ReleaseRetiredAudioStates();
	RenderStationBlock(station, 256u);
	station->AcknowledgeAudioBoundary();
	station->ReleaseRetiredAudioStates();
	EXPECT_TRUE(plugin->ProcessedEvents.empty());
	std::weak_ptr<vst::IVstPlugin> lifetime = plugin;
	plugin.reset();
	station->ForceUnloadAllVstPlugins();
	vst::DrainUiThreadDestroyQueue();
	EXPECT_TRUE(lifetime.expired());
}

TEST(PlaybackDelay, ChangedTargetWaitsForCurrentTransition)
{
	audio::PlaybackDelay delay;
	ASSERT_TRUE(delay.Configure(0u));
	ASSERT_TRUE(delay.Configure(32u));
	EXPECT_FALSE(delay.CanConfigure(64u));
	EXPECT_FALSE(delay.Configure(64u));
	EXPECT_EQ(32u, delay.ConfiguredDelaySamps());
	std::array<float, audio::PlaybackDelay::TransitionSamps> silence{};
	delay.Process(silence.data(), static_cast<unsigned int>(silence.size()));
	EXPECT_TRUE(delay.CanConfigure(64u));
	EXPECT_TRUE(delay.Configure(64u));
	EXPECT_EQ(64u, delay.ConfiguredDelaySamps());
}

TEST(StationMidiInstrument, LiveHeldKeyPreservesRecordedAttackAndDelaysRecordedRelease)
{
	auto station = MakeStation("live-over-recorded-delay");
	auto plugin = AddPlugin(station, L"fake-live-over-recorded.dll");
	AllowAllMidiChannels(station);
	auto take = MakeMidiTake("live-over-recorded");
	take->Record({}, station->Name(), { 0u }, { "source" });
	take->Play(0u, 1000u, 0u);
	const std::array source{ MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u),
		MidiEvent::MakeNoteOff(256u, 0u, 60u) };
	take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	RenderStationBlock(station, 0u);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(128u, 0u, 60u, 100u)));
	RenderStationBlock(station, 128u);
	RenderStationBlock(station, 256u); // Recorded attack remains audible while live is held.
	RenderStationBlock(station, 384u);
	RenderStationBlock(station, 512u); // Recorded release cannot cut the live key.
	ASSERT_EQ(2u, plugin->ProcessedEvents.size());
	EXPECT_TRUE(plugin->ProcessedEvents[0].IsNoteOn());
	EXPECT_TRUE(plugin->ProcessedEvents[1].IsNoteOn());
	EXPECT_EQ(128u, plugin->ProcessedEvents[0].sampleOffset);
	EXPECT_EQ(256u, plugin->ProcessedEvents[1].sampleOffset);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOff(640u, 0u, 60u)));
	RenderStationBlock(station, 640u);
	ASSERT_EQ(3u, plugin->ProcessedEvents.size());
	EXPECT_TRUE(plugin->ProcessedEvents[2].IsNoteOff());
}

TEST(StationMidiInstrument, LiveReleaseWaitsForAudibleDelayedRecordedOwner)
{
	auto station = MakeStation("recorded-over-live-release");
	auto plugin = AddPlugin(station, L"fake-recorded-over-live.dll");
	AllowAllMidiChannels(station);
	auto take = MakeMidiTake("recorded-over-live");
	take->Record({}, station->Name(), { 0u }, { "source" });
	take->Play(0u, 1000u, 0u);
	const std::array source{ MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u),
		MidiEvent::MakeNoteOff(256u, 0u, 60u) };
	take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	RenderStationBlock(station, 0u);
	RenderStationBlock(station, 128u);
	RenderStationBlock(station, 256u); // Recorded voice is now audible.
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(384u, 0u, 60u, 100u)));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOff(448u, 0u, 60u)));
	RenderStationBlock(station, 384u);
	EXPECT_EQ(0u, std::count_if(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
		[](const MidiEvent& event) { return event.IsNoteOff() && event.data1 == 60u; }));
	RenderStationBlock(station, 512u);
	EXPECT_EQ(1u, std::count_if(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
		[](const MidiEvent& event) { return event.IsNoteOff() && event.data1 == 60u; }));
}

TEST(StationMidiInstrument, FutureRecordedOwnerDoesNotDelayLiveRelease)
{
	auto station = MakeStation("live-before-future-recorded");
	auto plugin = AddPlugin(station, L"fake-live-before-future.dll");
	AllowAllMidiChannels(station);
	auto take = MakeMidiTake("future-owner");
	take->Record({}, station->Name(), { 0u }, { "source" });
	take->Play(0u, 1000u, 0u);
	const auto attack = MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u);
	take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(&attack, 1u, 1000u);
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	RenderStationBlock(station, 0u); // Recorded attack is queued for 256.
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(128u, 0u, 60u, 100u)));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOff(192u, 0u, 60u)));
	RenderStationBlock(station, 128u);
	ASSERT_EQ(2u, plugin->ProcessedEvents.size());
	EXPECT_TRUE(plugin->ProcessedEvents[0].IsNoteOn());
	EXPECT_TRUE(plugin->ProcessedEvents[1].IsNoteOff());
	RenderStationBlock(station, 256u);
	EXPECT_EQ(3u, plugin->ProcessedEvents.size());
	EXPECT_TRUE(plugin->ProcessedEvents[2].IsNoteOn());
}

TEST(StationMidiInstrument, ReroutingAudibleUnmatchedNoteReleasesOldDestination)
{
	auto station = MakeStation("reroute-audible-recorded");
	auto oldPlugin = AddPlugin(station, L"fake-reroute-old.dll");
	auto newPlugin = AddPlugin(station, L"fake-reroute-new.dll");
	auto take = MakeMidiTake("reroute-audible-take");
	take->Record({}, station->Name(), { 0u }, { "source" });
	take->Play(0u, 1000u, 0u);
	const auto attack = MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u);
	take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(&attack, 1u, 1000u);
	station->AddTake(take);
	ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{oldPlugin->StateId()}}, station->RackRevision()));
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	RenderStationBlock(station, 0u);
	RenderStationBlock(station, 128u);
	RenderStationBlock(station, 256u);
	ASSERT_EQ(1u, oldPlugin->ProcessedEvents.size());
	ASSERT_TRUE(oldPlugin->ProcessedEvents[0].IsNoteOn());
	ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{newPlugin->StateId()}}, station->RackRevision()));
	station->CommitChanges();
	RenderStationBlock(station, 384u);
	ASSERT_EQ(2u, oldPlugin->ProcessedEvents.size());
	EXPECT_TRUE(oldPlugin->ProcessedEvents[1].IsNoteOff());
	EXPECT_EQ(60u, oldPlugin->ProcessedEvents[1].data1);
	EXPECT_TRUE(newPlugin->ProcessedEvents.empty());
}

class PlaybackReviewDelivery : public midi::MidiDelivery
{
public:
	using MidiDelivery::MidiPlaybackSink;
	using MidiDelivery::_ReleaseLostPlaybackMidi;
	// Direct scheduler fixtures construct the same immutable fanout indices that
	// production Prepare resolves off callback; source/destination state stays explicit.
	static void CompleteFixtureTopology(PreparedState& state)
	{
		state.DestinationLegacyVelocity.assign(state.MidiDestinations.size(), true);
		state.PlaybackDestinations.clear();
		for (const auto& routes : state.MidiPlaybackRoutes)
		{
			std::vector<PreparedPlaybackDestination> destinations;
			for (const auto& binding : routes)
				destinations.push_back({static_cast<std::size_t>(std::find(state.MidiDestinations.begin(),
					state.MidiDestinations.end(), binding->Destination) - state.MidiDestinations.begin())});
			state.PlaybackDestinations.push_back(std::move(destinations));
		}
	}

	static void CheckControllerRetry(unsigned delay, bool refuseAttack = false, bool fullBlock = false)
	{
		PreparedState state;
		auto healthy = std::make_shared<StationMidiInstrumentFakePlugin>();
		auto refused = std::make_shared<StationMidiInstrumentFakePlugin>();
		auto loop = std::make_shared<midi::MidiLoop>();
		auto take = MakeMidiTake("controller-retry");
		state.MidiPlaybackRoutes.resize(1);
		for (const auto& plugin : {healthy, refused})
		{
			plugin->Load(L"", 48000.f, 256u, 2u);
			auto binding = std::make_shared<MidiPlaybackBinding>();
			binding->Take = take;
			binding->Loop = loop;
			binding->Destination = std::make_shared<MidiDestination>();
			binding->Destination->Plugin = plugin;
			binding->Destination->ActiveCompensationDelaySamps = delay;
			state.MidiDestinations.push_back(binding->Destination);
			state.MidiPlaybackRoutes[0].push_back(binding);
		}
		CompleteFixtureTopology(state);
		if (fullBlock) state.MidiDestinations.back()->BlockEvents = vst::MidiBlockCapacity::Ordinary - 1;
		else refused->MaxAcceptedPerBlock = refuseAttack ? 1 : 0;
		if (refuseAttack)
			for (const auto& route : state.MidiPlaybackRoutes[0]) route->RetryRouteChase = true;
		for (unsigned start : {0u, 256u})
		{
			MidiPlaybackSink output(state);
			if (start)
			{
				ASSERT_EQ(refuseAttack ? 1u : 0u, refused->Events.size());
				EXPECT_TRUE(state.MidiPlaybackRoutes[0][0]->AudibleHeld.any());
				EXPECT_FALSE(state.MidiPlaybackRoutes[0][1]->Held.any());
				refused->MaxAcceptedPerBlock = 16;
				state.MidiDestinations.back()->BlockEvents = 0;
			}
			if (start || refuseAttack) ASSERT_TRUE(output.BeginRouteChase(0));
			midi::MidiVoiceEvent restore;
			restore.RestoringController = true;
			EXPECT_TRUE(output.TryOnVoiceEvent(0, {start, 0xe0, 0, 72}, restore));
			EXPECT_TRUE(output.TryOnEvent(0, MidiEvent::MakeNoteOn(start, 0, 60, 90)));
			output.FinishRouteChase();
			_DrainScheduledMidi(state, start, 256);
		}
		for (const auto& plugin : {healthy, refused})
		{
			ASSERT_EQ(refuseAttack && plugin == refused ? 3u : 2u, plugin->Events.size());
			EXPECT_EQ(0xe0, plugin->Events.front().status);
			EXPECT_TRUE(plugin->Events.back().IsNoteOn());
		}
	}

	static void CheckRejectedChaseBeforeRetrigger()
	{
		PreparedState state;
		auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
		plugin->Load(L"", 48000.f, 128u, 2u);
		auto route = std::make_shared<MidiPlaybackBinding>();
		route->Take = MakeMidiTake("retrigger");
		route->Loop = std::make_shared<midi::MidiLoop>();
		route->Destination = std::make_shared<MidiDestination>();
		route->Destination->Plugin = plugin;
		route->Destination->ActiveCompensationDelaySamps = 96;
		state.MidiDestinations.push_back(route->Destination);
		state.MidiPlaybackRoutes.push_back({route});
		CompleteFixtureTopology(state);
		route->RetryRouteChase = true;
		MidiPlaybackSink output(state);
		ASSERT_TRUE(output.BeginRouteChase(0));
		ASSERT_TRUE(output.TryOnEvent(0, MidiEvent::MakeNoteOn(0, 0, 60, 90)));
		output.FinishRouteChase();
		ASSERT_TRUE(output.TryOnEvent(0, MidiEvent::MakeNoteOff(32, 0, 60)));
		ASSERT_TRUE(output.TryOnEvent(0, MidiEvent::MakeNoteOn(64, 0, 60, 80)));
		plugin->MaxAcceptedPerBlock = 0;
		_DrainScheduledMidi(state, 0, 128);
		EXPECT_TRUE(plugin->Events.empty());
		plugin->MaxAcceptedPerBlock = 16;
		MidiPlaybackSink next(state);
		ASSERT_TRUE(next.TryOnEvent(0, MidiEvent::MakeNoteOff(128, 0, 60)));
		_DrainScheduledMidi(state, 128, 128);
		ASSERT_EQ(2u, plugin->Events.size());
		EXPECT_TRUE(plugin->Events[0].IsNoteOn());
		EXPECT_EQ(160u, plugin->Events[0].sampleOffset);
		EXPECT_TRUE(plugin->Events[1].IsNoteOff());
		EXPECT_EQ(224u, plugin->Events[1].sampleOffset);
		EXPECT_FALSE(route->AudibleHeld.any());
	}

	static void CheckSharedInstrumentBudget(unsigned delay)
	{
		PreparedState state;
		auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
		plugin->Load(L"", 48000.f, 4096u, 2u);
		auto dest = std::make_shared<MidiDestination>();
		dest->Plugin = plugin;
		dest->ActiveCompensationDelaySamps = delay;
		state.MidiDestinations.push_back(dest);
		for (unsigned i = 0; i < 2; ++i)
		{
			auto binding = std::make_shared<MidiPlaybackBinding>();
			binding->Take = MakeMidiTake(std::to_string(i));
			binding->Loop = std::make_shared<midi::MidiLoop>();
			binding->Destination = dest;
			state.MidiPlaybackRoutes.push_back({binding});
		}
		CompleteFixtureTopology(state);
		MidiPlaybackSink output(state);
		for (unsigned tick = 0; tick < 11; ++tick)
			for (unsigned i = 0; i < 2; ++i)
				for (unsigned rank = 0; rank < 11; ++rank)
				{
					const auto pitch = static_cast<std::uint8_t>(36 + i * 11 + rank);
					output.TryOnEvent(i, tick % 2 ? MidiEvent::MakeNoteOff(tick * 300, 0, pitch)
						: MidiEvent::MakeNoteOn(tick * 300, 0, pitch, 90));
				}
		_DrainScheduledMidi(state, 0, 4096);
		EXPECT_TRUE(dest->Overloaded.load());
		EXPECT_EQ(104, std::count_if(plugin->Events.begin(), plugin->Events.end(),
			[](const auto& e) { return e.IsNoteOn(); }));
		EXPECT_LE(plugin->Events.size(), 256u);
		EXPECT_FALSE(dest->PluginHeld.any());
	}

	static void CheckArpBypassWithDelayedPedalTail()
	{
		PreparedState state;
		auto loop = std::make_shared<midi::MidiLoop>();
		const std::array source{MidiEvent::MakeNoteOn(0, 0, 60, 80), MidiEvent{100, 0xb0, 64, 127},
			MidiEvent::MakeNoteOff(200, 0, 60), MidiEvent{275, 0xe0, 13, 70},
			MidiEvent{276, 0xb0, 1, 45}, MidiEvent{500, 0xb0, 64, 0}};
		loop->ReplaceRecordedEvents(source.data(), source.size(), 8000);
		midi::MidiQuantisationSettings grid;
		grid.GrainSamps = 2000;
		grid.Fraction = midi::MidiQuantisationFraction::Half;
		ASSERT_TRUE(loop->SetQuantisation(grid));
		midi::ArpLesson lesson;
		lesson.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 99));
		ASSERT_TRUE(loop->SetArp(lesson.Finish()));
		auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
		plugin->Load(L"", 44100.f, 512u, 2u);
		auto destination = std::make_shared<MidiDestination>();
		destination->Plugin = plugin;
		destination->ActiveCompensationDelaySamps = 50u;
		auto binding = std::make_shared<MidiPlaybackBinding>();
		binding->Take = MakeMidiTake("arp-tail");
		binding->Loop = loop;
		binding->Destination = destination;
		state.MidiPlaybackRoutes.push_back({binding});
		state.MidiDestinations.push_back(destination);
		CompleteFixtureTopology(state);
		MidiPlaybackSink output(state);
		midi::MidiIndexedOutputSink sink(output, 0u, 0u, 0u);
		_InvalidateScheduledMidiAtBlockStart(state, 0);
		loop->ReadBlock(0, 300, sink);
		_DrainScheduledMidi(state, 0, 300);
		ASSERT_TRUE(binding->AudibleHeld.test(60));
		ASSERT_TRUE(loop->SetArp({}));
		_InvalidateScheduledMidiAtBlockStart(state, 300);
		loop->ReadBlock(300, 201, sink);
		_DrainScheduledMidi(state, 300, 251);
		EXPECT_EQ(1, std::count_if(plugin->Events.begin(), plugin->Events.end(), [](const auto& e) {
			return e.sampleOffset == 350 && e.status == 0xe0 && e.data1 == 13 && e.data2 == 70;
		}));
		EXPECT_EQ(1, std::count_if(plugin->Events.begin(), plugin->Events.end(), [](const auto& e) {
			return e.sampleOffset == 350 && e.status == 0xb0 && e.data1 == 1 && e.data2 == 45;
		}));
		EXPECT_FALSE(binding->AudibleHeld.any());
		EXPECT_FALSE(binding->AudibleSustain.any());
		EXPECT_FALSE(binding->Held.any());
		EXPECT_EQ(0u, destination->ScheduledCount);
		EXPECT_EQ(2, std::count_if(plugin->Events.begin(), plugin->Events.end(), [](const auto& e) { return e.IsNoteOn(); }));
	}

	static void CheckCircularQueuedReleaseExtension()
	{
		PreparedState state; auto take = MakeMidiTake("edit-circular-queue"); auto loop = std::make_shared<midi::MidiLoop>();
		const std::array source{MidiEvent::MakeNoteOff(20u, 0u, 60u, 23u).WithFlags(MidiEvent::TriggerSeamEndpoint),
			MidiEvent::MakeNoteOn(80u, 0u, 60u, 100u).WithFlags(MidiEvent::TriggerSeamEndpoint)};
		loop->ReplaceRecordedEvents(source.data(), source.size(), 100u);
		auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>(); plugin->Load(L"", 44100.f, 128u, 2u);
		auto destination = std::make_shared<MidiDestination>(); destination->Plugin = plugin; destination->ActiveCompensationDelaySamps = 50u;
		auto binding = std::make_shared<MidiPlaybackBinding>(); binding->Take = take; binding->Loop = loop; binding->Destination = destination;
		state.MidiPlaybackRoutes.push_back({binding}); state.MidiDestinations.push_back(destination);
		CompleteFixtureTopology(state);
		_InvalidateScheduledMidiAtBlockStart(state, 10000u);
		MidiPlaybackSink output(state); midi::MidiIndexedOutputSink sink(output, 0u, 80u, 10000u);
		loop->ReadBlock(80u, 41u, sink); ASSERT_FALSE(binding->Held.any()); ASSERT_EQ(2u, destination->ScheduledCount);
		_DrainScheduledMidi(state, 10000u, 61u); ASSERT_TRUE(binding->AudibleHeld.test(60u)); ASSERT_EQ(1u, plugin->Events.size());
		midi::MidiLoop::EditState edit; ASSERT_TRUE(loop->SnapshotForEdit(edit));
		edit.Events[0].sampleOffset = 40u; edit.Events[1].sampleOffset = 70u; ASSERT_TRUE(loop->PublishEdit(edit));
		_InvalidateScheduledMidiAtBlockStart(state, 10061u); _DrainScheduledMidi(state, 10061u, 49u);
		EXPECT_TRUE(binding->AudibleHeld.test(60u)); EXPECT_EQ(1u, plugin->Events.size());
		_DrainScheduledMidi(state, 10110u, 1u); ASSERT_EQ(2u, plugin->Events.size());
		EXPECT_TRUE(plugin->Events.back().IsNoteOff()); EXPECT_EQ(10110u, plugin->Events.back().sampleOffset);
		EXPECT_EQ(23u, plugin->Events.back().data2); EXPECT_FALSE(binding->AudibleHeld.any());
	}

	static void CheckOrdinaryEditPartialFanoutRetry()
	{
		PreparedState state; auto take = MakeMidiTake("edit-partial-fanout");
		auto loop = std::make_shared<midi::MidiLoop>();
		const std::array source{MidiEvent::MakeNoteOn(10u, 0u, 60u, 100u), MidiEvent::MakeNoteOn(10u, 0u, 64u, 90u),
			MidiEvent::MakeNoteOff(20u, 0u, 60u, 23u), MidiEvent::MakeNoteOff(900u, 0u, 64u)};
		loop->ReplaceRecordedEvents(source.data(), source.size(), 1000u); state.MidiPlaybackRoutes.emplace_back();
		std::array<std::shared_ptr<StationMidiInstrumentFakePlugin>, 2> plugins;
		for (auto index = 0u; index < plugins.size(); ++index)
		{
			plugins[index] = std::make_shared<StationMidiInstrumentFakePlugin>(); plugins[index]->Load(L"", 44100.f, 128u, 2u);
			auto destination = std::make_shared<MidiDestination>(); destination->Plugin = plugins[index];
			auto binding = std::make_shared<MidiPlaybackBinding>(); binding->Take = take; binding->Loop = loop; binding->Destination = destination;
			state.MidiDestinations.push_back(destination); state.MidiPlaybackRoutes[0].push_back(binding);
		}
		CompleteFixtureTopology(state);
		_InvalidateScheduledMidiAtBlockStart(state, 0u);
		MidiPlaybackSink output(state); midi::MidiIndexedOutputSink sink(output, 0u, 0u, 0u);
		loop->ReadBlock(0u, 15u, sink);
		auto& slow = *state.MidiDestinations[0]; slow.ActiveCompensationDelaySamps = 256u;
		slow.ScheduledCount = MidiDestination::ScheduledCapacity;
		loop->ReadBlock(15u, 16u, sink);
		ASSERT_TRUE(state.MidiPlaybackRoutes[0][0]->Held.test(60u)); ASSERT_FALSE(state.MidiPlaybackRoutes[0][1]->Held.test(60u));
		midi::MidiLoop::EditState edit; ASSERT_TRUE(loop->SnapshotForEdit(edit));
		edit.Events[edit.EventCount++] = MidiEvent::MakeNoteOn(950u, 0u, 72u, 80u);
		edit.Events[edit.EventCount++] = MidiEvent::MakeNoteOff(960u, 0u, 72u); ASSERT_TRUE(loop->PublishEdit(edit));
		slow.ScheduledCount = 0u; _InvalidateScheduledMidiAtBlockStart(state, 31u); loop->ReadBlock(31u, 1u, sink);
		ASSERT_EQ(1u, slow.ScheduledCount); _DrainScheduledMidi(state, 256u, 128u);
		for (auto index = 0u; index < plugins.size(); ++index)
		{
			EXPECT_TRUE(state.MidiPlaybackRoutes[0][index]->AudibleHeld.test(64u));
			EXPECT_FALSE(state.MidiPlaybackRoutes[0][index]->AudibleHeld.test(60u));
			EXPECT_EQ(2, std::count_if(plugins[index]->Events.begin(), plugins[index]->Events.end(), [](const auto& e) { return e.IsNoteOn(); }));
			EXPECT_EQ(1, std::count_if(plugins[index]->Events.begin(), plugins[index]->Events.end(), [](const auto& e) { return e.IsNoteOff(); }));
			EXPECT_EQ(23u, plugins[index]->Events.back().data2);
		}
	}

	static void CheckOrdinaryEditDelayedQueue()
	{
		for (const auto rate : {0.5, 1.0, 2.0})
        for (auto mode = 0u; mode < 3u; ++mode)
		for (const auto deviceStart : {10000u, 0xfffffff0u})
		{
			SCOPED_TRACE(mode);
            SCOPED_TRACE(rate);
			SCOPED_TRACE(deviceStart);
			PreparedState state;
			auto take = MakeMidiTake("edit-delayed-queue");
            take->ResetPlaybackRateHistoryForDevice(48000u);
            take->RestoreRecordingPlaybackRate(1.0);
			auto loop = std::make_shared<midi::MidiLoop>();
			const std::array source{MidiEvent::MakeNoteOn(10u, 0u, 60u, 100u), MidiEvent::MakeNoteOn(12u, 0u, 64u, 90u),
				MidiEvent::MakeNoteOff(50u, 0u, 60u, 23u), MidiEvent::MakeNoteOff(52u, 0u, 64u, 31u)};
			loop->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
			state.MidiPlaybackRoutes.emplace_back();
			auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
			plugin->Load(L"", 44100.f, 128u, 2u);
			auto destination = std::make_shared<MidiDestination>();
			destination->Plugin = plugin; destination->ActiveCompensationDelaySamps = 50u;
			auto binding = std::make_shared<MidiPlaybackBinding>();
			binding->Take = take; binding->Loop = loop; binding->Destination = destination;
			state.MidiPlaybackRoutes[0].push_back(binding); state.MidiDestinations.push_back(destination);
			CompleteFixtureTopology(state);
			MidiPlaybackSink output(state);
			auto render = [&](unsigned int offset, unsigned int count) {
				audio::PlaybackRateBlock block;
                block.InitialRate = block.TargetRate = rate;
                block.Frames = count;
                take->BeginPlaybackRateBlock(block, static_cast<std::uint64_t>(deviceStart) + offset, nullptr, false);
                _InvalidateScheduledMidiAtBlockStart(state, deviceStart + offset);
				// The source clock deliberately differs from the device clock, including uint32 wrap.
				midi::MidiIndexedOutputSink sink(output, 0u, 1000u + offset, deviceStart + offset);
				loop->ReadBlock(1000u + offset, count, sink);
				_DrainScheduledMidi(state, deviceStart + offset, count);
			};
			render(0u, 55u);
			ASSERT_EQ(4u, destination->ScheduledCount); ASSERT_FALSE(binding->Held.any());
			if (mode == 2u) { render(55u, 10u); ASSERT_TRUE(binding->AudibleHeld.test(60u)); }
			midi::MidiLoop::EditState edit; ASSERT_TRUE(loop->SnapshotForEdit(edit));
			if (mode == 1u)
			{
				edit.Events[0] = edit.Events[1]; edit.Tokens[0] = edit.Tokens[1];
				edit.Events[1] = edit.Events[3]; edit.Tokens[1] = edit.Tokens[3]; edit.EventCount = 2u;
			}
			else if (mode == 2u) { edit.Events[0].sampleOffset = 5u; edit.Events[2].sampleOffset = 90u; }
			else { edit.Events[edit.EventCount++] = MidiEvent::MakeNoteOn(200u, 0u, 72u, 80u); edit.Events[edit.EventCount++] = MidiEvent::MakeNoteOff(210u, 0u, 72u); }
			midi::MidiNote::SortMidiEvents(edit.Events.data(), edit.EventCount, nullptr, nullptr, edit.Tokens.data());
			ASSERT_TRUE(loop->PublishEdit(edit));
			render(mode == 2u ? 65u : 55u, mode == 2u ? 35u : 45u);
			if (mode == 0u) ASSERT_EQ(2u, plugin->Events.size()); // Both attacks survive a revision after their source ends.
			if (mode == 1u) { ASSERT_EQ(1u, plugin->Events.size()); EXPECT_EQ(64u, plugin->Events[0].data1); }
			if (mode == 2u) { ASSERT_EQ(2u, plugin->Events.size()); EXPECT_TRUE(binding->AudibleHeld.test(60u)); }
			const auto release = static_cast<unsigned int>(100u + 40.0 / rate);
            render(100u, release - 100u);
			if (mode == 2u) { EXPECT_TRUE(binding->AudibleHeld.test(60u)); EXPECT_FALSE(binding->AudibleHeld.test(64u)); }
			render(release, 1u);
			EXPECT_FALSE(binding->AudibleHeld.any()); EXPECT_EQ(0u, destination->ScheduledCount);
			const auto releases = std::count_if(plugin->Events.begin(), plugin->Events.end(), [](const auto& event) { return event.IsNoteOff(); });
			EXPECT_EQ(mode == 1u ? 1 : 2, releases);
			if (mode == 2u) { EXPECT_EQ(deviceStart + release, plugin->Events.back().sampleOffset); EXPECT_EQ(23u, plugin->Events.back().data2); }
		}
	}

    static void CheckRateMappedEditedEndpointOwnership()
    {
        for (const auto rate : {0.5, 2.0})
        for (const bool loseHistory : {false, true})
        for (const auto deviceStart : {10000u, 0xfffffff0u})
        {
            SCOPED_TRACE(rate);
            SCOPED_TRACE(loseHistory);
            SCOPED_TRACE(deviceStart);
            PreparedState state;
            auto take = MakeMidiTake("actual-rate-endpoint");
            take->ResetPlaybackRateHistoryForDevice(48000u);
            take->RestoreRecordingPlaybackRate(1.0);
            auto loop = std::make_shared<midi::MidiLoop>();
            const std::array source{MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), MidiEvent::MakeNoteOff(1u, 0u, 60u, 23u)};
            loop->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
            auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
            plugin->Load(L"", 48000.f, 128u, 2u);
            auto destination = std::make_shared<MidiDestination>();
            destination->Plugin = plugin; destination->ActiveCompensationDelaySamps = 100u;
            auto binding = std::make_shared<MidiPlaybackBinding>();
            binding->Take = take; binding->Loop = loop; binding->Destination = destination;
            state.MidiPlaybackRoutes.emplace_back(); state.MidiPlaybackRoutes[0].push_back(binding);
            state.MidiDestinations.push_back(destination);
            CompleteFixtureTopology(state);
            audio::PlaybackRateBlock block;
            block.InitialRate = block.TargetRate = rate; block.Frames = 4u;
            take->BeginPlaybackRateBlock(block, deviceStart, nullptr, false);
            _InvalidateScheduledMidiAtBlockStart(state, deviceStart);
            MidiPlaybackSink output(state);
            midi::MidiIndexedOutputSink sink(output, 0u, 0u, deviceStart);
            sink.SetPlaybackRate(block, 1.0, 0.0);
            loop->ReadBlock(0u, static_cast<unsigned>(4.0 * rate), sink);
            ASSERT_EQ(2u, destination->ScheduledCount);
            midi::MidiLoop::EditState edit; ASSERT_TRUE(loop->SnapshotForEdit(edit));
            edit.Events[1].sampleOffset = 2u; ASSERT_TRUE(loop->PublishEdit(edit));
            if (loseHistory) take->ResetPlaybackRateHistoryForDevice(48000u);
            take->BeginPlaybackRateBlock(block, static_cast<std::uint64_t>(deviceStart) + 4u, nullptr, false);
            _InvalidateScheduledMidiAtBlockStart(state, deviceStart + 4u);
            _DrainScheduledMidi(state, deviceStart + 100u, 10u);
            EXPECT_EQ(0u, destination->ScheduledCount);
            EXPECT_EQ(0u, binding->QueuedEvents.load());
            EXPECT_FALSE(binding->AudibleHeld.any());
            if (loseHistory) EXPECT_TRUE(plugin->Events.empty());
            else
            {
                ASSERT_EQ(2u, plugin->Events.size());
                EXPECT_TRUE(plugin->Events.back().IsNoteOff());
                EXPECT_EQ(deviceStart + 100u + static_cast<unsigned>(2.0 / rate), plugin->Events.back().sampleOffset);
            }
        }
    }

    static void CheckEndpointMappingBudgetRecovery()
    {
        PreparedState state;
        auto take = MakeMidiTake("endpoint-budget");
        auto loop = std::make_shared<midi::MidiLoop>();
        std::vector<MidiEvent> events;
        for (unsigned char note = 60u; note < 65u; ++note)
            events.push_back(MidiEvent::MakeNoteOn(0u, 0u, note, 100u));
        for (unsigned char note = 60u; note < 65u; ++note)
            events.push_back(MidiEvent::MakeNoteOff(10u, 0u, note, 23u));
        loop->ReplaceRecordedEvents(events.data(), events.size(), 1000u);
        auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
        plugin->Load(L"", 48000.f, 128u, 2u);
        auto destination = std::make_shared<MidiDestination>();
        destination->Plugin = plugin; destination->ActiveCompensationDelaySamps = 100u;
        auto binding = std::make_shared<MidiPlaybackBinding>();
        binding->Take = take; binding->Loop = loop; binding->Destination = destination;
        state.MidiPlaybackRoutes.emplace_back(); state.MidiPlaybackRoutes[0].push_back(binding);
        state.MidiDestinations.push_back(destination);
        CompleteFixtureTopology(state);
        _InvalidateScheduledMidiAtBlockStart(state, 0u);
        MidiPlaybackSink output(state);
        midi::MidiIndexedOutputSink sink(output, 0u, 0u, 0u);
        loop->ReadBlock(0u, 11u, sink);
        _DrainScheduledMidi(state, 100u, 1u);
        ASSERT_EQ(5u, plugin->Events.size()); ASSERT_EQ(5u, destination->ScheduledCount);
        midi::MidiLoop::EditState edit; ASSERT_TRUE(loop->SnapshotForEdit(edit));
        for (auto index = 0u; index < edit.EventCount; ++index)
            if (edit.Events[index].IsNoteOff()) edit.Events[index].sampleOffset = 9u;
        ASSERT_TRUE(loop->PublishEdit(edit));
        _InvalidateScheduledMidiAtBlockStart(state, 109u);
        _DrainPendingMidiReleases(state, 109u);
        _DrainScheduledMidi(state, 109u, 1u);
        EXPECT_EQ(0u, destination->ScheduledCount); EXPECT_EQ(0u, binding->QueuedEvents.load());
        EXPECT_FALSE(binding->AudibleHeld.any()); EXPECT_FALSE(destination->PluginHeld.any());
        ASSERT_EQ(10u, plugin->Events.size());
        for (auto index = 5u; index < 10u; ++index)
        {
            EXPECT_TRUE(plugin->Events[index].IsNoteOff());
            EXPECT_EQ(109u, plugin->Events[index].sampleOffset);
        }
    }

	static void CheckFanoutReleaseRetry()
	{
		for (const bool sustain : {false, true})
		{
			SCOPED_TRACE(sustain);
			PreparedState state;
			auto take = MakeMidiTake("review-fanout");
			auto loop = std::make_shared<midi::MidiLoop>();
			state.MidiPlaybackRoutes.emplace_back();
			for (unsigned int index = 0; index < 2u; ++index)
			{
				auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
				plugin->Load(L"", 44100.f, 128u, 2u);
				auto destination = std::make_shared<MidiDestination>();
				destination->Plugin = plugin;
				auto binding = std::make_shared<MidiPlaybackBinding>();
				binding->Take = take; binding->Loop = loop; binding->Destination = destination;
				state.MidiPlaybackRoutes[0].push_back(binding);
				state.MidiDestinations.push_back(destination);
			}
			CompleteFixtureTopology(state);
			MidiPlaybackSink sink(state);
			const auto on = sustain ? MidiEvent{0u, 0xb0u, 64u, 127u} : MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u);
			ASSERT_TRUE(sink.TryOnEvent(0u, on));
			auto slow = state.MidiPlaybackRoutes[0][0]->Destination;
			slow->ActiveCompensationDelaySamps = 256u;
			slow->ScheduledCount = MidiDestination::ScheduledCapacity;
			const auto off = sustain ? MidiEvent{64u, 0xb0u, 64u, 0u} : MidiEvent::MakeNoteOff(64u, 0u, 60u);
			EXPECT_FALSE(sink.TryOnEvent(0u, off));
			if (sustain)
			{
				EXPECT_TRUE(state.MidiPlaybackRoutes[0][0]->AudibleSustain.test(0u));
				EXPECT_FALSE(state.MidiPlaybackRoutes[0][1]->AudibleSustain.test(0u));
			}
			else
			{
				EXPECT_TRUE(state.MidiPlaybackRoutes[0][0]->Held.test(60u));
				EXPECT_FALSE(state.MidiPlaybackRoutes[0][1]->Held.test(60u));
			}
			slow->ScheduledCount = 0u;
			EXPECT_TRUE(sink.TryOnEvent(0u, off));
			EXPECT_FALSE(state.MidiPlaybackRoutes[0][0]->Held.test(60u));
			EXPECT_EQ(1u, slow->ScheduledCount);
			_DrainScheduledMidi(state, 256u, 128u);
			EXPECT_FALSE(state.MidiPlaybackRoutes[0][0]->AudibleSustain.test(0u));
			EXPECT_FALSE(slow->PluginSustain.test(0u));
		}
	}

	static void CheckSourcePedalReleaseRetry(bool flush)
	{
		PreparedState state;
		auto take = MakeMidiTake("source-pedal-fanout");
		auto loop = std::make_shared<midi::MidiLoop>();
		const std::array source{MidiEvent{0u, 0xb0u, 64u, 127u}, MidiEvent{10u, 0xb0u, 64u, 27u},
			MidiEvent{20u, 0xb0u, 64u, 127u}, MidiEvent{400u, 0xb0u, 64u, 127u}};
		loop->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
		state.MidiPlaybackRoutes.emplace_back();
		std::array<std::shared_ptr<StationMidiInstrumentFakePlugin>, 2> plugins;
		for (auto index = 0u; index < plugins.size(); ++index)
		{
			plugins[index] = std::make_shared<StationMidiInstrumentFakePlugin>();
			plugins[index]->Load(L"", 44100.f, 128u, 2u);
			auto destination = std::make_shared<MidiDestination>();
			destination->Plugin = plugins[index];
			auto binding = std::make_shared<MidiPlaybackBinding>();
			binding->Take = take; binding->Loop = loop; binding->Destination = destination;
			state.MidiDestinations.push_back(destination);
			state.MidiPlaybackRoutes[0].push_back(binding);
		}
		CompleteFixtureTopology(state);
		MidiPlaybackSink output(state);
		midi::MidiIndexedOutputSink sink(output, 0u, 0u, 0u);
		loop->ReadBlock(0u, 10u, sink);
		for (const auto& destination : state.MidiDestinations) ASSERT_TRUE(destination->PluginSustain.test(0u));
		auto& slow = *state.MidiDestinations[0];
		auto& fast = *state.MidiDestinations[1];
		slow.ActiveCompensationDelaySamps = 256u;
		slow.ScheduledCount = MidiDestination::ScheduledCapacity;
		loop->ReadBlock(10u, 20u, sink);
		EXPECT_TRUE(slow.PluginSustain.test(0u));
		EXPECT_FALSE(fast.PluginSustain.test(0u));
		ASSERT_EQ(2u, plugins[1]->Events.size()); // Down20 must not overtake the source's pending up10.
		EXPECT_EQ(27u, plugins[1]->Events.back().data2);
		if (flush) loop->FlushPlaybackHeldNotes(29u, sink); // Full queue must retain the actual lift.
		slow.ScheduledCount = 0u;
		if (flush) loop->FlushPlaybackHeldNotes(30u, sink);
		else loop->ReadBlock(30u, 10u, sink);
		_DrainScheduledMidi(state, 256u, 128u);
		ASSERT_EQ(2u, plugins[0]->Events.size());
		EXPECT_EQ(27u, plugins[0]->Events.back().data2);
		EXPECT_FALSE(slow.PluginSustain.test(0u));
		EXPECT_FALSE(fast.PluginSustain.test(0u));
		loop->ReadBlock(400u, 1u, sink);
		loop->ReadBlock(401u, 10u, sink);
		EXPECT_TRUE(fast.PluginSustain.test(0u));
		ASSERT_EQ(3u, plugins[1]->Events.size());
		EXPECT_EQ(127u, plugins[1]->Events.back().data2);
		_DrainScheduledMidi(state, 656u, 128u);
		EXPECT_TRUE(slow.PluginSustain.test(0u));
		loop->FlushPlaybackHeldNotes(700u, sink);
		_DrainScheduledMidi(state, 896u, 128u);
		EXPECT_FALSE(slow.PluginSustain.test(0u));
		EXPECT_FALSE(fast.PluginSustain.test(0u));
	}
	static void CheckSharedHalfPedal()
	{
		PreparedState state;
		auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
		plugin->Load(L"", 44100.f, 128u, 2u);
		auto destination = std::make_shared<MidiDestination>();
		destination->Plugin = plugin;
		state.MidiDestinations.push_back(destination);
		state.LiveChannelDestinations[0].push_back(destination);
		MidiPlaybackBinding first, second;
		auto send = [&](MidiPlaybackBinding& owner, std::uint8_t value) {
			return _TryDeliverRecordedMidiNow(*destination, {0u, 0xb0u, 64u, value}, owner, true);
		};
		ASSERT_TRUE(send(first, 17u));
		ASSERT_TRUE(send(first, 17u));
		ASSERT_TRUE(send(first, 79u));
		ASSERT_TRUE(send(second, 91u));
		ASSERT_TRUE(send(first, 39u));
		ASSERT_TRUE(send(first, 21u));
		ASSERT_EQ(4u, plugin->Events.size());
		_DispatchLiveMidi(state, {0u, 0xb0u, 64u, 90u}, false, 1u);
		ASSERT_TRUE(send(second, 22u));
		ASSERT_EQ(5u, plugin->Events.size());
		_DispatchLiveMidi(state, {0u, 0xb0u, 64u, 15u}, false, 2u);
		ASSERT_EQ(6u, plugin->Events.size());
		EXPECT_EQ(15u, plugin->Events.back().data2);
		ASSERT_TRUE(send(first, 82u));
		plugin->MaxAcceptedPerBlock = 0u;
		ASSERT_TRUE(send(first, 41u));
		EXPECT_TRUE(destination->PendingSustainRelease.test(0u));
		plugin->MaxAcceptedPerBlock = 100u;
		_DrainPendingMidiReleases(state, 128u);
		EXPECT_EQ(41u, plugin->Events.back().data2);
		EXPECT_FALSE(destination->PluginSustain.test(0u));

		// A Station may leave the inventory before another normal retry.
		ASSERT_TRUE(send(first, 88u));
		plugin->MaxAcceptedPerBlock = 0u;
		ASSERT_TRUE(send(first, 37u));
		ASSERT_TRUE(destination->PendingSustainRelease.test(0u));
		plugin->MaxAcceptedPerBlock = 100u;
		FinalReleaseWhileQuiescent(state);
		EXPECT_EQ(37u, plugin->Events.back().data2);
		EXPECT_FALSE(destination->PendingSustainRelease.test(0u));
	}

	static void CheckReplacementPedalOrdering()
	{
		for (const bool live : {false, true})
		{
			SCOPED_TRACE(live);
			PreparedState state;
			auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
			plugin->Load(L"", 44100.f, 128u, 2u);
			auto destination = std::make_shared<MidiDestination>();
			destination->Plugin = plugin;
			state.MidiDestinations.push_back(destination);
			state.LiveChannelDestinations[0].push_back(destination);
			MidiPlaybackBinding owner;
			const MidiEvent down{0u, 0xb0u, 64u, 127u};
			const MidiEvent up{1u, 0xb0u, 64u, 0u};
			auto deliver = [&](const MidiEvent& event) {
				if (live) _DispatchLiveMidi(state, event, false, event.sampleOffset);
				else _TryDeliverRecordedMidiNow(*destination, event, owner, true);
			};
			deliver(down);
			plugin->MaxAcceptedPerBlock = 0u;
			deliver(up);
			ASSERT_TRUE(destination->PendingSustainRelease.test(0u));
			const auto accepted = plugin->Events.size();
			deliver(down);
			EXPECT_EQ(accepted, plugin->Events.size());
			EXPECT_FALSE(live ? destination->LiveSustain.test(0u) : owner.AudibleSustain.test(0u));
			plugin->MaxAcceptedPerBlock = 100u;
			deliver(down);
			ASSERT_EQ(accepted + 2u, plugin->Events.size());
			EXPECT_EQ(0u, plugin->Events[accepted].data2);
			EXPECT_EQ(127u, plugin->Events[accepted + 1u].data2);
			EXPECT_FALSE(destination->PendingSustainRelease.test(0u));
			_DrainPendingMidiReleases(state, 128u);
			EXPECT_EQ(accepted + 2u, plugin->Events.size());
			EXPECT_TRUE(destination->PluginSustain.test(0u));
			EXPECT_TRUE(live ? destination->LiveSustain.test(0u) : owner.AudibleSustain.test(0u));
			deliver(up);
			EXPECT_FALSE(destination->PluginSustain.test(0u));
		}
	}
};

TEST(StationMidiInstrument, LegacyAmbiguousFifoReleasesSurviveRecordedDeliveryCompensation)
{
	auto station = MakeStation("legacy-fifo-delivery");
	station->SetSampleRate(static_cast<float>(constants::DefaultSampleRate), 0u);
	auto plugin = AddPlugin(station, L"fake-fifo-delivery.dll");
	auto take = MakeMidiTake("legacy-fifo-take");
	take->Record({}, station->Name(), {0u}, {"source"}); take->Play(0u, 1000u, 0u);
	const std::array source{MidiEvent::MakeNoteOn(10u, 0u, 60u, 80u), MidiEvent::MakeNoteOn(20u, 0u, 60u, 90u),
		MidiEvent::MakeNoteOff(30u, 0u, 60u), MidiEvent::MakeNoteOn(40u, 0u, 60u, 100u)};
	take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	station->AddTake(take); station->CommitChanges(); ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	for (auto sample = 0u; sample < 1664u; sample += 128u) RenderStationBlock(station, sample);
	const std::array expected{266u, 276u, 286u, 296u, 1256u, 1266u, 1276u, 1286u, 1296u};
	ASSERT_EQ(expected.size(), plugin->ProcessedEvents.size());
	for (auto i = 0u; i < expected.size(); ++i) EXPECT_EQ(expected[i], plugin->ProcessedEvents[i].sampleOffset);
	EXPECT_TRUE(plugin->ProcessedEvents[2].IsNoteOff()); EXPECT_TRUE(plugin->ProcessedEvents[4].IsNoteOff());
	EXPECT_TRUE(plugin->ProcessedEvents[7].IsNoteOff());
}

TEST(StationMidiInstrument, OrdinaryEditorPublicationPreservesAudibleChordThroughStationDelivery)
{
	auto station = MakeStation("ordinary-edit-chord");
	auto plugin = AddPlugin(station, L"fake-edit-chord.dll");
	auto take = MakeMidiTake("ordinary-edit-chord-take");
	take->Record({}, station->Name(), {0u}, {"source"}); take->Play(0u, 1000u, 0u);
	auto loop = take->GetMidiLoops().at(0u);
	const std::array source{MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), MidiEvent::MakeNoteOn(0u, 0u, 64u, 90u),
		MidiEvent::MakeNoteOff(800u, 0u, 60u), MidiEvent::MakeNoteOff(900u, 0u, 64u)};
	loop->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	station->AddTake(take); station->CommitChanges(); ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	RenderStationBlock(station, 0u); RenderStationBlock(station, 128u); RenderStationBlock(station, 256u);
	ASSERT_EQ(2u, plugin->ProcessedEvents.size());
	midi::MidiLoop::EditState edit; ASSERT_TRUE(loop->SnapshotForEdit(edit));
	edit.Events[edit.EventCount++] = MidiEvent::MakeNoteOn(700u, 0u, 72u, 80u);
	edit.Events[edit.EventCount++] = MidiEvent::MakeNoteOff(750u, 0u, 72u);
	midi::MidiNote::SortMidiEvents(edit.Events.data(), edit.EventCount, nullptr, nullptr, edit.Tokens.data());
	ASSERT_TRUE(loop->PublishEdit(edit)); RenderStationBlock(station, 384u);
	ASSERT_EQ(2u, plugin->ProcessedEvents.size()); // No delivery-originated full flush on an ordinary revision.
	ASSERT_TRUE(loop->SnapshotForEdit(edit));
	edit.Events[0].data1 = 61u; // A changes pitch; B remains owned.
	// Find A's paired release by pitch rather than relying on sorted insertion positions.
	for (std::size_t n = 0u; n < edit.EventCount; ++n) if (edit.Events[n].IsNoteOff() && edit.Events[n].data1 == 60u) edit.Events[n].data1 = 61u;
	ASSERT_TRUE(loop->PublishEdit(edit)); RenderStationBlock(station, 512u); RenderStationBlock(station, 640u); RenderStationBlock(station, 768u);
	EXPECT_EQ(1, std::count_if(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(), [](const auto& e) { return e.IsNoteOff() && e.data1 == 60u; }));
	EXPECT_EQ(0, std::count_if(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(), [](const auto& e) { return e.IsNoteOff() && e.data1 == 64u; }));
}

TEST(StationMidiInstrument, OrdinaryEditReconcilesDelayedArticulationsInMappedDeviceTime)
{
	PlaybackReviewDelivery::CheckOrdinaryEditDelayedQueue();
	PlaybackReviewDelivery::CheckOrdinaryEditPartialFanoutRetry();
	PlaybackReviewDelivery::CheckCircularQueuedReleaseExtension();
	PlaybackReviewDelivery::CheckArpBypassWithDelayedPedalTail();
}

TEST(StationMidiInstrument, RecordedHalfPedalRespectsLiveAndRecordedOwnersAndRetriesExactRelease)
{
	PlaybackReviewDelivery::CheckSharedHalfPedal();
}

TEST(StationMidiInstrument, FullDelayedDestinationRetainsReleaseUntilRetry)
{
	PlaybackReviewDelivery::CheckFanoutReleaseRetry();
	PlaybackReviewDelivery::CheckSourcePedalReleaseRetry(false);
	PlaybackReviewDelivery::CheckSourcePedalReleaseRetry(true);
	PlaybackReviewDelivery::CheckReplacementPedalOrdering();
}

TEST(StationMidiInstrument, RejectedPlaybackReleasePreservesVelocity)
{
	auto station = MakeStation("release-velocity");
	auto plugin = AddPlugin(station, L"fake-release-velocity.dll");
	auto take = MakeMidiTake("release-velocity-take");
	take->Record({}, station->Name(), { 0u }, { "source" });
	take->Play(0u, 1000u, 0u);
	const std::array source{ MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u),
		MidiEvent::MakeNoteOff(10u, 0u, 60u, 23u) };
	take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(source.data(), source.size(), 1000u);
	station->AddTake(take);
	station->CommitChanges();
	plugin->MaxAcceptedPerBlock = 1u;
	RenderStationBlock(station, 0u);
	ASSERT_EQ(1u, plugin->ProcessedEvents.size());
	ASSERT_TRUE(plugin->ProcessedEvents[0].IsNoteOn());
	RenderStationBlock(station, 128u);
	ASSERT_EQ(2u, plugin->ProcessedEvents.size());
	EXPECT_TRUE(plugin->ProcessedEvents[1].IsNoteOff());
	EXPECT_EQ(23u, plugin->ProcessedEvents[1].data2);
}

TEST(StationMidiInstrument, RemovingAudioInstrumentReleasesItsRecordedVoiceAndKeepsMidiSource)
{
	auto station = MakeStation("remove-host");
	auto take = MakeMidiTake("mixed");
	take->Record({}, station->Name(), {0u}, {"keys"});
	take->Play(0, 10000, 0);
	auto source = take->GetMidiLoops().front();
	const std::array notes{MidiEvent{0u, 0xb0u, 64u, 127u}, MidiEvent::MakeNoteOn(1, 0, 43, 100)};
	source->ReplaceRecordedEvents(notes.data(), notes.size(), 10000);
	auto host = take->AddLoop(0, station->Id());
	auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
	ASSERT_TRUE(plugin->Load(L"", 44100.f, 128u, 1u));
	plugin->RenderRole = vst::RenderRole::Instrument;
	plugin->SetStateId("host");
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(plugin);
	const io::JamFile::MidiStreamRack rack{{{"host.dll", false, {}, "host"}}, "host"};
	ASSERT_TRUE(host->InstallCapturedRack(rack, 0u, source->Id(), chain, [] { return true; }));
	take->CommitChanges();
	station->AddTake(take);
	station->CommitChanges();
	RenderStationBlock(station, 0);
	ASSERT_TRUE(std::ranges::any_of(plugin->ProcessedEvents, [](const auto& e) { return e.IsNoteOn(); }));
	plugin->ProcessedEvents.clear();
	auto edit = take->PrepareChildRemoval({host}, {});
	ASSERT_TRUE(edit);
	// Deleting the instrument is valid, but moving either endpoint alone would orphan it.
	auto destination = MakeStation("other");
	engine::Station::Removal incoming;
	EXPECT_FALSE(destination->PrepareIncoming(incoming, take, &*edit));
	auto withoutStream = take->PrepareChildRemoval({}, {source});
	ASSERT_TRUE(withoutStream);
	EXPECT_FALSE(destination->PrepareIncoming(incoming, take, &*withoutStream));
	ASSERT_TRUE(station->RemoveChildren(take, *edit));
	RenderStationBlock(station, 128);
	RenderStationBlock(station, 256);
	EXPECT_TRUE(std::ranges::any_of(plugin->ProcessedEvents, [](const auto& e) { return e.IsNoteOff() && e.data1 == 43; }));
	EXPECT_TRUE(std::ranges::any_of(plugin->ProcessedEvents, [](const auto& e) { return e.status == 0xb0 && e.data1 == 64 && e.data2 == 0; }));
	ASSERT_EQ(1u, take->GetMidiLoops().size());
	EXPECT_EQ(source, take->GetMidiLoops().front());
}

TEST(StationMidiInstrument, MovingOneStreamKeepsItsIdentityAndLeavesSiblingPlaying)
{
	auto source = MakeStation("source");
	auto destination = MakeStation("destination");
	auto take = MakeMidiTake("split");
	take->Record({}, source->Name(), {4u, 5u}, {"keys"});
	engine::RemoteTransportGeometry geometry;
	geometry.IntervalLengthSamps = 10000;
	geometry.Bpi = 8;
	take->CaptureRecordingBaselineAtAudioBoundary(geometry, 0);
	take->Play(0, 10000, 0);
	take->SetMasterGain(0.5);
	const auto streams = take->GetMidiLoopSnapshot();
	ASSERT_EQ(2u, streams.size());
	source->AddTake(take);
	source->CommitChanges();
	destination->CommitChanges();
	RenderStationBlock(source, 0);
	take->SetLocalTransportOffsetSamps(250);
	auto edit = take->PrepareChildRemoval({}, {streams[1]});
	ASSERT_TRUE(edit);
	engine::Station::Removal from, to;
	from.Moving = true;
	from.Partial.emplace(take, &*edit);
	ASSERT_TRUE(destination->PrepareIncoming(to, take, &*edit));
	ASSERT_TRUE(source->PrepareRemoval(from));
	ASSERT_TRUE(destination->PrepareRemoval(to));
	destination->AdoptRemovalAtAudioBoundary(to);
	source->AdoptRemovalAtAudioBoundary(from);
	source->CommitRemoval(from);
	destination->CommitRemoval(to);
	source->FinishRemoval(from);
	destination->FinishRemoval(to);
	ASSERT_EQ(1u, destination->GetLoopTakes().size());
	const auto moved = destination->GetLoopTakes().front();
	ASSERT_EQ(1u, moved->GetMidiLoops().size());
	ASSERT_EQ(1u, take->GetMidiLoops().size());
	EXPECT_EQ(streams[1], moved->GetMidiLoops().front());
	EXPECT_EQ(streams[0], take->GetMidiLoops().front());
	EXPECT_EQ(moved, streams[1]->Model()->Parent());
	EXPECT_EQ(5u, moved->MidiLoopChannels().front());
	streams[1]->Model()->PrepareSceneGeometry();
	EXPECT_EQ(1u, streams[1]->Model()->TotalInstanceCount());
	EXPECT_DOUBLE_EQ(0.5, moved->GetGuiRack()->GetMasterSlider()->Value());
	EXPECT_EQ(10000u, moved->RecordingMasterLengthSamps());
	EXPECT_EQ(8u, moved->RecordingGeometry().Bpi);
	EXPECT_TRUE(moved->IsIndependentRecording());
	EXPECT_EQ(take->MidiPlayIndex(), moved->MidiPlayIndex());
	EXPECT_EQ(take->MidiAnchorCorrection(), moved->MidiAnchorCorrection());
	// Reapplying an absolute offset must not shift the new half a second time.
	moved->SetLocalTransportOffsetSamps(250);
	EXPECT_EQ(take->MidiPlayIndex(), moved->MidiPlayIndex());
	RenderStationBlock(source, 128);
	RenderStationBlock(destination, 128);
}

TEST(StationMidiInstrument, RemovingStreamRetriesItsHeldNoteAndPedalThroughOldBinding)
{
	auto station = MakeStation("remove-stream");
	auto plugin = AddPlugin(station, L"fake-keys.dll");
	AllowAllMidiChannels(station);
	auto take = MakeMidiTake("two-streams");
	take->Record({}, station->Name(), {0u, 1u}, {"keys"});
	take->Play(0, 10000, 0);
	const auto streams = take->GetMidiLoopSnapshot();
	ASSERT_EQ(2u, streams.size());
	const std::array source{MidiEvent{0u, 0xb0u, 64u, 127u}, MidiEvent::MakeNoteOn(1, 0, 43, 100)};
	streams[0]->ReplaceRecordedEvents(source.data(), source.size(), 10000);
	streams[1]->ReplaceRecordedEvents(nullptr, 0, 10000);
	for (unsigned i = 0; i < 2; ++i)
	{
		ASSERT_TRUE(streams[i]->WireEditorAutomationLane(0, plugin.get(), i + 1, plugin->StateId()));
		streams[i]->SetAutomationValueAtFrac(0, 0.0, i ? 0.75f : 0.25f);
	}
	station->AddTake(take);
	station->CommitChanges();
	RenderStationBlock(station, 0);
	ASSERT_EQ(2u, plugin->ParamSetCalls);
	ASSERT_TRUE(std::ranges::any_of(plugin->ProcessedEvents, [](const auto& e) { return e.IsNoteOn(); }));
	plugin->ProcessedEvents.clear();
	const auto firstSlot = static_cast<unsigned char>(streams[0]->Model()->Index());
	ASSERT_EQ(streams[0]->Model(), take->TryGetChild(firstSlot));
	auto edit = take->PrepareChildRemoval({}, {streams[0]});
	ASSERT_TRUE(edit);
	engine::Station::Removal batch;
	batch.Partial.emplace(take, &*edit);
	ASSERT_TRUE(station->PrepareRemoval(batch));
	station->AdoptRemovalAtAudioBoundary(batch);
	plugin->MaxAcceptedPerBlock = 0;
	// Both the failed release attempt and retry run while the owner still
	// holds the prepared edit and before it reconciles membership or GUI.
	RenderStationBlock(station, 128);
	EXPECT_EQ(3u, plugin->ParamSetCalls);
	EXPECT_EQ(2u, plugin->LastParamIndex);
	EXPECT_FLOAT_EQ(0.75f, plugin->LastParamValue);
	plugin->MaxAcceptedPerBlock = 32;
	RenderStationBlock(station, 256);
	RenderStationBlock(station, 384);
	EXPECT_TRUE(std::ranges::any_of(plugin->ProcessedEvents, [](const auto& e) { return e.IsNoteOff() && e.data1 == 43; }));
	EXPECT_TRUE(std::ranges::any_of(plugin->ProcessedEvents, [](const auto& e) { return e.status == 0xb0 && e.data1 == 64 && e.data2 == 0; }));
	station->CommitRemoval(batch);
	station->FinishRemoval(batch);
	EXPECT_EQ(nullptr, streams[0]->Model()->Parent());
	EXPECT_EQ(streams[1]->Model(), take->TryGetChild(firstSlot));
	ASSERT_EQ(1u, take->GetMidiLoops().size());
	EXPECT_EQ(streams[1], take->GetMidiLoops().front());
	EXPECT_EQ(1u, take->MidiLoopChannels().front());
}

TEST(StationMidiInstrument, DeletingWholeTakePreservesPhysicalPedalOnSurvivingRack)
{
	auto station = MakeStation("delete-take-live-pedal");
	auto plugin = AddPlugin(station, L"fake-keys.dll");
	AllowAllMidiChannels(station);
	auto take = MakeMidiTake("removed");
	take->Record({}, station->Name(), {0u}, {"keys"});
	take->Play(0u, 10000u, 0u);
	const MidiEvent recorded{0u, 0xb0u, 64u, 81u};
	take->GetMidiLoops().front()->ReplaceRecordedEvents(&recorded, 1u, 10000u);
	station->AddTake(take);
	station->CommitChanges();
	const MidiEvent down{0u, 0xb0u, 64u, 92u};
	station->ObservePhysicalMidiForRecording(down, "keys");
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(down));
	RenderStationBlock(station, 0u);
	ASSERT_EQ(2u, plugin->ProcessedEvents.size());
	engine::Station::Removal batch;
	batch.Whole.push_back(take);
	ASSERT_TRUE(station->PrepareRemoval(batch));
	station->AdoptRemovalAtAudioBoundary(batch);
	station->CommitRemoval(batch);
	station->FinishRemoval(batch);
	RenderStationBlock(station, 128u);
	EXPECT_EQ(2u, plugin->ProcessedEvents.size());
	const MidiEvent lift{256u, 0xb0u, 64u, 31u};
	station->ObservePhysicalMidiForRecording(lift, "keys");
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(lift));
	RenderStationBlock(station, 256u);
	ASSERT_EQ(3u, plugin->ProcessedEvents.size());
	EXPECT_EQ(31u, plugin->ProcessedEvents.back().data2);
}

TEST(StationMidiInstrument, PartialRemovalCancelsOnlyRetiredControllersAndKeepsLivePedal)
{
	auto station = MakeStation("remove-pending-controllers");
	auto plugin = AddPlugin(station, L"fake-keys.dll");
	AllowAllMidiChannels(station);
	auto take = MakeMidiTake("two-controllers");
	take->Record({}, station->Name(), {0u, 1u}, {"keys"});
	take->Play(0u, 10000u, 0u);
	const auto streams = take->GetMidiLoopSnapshot();
	ASSERT_EQ(2u, streams.size());
	const std::array removed{MidiEvent{0u, 0xb0u, 64u, 83u}, MidiEvent::MakeNoteOn(1u, 0u, 43u, 100u),
		MidiEvent{300u, 0xb0u, 96u, 1u}, MidiEvent{301u, 0xb0u, 64u, 17u}};
	const std::array kept{MidiEvent{300u, 0xb1u, 99u, 5u}, MidiEvent{300u, 0xb1u, 98u, 7u}};
	streams[0]->ReplaceRecordedEvents(removed.data(), removed.size(), 10000u);
	streams[1]->ReplaceRecordedEvents(kept.data(), kept.size(), 10000u);
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	for (auto sample : {0u, 128u, 256u}) RenderStationBlock(station, sample);
	ASSERT_EQ(2u, plugin->ProcessedEvents.size());
	EXPECT_EQ(83u, plugin->ProcessedEvents.front().data2);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent{384u, 0xb0u, 64u, 92u}));
	RenderStationBlock(station, 384u);
	ASSERT_EQ(3u, plugin->ProcessedEvents.size());
	EXPECT_EQ(92u, plugin->ProcessedEvents.back().data2);
	plugin->ProcessedEvents.clear();

	// Both streams already have commands due in the first block after adoption.
	auto edit = take->PrepareChildRemoval({}, {streams[0]});
	ASSERT_TRUE(edit);
	engine::Station::Removal batch;
	batch.Partial.emplace(take, &*edit);
	ASSERT_TRUE(station->PrepareRemoval(batch));
	station->AdoptRemovalAtAudioBoundary(batch);
	RenderStationBlock(station, 512u);
	station->CommitRemoval(batch);
	station->FinishRemoval(batch);
	ASSERT_EQ(3u, plugin->ProcessedEvents.size());
	EXPECT_TRUE(plugin->ProcessedEvents.front().IsNoteOff());
	for (size_t i = 0; i < kept.size(); ++i)
	{
		const auto& actual = plugin->ProcessedEvents[i + 1];
		EXPECT_EQ(556u, actual.sampleOffset);
		EXPECT_EQ(kept[i].status, actual.status);
		EXPECT_EQ(kept[i].data1, actual.data1);
		EXPECT_EQ(kept[i].data2, actual.data2);
	}
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent{640u, 0xb0u, 64u, 29u}));
	RenderStationBlock(station, 640u);
	ASSERT_EQ(4u, plugin->ProcessedEvents.size());
	EXPECT_TRUE(plugin->ProcessedEvents.back().IsSustain());
	EXPECT_EQ(29u, plugin->ProcessedEvents.back().data2);
}

TEST(StationMidiInstrument, RemovalBacklogRetriesRecordedReleasesAndLetsThroughLiveInput)
{
	constexpr auto takeCount = 40u;
	constexpr auto firstPitch = 20u;
	constexpr auto livePitch = 100u;
	auto station = MakeStation("remove-many-midi-takes");
	auto plugin = AddPlugin(station, L"fake-keys.dll");
	engine::Station::Removal batch;
	for (auto i = 0u; i < takeCount; ++i)
	{
		auto take = MakeMidiTake("removed-" + std::to_string(i));
		take->Record({}, station->Name(), {0u}, {"keys"});
		ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(1u, 0u,
			static_cast<std::uint8_t>(firstPitch + i), 100u), "keys", 0u));
		take->Play(0u, 10000u, 0u);
		station->AddTake(take);
		batch.Whole.push_back(take);
	}
	station->CommitChanges();
	RenderStationBlock(station, 0u);
	ASSERT_EQ(takeCount, std::ranges::count_if(plugin->ProcessedEvents, &MidiEvent::IsNoteOn));
	plugin->ProcessedEvents.clear();

	ASSERT_TRUE(station->PrepareRemoval(batch));
	station->AdoptRemovalAtAudioBoundary(batch);
	plugin->MaxAcceptedPerBlock = 1u;
	RenderStationBlock(station, 128u);
	ASSERT_EQ(1u, std::ranges::count_if(plugin->ProcessedEvents, &MidiEvent::IsNoteOff));

	plugin->MaxAcceptedPerBlock = takeCount + 1u;
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(256u, 0u, livePitch, 100u)));
	RenderStationBlock(station, 256u);
	EXPECT_TRUE(std::ranges::any_of(plugin->ProcessedEvents, [](const auto& e) {
		return e.IsNoteOn() && e.data1 == livePitch;
	}));
	station->CommitRemoval(batch);
	station->FinishRemoval(batch);
	for (auto sample : {384u, 512u, 640u}) RenderStationBlock(station, sample);

	for (auto pitch = firstPitch; pitch < firstPitch + takeCount; ++pitch)
		EXPECT_EQ(1u, std::ranges::count_if(plugin->ProcessedEvents, [pitch](const auto& e) {
			return e.IsNoteOff() && e.data1 == pitch;
		})) << pitch;
}

TEST(StationMidiInstrument, OrdinaryDitchReleasesSharedLiveAndPlaybackVoice)
{
	for (const bool recording : { false, true })
	for (const auto delay : { 0u, 256u })
	for (const bool rejectRelease : { false, true })
	{
		SCOPED_TRACE(testing::Message() << "recording=" << recording
			<< " delay=" << delay << " rejected=" << rejectRelease);
		auto station = MakeStation("ordinary-held-ditch");
		auto plugin = AddPlugin(station, L"fake-ordinary-held-ditch.dll");
		AllowAllMidiChannels(station);
		auto take = MakeMidiTake("ordinary-held-ditch-take");
		take->Record({}, station->Name(), { 0u }, { "Keys" });
		if (!recording)
		{
			ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 43u, 100u), "Keys", 0u));
			take->Play(0u, 10000u, 0u);
		}
		station->AddTake(take);
		station->CommitChanges();
		ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(delay));
		const auto liveOn = MidiEvent::MakeNoteOn(0u, 0u, 43u, 90u);
		station->ObservePhysicalMidiForRecording(liveOn, "Keys");
		ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(liveOn));
		RenderStationBlock(station, 0u);
		RenderStationBlock(station, 128u);
		RenderStationBlock(station, 256u);
		ASSERT_TRUE(std::any_of(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
			[](const auto& event) { return event.IsNoteOn() && event.data1 == 43u; }));
		plugin->ProcessedEvents.clear();
		TriggerAction ditch;
		ditch.ActionType = TriggerAction::TRIGGER_DITCH;
		ditch.TargetId = take->Id();
		ASSERT_EQ(actions::DitchDisposition::Removed, station->OnAction(ditch).DitchResult);
		station->CommitChanges();
		if (rejectRelease) plugin->MaxAcceptedPerBlock = 0u;
		RenderStationBlock(station, 384u);
		plugin->MaxAcceptedPerBlock = static_cast<std::size_t>(-1);
		RenderStationBlock(station, 512u);
		RenderStationBlock(station, 640u);
		EXPECT_TRUE(std::any_of(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
			[](const auto& event) { return event.IsNoteOff() && event.data1 == 43u; }));
		EXPECT_TRUE(std::none_of(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(),
			[](const auto& event) { return event.IsNoteOn() && event.data1 == 43u; }));
	}
}

TEST(StationMidiInstrument, QuiescentResetReleasesSoundedNoteBeforeJobObservedIt)
{
	auto station = MakeStation("quiescent-live-reset");
	auto plugin = AddPlugin(station, L"fake-reset.dll");
	AllowAllMidiChannels(station);
	// Live monitoring wins the race with the job-side physical-note observer.
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u)));
	RenderStationBlock(station, 0u);
	ASSERT_EQ(1u, plugin->Events.size());
	ASSERT_TRUE(plugin->Events[0].IsNoteOn());
	plugin->Events.clear();
	station->ResetLiveMidiWhileQuiescent();
	EXPECT_TRUE(plugin->Events.empty()); // Delivered after BeginMidiBlock on resume.
	RenderStationBlock(station, 128u);
	ASSERT_EQ(1u, plugin->Events.size());
	EXPECT_TRUE(plugin->Events[0].IsNoteOff());
	EXPECT_EQ(60u, plugin->Events[0].data1);
	RenderStationBlock(station, 256u);
	EXPECT_EQ(1u, plugin->Events.size());
}

TEST(StationMidiInstrument, QuiescentResetDiscardsFutureNotesAndResetsIngressWatermark)
{
	auto station = MakeStation("quiescent-future-reset");
	auto plugin = AddPlugin(station, L"fake-future-reset.dll");
	AllowAllMidiChannels(station);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(100000u, 0u, 60u, 100u)));
	ASSERT_TRUE(station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(100000u, 0u, 61u, 100u)));
	station->ResetLiveMidiWhileQuiescent();
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 0u, 62u, 100u)));
	RenderStationBlock(station, 0u);
	ASSERT_EQ(1u, plugin->Events.size());
	EXPECT_TRUE(plugin->Events[0].IsNoteOn());
	EXPECT_EQ(62u, plugin->Events[0].data1);
	plugin->Events.clear();
	RenderStationBlock(station, 100000u);
	EXPECT_TRUE(plugin->Events.empty());
}

TEST(StationMidiInstrument, QuiescentLiveResetPreservesOverlappingPlaybackOwnership)
{
	auto station = MakeStation("quiescent-playback-reset");
	auto plugin = AddPlugin(station, L"fake-playback-reset.dll");
	AllowAllMidiChannels(station);
	auto take = MakeMidiTake("playback-preserved");
	take->Record({}, station->Name(), { 0u }, { "playback" });
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "playback", 0u));
	take->Play(0u, 1000u, 0u);
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u)));
	RenderStationBlock(station, 0u);
	ASSERT_FALSE(plugin->Events.empty());
	plugin->Events.clear();
	station->ResetLiveMidiWhileQuiescent();
	RenderStationBlock(station, 128u);
	EXPECT_TRUE(plugin->Events.empty());
}

TEST(StationMidiInstrument, QuiescentResetRetainsQueuedPlaybackSourceLossRelease)
{
	auto station = MakeStation("quiescent-playback-release");
	auto plugin = AddPlugin(station, L"fake-playback-release.dll");
	AllowAllMidiChannels(station);
	auto take = MakeMidiTake("lost-playback");
	take->Record({}, station->Name(), { 0u }, { "lost" });
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 67u, 100u), "lost", 0u));
	take->Play(0u, 1000u, 0u);
	station->AddTake(take);
	station->CommitChanges();
	RenderStationBlock(station, 0u);
	plugin->Events.clear();
	TriggerAction ditch;
	ditch.ActionType = TriggerAction::TRIGGER_DITCH;
	ditch.TargetId = take->Id();
	ditch.IsSourceLossCancellation = true;
	ASSERT_EQ(actions::DitchDisposition::Removed, station->OnAction(ditch).DitchResult);
	station->CommitChanges();
	station->ResetLiveMidiWhileQuiescent();
	RenderStationBlock(station, 128u);
	ASSERT_EQ(1u, plugin->Events.size());
	EXPECT_TRUE(plugin->Events[0].IsNoteOff());
	EXPECT_EQ(67u, plugin->Events[0].data1);
}

TEST(StationMidiInstrument, SoundingSustainSurvivesHealthySourceAndRecoversAcrossBypassLatencyAndResize)
{
	auto station = MakeStation("pedal-lifecycle");
	auto plugin = AddPlugin(station, L"pedal.dll");
	AllowAllMidiChannels(station);
	const MidiEvent down{0, 0xb0, 64, 127};
	station->ObservePhysicalMidiForRecording(down, "lost");
	station->ObservePhysicalMidiForRecording(down, "healthy");
	station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0, 0, 60, 100));
	station->TryEnqueueImmediateLiveMidi(down);
	RenderStationBlock(station, 0);
	plugin->ProcessedEvents.clear();
	station->FlushLiveHeldMidiNotesForDevice("lost");
	RenderStationBlock(station, 128);
	EXPECT_TRUE(plugin->ProcessedEvents.empty());
	plugin->SetBypassed(true);
	station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOff(256, 0, 60));
	station->TryEnqueueImmediateLiveMidi({256, 0xb0, 64, 0});
	RenderStationBlock(station, 256);
	plugin->SetBypassed(false);
	RenderStationBlock(station, 384);
	EXPECT_TRUE(std::any_of(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(), [](const auto& event) { return event.IsNoteOff(); }));
	EXPECT_TRUE(std::any_of(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(), [](const auto& event) { return event.MessageType() == 0xb0 && event.data1 == 64 && event.data2 == 0; }));
	plugin->LatencySamps = 262145;
	station->RefreshRackLatency();
	EXPECT_TRUE(station->RackLatencySuspended());
	EXPECT_FALSE(station->RackDiagnostic().empty());
	station->SetNumBusChannels(1); station->CommitChanges();
	RenderStationBlock(station, 512);
	station->AcknowledgeAudioBoundary(); station->ReleaseRetiredAudioStates();
	RenderStationBlock(station, 640);
	station->AcknowledgeAudioBoundary(); station->ReleaseRetiredAudioStates();
	plugin->LatencySamps = 0;
	station->RefreshRackLatency();
	EXPECT_FALSE(station->RackLatencySuspended());
	// A recreated destination still uses the processor's original two-channel
	// hosted layout after the Station bus shrank while suspended.
	station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(768, 0, 61, 100));
	RenderStationBlock(station, 768);
	EXPECT_TRUE(plugin->LastBlockProcessed);
	// Pending membership must count toward admission, before CommitChanges.
	auto pending = MakeMidiTake("pending-ceiling");
	auto child = std::make_shared<StationMidiInstrumentFakePlugin>();
	child->LatencySamps = 262144;
	JobAction childLoad; childLoad.JobActionType = JobAction::JOB_LOADVST;
	childLoad.VstPath = L"child-ceiling.dll"; childLoad.PreInitPlugin = child;
	pending->OnAction(childLoad); pending->CommitChanges();
	plugin->LatencySamps = 1;
	station->AddTake(pending);
	station->RefreshRackLatency();
	EXPECT_TRUE(station->RackLatencySuspended());
	child->LatencySamps = 0;
	ASSERT_TRUE(station->UnloadManagedVstPlugin(plugin->StateId()));
	for (const auto& job : station->CommitChanges()) station->OnAction(job);
	station->CommitChanges();
	station->SetNumBusChannels(1); station->CommitChanges();
	plugin->ProcessedEvents.clear();
	RenderStationBlock(station, 896);
	EXPECT_TRUE(plugin->LastBlockProcessed); // Retirement kept original hosted width.
	EXPECT_TRUE(std::any_of(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(), [](const auto& event) { return event.IsNoteOff() && event.data1 == 61; }));
}

TEST(StationMidiInstrument, RecordedPedalFlushRetriesWithoutLiftingLiveOwner)
{
	for (const bool liveOwner : {false, true})
	{
		SCOPED_TRACE(liveOwner);
		auto station = MakeStation("recorded-pedal");
		auto plugin = AddPlugin(station, L"shared-pedal.dll");
		AllowAllMidiChannels(station);
		auto take = MakeMidiTake("pedal-take");
		take->Record({}, station->Name(), {0u}, {"source"});
		take->Play(0, 1000, 0);
		const std::array events{MidiEvent{0, 0xb0, 64, 127}, MidiEvent::MakeNoteOn(0, 0, 60, 100), MidiEvent::MakeNoteOff(32, 0, 60)};
		auto loop = take->GetMidiLoops().at(0);
		loop->ReplaceRecordedEvents(events.data(), events.size(), 1000);
		station->AddTake(take); station->CommitChanges();
		if (liveOwner) station->TryEnqueueImmediateLiveMidi({0, 0xb0, 64, 127});
		RenderStationBlock(station, 0);
		plugin->ProcessedEvents.clear();
		ASSERT_TRUE(take->Mute());
		plugin->MaxAcceptedPerBlock = 0;
		RenderStationBlock(station, 128);
		plugin->MaxAcceptedPerBlock = 100;
		RenderStationBlock(station, 256);
		const auto pedalUp = [](const auto& event) { return event.MessageType() == 0xb0 && event.data1 == 64 && event.data2 == 0; };
		EXPECT_EQ(!liveOwner, std::any_of(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(), pedalUp));
		if (!liveOwner)
		{
			auto filled = 0u;
			while (filled < 1024u && station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(100000u, 0, 70, 100))) ++filled;
			ASSERT_GT(filled, 0u);
			EXPECT_FALSE(station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(100000u, 0, 70, 100)));
			plugin->LatencySamps = 262145;
			station->RefreshRackLatency();
			RenderStationBlock(station, 384);
			station->AcknowledgeAudioBoundary(); station->ReleaseRetiredAudioStates();
			RenderStationBlock(station, 512);
			station->AcknowledgeAudioBoundary(); station->ReleaseRetiredAudioStates();
			plugin->LatencySamps = 0;
			station->RefreshRackLatency();
			EXPECT_TRUE(station->RackLatencySuspended()); // DSP cleanup alone cannot consume a full ingress queue's receipt.
			station->ResetLiveMidiWhileQuiescent();
			station->FlushPendingLostLiveMidiNotes();
			RenderStationBlock(station, 640);
			station->AcknowledgeAudioBoundary(); station->ReleaseRetiredAudioStates();
			station->RefreshRackLatency();
			EXPECT_FALSE(station->RackLatencySuspended());
		}
		if (liveOwner)
		{
			station->TryEnqueueImmediateLiveMidi({384, 0xb0, 64, 0});
			RenderStationBlock(station, 384);
			EXPECT_TRUE(std::any_of(plugin->ProcessedEvents.begin(), plugin->ProcessedEvents.end(), pedalUp));
		}
	}
}

TEST(StationMidiInstrument, MaskOnlyDisableCancelsDelayedAttackControllersAndPedalBeforeReenable)
{
	for (const bool skipDisabledBlock : {false, true})
	{
	SCOPED_TRACE(skipDisabledBlock);
	auto station = MakeStation("disable-delayed-broadcast");
	auto plugin = AddPlugin(station, L"disable-delayed.dll");
	station->SetAllowedMidiChannels({1, 16});
	auto take = MakeMidiTake("disable-material");
	take->Record({}, station->Name(), {0u}, {"source"}); take->Play(0u, 1024u, 0u);
	const std::array events{MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), MidiEvent{0u, 0xb0u, 64u, 127u},
		MidiEvent{0u, 0xb0u, 74u, 99u}, MidiEvent::MakeNoteOff(64u, 0u, 60u),
		MidiEvent::MakeNoteOn(0u, 15u, 62u, 100u)};
	auto loop = take->GetMidiLoops().at(0u);
	loop->ReplaceRecordedEvents(events.data(), events.size(), 1024u);
	station->AddTake(take); station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	RenderStationBlock(station, 0u);
	station->SetAllowedMidiChannels({16}); // No cables existed or changed.
	if (!skipDisabledBlock) RenderStationBlock(station, 128u);
	station->SetAllowedMidiChannels({1, 16});
	if (skipDisabledBlock) RenderStationBlock(station, 128u);
	RenderStationBlock(station, 256u); RenderStationBlock(station, 384u);
	ASSERT_EQ(1u, plugin->Events.size()); EXPECT_EQ(15u, plugin->Events[0].Channel());
	midi::MidiLoop::ExportState saved;
	ASSERT_TRUE(loop->SnapshotForExport(saved));
	EXPECT_EQ(events.size(), saved.EventCount);
	// Only the next loop occurrence may attack on the re-enabled channel.
	for (auto sample = 512u; sample <= 1280u; sample += 128u) RenderStationBlock(station, sample);
	EXPECT_TRUE(std::any_of(plugin->Events.begin(), plugin->Events.end(), [](const auto& e) { return e.IsNoteOn() && e.Channel() == 0u && e.sampleOffset == 1280u; }));
	}
}

TEST(StationMidiInstrument, DisablingAudibleRecordedChannelRetriesReleasesAndPreservesOtherChannel)
{
	auto station = MakeStation("disable-audible-recorded");
	auto plugin = AddPlugin(station, L"disable-audible.dll");
	station->SetAllowedMidiChannels({1, 16});
	auto take = MakeMidiTake("audible-material");
	take->Record({}, station->Name(), {0u}, {"source"}); take->Play(0u, 1024u, 0u);
	const std::array events{MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), MidiEvent{0u, 0xb0u, 64u, 127u},
		MidiEvent::MakeNoteOn(0u, 15u, 60u, 100u), MidiEvent{0u, 0xbfu, 64u, 127u}};
	take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(events.data(), events.size(), 1024u);
	station->AddTake(take); station->CommitChanges(); RenderStationBlock(station, 0u);
	ASSERT_EQ(4u, plugin->Events.size()); plugin->Events.clear();
	plugin->MaxAcceptedPerBlock = 0u;
	station->SetAllowedMidiChannels({16}); RenderStationBlock(station, 128u);
	EXPECT_TRUE(plugin->Events.empty());
	plugin->MaxAcceptedPerBlock = 100u; RenderStationBlock(station, 256u);
	ASSERT_EQ(2u, plugin->Events.size());
	for (const auto& event : plugin->Events) EXPECT_EQ(0u, event.Channel());
	EXPECT_TRUE(std::any_of(plugin->Events.begin(), plugin->Events.end(), [](const auto& e) { return e.IsNoteOff() && e.data1 == 60u; }));
	EXPECT_TRUE(std::any_of(plugin->Events.begin(), plugin->Events.end(), [](const auto& e) { return e.MessageType() == 0xb0u && e.data1 == 64u && e.data2 == 0u; }));
	station->SetAllowedMidiChannels({1, 16}); RenderStationBlock(station, 384u);
	EXPECT_EQ(2u, plugin->Events.size());
}

TEST(StationMidiInstrument, EmptyRetainedMuteAllowsMidiCaptureAndLiveMonitoringButOnlyFutureRecordedOnsetsAfterUnmute)
{
	auto station=MakeStation("retained-midi"); auto plugin=AddPlugin(station,L"fake-retained-midi.dll"); station->Mute();
	auto take=station->AddTake(); take->Record({},station->Name(),{0u},{"source"}); take->CommitChanges();
	std::uint32_t captured=0u;
	for (const auto event : {MidiEvent::MakeNoteOn(0u,0u,60u,90u),MidiEvent::MakeNoteOff(80u,0u,60u),MidiEvent::MakeNoteOn(400u,0u,67u,95u),MidiEvent::MakeNoteOff(450u,0u,67u)})
	{
		take->EndMultiWrite(event.sampleOffset-captured,true,base::Audible::AUDIOSOURCE_ADC); captured=event.sampleOffset;
		ASSERT_EQ(captured,take->NumRecordedSamps()); ASSERT_TRUE(take->RecordMidiEvent(event,"source",event.sampleOffset));
	}
	ASSERT_EQ(4u,take->GetMidiLoops().front()->EventCount());
	take->EndMultiWrite(1000u-captured,true,base::Audible::AUDIOSOURCE_ADC);
	take->Play(0u,1000u,0u); station->CommitChanges(); take->UnMute();
	const auto savedCount=take->GetMidiLoops().front()->EventCount();
	midi::MidiEvent authored; bool futureStored=false;
	for (auto i=0u; i<savedCount; ++i) if (take->GetMidiLoops().front()->TryGetEvent(i,authored) && authored.IsNoteOn() && authored.data1==67u) { EXPECT_EQ(400u,authored.sampleOffset); futureStored=true; }
	ASSERT_TRUE(futureStored);
	ASSERT_TRUE(take->IsMuted()); EXPECT_FALSE(take->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED);
	RenderStationBlock(station,0u); ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(128u,0u,72u,100u)));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOff(192u,0u,72u))); RenderStationBlock(station,128u);
	EXPECT_EQ(256u,take->MidiPlayIndex()); EXPECT_EQ(savedCount,take->GetMidiLoops().front()->EventCount());
	ASSERT_EQ(2u,plugin->ProcessedEvents.size()); EXPECT_EQ(72u,plugin->ProcessedEvents[0].data1); EXPECT_EQ(72u,plugin->ProcessedEvents[1].data1);
	station->UnMute(); RenderStationBlock(station,256u);
	EXPECT_EQ(0,std::count_if(plugin->ProcessedEvents.begin(),plugin->ProcessedEvents.end(),[](const auto& e){return e.IsNoteOn() && e.data1==67u;}));
	RenderStationBlock(station,384u);
	EXPECT_EQ(0,std::count_if(plugin->ProcessedEvents.begin(),plugin->ProcessedEvents.end(),[](const auto& e){return e.IsNoteOn() && e.data1==60u;}));
	EXPECT_EQ(1,std::count_if(plugin->ProcessedEvents.begin(),plugin->ProcessedEvents.end(),[](const auto& e){return e.IsNoteOn() && e.data1==67u && e.sampleOffset==400u;}));
}

TEST(StationMidiInstrument, PunchOutChasesOnlySoundingRecordedNotesAndPedalAfterARejectedRelease)
{
	auto station = MakeStation("punch-chase");
	auto plugin = AddPlugin(station, L"punch-chase.dll");
	auto source = MakeMidiTake("punch-source");
	source->Record({}, station->Name(), {0u}, {"Keys"});
	source->Play(0u, 1024u, 0u);
	const std::array events{
		MidiEvent{0u, 0xb0u, 64u, 127u}, MidiEvent::MakeNoteOn(10u, 0u, 60u, 90u),
		MidiEvent::MakeNoteOff(160u, 0u, 60u), MidiEvent::MakeNoteOn(200u, 0u, 67u, 80u),
		MidiEvent::MakeNoteOff(530u, 0u, 67u), MidiEvent{560u, 0xb0u, 64u, 0u}};
	source->GetMidiLoops().front()->ReplaceRecordedEvents(events.data(), events.size(), 1024u);
	station->AddTake(source);
	station->CommitChanges();
	RenderStationBlock(station, 0u);
	ASSERT_EQ(2u, plugin->ProcessedEvents.size());
	source->AcquireTriggerSourceMuteAudio();
	plugin->MaxAcceptedPerBlock = 0u;
	RenderStationBlock(station, 128u);
	plugin->MaxAcceptedPerBlock = 100u;
	RenderStationBlock(station, 256u);
	const auto& heard = plugin->ProcessedEvents;
	ASSERT_EQ(4u, heard.size());
	EXPECT_TRUE(std::ranges::any_of(heard, [](const auto& event) {
		return event.IsNoteOff() && event.data1 == 60u && event.sampleOffset == 256u;
	}));
	source->ReleaseTriggerSourceMuteAudio();
	RenderStationBlock(station, 384u);
	ASSERT_EQ(6u, heard.size());
	EXPECT_EQ(64u, heard[4].data1);
	EXPECT_EQ(127u, heard[4].data2);
	EXPECT_TRUE(heard[5].IsNoteOn());
	EXPECT_EQ(67u, heard[5].data1);
	EXPECT_EQ(384u, heard[5].sampleOffset);
	RenderStationBlock(station, 512u);
	ASSERT_EQ(8u, heard.size());
	EXPECT_TRUE(heard[6].IsNoteOff());
	EXPECT_EQ(67u, heard[6].data1);
	EXPECT_EQ(530u, heard[6].sampleOffset);
	EXPECT_EQ(64u, heard[7].data1);
	EXPECT_EQ(0u, heard[7].data2);
}

TEST(StationMidiInstrument, RetainedParentMuteCleansHeldChordAndPedalWithRejectedReleaseRetry)
{
	auto station=MakeStation("parent-held"); auto plugin=AddPlugin(station,L"fake-parent-held.dll"); auto take=MakeMidiTake("parent-held-take");
	take->Record({},station->Name(),{0u},{"source"}); take->Play(0u,1000u,0u);
	const std::array source{MidiEvent{0u,0xb0u,64u,127u},MidiEvent::MakeNoteOn(10u,0u,60u,90u),MidiEvent::MakeNoteOn(10u,0u,64u,80u),
		MidiEvent::MakeNoteOff(800u,0u,60u,23u),MidiEvent::MakeNoteOff(800u,0u,64u),MidiEvent{900u,0xb0u,64u,0u}};
	take->GetMidiLoops().front()->ReplaceRecordedEvents(source.data(),source.size(),1000u); station->AddTake(take); station->CommitChanges(); RenderStationBlock(station,0u);
	ASSERT_EQ(3u,plugin->ProcessedEvents.size()); station->SetRetainedMuted(true); plugin->MaxAcceptedPerBlock=0u;
	RenderStationBlock(station,128u); EXPECT_EQ(3u,plugin->ProcessedEvents.size()); plugin->MaxAcceptedPerBlock=100u; RenderStationBlock(station,256u);
	EXPECT_FALSE(take->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED); EXPECT_TRUE(take->IsMuted());
	EXPECT_EQ(2,std::count_if(plugin->ProcessedEvents.begin(),plugin->ProcessedEvents.end(),[](const auto& e){return e.IsNoteOff();}));
	EXPECT_EQ(1,std::count_if(plugin->ProcessedEvents.begin(),plugin->ProcessedEvents.end(),[](const auto& e){return e.MessageType()==0xb0u && e.data1==64u && e.data2==0u;}));
	station->SetRetainedMuted(false); RenderStationBlock(station,384u);
	EXPECT_EQ(2,std::count_if(plugin->ProcessedEvents.begin(),plugin->ProcessedEvents.end(),[](const auto& e){return e.IsNoteOn();}));
}

TEST(StationMidiInstrument, RetainedMuteGatesActualTakePluginOutputFromFirstBlockButNotStationLiveRack)
{
	auto station=MakeStation("muted-take-plugin"); station->SetNumBusChannels(2u); station->SetupBuffers(32u); station->Mute(); auto take=MakeMidiTake("muted-take-plugin-source");
	take->SetNumBusChannels(2u); take->SetupBuffers(32u); take->Record({0u},station->Name()); take->CommitChanges();
	std::vector<float> silence(constants::MaxLoopFadeSamps+128u,0.0f); base::AudioWriteRequest request;
	request.samples=silence.data(); request.numSamps=static_cast<unsigned int>(silence.size()); request.stride=1u; request.fadeNew=1.0f; request.source=base::Audible::AUDIOSOURCE_ADC;
	take->OnBlockWriteChannel(0u,request,0); take->EndMultiWrite(request.numSamps,true,base::Audible::AUDIOSOURCE_ADC); take->Play(constants::MaxLoopFadeSamps,128u,0u);
	auto plugin=std::make_shared<StationMidiInstrumentFakePlugin>(); plugin->RenderRole=vst::RenderRole::Instrument; plugin->ReplaceOutput=true; plugin->OutputValue=0.75f;
	JobAction load; load.JobActionType=JobAction::JOB_LOADVST; load.VstPath=L"fake-retained-take-output.dll"; load.PreInitPlugin=plugin; take->OnAction(load); take->CommitChanges();
	station->AddTake(take); station->CommitChanges();
	const auto muted=RenderStationAudioBlock(station,0u,32u); ASSERT_GT(plugin->ProcessCalls,0u);
	EXPECT_TRUE(std::all_of(muted.begin(),muted.end(),[](float value){return value==0.0f;}));
	for (auto frame=1u; frame<=8u; ++frame)
	{
		const auto processed=plugin->ProcessCalls; const auto quiet=RenderStationAudioBlock(station,frame*32u,32u);
		EXPECT_GT(plugin->ProcessCalls,processed); EXPECT_TRUE(std::all_of(quiet.begin(),quiet.end(),[](float value){return value==0.0f;}));
	}
	station->SetRetainedMuted(false); ASSERT_FALSE(take->IsMuted()); bool audible=false;
	for (auto frame=9u; frame<25u; ++frame)
	{
		const auto signal=RenderStationAudioBlock(station,frame*32u,32u);
		audible |= std::any_of(signal.begin(),signal.end(),[](float value){return std::abs(value)>0.000001f;});
	}
	EXPECT_TRUE(audible);
	auto live=MakeStation("muted-live-rack"); live->Mute(); auto livePlugin=AddPlugin(live,L"fake-retained-live-output.dll");
	livePlugin->RenderRole=vst::RenderRole::Instrument; livePlugin->ReplaceOutput=true; livePlugin->OutputValue=0.25f;
	const auto monitored=RenderStationAudioBlock(live,0u,32u); EXPECT_TRUE(std::any_of(monitored.begin(),monitored.end(),[](float value){return std::abs(value)>0.000001f;}));
}

TEST(StationMidiInstrument, ResetModesReleaseSoundedNoteAndPedalBeforeRetirementOrThroughExistingResumeRetry)
{
    for(const bool removeVsts:{false,true})
    {
        SCOPED_TRACE(removeVsts);
        auto station=MakeStation("reset-mode-midi"); auto plugin=AddPlugin(station,L"reset-mode-midi.dll");
        ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u,0u,60u,100u)));
        ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi({1u,0xb0u,64u,127u})); RenderStationBlock(station,0u);
        ASSERT_EQ(2u,plugin->Events.size()); plugin->Events.clear();
        station->ResetLiveMidiWhileQuiescent(); EXPECT_TRUE(plugin->Events.empty());
        if(removeVsts)
        {
            station->ResetVstRackAfterReadersStopped(); EXPECT_EQ(0u,station->RackSlotCount());
            EXPECT_EQ(nullptr,station->GetVstPlugin(0u));
        }
        else
        {
            plugin->MaxAcceptedPerBlock=0u; RenderStationBlock(station,128u); EXPECT_TRUE(plugin->Events.empty());
            plugin->MaxAcceptedPerBlock=64u; RenderStationBlock(station,256u); EXPECT_EQ(plugin,station->GetVstPlugin(0u));
        }
        EXPECT_EQ(1u,std::count_if(plugin->Events.begin(),plugin->Events.end(),[](const auto& event) { return event.IsNoteOff() && event.data1==60u; }));
        EXPECT_EQ(1u,std::count_if(plugin->Events.begin(),plugin->Events.end(),[](const auto& event) { return event.MessageType()==0xb0u && event.data1==64u && event.data2==0u; }));
        const auto count=plugin->Events.size(); RenderStationBlock(station,384u); EXPECT_EQ(count,plugin->Events.size());
    }
}

TEST(StationMidiInstrument, RevisedMidiEndpointUsesAcceptedRampHistoryAndReportsMissingOrFuture)
{
    auto take = MakeMidiTake("endpoint-ramp");
    take->ResetPlaybackRateHistoryForDevice(48000u);
    take->RestoreRecordingPlaybackRate(1.0);
    audio::PlaybackRateBlock first;
    first.InitialRate = first.TargetRate = 0.5;
    first.Frames = 64u;
    take->BeginPlaybackRateBlock(first, 1000u, nullptr, false);
    audio::PlaybackRateBlock ramp;
    ramp.InitialRate = 0.5; ramp.TargetRate = 2.0; ramp.Damping = 50.0; ramp.Frames = 64u; ramp.Revision = 1u;
    take->BeginPlaybackRateBlock(ramp, 1064u, nullptr, false);
    const auto delta = take->SourceProgressBetweenDeviceSamples(1020u, 1090u);
    ASSERT_TRUE(delta);
    const auto mapped = take->MapSourceDeltaToDeviceSample(1020u, *delta);
    EXPECT_EQ(engine::LoopTake::SourceEventMapStatus::Mapped, mapped.Status);
    EXPECT_EQ(1090u, mapped.Sample);
    const auto shorter = take->MapSourceDeltaToDeviceSample(1060u, -10.0);
    EXPECT_EQ(engine::LoopTake::SourceEventMapStatus::Mapped, shorter.Status);
    EXPECT_EQ(1040u, shorter.Sample);
    EXPECT_EQ(engine::LoopTake::SourceEventMapStatus::Future,
        take->MapSourceDeltaToDeviceSample(1020u, 10000.0).Status);
    EXPECT_EQ(engine::LoopTake::SourceEventMapStatus::Missing,
        take->MapSourceDeltaToDeviceSample(900u, 10.0).Status);
}

TEST(StationMidiInstrument, EditedDelayedEndpointKeepsSubframeSourceResidualAndCancelsAttackIfHistoryIsLost)
{
    PlaybackReviewDelivery::CheckRateMappedEditedEndpointOwnership();
}

TEST(StationMidiInstrument, FiveSimultaneousEditedEndpointsRecoverOwnershipWithinCurrentCallback)
{
    PlaybackReviewDelivery::CheckEndpointMappingBudgetRecovery();
}

TEST(StationMidiInstrument, RetiringPlaybackBindingRejectsAttacksInAnOlderGraph)
{
	using Delivery = PlaybackReviewDelivery;
	Delivery::PreparedState oldState;
	auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
	ASSERT_TRUE(plugin->Load(L"", 44100.f, 128u, 2u));
	auto destination = std::make_shared<Delivery::MidiDestination>();
	destination->Plugin = plugin;
	auto binding = std::make_shared<Delivery::MidiPlaybackBinding>();
	binding->Take = MakeMidiTake("retiring-binding");
	binding->Loop = std::make_shared<midi::MidiLoop>();
	binding->Destination = destination;
	oldState.MidiDestinations.push_back(destination);
	oldState.MidiPlaybackRoutes.push_back({binding});
	Delivery::CompleteFixtureTopology(oldState);

	Delivery::MidiPlaybackSink firstBlock(oldState);
	ASSERT_TRUE(firstBlock.TryOnEvent(0u, MidiEvent::MakeNoteOn(0u, 0u, 12u, 100u)));
	ASSERT_TRUE(firstBlock.TryOnEvent(0u, MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u)));
	binding->RoutingActive.store(false, std::memory_order_release);

	// Leave the scan cursor after the low note while audio still borrows the old graph.
	auto releaseBudget = 1u;
	auto slotBudget = static_cast<unsigned int>(midi::MidiNote::TotalNoteSlots);
	ASSERT_FALSE(Delivery::_ReleaseLostPlaybackMidi(*binding, 128u, releaseBudget, slotBudget));
	ASSERT_FALSE(binding->Held.test(12u));
	ASSERT_TRUE(binding->Held.test(60u));
	const auto eventCount = plugin->Events.size();
	binding->RetryRouteChase = true;
	Delivery::MidiPlaybackSink oldBlock(oldState);
	EXPECT_FALSE(oldBlock.BeginRouteChase(0u));
	// Consume the source event without adding ownership in the retired binding.
	EXPECT_TRUE(oldBlock.TryOnEvent(0u, MidiEvent::MakeNoteOn(129u, 0u, 12u, 100u)));
	EXPECT_EQ(eventCount, plugin->Events.size());
	EXPECT_FALSE(binding->Held.test(12u));

	releaseBudget = 64u;
	slotBudget = static_cast<unsigned int>(midi::MidiNote::TotalNoteSlots);
	ASSERT_TRUE(Delivery::_ReleaseLostPlaybackMidi(*binding, 256u, releaseBudget, slotBudget));
	EXPECT_FALSE(binding->HasHeld.load(std::memory_order_acquire));
	EXPECT_TRUE(binding->Held.none());
	EXPECT_TRUE(binding->AudibleHeld.none());
	EXPECT_EQ(0u, destination->PlaybackOwners[12u]);
	EXPECT_EQ(0u, destination->PlaybackOwners[60u]);
}

TEST(StationMidiInstrument, RetriedPlaybackChaseDoesNotRequireTheDefaultMonitorChannel)
{
	midi::MidiDelivery::PreparedState state;
	auto binding = std::make_shared<midi::MidiDelivery::MidiPlaybackBinding>();
	binding->AllowedChannels = 1u << 4u;
	binding->RetryRouteChase = true;
	state.MidiPlaybackRoutes.push_back({binding});

	PlaybackReviewDelivery::MidiPlaybackSink sink(state);
	EXPECT_TRUE(sink.BeginRouteChase(0u));
	EXPECT_TRUE(binding->ChaseRoute);
	EXPECT_FALSE(binding->RetryRouteChase);
}

TEST(StationMidiInstrument, CapturedMidiRackOnlyBindsItsStreamAndWaitsForLiveRelease)
{
	midi::MidiDelivery delivery;
	auto take = MakeMidiTake("captured-stream");
	auto captured = std::make_shared<midi::MidiLoop>();
	auto sibling = std::make_shared<midi::MidiLoop>();
	auto monitor = std::make_shared<StationMidiInstrumentFakePlugin>();
	auto instrument = std::make_shared<StationMidiInstrumentFakePlugin>();
	monitor->RenderRole = instrument->RenderRole = vst::RenderRole::Instrument;
	ASSERT_TRUE(monitor->Load(L"", 44100.f, 128u, 2u));
	ASSERT_TRUE(instrument->Load(L"", 44100.f, 128u, 2u));
	auto monitorChain = std::make_shared<vst::VstChain>();
	auto recordedChain = std::make_shared<vst::VstChain>();
	monitorChain->AddSlot(monitor);
	recordedChain->AddSlot(instrument);
	std::array<midi::MidiDelivery::SourceGroup, 1> sources{
		midi::MidiDelivery::SourceGroup{take, {sibling, captured}, take->PrepareRenderState()->Audio}
	};
	std::array<midi::MidiDelivery::PreparedRack, 2> racks{
		midi::MidiDelivery::PreparedRack{monitorChain, nullptr, nullptr, 2u, 1u, {}, "monitor", base::DEPTH_LOOP},
		midi::MidiDelivery::PreparedRack{recordedChain, take.get(), nullptr, 2u, 1u}
	};
	auto& recorded = racks.back();
	recorded.RecordedSource = captured.get();
	recorded.MidiStreamOwner = true;
	recorded.WaitForLiveRelease = true;
	recorded.AdmittedMonitor = monitor;
	midi::MidiDelivery::PreparedState state;
	ASSERT_TRUE(delivery.Prepare(state, nullptr, {}, {take}, 0u, {}, 2u, racks, sources));
	ASSERT_EQ(1u, state.SourceGroups.size());
	ASSERT_EQ(1u, state.SourceGroups.front().Sources.size());
	EXPECT_EQ(captured, state.SourceGroups.front().Sources.front());
	ASSERT_EQ(1u, state.MidiPlaybackRoutes.size());
	ASSERT_EQ(1u, state.MidiPlaybackRoutes.front().size());
	const auto& binding = state.MidiPlaybackRoutes.front().front();
	ASSERT_TRUE(binding->AdmittedMonitor);
	auto& monitorDestination = *state.LiveChannelDestinations[0].front();
	monitorDestination.LiveHeld.set(60u);
	PlaybackReviewDelivery::MidiPlaybackSink sink(state);
	sink.BeginRouteChase(0u);
	EXPECT_TRUE(binding->WaitForLiveRelease);
	monitorDestination.LiveHeld.reset(60u);
	monitorDestination.LiveSustain.set(0u);
	sink.BeginRouteChase(0u);
	EXPECT_TRUE(binding->WaitForLiveRelease);
	monitorDestination.LiveSustain.reset(0u);
	ASSERT_TRUE(sink.BeginRouteChase(0u));
	EXPECT_FALSE(binding->WaitForLiveRelease);

	instrument->MaxAcceptedPerBlock = 1u;
	const auto first = MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u);
	const auto second = MidiEvent::MakeNoteOn(0u, 0u, 62u, 100u);
	EXPECT_TRUE(sink.TryOnEvent(0u, first));
	EXPECT_FALSE(sink.TryOnEvent(0u, second));
	sink.FinishRouteChase();
	EXPECT_FALSE(sink.BeginRouteChase(0u)); // At most one chase per source in an audio block.

	instrument->MaxAcceptedPerBlock = 2u;
	PlaybackReviewDelivery::MidiPlaybackSink nextBlock(state);
	ASSERT_TRUE(nextBlock.BeginRouteChase(0u));
	EXPECT_TRUE(nextBlock.TryOnEvent(0u, first));
	EXPECT_TRUE(nextBlock.TryOnEvent(0u, second));
	nextBlock.FinishRouteChase();
	ASSERT_EQ(2u, instrument->Events.size());
	EXPECT_EQ(60u, instrument->Events[0].data1);
	EXPECT_EQ(62u, instrument->Events[1].data1);
	delivery.ClearAfterReadersStopped();
}

TEST(StationMidiInstrument, CompensationPreservesPedalBeforeKeyReleaseAndRepeatedCommands)
{
	auto station = MakeStation("controller-compensation");
	auto plugin = AddPlugin(station, L"controller-compensation.dll");
	auto take = MakeMidiTake("cc-delay");
	take->Record({}, station->Name(), {0u}, {"source"});
	take->Play(0u, 1000u, 0u);
	const std::array events{MidiEvent::MakeNoteOn(1u, 0u, 60u, 100u),
		MidiEvent{20u, 0xb0u, 64u, 81u}, MidiEvent::MakeNoteOff(20u, 0u, 60u),
		MidiEvent{20u, 0xb0u, 96u, 1u}, MidiEvent{20u, 0xb0u, 96u, 1u},
		MidiEvent{90u, 0xb0u, 64u, 15u}};
	take->GetMidiLoops().front()->ReplaceRecordedEvents(events.data(), events.size(), 1000u);
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	for (auto sample = 0u; sample <= 256u; sample += 128u) RenderStationBlock(station, sample);
	ASSERT_EQ(events.size(), plugin->ProcessedEvents.size());
	for (std::size_t i = 0; i < events.size(); ++i)
	{
		EXPECT_EQ(events[i].sampleOffset + 256u, plugin->ProcessedEvents[i].sampleOffset);
		EXPECT_EQ(events[i].status, plugin->ProcessedEvents[i].status);
		EXPECT_EQ(events[i].data1, plugin->ProcessedEvents[i].data1);
		if (events[i].IsControlChange()) EXPECT_EQ(events[i].data2, plugin->ProcessedEvents[i].data2);
	}
}

TEST(StationMidiInstrument, OnlyRouteRejectingControllerRetriesBeforeItsAttack)
{
	PlaybackReviewDelivery::CheckControllerRetry(0);
	PlaybackReviewDelivery::CheckControllerRetry(50);
	PlaybackReviewDelivery::CheckControllerRetry(50, true);
	PlaybackReviewDelivery::CheckControllerRetry(50, true, true);
	PlaybackReviewDelivery::CheckRejectedChaseBeforeRetrigger();
}

TEST(StationMidiInstrument, SharedMidiBudgetReservesReleasesForTwoStreamsIncludingDelayedEvents)
{
	PlaybackReviewDelivery::CheckSharedInstrumentBudget(0);
	PlaybackReviewDelivery::CheckSharedInstrumentBudget(50);
}
