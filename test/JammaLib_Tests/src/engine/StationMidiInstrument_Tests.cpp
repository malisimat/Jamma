#include "engine/FreezeOperation.h"
#include "StationMidiInstrumentTestSupport.h"
#include "../midi/MidiTestSinks.h"

#include "../../TestPaths.h"
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <sstream>
#include <thread>
#include "actions/TriggerAction.h"
#include "engine/Scene.h"
#include "engine/Trigger.h"
#include "io/IoSessionExporter.h"
#include "midi/CaptureHistory.h"
#include "midi/LoopGridEditor.h"
#include "midi/MidiLoop.h"
#include "utils/StringUtils.h"
#include "utils/Timer.h"

using actions::TriggerAction;
using namespace test::station_midi;

TEST(StationMidiInstrument, LiveMidiIsDeliveredToStationVstPlugin)
{
	auto station = MakeStation("station-live");
	auto plugin = AddPlugin(station, L"fake-live.dll");
	AllowAllMidiChannels(station);

	auto event = MidiEvent::MakeNoteOn(72u, 0u, 60u, 100u);
	station->TryEnqueueSyntheticLiveMidi(event);

	RenderStationBlock(station, 64u);

	ASSERT_EQ(1u, plugin->Events.size());
	EXPECT_EQ(event.status, plugin->Events[0].status);
	EXPECT_EQ(event.data1, plugin->Events[0].data1);
	EXPECT_TRUE(plugin->RealtimeFlags[0]);
	EXPECT_EQ(64u, plugin->BlockStart);
	EXPECT_EQ(128u, plugin->BlockSamples);
}

TEST(StationMidiInstrument, LiveArpArmingRetainsDirectReleasesAndFiltersByKeyboard)
{
	auto station = MakeStation("arp");
	auto plugin = AddPlugin(station, L"fake-live.dll");
	AllowAllMidiChannels(station);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0, 0, 60, 70), "Keys"));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi({1, 0xb0, 64, 127}, "Keys"));
	RenderStationBlock(station, 0);
	const auto before = plugin->Events.size();
	ASSERT_EQ(2u, before);
	station->LiveArpeggiator().Set(midi::LiveArpSettings::Rising("Keys"));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOff(129, 0, 60), "Keys"));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi({130, 0xb0, 64, 0}, "Keys"));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(131, 0, 62, 71), "Keys"));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(132, 0, 67, 72), "Other"));
	RenderStationBlock(station, 128);
	ASSERT_EQ(before + 3, plugin->Events.size());
	EXPECT_TRUE(plugin->Events[before].IsNoteOff());
	EXPECT_EQ(64, plugin->Events[before+1].data1);
	EXPECT_EQ(0, plugin->Events[before+1].data2);
	EXPECT_EQ(67, plugin->Events.back().data1);
}

TEST(StationMidiInstrument, LiveArpSendsStarterVelocitiesInPitchOrderToPlugin)
{
	auto station = MakeStation("arp");
	auto plugin = AddPlugin(station, L"fake-live.dll");
	AllowAllMidiChannels(station);
	auto& arp = station->LiveArpeggiator();
	auto settings = midi::LiveArpSettings::Rising("Keys");
	settings.Pattern.Enabled = false;
	arp.Set(settings);
	settings = *arp.Settings();
	settings.Pattern.Enabled = true;
	arp.Set(settings);
	arp.Tap(10, 400);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(1, 0, 67, 95), "Keys"));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(2, 0, 60, 43), "Keys"));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(3, 0, 64, 71), "Keys"));
	RenderStationBlock(station, 0);
	RenderStationBlock(station, 128);
	ASSERT_EQ(5u, plugin->Events.size());
	EXPECT_EQ(43, plugin->Events[0].data2);
	EXPECT_EQ(71, plugin->Events[2].data2);
	EXPECT_EQ(95, plugin->Events[4].data2);
}

TEST(StationMidiInstrument, FirstLoopAndLiveArpShareShiftedMasterTicksAfterOffGridPreview)
{
	for (bool retrigger : {false, true})
	{
		auto station = MakeStation("arp");
		auto plugin = AddPlugin(station, L"fake-live.dll");
		auto clock = std::make_shared<utils::Timer>();
		station->SetClock(clock);
		auto& arp = station->LiveArpeggiator();
		auto settings = midi::LiveArpSettings::Rising("Keys");
		settings.Pattern.Count = 1;
		settings.Pattern.Retrigger = retrigger;
		arp.Set(settings);
		arp.Tap(45, 400);
		RenderStationBlock(station, 0);
		auto captured = arp.Capture(*arp.Settings(), 0, 128);
		EXPECT_EQ(0u, captured.FirstCellDelay);

		// The first take defines beat zero at device frame 128, between preview ticks.
		clock->SetQuantisation(400, utils::Timer::QUANTISE_MULTIPLE);
		clock->SetSeedSourceLength(400);
		station->SetGlobalPhaseOffsetSamps(19);
		ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(128, 0, 60, 90), "Keys"));
		RenderStationBlock(station, 128);
		std::vector<unsigned> live, recorded;
		for (const auto& event : plugin->Events)
			if (event.IsNoteOn()) live.push_back(event.sampleOffset - 128);
		EXPECT_EQ((std::vector<unsigned>{19, 119}), live);

		auto loop = std::make_unique<midi::MidiLoop>(44100.f, 0);
		const MidiEvent notes[]{MidiEvent::MakeNoteOn(0, 0, 60, 90), MidiEvent::MakeNoteOff(350, 0, 60)};
		loop->ReplaceRecordedEvents(notes, 2, 400);
		midi::MidiQuantisationSettings grid;
		grid.GrainSamps = 400;
		grid.Fraction = settings.Fraction;
		grid.PhaseOffsetSamps = 19;
		ASSERT_TRUE(loop->SetQuantisation(grid));
		captured.FirstCellDelay = 170000; // Legacy preview delay must not shift playback.
		ASSERT_TRUE(loop->SetArp(captured));
		for (const auto& event : loop->ProjectPlaybackEvents())
			if (event.IsNoteOn() && event.sampleOffset < 128) recorded.push_back(event.sampleOffset);
		EXPECT_EQ(live, recorded);
	}
}

TEST(StationMidiInstrument, LiveArpTakesOverDirectChordAndSustain)
{
	auto station = MakeStation("arp");
	auto plugin = AddPlugin(station, L"fake-live.dll");
	auto& arp = station->LiveArpeggiator();
	auto settings = midi::LiveArpSettings::Rising("Keys");
	settings.Pattern.Enabled = false;
	arp.Set(settings);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0, 0, 60, 70), "Keys"));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi({1, 0xb0, 64, 127}, "Keys"));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(2, 0, 64, 70), "Keys"));
	RenderStationBlock(station, 0);
	ASSERT_EQ(3u, plugin->Events.size());
	settings.Pattern.Enabled = true;
	arp.Set(settings);
	arp.Tap(128, 400);
	RenderStationBlock(station, 128);
	ASSERT_EQ(9u, plugin->Events.size());
	EXPECT_TRUE(plugin->Events[3].IsNoteOff());
	EXPECT_TRUE(plugin->Events[4].IsNoteOff());
	EXPECT_EQ(64, plugin->Events[5].data1);
	EXPECT_EQ(0, plugin->Events[5].data2);
	EXPECT_TRUE(plugin->Events[6].IsNoteOn());
	EXPECT_EQ(60, plugin->Events[6].data1);
	EXPECT_TRUE(plugin->Events[7].IsNoteOff());
	EXPECT_TRUE(plugin->Events[8].IsNoteOn());
	EXPECT_EQ(64, plugin->Events[8].data1);
}

TEST(CaptureHistory, LiveArpReplaysPedalHeldKeysWithoutChangingOrdinaryCapture)
{
	midi::CaptureHistory history;
	const auto arp = midi::LiveArpSettings::Rising("Keys");
	history.Observe(MidiEvent::MakeNoteOn(1, 0, 60, 90), "Keys", 44100, true);
	history.Observe({5, 0xb0, 64, 91}, "Keys", 44100, true);
	history.Observe({12, 0xb0, 1, 10}, "Keys", 44100, true);
	history.Observe(MidiEvent::MakeNoteOff(10, 0, 60), "Keys", 44100, true);
	history.Observe({400, 0xb0, 64, 0}, "Keys", 44100, true);
	const auto dry = history.PrepareReplay(200);
	ASSERT_TRUE(dry);
	ASSERT_EQ(1u, dry->Events.size());
	EXPECT_EQ(400u, dry->Events[0].Event.sampleOffset);
	EXPECT_EQ(91u, dry->PedalFor("Keys", 0));
	const auto replay = history.PrepareReplay(200, &arp);
	ASSERT_TRUE(replay);
	// The exact pedal is seeded once by StartCapture, independently of ARP.
	EXPECT_EQ(91u, replay->PedalFor("Keys", 0));
	ASSERT_EQ(3u, replay->Events.size());
	EXPECT_TRUE(replay->Events[0].Seed && replay->Events[1].Seed);
	EXPECT_TRUE(replay->Events[0].Event.IsNoteOn());
	EXPECT_EQ(90, replay->Events[0].Event.data2);
	EXPECT_TRUE(replay->Events[1].Event.IsNoteOff());
	EXPECT_FALSE(replay->Events[2].Seed);
	EXPECT_EQ(400, replay->Events[2].Event.sampleOffset);
}

TEST(CaptureHistory, LatestNoteOnUsesCaptureDevicesAndPhysicalEventTime)
{
	midi::CaptureHistory history;
	history.Observe(MidiEvent::MakeNoteOn(10u, 1u, 60u, 100u), "Keys", 44100.0f, true);
	history.Observe(MidiEvent::MakeNoteOn(5u, 2u, 61u, 100u), "Keys", 44100.0f, true);
	history.Observe(MidiEvent::MakeNoteOff(11u, 2u, 61u), "Keys", 44100.0f, true);
	history.Observe(MidiEvent::MakeNoteOn(12u, 3u, 62u, 100u), "Drums", 44100.0f, true);
	history.Observe(MidiEvent::MakeNoteOn(20u, 4u, 63u, 100u), "Keys", 44100.0f, true);

	const auto source = history.LatestNoteOn({"Keys"}, 15u);
	ASSERT_TRUE(source);
	EXPECT_EQ(1u, source->first);
	EXPECT_EQ("Keys", source->second);
	EXPECT_FALSE(history.LatestNoteOn({"Other"}, 15u));
}

TEST(StationMidiInstrument, AdditiveRackPreservesGeneratorsEffectOrderAndDestinationLatency)
{
	vst::VstChain chain;
	auto a = std::make_shared<StationMidiInstrumentFakePlugin>();
	auto b = std::make_shared<StationMidiInstrumentFakePlugin>();
	auto effect = std::make_shared<StationMidiInstrumentFakePlugin>();
	for (const auto& plugin : {a, b, effect}) plugin->Load(L"fake", 48000, 128, 1);
	a->RenderRole = b->RenderRole = vst::RenderRole::Instrument;
	a->ReplaceOutput = b->ReplaceOutput = true;
	a->OutputValue = 2.0f; b->OutputValue = 3.0f; effect->OutputValue = 4.0f;
	a->LatencySamps = 11; b->LatencySamps = 23; effect->LatencySamps = 7;
	chain.AddSlot(a); chain.AddSlot(effect); chain.AddSlot(b);
	std::array<float, 4> audio{1, 1, 1, 1}, scratch{};
	float* channels[]{audio.data()}; float* instruments[]{scratch.data()};
	chain.ProcessRack(channels, instruments, 1, 4);
	for (const auto sample : audio) EXPECT_FLOAT_EQ(15.0f, sample); // (input + A) * effect + B
	EXPECT_EQ(7, chain.GetLatencySamples());
	EXPECT_EQ(18, chain.GetLatencySamplesFrom(0));
	EXPECT_EQ(7, chain.GetLatencySamplesFrom(1));
	EXPECT_EQ(23, chain.GetLatencySamplesFrom(2));
}

TEST(StationMidiInstrument, ChannelRoutesAreManyToManyAndEmptyTargetsBroadcast)
{
	auto station = MakeStation("channel-routes");
	auto a = AddPlugin(station, L"a.dll");
	auto b = AddPlugin(station, L"b.dll");
	station->SetAllowedMidiChannels({1});
	ASSERT_TRUE(station->SetMidiChannelRoute(0, {{a->StateId(), a->StateId(), b->StateId()}}, station->RackRevision()));
	ASSERT_TRUE(station->SetMidiChannelRoute(1, {{b->StateId()}}, station->RackRevision()));
	EXPECT_EQ((std::vector<int>{1, 2}), station->AllowedMidiChannels());
	station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(0, 0, 60, 100));
	station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(0, 1, 61, 100));
	RenderStationBlock(station, 0);
	EXPECT_EQ(1u, a->Events.size());
	EXPECT_EQ(2u, b->Events.size());
	auto routes = station->MidiChannelRoutes();
	routes[0] = {{}};
	routes[2] = {{a->StateId()}};
	const auto revision = station->RackRevision();
	ASSERT_TRUE(station->SetMidiChannelRoutes(routes, revision));
	EXPECT_EQ(revision + 1u, station->RackRevision());
	EXPECT_FALSE(station->SetMidiChannelRoutes(routes, revision));
	station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(128, 0, 62, 100));
	station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(128, 2, 63, 100));
	RenderStationBlock(station, 128);
	EXPECT_EQ(3u, std::count_if(a->Events.begin(), a->Events.end(), [](const auto& event) { return event.IsNoteOn(); }));
	EXPECT_EQ(3u, std::count_if(b->Events.begin(), b->Events.end(), [](const auto& event) { return event.IsNoteOn(); }));
	routes = station->MidiChannelRoutes();
	routes[3] = {{a->StateId()}};
	routes[4] = {{b->StateId()}};
	ASSERT_TRUE(station->SetMidiChannelRoutes(routes, station->RackRevision()));
	EXPECT_TRUE(station->AcceptsLiveMidiChannel(3u));
	EXPECT_TRUE(station->AcceptsLiveMidiChannel(4u));
	station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(256, 3, 64, 100));
	station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(256, 4, 65, 100));
	RenderStationBlock(station, 256);
	EXPECT_TRUE(std::any_of(a->Events.begin(), a->Events.end(), [](const auto& event) { return event.IsNoteOn() && event.Channel() == 3u; }));
	EXPECT_FALSE(std::any_of(a->Events.begin(), a->Events.end(), [](const auto& event) { return event.IsNoteOn() && event.Channel() == 4u; }));
	EXPECT_TRUE(std::any_of(b->Events.begin(), b->Events.end(), [](const auto& event) { return event.IsNoteOn() && event.Channel() == 4u; }));
	EXPECT_FALSE(std::any_of(b->Events.begin(), b->Events.end(), [](const auto& event) { return event.IsNoteOn() && event.Channel() == 3u; }));
}

TEST(StationMidiInstrument, DisablingMidiChannelClearsRoutesAndReenableBroadcasts)
{
	auto station = MakeStation("channel-toggle-routes");
	auto a = AddPlugin(station, L"toggle-a.dll");
	auto b = AddPlugin(station, L"toggle-b.dll");
	station->SetAllowedMidiChannels({1});
	ASSERT_TRUE(station->SetMidiChannelRoute(0, {{a->StateId()}}, station->RackRevision()));
	const auto staleRevision = station->RackRevision();
	const auto staleRoutes = station->MidiChannelRoutes();

	station->SetAllowedMidiChannels({});
	EXPECT_FALSE(station->AcceptsLiveMidiChannel(0u));
	EXPECT_TRUE(station->MidiChannelRoutes()[0].PluginIds.empty());
	EXPECT_EQ(staleRevision + 1u, station->RackRevision());
	EXPECT_FALSE(station->SetMidiChannelRoutes(staleRoutes, staleRevision));

	station->SetAllowedMidiChannels({1});
	station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(0, 0, 60, 100));
	RenderStationBlock(station, 0);
	EXPECT_EQ(1u, a->Events.size());
	EXPECT_EQ(1u, b->Events.size());
}

TEST(StationMidiInstrument, DisablingUnroutedChannelRejectsPendingCableEdit)
{
	auto station = MakeStation("pending-channel-cable");
	auto plugin = AddPlugin(station, L"pending-cable.dll");
	station->SetAllowedMidiChannels({1});
	auto pendingRoutes = station->MidiChannelRoutes();
	pendingRoutes[0] = {{plugin->StateId()}};
	const auto staleRevision = station->RackRevision();

	station->SetAllowedMidiChannels({});
	EXPECT_EQ(staleRevision + 1u, station->RackRevision());
	EXPECT_FALSE(station->SetMidiChannelRoutes(std::move(pendingRoutes), staleRevision));
	EXPECT_FALSE(station->AcceptsLiveMidiChannel(0u));
}

TEST(StationMidiInstrument, RackRerouteAndRemovalRetryOwnedNoteAndSustainReleases)
{
	auto station = MakeStation("rack-release");
	auto a = AddPlugin(station, L"a.dll");
	auto b = AddPlugin(station, L"b.dll");
	AllowAllMidiChannels(station);
	ASSERT_TRUE(station->SetMidiChannelRoute(0, {{a->StateId()}}, station->RackRevision()));
	station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(0, 0, 60, 100));
	station->TryEnqueueSyntheticLiveMidi({0, 0xb0, 64, 127});
	RenderStationBlock(station, 0);
	a->MaxAcceptedPerBlock = 0;
	ASSERT_TRUE(station->SetMidiChannelRoute(0, {{b->StateId()}}, station->RackRevision()));
	RenderStationBlock(station, 128);
	a->MaxAcceptedPerBlock = 100;
	RenderStationBlock(station, 256);
	EXPECT_TRUE(std::any_of(a->ProcessedEvents.begin(), a->ProcessedEvents.end(), [](const auto& event) { return event.IsNoteOff(); }));
	EXPECT_TRUE(std::any_of(a->ProcessedEvents.begin(), a->ProcessedEvents.end(), [](const auto& event) { return event.MessageType() == 0xb0u && event.data1 == 64u && event.data2 == 0u; }));
	station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(384, 0, 61, 100));
	station->TryEnqueueSyntheticLiveMidi({384, 0xb0, 64, 127});
	RenderStationBlock(station, 384);
	ASSERT_TRUE(station->SetMidiChannelRoute(1, {{a->StateId(), b->StateId()}}, station->RackRevision()));
	ASSERT_TRUE(station->SetMidiChannelRoute(2, {{}}, station->RackRevision()));
	ASSERT_TRUE(station->SetMidiChannelRoute(15, {{b->StateId()}}, station->RackRevision()));
	ASSERT_TRUE(station->UnloadManagedVstPlugin(b->StateId()));
	for (const auto& job : station->CommitChanges()) station->OnAction(job);
	station->CommitChanges();
	const auto& liveRoutes = station->MidiChannelRoutes();
	EXPECT_TRUE(liveRoutes[0].PluginIds.empty());
	EXPECT_EQ((std::vector<std::string>{a->StateId()}), liveRoutes[1].PluginIds);
	EXPECT_TRUE(liveRoutes[2].PluginIds.empty());
	EXPECT_TRUE(liveRoutes[15].PluginIds.empty());
	for (const auto& route : liveRoutes)
		EXPECT_EQ(route.PluginIds.end(), std::find(route.PluginIds.begin(), route.PluginIds.end(), b->StateId()));
	EXPECT_EQ(1u, station->GetVstRackSlots().size());
	b->MaxAcceptedPerBlock = 0;
	RenderStationBlock(station, 512);
	b->MaxAcceptedPerBlock = 100;
	RenderStationBlock(station, 640);
	EXPECT_TRUE(std::any_of(b->ProcessedEvents.begin(), b->ProcessedEvents.end(), [](const auto& event) { return event.IsNoteOff() && event.data1 == 61; }));
	EXPECT_TRUE(std::any_of(b->ProcessedEvents.begin(), b->ProcessedEvents.end(), [](const auto& event) { return event.MessageType() == 0xb0u && event.data1 == 64u && event.data2 == 0u; }));

}

TEST(StationMidiInstrument, QueuedRackRemovalsClearOnlyDeletedCableIdentities)
{
	auto station = MakeStation("queued-rack-removals");
	auto a = AddPlugin(station, L"queued-a.dll");
	auto b = AddPlugin(station, L"queued-b.dll");
	auto c = AddPlugin(station, L"queued-c.dll");
	ASSERT_TRUE(station->SetMidiChannelRoute(0,
		{{a->StateId(), b->StateId(), c->StateId()}}, station->RackRevision()));
	ASSERT_TRUE(station->SetMidiChannelRoute(15,
		{{a->StateId(), b->StateId()}}, station->RackRevision()));
	ASSERT_TRUE(station->UnloadManagedVstPlugin(a->StateId()));
	ASSERT_TRUE(station->UnloadManagedVstPlugin(b->StateId()));
	for (const auto& job : station->CommitChanges()) station->OnAction(job);
	station->CommitChanges();
	ASSERT_EQ(1u, station->GetVstRackSlots().size());
	EXPECT_EQ(c->StateId(), station->GetVstRackSlots()[0].Identity);
	const auto& routes = station->MidiChannelRoutes();
	EXPECT_EQ((std::vector<std::string>{c->StateId()}), routes[0].PluginIds);
	EXPECT_TRUE(routes[15].PluginIds.empty());
}

TEST(StationMidiInstrument, AutomationSurvivesCompactionAndReleasesRemovedProcessor)
{
	auto station = MakeStation("automation-compaction");
	auto a = AddPlugin(station, L"fake-auto-a.dll");
	auto b = AddPlugin(station, L"fake-auto-b.dll");
	auto c = AddPlugin(station, L"fake-auto-c.dll");
	const auto removedId = b->StateId();
	const auto survivingId = c->StateId();
	auto take = MakeMidiTake("automation-take");
	LoopTake::MidiExportState state;
	state.LoopLengthSamps = 1024u;
	LoopTake::MidiStreamExport stream;
	stream.Loop.LoopLengthSamps = 1024u;
	state.Streams.push_back(std::move(stream));
	ASSERT_TRUE(take->RestoreMidiFromExport(state));
	auto loop = take->GetMidiLoopSnapshot().front();
	ASSERT_TRUE(loop->WireEditorAutomationLane(0u, b.get(), 1u, removedId));
	ASSERT_TRUE(loop->WireEditorAutomationLane(1u, c.get(), 2u, survivingId));
	loop->SetAutomationValueAtFrac(0u, 0.0, 0.25f);
	loop->SetAutomationValueAtFrac(1u, 0.0, 0.75f);
	station->AddTake(take);
	station->CommitChanges();
	RenderStationBlock(station, 0u);
	ASSERT_GT(b->ParamSetCalls, 0u);
	ASSERT_GT(c->ParamSetCalls, 0u);
	const auto removedCalls = b->ParamSetCalls;
	const auto survivingCalls = c->ParamSetCalls;
	ASSERT_TRUE(station->UnloadManagedVstPlugin(removedId));
	for (const auto& job : station->CommitChanges()) station->OnAction(job);
	station->CommitChanges();
	RenderStationBlock(station, 128u);
	EXPECT_EQ(removedCalls, b->ParamSetCalls);
	EXPECT_GT(c->ParamSetCalls, survivingCalls);
	EXPECT_EQ(0u, a->ParamSetCalls);
	LoopTake::MidiExportState captured;
	ASSERT_TRUE(take->SnapshotMidiForExport(captured));
	const auto& lanes = captured.Streams.front().Loop.AutomationLanes;
	EXPECT_EQ(removedId, lanes[0].SavedTarget.PluginId);
	EXPECT_EQ(survivingId, lanes[1].SavedTarget.PluginId);
	EXPECT_EQ(1u, lanes[1].SavedTarget.PluginIndex);
	std::weak_ptr<vst::IVstPlugin> lifetime = b;
	b.reset();
	for (auto block = 2u; block < 6u; ++block)
	{
		RenderStationBlock(station, block * 128u);
		station->AcknowledgeAudioBoundary();
		station->ReleaseRetiredAudioStates();
		vst::DrainUiThreadDestroyQueue();
	}
	EXPECT_TRUE(lifetime.expired());
	// A later rebuild must not dereference or republish the lane's old observer.
	station->RebuildAutomationDispatch();
	RenderStationBlock(station, 768u);
	EXPECT_EQ(0u, a->ParamSetCalls);
}

TEST(StationMidiInstrument, GuardedStateReadKeepsAControllerEditOverAStationaryAutomationValue)
{
	auto station = MakeStation("state-read-automation");
	auto plugin = AddPlugin(station, L"automation-instrument.dll");
	plugin->Patch = 30u;
	auto take = MakeMidiTake("automation-source");
	LoopTake::MidiExportState state;
	state.LoopLengthSamps = 1024u;
	state.Streams.emplace_back().Loop.LoopLengthSamps = 1024u;
	ASSERT_TRUE(take->RestoreMidiFromExport(state));
	const auto loop = take->GetMidiLoopSnapshot().front();
	ASSERT_TRUE(loop->WireEditorAutomationLane(0u, plugin.get(), 1u, plugin->StateId()));
	loop->SetAutomationValueAtFrac(0u, 0.0, 0.25f);
	station->AddTake(take);
	station->CommitChanges();
	RenderStationBlock(station, 0u);
	ASSERT_FLOAT_EQ(0.25f, plugin->LastParamValue);
	const auto initial = plugin->EditRevision();
	loop->SetAutomationValueAtFrac(0u, 0.0, 0.25f);
	EXPECT_EQ(initial, plugin->EditRevision());

	plugin->SetParameter(1u, 0.75f);
	const auto calls = plugin->ParamSetCalls;
	std::vector<std::uint8_t> captured;
	ASSERT_TRUE(plugin->TryCaptureLiveState(captured));
	RenderStationBlock(station, 128u);
	EXPECT_EQ(calls, plugin->ParamSetCalls);
	EXPECT_FLOAT_EQ(0.75f, plugin->LastParamValue);
	EXPECT_EQ(initial, plugin->EditRevision());
	loop->SetAutomationValueAtFrac(0u, 0.0, 0.75f);
	EXPECT_GT(plugin->EditRevision(), initial);
}

TEST(StationMidiInstrument, ChildPluginRemovalSchedulesPinnedAutomationRefresh)
{
	auto station = MakeStation("child-automation");
	auto take = MakeMidiTake("child-automation-take");
	auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
	JobAction load;
	load.JobActionType = JobAction::JOB_LOADVST;
	load.VstPath = L"fake-child-automation.dll";
	load.PreInitPlugin = plugin;
	take->OnAction(load);
	take->CommitChanges();
	LoopTake::MidiExportState state;
	state.LoopLengthSamps = 1024u;
	LoopTake::MidiStreamExport stream;
	stream.Loop.LoopLengthSamps = 1024u;
	state.Streams.push_back(std::move(stream));
	ASSERT_TRUE(take->RestoreMidiFromExport(state));
	auto loop = take->GetMidiLoopSnapshot().front();
	ASSERT_TRUE(loop->WireEditorAutomationLane(0u, plugin.get(), 3u, plugin->StateId()));
	loop->SetAutomationValueAtFrac(0u, 0.0, 0.5f);
	station->AddTake(take);
	station->CommitChanges();
	RenderStationBlock(station, 0u);
	ASSERT_GT(plugin->ParamSetCalls, 0u);
	const auto calls = plugin->ParamSetCalls;
	JobAction unload;
	unload.JobActionType = JobAction::JOB_UNLOADVST;
	unload.VstIdentity = plugin->StateId();
	take->OnAction(unload);
	station->CommitChanges(); // Child commits after parent and schedules refresh.
	station->CommitChanges();
	RenderStationBlock(station, 128u);
	EXPECT_EQ(calls, plugin->ParamSetCalls);
	EXPECT_EQ("take", loop->GetLane(0u).Mapping.SavedTarget.Scope);
	EXPECT_EQ(plugin->StateId(), loop->GetLane(0u).Mapping.SavedTarget.PluginId);
}

TEST(StationMidiInstrument, ShutdownReleasesPluginWithoutAnotherAudioBoundary)
{
	auto station = MakeStation("shutdown");
	auto plugin = AddPlugin(station, L"fake-shutdown.dll");
	std::weak_ptr<vst::IVstPlugin> lifetime = plugin;
	plugin.reset();
	station->ForceUnloadAllVstPlugins();
	vst::DrainUiThreadDestroyQueue();
	EXPECT_TRUE(lifetime.expired());
	// Shutdown is also called again from Scene destruction.
	station->ForceUnloadAllVstPlugins();
	vst::DrainUiThreadDestroyQueue();
}

TEST(StationMidiInstrument, ShutdownReleasesRemovedPluginHeldByPlaybackRoute)
{
	auto station = MakeStation("shutdown-held-route");
	auto plugin = AddPlugin(station, L"fake-held-shutdown.dll");
	AllowAllMidiChannels(station);
	auto take = MakeMidiTake("held-route");
	take->Record({}, station->Name(), { 0u }, { "source" });
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "source", 0u));
	take->Play(0u, 1000u, 0u);
	station->AddTake(take);
	station->CommitChanges();
	RenderStationBlock(station, 0u);
	ASSERT_FALSE(plugin->Events.empty());
	JobAction unload;
	unload.JobActionType = JobAction::JOB_UNLOADVST;
	unload.VstIndex = 0u;
	unload.VstIdentity = plugin->StateId();
	ASSERT_TRUE(station->StageVstJob(unload));
	station->OnAction(unload);
	station->CommitChanges();
	std::weak_ptr<vst::IVstPlugin> lifetime = plugin;
	plugin.reset();
	station->ForceUnloadAllVstPlugins();
	vst::DrainUiThreadDestroyQueue();
	EXPECT_TRUE(lifetime.expired());
}

class ChannelOverrideSettingsScene final : public engine::Scene
{
public:
	ChannelOverrideSettingsScene() : Scene(engine::SceneParams({ "" }, {}, { 800u, 600u }), io::UserConfig{}) {}
	void Attach(const std::shared_ptr<Station>& station) { _AddStation(station); }
	const auto& ChannelControl() const { return _workspace->Settings().Channel(); }
	void RefreshChannel() { _workspace->Settings().RefreshChannelPresentation(ChannelControl()->Channel()); }
};

TEST(StationMidiInstrument, SettingsOverrideChangesFlushHeldNotesAndPresentationDoesNot)
{
	auto scene = std::make_shared<ChannelOverrideSettingsScene>();
	scene->InitReceivers();
	auto station = MakeStation("override-settings");
	auto plugin = AddPlugin(station, L"fake-channel-override.dll");
	AllowAllMidiChannels(station);
	scene->Attach(station);
	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "keyboard");
	auto channel = std::dynamic_pointer_cast<gui::GuiToggle>(scene->ChannelControl()->TryGetChild(6));
	ASSERT_TRUE(channel);
	channel->SetToggleState(gui::GuiToggleParams::TOGGLE_ON, false);
	EXPECT_EQ(7u, scene->ChannelControl()->Channel());
	RenderStationBlock(station, 0u);
	ASSERT_EQ(1u, plugin->Events.size());
	EXPECT_TRUE(plugin->Events.front().IsNoteOff());
	EXPECT_EQ(0u, plugin->Events.front().Channel());
	plugin->Events.clear();
	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 6u, 62u, 100u), "keyboard");
	scene->RefreshChannel();
	RenderStationBlock(station, 128u);
	EXPECT_TRUE(plugin->Events.empty());
	channel->SetToggleState(gui::GuiToggleParams::TOGGLE_OFF, false);
	EXPECT_EQ(0u, scene->ChannelControl()->Channel());
	RenderStationBlock(station, 256u);
	ASSERT_EQ(1u, plugin->Events.size());
	EXPECT_TRUE(plugin->Events.front().IsNoteOff());
	EXPECT_EQ(6u, plugin->Events.front().Channel());
	scene->Shutdown();
}

TEST(StationMidiInstrument, LostDeviceReleasePreservesHealthyAndAnonymousHeldNotes)
{
    auto station = MakeStation("scoped-source-loss");
    auto plugin = AddPlugin(station, L"fake-scoped-loss.dll");
    AllowAllMidiChannels(station);
    station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "lost");
    station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "healthy");
    station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 0u, 61u, 100u), "lost");
    station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 0u, 62u, 100u), "lost");
    station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 0u, 62u, 100u), "");
    station->FlushLiveHeldMidiNotesForDevice("lost");
    RenderStationBlock(station, 0u);
    ASSERT_EQ(1u, plugin->Events.size());
    EXPECT_TRUE(plugin->Events.front().IsNoteOff());
    EXPECT_EQ(61u, plugin->Events.front().data1);
    plugin->Events.clear();
    station->FlushLiveHeldMidiNotes();
    RenderStationBlock(station, 128u);
    ASSERT_EQ(2u, plugin->Events.size());
    EXPECT_EQ(60u, plugin->Events[0].data1);
    EXPECT_EQ(62u, plugin->Events[1].data1);
}

TEST(StationMidiInstrument, LostDeviceReleaseRetriesAfterSyntheticQueueSaturation)
{
    for (const bool allSources : { false, true })
    for (const bool acceptHealthy : { false, true })
    {
        SCOPED_TRACE(allSources ? "station flush" : "device loss");
        SCOPED_TRACE(acceptHealthy ? "accepted live owner" : "dropped live owner");
        auto station = MakeStation("saturated-source-loss");
        auto plugin = AddPlugin(station, L"fake-saturated-loss.dll");
        AllowAllMidiChannels(station);
        station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 0u, 65u, 100u), "lost");
        station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 0u, 66u, 100u), "lost");
        ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 0u, 65u, 100u)));
        ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 0u, 66u, 100u)));
        RenderStationBlock(station, 0u);
        plugin->Events.clear();
        unsigned int queued = 0u;
        while (queued < 10000u && station->TryEnqueueSyntheticLiveMidi(
            MidiEvent::MakeNoteOn(1u, 0u, 30u, 100u))) ++queued;
        ASSERT_GT(queued, 0u);
        ASSERT_LT(queued, 10000u);
        if (allSources) station->FlushLiveHeldMidiNotes();
        else station->FlushLiveHeldMidiNotesForDevice("lost");
        RenderStationBlock(station, 0u);
        station->FlushPendingLostLiveMidiNotes();
        unsigned int immediateQueued = 0u;
        if (!acceptHealthy)
            while (immediateQueued < 1024u && station->TryEnqueueImmediateLiveMidi(
                MidiEvent::MakeNoteOn(0u, 0u, 30u, 100u))) ++immediateQueued;
        // Earlier than the backlogged synthetic traffic, so an accepted owner is
        // delivered before the queued release. Observation alone cannot claim it.
        const auto healthy = MidiEvent::MakeNoteOn(0u, 0u, 66u, 100u);
        station->ObservePhysicalMidiForRecording(healthy, "healthy");
        ASSERT_EQ(acceptHealthy, station->TryEnqueueImmediateLiveMidi(healthy));
        plugin->Events.clear();
        unsigned int releases = 0u;
        unsigned int sharedReleases = 0u;
        // Production drains a bounded slice per block. Keep that limit intact and
        // retry while the queued traffic ahead of our release is consumed.
        for (unsigned int block = 1u; block <= (queued + immediateQueued + 63u) / 64u + 2u; ++block)
        {
            station->FlushPendingLostLiveMidiNotes();
            RenderStationBlock(station, block * 128u);
            for (const auto& event : plugin->Events)
            {
                if (event.IsNoteOff() && event.data1 == 65u) ++releases;
                if (event.IsNoteOff() && event.data1 == 66u) ++sharedReleases;
            }
            plugin->Events.clear();
        }
        EXPECT_EQ(1u, releases);
        EXPECT_EQ(acceptHealthy ? 0u : 1u, sharedReleases);
        plugin->Events.clear();
        station->FlushPendingLostLiveMidiNotes();
        RenderStationBlock(station, 256u);
        EXPECT_TRUE(plugin->Events.empty());
    }
}

TEST(StationMidiInstrument, LiveMidiAllowedChannelIsDelivered)
{
	auto station = MakeStation("station-live-allow");
	auto plugin = AddPlugin(station, L"fake-live-allow.dll");
	station->SetAllowedMidiChannels({ 2 });

	auto event = MidiEvent::MakeNoteOn(32u, 1u, 61u, 100u);
	station->TryEnqueueSyntheticLiveMidi(event);

	RenderStationBlock(station, 0u);

	ASSERT_EQ(1u, plugin->Events.size());
	EXPECT_EQ(event.status, plugin->Events[0].status);
	EXPECT_EQ(event.data1, plugin->Events[0].data1);
}

TEST(StationMidiInstrument, RemovingAllowedChannelFlushesHeldNoteAndIgnoresLaterExternalRelease)
{
	auto station = MakeStation("station-live-disable");
	auto plugin = AddPlugin(station, L"fake-live-disable.dll");
	station->SetAllowedMidiChannels({ 1 });

	const auto noteOn = MidiEvent::MakeNoteOn(0u, 0u, 62u, 100u);
	station->TryEnqueueImmediateLiveMidi(noteOn);
	station->ObservePhysicalMidiForRecording(noteOn, "Keys");
	RenderStationBlock(station, 0u);
	station->SetAllowedMidiChannels({});
	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOff(16u, 0u, 62u), "Keys");

	RenderStationBlock(station, 128u);

	ASSERT_EQ(2u, plugin->Events.size()) << testing::PrintToString(plugin->Events);
	EXPECT_TRUE(plugin->Events[0].IsNoteOn());
	EXPECT_TRUE(plugin->Events[1].IsNoteOff());
	EXPECT_EQ(62u, plugin->Events[0].data1);
	EXPECT_EQ(62u, plugin->Events[1].data1);
}

TEST(StationMidiInstrument, SameLiveMidiInputCanPlayMultipleStations)
{
	auto stationA = MakeStation("station-a");
	auto stationB = MakeStation("station-b");
	auto pluginA = AddPlugin(stationA, L"fake-a.dll");
	auto pluginB = AddPlugin(stationB, L"fake-b.dll");
	AllowAllMidiChannels(stationA);
	AllowAllMidiChannels(stationB);

	auto event = MidiEvent::MakeNoteOn(10u, 1u, 64u, 96u);
	stationA->TryEnqueueSyntheticLiveMidi(event);
	stationB->TryEnqueueSyntheticLiveMidi(event);

	RenderStationBlock(stationA, 0u);
	RenderStationBlock(stationB, 0u);

	ASSERT_EQ(1u, pluginA->Events.size());
	ASSERT_EQ(1u, pluginB->Events.size());
	EXPECT_EQ(64u, pluginA->Events[0].data1);
	EXPECT_EQ(64u, pluginB->Events[0].data1);
}

TEST(StationMidiInstrument, LiveMidiCanRouteToSpecificStationPlugin)
{
	auto station = MakeStation("station-route-live");
	auto pluginA = AddPlugin(station, L"fake-a.dll");
	auto pluginB = AddPlugin(station, L"fake-b.dll");
	AllowAllMidiChannels(station);
	ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{pluginB->StateId()}}, station->RackRevision()));

	station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(16u, 0u, 36u, 120u));
	RenderStationBlock(station, 0u);

	EXPECT_TRUE(pluginA->Events.empty());
	ASSERT_EQ(1u, pluginB->Events.size());
	EXPECT_EQ(36u, pluginB->Events[0].data1);
}

TEST(StationMidiInstrument, RecordedMidiLoopPlaybackCanRouteToSpecificStationPlugin)
{
	auto station = MakeStation("station-route-loop");
	auto pluginA = AddPlugin(station, L"fake-a.dll");
	auto pluginB = AddPlugin(station, L"fake-b.dll");
	auto take = MakeMidiTake("midi-take");
	station->AddTake(take);
	station->CommitChanges();

	take->Record({}, station->Name(), { 0u }, { "Keys" }, {}, 0u, 0u);
	take->RecordMidiEvent(MidiEvent::MakeNoteOn(24u, 0u, 48u, 100u), "Keys", 24u);
	take->Play(0u, 128u, 0u);
	ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{pluginB->StateId()}}, station->RackRevision()));

	RenderStationBlock(station, 0u);

	RenderStationBlock(station, 128u, 1u); // Artificial closure releases exactly at the seam.

	EXPECT_TRUE(pluginA->Events.empty());
	ASSERT_EQ(2u, pluginB->Events.size());
	EXPECT_TRUE(pluginB->Events[0].IsNoteOn());
	EXPECT_EQ(48u, pluginB->Events[0].data1);
	EXPECT_TRUE(pluginB->Events[1].IsNoteOff());
	EXPECT_EQ(48u, pluginB->Events[1].data1);
	EXPECT_FALSE(pluginB->RealtimeFlags[0]);
	EXPECT_FALSE(pluginB->RealtimeFlags[1]);
}

TEST(StationMidiInstrument, RecordedMidiFollowsRackChannelCables)
{
	auto station = MakeStation("recorded-channel-cables");
	auto pluginA = AddPlugin(station, L"fake-channel-four.dll");
	auto pluginB = AddPlugin(station, L"fake-channel-five.dll");
	auto take = MakeMidiTake("recorded-channel-take");
	station->AddTake(take);
	station->CommitChanges();
	take->Record({}, station->Name(), {3u, 4u}, {"Keys"});
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(24u, 3u, 48u, 100u), "Keys", 24u));
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(24u, 4u, 52u, 100u), "Keys", 24u));
	take->Play(0u, 128u, 0u);
	ASSERT_TRUE(station->SetMidiChannelRoute(3u, {{pluginA->StateId()}}, station->RackRevision()));
	ASSERT_TRUE(station->SetMidiChannelRoute(4u, {{pluginB->StateId()}}, station->RackRevision()));
	RenderStationBlock(station, 0u);
	ASSERT_FALSE(pluginA->Events.empty());
	ASSERT_FALSE(pluginB->Events.empty());
	for (const auto& event : pluginA->Events) EXPECT_EQ(3u, event.Channel());
	for (const auto& event : pluginB->Events) EXPECT_EQ(4u, event.Channel());
}

TEST(StationMidiInstrument, RegularRecordFinalizationClosesHeldNotesAtLoopEnd)
{
	auto take = MakeMidiTake("regular-record-held-boundary");
	take->Record({}, "station-held-boundary", { 0u }, { "Keys" });

	EXPECT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(24u, 0u, 48u, 100u), "Keys", 24u));
	take->Play(0u, 128u, 0u);

	ASSERT_EQ(1u, take->GetMidiLoops().size());
	auto midiLoop = take->GetMidiLoops()[0];
	ASSERT_NE(nullptr, midiLoop);
	ASSERT_EQ(2u, midiLoop->EventCount());

	MidiEvent event{};
	ASSERT_TRUE(midiLoop->TryGetEvent(0u, event));
	EXPECT_TRUE(event.IsNoteOn());
	EXPECT_EQ(0u, event.sampleOffset);
	EXPECT_EQ(48u, event.data1);
	EXPECT_EQ(100u, event.data2);

	ASSERT_TRUE(midiLoop->TryGetEvent(1u, event));
	EXPECT_TRUE(event.IsNoteOff());
	EXPECT_EQ(127u, event.sampleOffset);
	EXPECT_EQ(48u, event.data1);
}

TEST(StationMidiInstrument, RecStartSeedsHeldChordIntoRecordingAndPlayback)
{
	auto station = MakeStation("station-recstart-held-seed");
	station->SetAllowedMidiChannels({ 1 });

	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "Keys");
	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 0u, 64u, 110u), "Keys");

	TriggerAction start;
	start.ActionType = TriggerAction::TRIGGER_REC_START;
	start.MidiSample = 0u;
	start.InputChannels = {};
	start.MidiInputDevices = { "Keys" };
	auto startRes = station->OnAction(start);

	ASSERT_TRUE(startRes.IsEaten);
	ASSERT_FALSE(startRes.TargetId.empty());
	station->CommitChanges();

	std::shared_ptr<LoopTake> take;
	for (const auto& candidate : station->GetLoopTakes())
	{
		if (candidate && candidate->Id() == startRes.TargetId)
		{
			take = candidate;
			break;
		}
	}

	ASSERT_NE(nullptr, take);
	ASSERT_EQ(16u, take->GetMidiLoops().size());
	for (auto channel=1u;channel<16u;++channel) EXPECT_EQ(0u,take->GetMidiLoops()[channel]->EventCount());
	auto midiLoop = take->GetMidiLoops()[0];
	ASSERT_NE(nullptr, midiLoop);

	// Seeded notes must be present while still recording, so model updates can show them immediately.
	EXPECT_EQ(2u, midiLoop->EventCount());

	take->Play(0u, 128u, 0u);
	EXPECT_TRUE(take->MidiTriggerCapturePending());
	station->CompleteMidiIngressPump(128u + 4410u);
	EXPECT_FALSE(take->MidiTriggerCapturePending());
	ASSERT_EQ(4u, midiLoop->EventCount());

	std::array<bool, 2u> foundOn{ false, false };
	std::array<bool, 2u> foundOff{ false, false };
	for (std::size_t i = 0u; i < midiLoop->EventCount(); ++i)
	{
		MidiEvent event{};
		ASSERT_TRUE(midiLoop->TryGetEvent(i, event));
		if (event.data1 == 60u)
		{
			if (event.IsNoteOn() && event.sampleOffset == 0u) foundOn[0] = true;
			if (event.IsNoteOff() && event.sampleOffset == 127u) foundOff[0] = true;
		}
		else if (event.data1 == 64u)
		{
			if (event.IsNoteOn() && event.sampleOffset == 0u) foundOn[1] = true;
			if (event.IsNoteOff() && event.sampleOffset == 127u) foundOff[1] = true;
		}
	}

	EXPECT_TRUE(foundOn[0]);
	EXPECT_TRUE(foundOn[1]);
	EXPECT_TRUE(foundOff[0]);
	EXPECT_TRUE(foundOff[1]);
}

TEST(StationMidiInstrument, RecStartCapturesAllWiredChannelsIndependentlyOfRackMask)
{
	auto station = MakeStation("station-recstart-station-midi-channels");
	station->SetAllowedMidiChannels({ 2 });

	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 1u, 62u, 90u), "Keys");

	TriggerAction start;
	start.ActionType = TriggerAction::TRIGGER_REC_START;
	start.InputChannels = {};
	start.MidiInputDevices = { "Keys" };
	auto startRes = station->OnAction(start);

	ASSERT_TRUE(startRes.IsEaten);
	ASSERT_FALSE(startRes.TargetId.empty());
	station->CommitChanges();

	std::shared_ptr<LoopTake> take;
	for (const auto& candidate : station->GetLoopTakes())
	{
		if (candidate && candidate->Id() == startRes.TargetId)
		{
			take = candidate;
			break;
		}
	}

	ASSERT_NE(nullptr, take);
	ASSERT_EQ(16u, take->GetMidiLoops().size());
	ASSERT_EQ(1u, take->MidiLoopChannels()[1]);
	ASSERT_EQ("Keys", take->MidiLoopDevices()[1]);

	auto midiLoop = take->GetMidiLoops()[1];
	ASSERT_NE(nullptr, midiLoop);
	ASSERT_EQ(1u, midiLoop->EventCount());

	MidiEvent event{};
	ASSERT_TRUE(midiLoop->TryGetEvent(0u, event));
	EXPECT_TRUE(event.IsNoteOn());
	EXPECT_EQ(1u, event.Channel());
	EXPECT_EQ(62u, event.data1);
	EXPECT_EQ(90u, event.data2);
}

TEST(StationMidiInstrument, ChannelCableReplacementSelectsNewDestination)
{
	auto station = MakeStation("station-route-replace");
	auto pluginA = AddPlugin(station, L"fake-a.dll");
	auto pluginB = AddPlugin(station, L"fake-b.dll");
	auto pluginC = AddPlugin(station, L"fake-c.dll");
	AllowAllMidiChannels(station);

	ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{pluginB->StateId()}}, station->RackRevision()));
	ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{pluginC->StateId()}}, station->RackRevision()));
	station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(8u, 0u, 40u, 100u));

	RenderStationBlock(station, 0u);

	EXPECT_TRUE(pluginA->Events.empty());
	EXPECT_TRUE(pluginB->Events.empty());
	ASSERT_EQ(1u, pluginC->Events.size());
	EXPECT_EQ(40u, pluginC->Events[0].data1);
}

TEST(StationMidiInstrument, RemovingLastChannelCableRestoresBroadcast)
{
	auto station = MakeStation("station-route-clear");
	auto pluginA = AddPlugin(station, L"fake-a.dll");
	auto pluginB = AddPlugin(station, L"fake-b.dll");
	AllowAllMidiChannels(station);

	ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{pluginB->StateId()}}, station->RackRevision()));
	ASSERT_TRUE(station->SetMidiChannelRoute(0u, {}, station->RackRevision()));
	station->TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOn(8u, 0u, 41u, 100u));

	RenderStationBlock(station, 0u);

	ASSERT_EQ(1u, pluginA->Events.size());
	ASSERT_EQ(1u, pluginB->Events.size());
	EXPECT_EQ(41u, pluginA->Events[0].data1);
	EXPECT_EQ(41u, pluginB->Events[0].data1);
}

TEST(StationMidiInstrument, OverdubMonitorsAndMovesTheCapturedTakeRack)
{
	auto station = MakeStation("overdub-rack");
	auto source = MakeMidiTake("original");
	station->AddTake(source);
	station->CommitChanges();
	source->Record({}, station->Name(), {4u}, {"Keys"});
	source->EndMultiWrite(100u, true, base::Audible::AUDIOSOURCE_ADC);
	ASSERT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOn(10, 4, 60, 96), "Keys", 100));
	ASSERT_TRUE(source->RecordMidiEvent(MidiEvent::MakeNoteOff(90, 4, 60), "Keys", 100));
	source->Play(0, 100, 0);
	source->BeginCaptureAudioBoundary(0, 0, 0);
	const auto original = source->GetMidiLoops().front();
	auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
	ASSERT_TRUE(plugin->Load(L"", 44100.f, 128u, 2u));
	plugin->RenderRole = vst::RenderRole::Instrument;
	plugin->SetStateId("keys");
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(plugin);
	ASSERT_TRUE(source->InstallCapturedRack({{{"keys.dll", false, {}, "keys"}}, "keys"},
		4u, original->Id(), chain, [] { return true; }));
	station->CommitChanges();

	TriggerAction start;
	start.ActionType = TriggerAction::TRIGGER_OVERDUB_START;
	start.MidiSample = 0;
	start.MidiInputDevices = {"Keys"};
	const auto result = station->OnAction(start);
	ASSERT_TRUE(result.IsEaten);
	station->CommitChanges();
	const auto target = station->GetLoopTakes().back();
	const auto monitored = station->ResolveLiveRack(4);
	ASSERT_TRUE(monitored);
	EXPECT_EQ(chain, monitored->Chain);
	EXPECT_FALSE(station->ResolveLiveRack(5));
	// Exercise the audible path as well as the live route lookup. Punch mute
	// suppresses the recorded C, while the live G still reaches the same rack.
	plugin->RenderMidiImpulses = true;
	target->BeginCaptureAudioBoundary(0, 0, 0);
	target->PunchIn(false, true, 0u);
	source->AcquireTriggerSourceMuteAudio();
	for (const auto& event : {MidiEvent::MakeNoteOn(30, 4, 67, 96), MidiEvent::MakeNoteOff(40, 4, 67)})
	{
		station->ObservePhysicalMidiForRecording(event, "Keys");
		ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(event, "Keys"));
	}
	const auto audio = RenderStationAudioBlock(station, 0, 100);
	source->ReleaseTriggerSourceMuteAudio();
	EXPECT_FLOAT_EQ(0.f, audio[10]);
	EXPECT_GT(audio[30], 0.f);
	target->EndMultiWrite(100u, true, base::Audible::AUDIOSOURCE_ADC);
	target->PunchOut(false, true, 100u);
	TriggerAction end;
	end.ActionType = TriggerAction::TRIGGER_OVERDUB_END;
	end.SourceId = source->Id();
	end.TargetId = target->Id();
	end.SampleCount = 100;
	end.MidiSample = 100;
	ASSERT_TRUE(station->OnAction(end).IsEaten);
	station->CompleteMidiIngressPump(4510);
	station->CommitChanges();
	ASSERT_FALSE(target->MidiTriggerCapturePending());
	ASSERT_FALSE(target->IsMuted());
	ASSERT_FALSE(target->IsCaptureCancelled());
	ASSERT_GT(target->GetMidiLoops().at(4)->EventCount(), 0u);
	target->BeginCaptureAudioBoundary(100, 100, 100);
	EXPECT_FALSE(source->PreparedVstChain());
	EXPECT_EQ(chain, target->PreparedVstChain());
	EXPECT_EQ(target->GetMidiLoops().at(4)->Id(), target->CapturedMidiStreamId());
	EXPECT_FALSE(station->ResolveLiveRack(4));
	plugin->ProcessedEvents.clear();
	const auto playback = RenderStationAudioBlock(station, 100, 100);
	EXPECT_TRUE(std::ranges::any_of(plugin->ProcessedEvents, [](const MidiEvent& event) {
		return event.IsNoteOn() && event.data1 == 67;
	}));
	EXPECT_TRUE(std::ranges::any_of(playback, [](float sample) { return sample > 0.f; }));
	ASSERT_TRUE(station->DitchTake(target));
	EXPECT_EQ(chain, source->PreparedVstChain());
	EXPECT_EQ(original->Id(), source->CapturedMidiStreamId());
}

TEST(StationMidiInstrument, OverdubStartPassesSourceMidiToTargetTake)
{
	auto station = MakeStation("station-overdub-source");
	auto instrument = AddPlugin(station, L"overdub-print.dll");
	instrument->RenderRole = vst::RenderRole::Instrument;
	station->SetAllowedMidiChannels({ 4 });
	auto sourceTake = MakeMidiTake("source-midi-take");
	station->AddTake(sourceTake);
	station->CommitChanges();

	sourceTake->Record({}, station->Name(), { 3u }, { "Keys" });
	sourceTake->EndMultiWrite(100u, true, base::Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(sourceTake->RecordMidiEvent(MidiEvent::MakeNoteOn(10u, 3u, 60u, 100u), "Keys", 100u));
	EXPECT_TRUE(sourceTake->RecordMidiEvent(MidiEvent::MakeNoteOff(90u, 3u, 60u), "Keys", 100u));
	sourceTake->Play(0u, 100u, 0u);
	midi::ArpLesson lesson;
	lesson.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 47));
	ASSERT_TRUE(sourceTake->GetMidiLoops().front()->SetArp(lesson.Finish()));
	auto paired = MakeMidiTake("paired");
	paired->Overdub({}, station->Name(), {3u}, {"Other", "Keys"}, sourceTake);
	paired->Play(0u, 100u, 0u);
	ASSERT_EQ(2u, paired->GetMidiLoops().size());
	EXPECT_FALSE(paired->GetMidiLoops()[0]->Arp());
	EXPECT_EQ(lesson.Finish(), paired->GetMidiLoops()[1]->Arp());
	sourceTake->BeginCaptureAudioBoundary(0u, 0u, 0u);
	sourceTake->CommitChanges();
	station->CommitChanges();
	const auto rack = engine::FreezeOperation::StationChain(*station);
	auto print = rack->Freeze().Prepare({100u, 2u, 0, 0, 0, true, true}, 1, 65536);
	ASSERT_TRUE(print);
	print->Status.store(vst::RackFreeze::State::Frozen);

	TriggerAction start;
	start.ActionType = TriggerAction::TRIGGER_OVERDUB_START;
	start.MidiSample = 0u;
	start.InputChannels = {};
	start.MidiInputDevices = { "Keys" };
	auto result = station->OnAction(start);

	ASSERT_TRUE(result.IsEaten);
	EXPECT_TRUE(print->Invalidated.load());
	EXPECT_TRUE(rack->Freeze().Refreeze());
	ASSERT_EQ(sourceTake->Id(), result.SourceId);
	ASSERT_FALSE(result.TargetId.empty());

	station->CommitChanges();

	std::shared_ptr<LoopTake> targetTake;
	for (const auto& take : station->GetLoopTakes())
	{
		if (take && take->Id() == result.TargetId)
		{
			targetTake = take;
			break;
		}
	}

	ASSERT_NE(nullptr, targetTake);
	ASSERT_EQ(16u, targetTake->GetMidiLoops().size());
	ASSERT_EQ(3u, targetTake->MidiLoopChannels()[3]);
	ASSERT_EQ("Keys", targetTake->MidiLoopDevices()[3]);

	targetTake->BeginCaptureAudioBoundary(0u, 0u, 0u);
	targetTake->EndMultiWrite(20u, true, base::Audible::AUDIOSOURCE_ADC);
	targetTake->BeginCaptureAudioBoundary(20u, 20u, 20u);
	targetTake->PunchIn();
	targetTake->EndMultiWrite(20u, true, base::Audible::AUDIOSOURCE_ADC);
	targetTake->BeginCaptureAudioBoundary(40u, 40u, 40u);
	targetTake->PunchOut();
	targetTake->Play(0u, 100u, 0u);
	station->CompleteMidiIngressPump(100u + 4410u);

	EXPECT_EQ(lesson.Finish(), targetTake->GetMidiLoops()[3]->Arp());
	EXPECT_FALSE(targetTake->GetMidiLoops()[2]->Arp());
	ASSERT_EQ(4u, targetTake->GetMidiLoops()[3]->EventCount());
	MidiEvent event{};
	ASSERT_TRUE(targetTake->GetMidiLoops()[3]->TryGetEvent(0u, event));
	EXPECT_EQ(10u, event.sampleOffset);
	EXPECT_EQ(100u, event.data2);
	ASSERT_TRUE(targetTake->GetMidiLoops()[3]->TryGetEvent(1u, event));
	EXPECT_EQ(20u, event.sampleOffset);
	ASSERT_TRUE(targetTake->GetMidiLoops()[3]->TryGetEvent(2u, event));
	EXPECT_EQ(40u, event.sampleOffset);
	ASSERT_TRUE(targetTake->GetMidiLoops()[3]->TryGetEvent(3u, event));
	EXPECT_EQ(90u, event.sampleOffset);
}

TEST(StationMidiInstrument, PunchRestoresRecordedOwnershipAndReleasesTheOriginalNoteAtItsEnd)
{
	auto station = MakeStation("station-punch-live-boundary");
	auto plugin = AddPlugin(station, L"fake-punch-live.dll");
	AllowAllMidiChannels(station);
	auto sourceTake = MakeMidiTake("source-punch-live");
	station->AddTake(sourceTake);
	station->CommitChanges();

	sourceTake->Record({}, station->Name(), { 3u }, { "Keys" });
	sourceTake->EndMultiWrite(100u, true, base::Audible::AUDIOSOURCE_ADC);
	EXPECT_TRUE(sourceTake->RecordMidiEvent(MidiEvent::MakeNoteOn(10u, 3u, 60u, 100u), "Keys", 100u));
	EXPECT_TRUE(sourceTake->RecordMidiEvent(MidiEvent::MakeNoteOff(90u, 3u, 60u), "Keys", 100u));
	sourceTake->Play(0u, 100u, 0u);

	auto targetTake = MakeMidiTake("target-punch-live");
	targetTake->Overdub({}, station->Name(), { 3u }, { "Keys" }, sourceTake);
	station->AddTake(targetTake);
	station->CommitChanges();

	targetTake->EndMultiWrite(15u, true, base::Audible::AUDIOSOURCE_ADC);
	EXPECT_FALSE(targetTake->RecordMidiEvent(MidiEvent::MakeNoteOn(15u, 3u, 62u, 110u), "Keys", 15u));
	targetTake->EndMultiWrite(5u, true, base::Audible::AUDIOSOURCE_ADC);

	RenderStationBlock(station, 0u, 20u);
	ASSERT_EQ(1u, plugin->Events.size());
	ASSERT_TRUE(plugin->Events.front().IsNoteOn());
	ASSERT_EQ(60u, plugin->Events.front().data1);
	plugin->Events.clear();
	plugin->RealtimeFlags.clear();

	// The trigger owns the source mute on audio. Its structural command only
	// updates the target and must not create a second, live owner for the source.
	sourceTake->AcquireTriggerSourceMuteAudio();
	TriggerAction punchIn;
	punchIn.ActionType = TriggerAction::TRIGGER_PUNCHIN_START;
	punchIn.TargetId = targetTake->Id();
	punchIn.SourceId = sourceTake->Id();
	punchIn.SampleCount = 20u;
	punchIn.ApplyToTargetTake = true;
	punchIn.ApplyToSourceTake = false;
	punchIn.ApplyToTargetAudio = false;
	punchIn.ApplyToTargetMidi = true;
	station->OnAction(punchIn);

	RenderStationBlock(station, 20u, 20u);
	ASSERT_EQ(1u, plugin->Events.size());
	EXPECT_TRUE(plugin->Events[0].IsNoteOff());
	EXPECT_EQ(60u, plugin->Events[0].data1);
	EXPECT_TRUE(plugin->RealtimeFlags[0]);

	plugin->Events.clear();
	plugin->RealtimeFlags.clear();
	targetTake->EndMultiWrite(20u, true, base::Audible::AUDIOSOURCE_ADC);

	sourceTake->ReleaseTriggerSourceMuteAudio();
	TriggerAction punchOut;
	punchOut.ActionType = TriggerAction::TRIGGER_PUNCHIN_END;
	punchOut.TargetId = targetTake->Id();
	punchOut.SourceId = sourceTake->Id();
	punchOut.SampleCount = 40u;
	punchOut.ApplyToTargetTake = true;
	punchOut.ApplyToSourceTake = false;
	punchOut.ApplyToTargetAudio = false;
	punchOut.ApplyToTargetMidi = true;
	station->OnAction(punchOut);

	RenderStationBlock(station, 40u, 20u);
	ASSERT_EQ(2u, plugin->Events.size());
	EXPECT_TRUE(plugin->Events[0].IsNoteOff());
	EXPECT_EQ(62u, plugin->Events[0].data1);
	EXPECT_TRUE(plugin->Events[1].IsNoteOn());
	EXPECT_EQ(60u, plugin->Events[1].data1);
	EXPECT_EQ(100u, plugin->Events[1].data2);
	EXPECT_TRUE(plugin->RealtimeFlags[0]);
	EXPECT_FALSE(plugin->RealtimeFlags[1]);

	plugin->Events.clear();
	RenderStationBlock(station, 60u, 40u);
	ASSERT_EQ(1u, plugin->Events.size());
	EXPECT_TRUE(plugin->Events.front().IsNoteOff());
	EXPECT_EQ(60u, plugin->Events.front().data1);
	EXPECT_EQ(90u, plugin->Events.front().sampleOffset);
}

TEST(StationMidiInstrument, UnwiredTriggerRecordsBlankMidiForTheEditorAndInstrument)
{
	const auto station = MakeStation("blank-midi");
	const auto plugin = AddPlugin(station, L"fake-instrument.dll");
	ASSERT_TRUE(station->SetMidiChannelRoute(3u, {{plugin->StateId()}}, station->RackRevision()));
	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0, 3, 55, 80), "unwired");
	TriggerAction start;
	start.MidiSample = 0u;
	const auto result = station->OnAction(start);
	ASSERT_TRUE(result.IsEaten);
	station->CommitChanges();
	ASSERT_EQ(1u, station->GetLoopTakes().size());
	const auto take = station->GetLoopTakes().front();
	ASSERT_TRUE(take->GetLoops().empty());
	ASSERT_EQ(16u, take->GetMidiLoops().size());
	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(16, 3, 57, 80), "unwired");
	TriggerAction stop;
	stop.ActionType = TriggerAction::TRIGGER_REC_END;
	stop.TargetId = result.TargetId;
	stop.MidiSample = stop.SampleCount = 128u;
	ASSERT_TRUE(station->OnAction(stop).IsEaten);
	station->CompleteMidiIngressPump(128u + 4410u, true); // Unrelated input overflow.
	ASSERT_TRUE(take->HasSettledPlayback());
	for (const auto& loop : take->GetMidiLoops())
	{
		EXPECT_EQ(128u, loop->CompletedLengthForEditor());
		EXPECT_EQ(0u, loop->EventCount());
	}
	std::vector<std::shared_ptr<engine::Station>> stations{station};
	std::mutex mutex;
	actions::ActionUndoHistory history;
	graphics::Camera camera{graphics::CameraParams(base::MoveableParams(), 0u)};
	midi::LoopGridEditor editor({camera, history, mutex, stations, {}, [](float) { return glm::mat4(1.f); },
		{}, {}, {}, {}, [] { return base::DEPTH_LOOPTAKE; }}, {800u, 600u});
	take->Select();
	actions::KeyAction key;
	key.KeyChar = 'E';
	key.KeyActionType = actions::KeyAction::KEY_UP;
	ASSERT_TRUE(editor.TryOpenFromKey(key));
	ASSERT_EQ(take->GetMidiLoops().front(), editor.TargetMidiLoop());
	ASSERT_TRUE(editor.SelectMidiChannel(4u));
	const auto loop = editor.TargetMidiLoop();
	ASSERT_EQ(take->GetMidiLoops()[3], loop);
	midi::MidiLoop::EditState edit;
	ASSERT_TRUE(loop->SnapshotForEdit(edit));
	edit.Events[0] = MidiEvent::MakeNoteOn(24, 3, 60, 100);
	edit.Events[1] = MidiEvent::MakeNoteOff(80, 3, 60);
	edit.EventCount = 2;
	ASSERT_TRUE(loop->PublishEdit(edit));
	editor.Close();
	RenderStationBlock(station, 128u);
	ASSERT_EQ(2u, plugin->Events.size());
	EXPECT_TRUE(plugin->Events.front().IsNoteOn());
	EXPECT_EQ(60u, plugin->Events.front().data1);
	EXPECT_EQ(3u, plugin->Events.front().Channel());
	EXPECT_TRUE(plugin->Events.back().IsNoteOff());
}

TEST(StationMidiInstrument, AudioOnlyTriggerDoesNotCreateMidiStreams)
{
	for (const auto actionType : { TriggerAction::TRIGGER_REC_START,
		TriggerAction::TRIGGER_OVERDUB_START })
	{
		SCOPED_TRACE(static_cast<int>(actionType));
		auto station = MakeStation("station-audio-only-trigger");
		station->SetAllowedMidiChannels({ 1, 4 });

		// Even a MIDI source take must not turn audio-only overdub into MIDI capture.
		if (actionType == TriggerAction::TRIGGER_OVERDUB_START)
		{
			auto sourceTake = MakeMidiTake("source-midi-take");
			sourceTake->Record({}, station->Name(), { 3u }, { "Keys" });
			sourceTake->Play(0u, 100u, 0u);
			station->AddTake(sourceTake);
			station->CommitChanges();
		}

		TriggerAction start;
		start.ActionType = actionType;
		start.InputChannels = { 0u };
		start.MidiInputDevices = {};
		const auto result = station->OnAction(start);
		ASSERT_TRUE(result.IsEaten);
		station->CommitChanges();

		std::shared_ptr<LoopTake> targetTake;
		for (const auto& take : station->GetLoopTakes())
			if (take && take->Id() == result.TargetId)
				targetTake = take;
		ASSERT_NE(nullptr, targetTake);
		EXPECT_EQ(1u, targetTake->GetLoops().size());
		EXPECT_TRUE(targetTake->GetMidiLoops().empty());
		EXPECT_TRUE(targetTake->MidiLoopChannels().empty());
		EXPECT_TRUE(targetTake->MidiLoopDevices().empty());
	}
}

TEST(StationMidiInstrument, LiveAndRecordedShareChannelStatesIncludingSixteenAndUnavailableCables)
{
	for (const bool recorded : {false, true})
		for (const unsigned int mode : {0u, 1u, 2u, 3u, 4u, 5u})
		{
			SCOPED_TRACE(recorded);
			SCOPED_TRACE(mode);
			auto station = MakeStation("shared-channel-states");
			auto a = AddPlugin(station, L"state-a.dll");
			auto b = AddPlugin(station, L"state-b.dll");
			a->RenderMidiImpulses = b->RenderMidiImpulses = true;
			station->SetAllowedMidiChannels(mode == 0u ? std::vector<int>{2} : std::vector<int>{1, 2, 16});
			if (mode >= 2u)
			{
				auto routes = station->MidiChannelRoutes();
				std::vector<std::string> targets{a->StateId()};
				if (mode == 3u) targets.push_back(b->StateId());
				if (mode == 4u) targets = {"unavailable-plugin"};
				if (mode == 5u) targets.push_back("unavailable-plugin");
				routes[0].PluginIds = routes[15].PluginIds = targets;
				// Startup restoration retains unavailable cable identities.
				station->RestoreSavedRack({}, routes, false);
				station->SetAllowedMidiChannels(station->AllowedMidiChannels());
			}
			std::vector<MidiEvent> events;
			for (const auto channel : {0u, 1u, 15u})
			{
				events.push_back(MidiEvent::MakeNoteOn(16u, channel, 60u + channel, 100u));
				events.push_back({24u, static_cast<std::uint8_t>(0xb0u | channel), 74u, 99u});
				events.push_back(MidiEvent::MakeNoteOff(32u, channel, 60u + channel));
			}
			std::stable_sort(events.begin(), events.end(), [](const auto& l, const auto& r) { return l.sampleOffset < r.sampleOffset; });
			if (recorded)
			{
				auto take = MakeMidiTake("multi-channel-loop");
				take->Record({}, station->Name(), {0u}, {"source"});
				take->Play(0u, 1024u, 0u);
				take->GetMidiLoops().at(0)->ReplaceRecordedEvents(events.data(), events.size(), 1024u);
				station->AddTake(take); station->CommitChanges();
			}
			else for (const auto& event : events)
			{
				const bool accepted = event.IsNoteOff() || event.Channel() == 1u || (mode != 0u && mode != 4u);
				EXPECT_EQ(accepted, station->TryEnqueueImmediateLiveMidi(event));
			}
			const auto audio = RenderStationAudioBlock(station, 0u, 128u);
			const auto selected = mode != 0u && mode != 4u;
			for (const auto& plugin : {a, b})
			{
				const auto routed = selected && ((mode != 2u && mode != 5u) || plugin == a);
				ASSERT_EQ(routed ? 9u : 3u, plugin->Events.size());
				for (const auto& event : plugin->Events)
				{
					EXPECT_TRUE(event.Channel() == 1u || routed);
					EXPECT_EQ(event.IsNoteOn() ? 16u : event.IsNoteOff() ? 32u : 24u, event.sampleOffset);
				}
				for (const auto realtime : plugin->RealtimeFlags) EXPECT_EQ(!recorded, realtime);
			}
			EXPECT_FLOAT_EQ(selected ? ((mode == 2u || mode == 5u) ? 4.0f : 6.0f) : 2.0f, audio[16]);
		}
}

TEST(StationMidiInstrument, SourceLossKeepsHealthyLiveOwnerOfSameChannelNoteAndPedal)
{
	auto station = MakeStation("source-loss-shared-owner");
	auto plugin = AddPlugin(station, L"source-loss-shared.dll");
	station->SetAllowedMidiChannels({1});
	auto take = MakeMidiTake("lost-recorded-owner");
	take->Record({}, station->Name(), {0u}, {"lost"}); take->Play(0u, 1024u, 0u);
	const std::array events{MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), MidiEvent{0u, 0xb0u, 64u, 127u}};
	take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(events.data(), events.size(), 1024u);
	station->AddTake(take); station->CommitChanges();
	for (const auto& event : events)
	{
		station->ObservePhysicalMidiForRecording(event, "healthy");
		ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(event));
	}
	RenderStationBlock(station, 0u); ASSERT_EQ(4u, plugin->Events.size()); plugin->Events.clear();
	TriggerAction ditch; ditch.ActionType = TriggerAction::TRIGGER_DITCH;
	ditch.TargetId = take->Id(); ditch.IsSourceLossCancellation = true;
	ASSERT_EQ(actions::DitchDisposition::Removed, station->OnAction(ditch).DitchResult);
	RenderStationBlock(station, 128u); station->CommitChanges(); RenderStationBlock(station, 256u);
	EXPECT_TRUE(plugin->Events.empty());
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOff(384u, 0u, 60u)));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi({384u, 0xb0u, 64u, 0u}));
	RenderStationBlock(station, 384u); ASSERT_EQ(2u, plugin->Events.size());
	EXPECT_TRUE(plugin->Events[0].IsNoteOff()); EXPECT_EQ(64u, plugin->Events[1].data1); EXPECT_EQ(0u, plugin->Events[1].data2);
}

TEST(StationMidiInstrument, BroadcastUsesMidiCapabilitiesRatherThanAudioRackOrder)
{
	auto station = MakeStation("broadcast-capabilities");
	auto a = AddPlugin(station, L"broadcast-first.dll");
	auto audioOnly = AddPlugin(station, L"audio-only.dll");
	auto b = AddPlugin(station, L"broadcast-last.dll");
	audioOnly->MidiCapabilities = {true, false, false};
	station->SetAllowedMidiChannels({16});
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 15u, 60u, 100u)));
	RenderStationBlock(station, 0u);
	EXPECT_EQ(1u, a->Events.size()); EXPECT_TRUE(audioOnly->Events.empty()); EXPECT_EQ(1u, b->Events.size());
}

TEST(StationMidiInstrument, ExplicitEarlierMidiOrMixedSourceRetainsMaterialAndItsAcceptedTimingBaseline)
{
	for (const bool mixed : {false, true})
	for (const bool remote : {false, true})
	{
		SCOPED_TRACE(mixed);
		SCOPED_TRACE(remote);
		auto station = MakeStation("explicit-midi-source");
		station->SetAllowedMidiChannels({4u});
		auto makeSource = [&](const std::string& id, unsigned int pitch, unsigned int length)
		{
			auto take = MakeMidiTake(id);
			take->Record(mixed ? std::vector<unsigned int>{0u, 1u} : std::vector<unsigned int>{},
				station->Name(), {3u}, {"Keys"});
			engine::RemoteTransportGeometry geometry;
			geometry.IntervalLengthSamps = remote ? length * 2u : length;
			geometry.Bpi = remote ? 8u : 4u;
			take->CaptureRecordingBaselineAtAudioBoundary(geometry, 0u);
			take->CommitChanges();
			if (mixed)
				for (unsigned int channel = 0u; channel < 2u; ++channel)
				{
					std::vector<float> samples(constants::MaxLoopFadeSamps + length, 0.0f);
					std::fill(samples.begin() + constants::MaxLoopFadeSamps, samples.end(), channel ? 0.5f : 0.25f);
					base::AudioWriteRequest request;
					request.samples = samples.data(); request.numSamps = static_cast<unsigned int>(samples.size());
					request.stride = 1u; request.fadeCurrent = 0.0f; request.fadeNew = 1.0f;
					request.source = base::Audible::AUDIOSOURCE_ADC;
					take->GetLoops()[channel]->OnBlockWrite(request, 0);
					take->GetLoops()[channel]->EndWrite(request.numSamps, true);
				}
			take->EndMultiWrite(length, true, base::Audible::AUDIOSOURCE_ADC);
			EXPECT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(10u, 3u, pitch, 100u), "Keys", length));
			EXPECT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOff(90u, 3u, pitch), "Keys", length));
			take->Play(mixed ? constants::MaxLoopFadeSamps : 0u, length, 0u);
			station->AddTake(take); station->CommitChanges();
			return take;
		};
		auto a = makeSource("explicit-A", 60u, 100u);
		auto b = makeSource("later-B", 67u, 200u);
		ASSERT_TRUE(a->IsCompletedRecording());
		engine::Trigger trigger(engine::TriggerParams{}); trigger.SetReceiver(station);
		EXPECT_FALSE(trigger.BindNextOverdubSource(station, a)); // No device phase observed yet.
		a->BeginCaptureAudioBoundary(0u, 0u, 0u);
		ASSERT_TRUE(trigger.BindNextOverdubSource(station, a));
		const auto aRevision = a->GetMidiLoops().front()->Revision();
		const auto bRevision = b->GetMidiLoops().front()->Revision();
		std::vector<std::vector<float>> audioBefore;
		for (const auto& loop : a->GetLoops()) audioBefore.push_back(loop->ExportSamples());
		TriggerAction start;
		start.ActionType = TriggerAction::TRIGGER_OVERDUB_START;
		start.SourceId = a->Id(); start.MidiSample = 0u;
		start.InputChannels = mixed ? std::vector<unsigned int>{0u, 1u} : std::vector<unsigned int>{};
		start.MidiInputDevices = {"Keys"};
		auto result = station->OnAction(start);
		ASSERT_TRUE(result.IsEaten);
		EXPECT_EQ(a->Id(), result.SourceId);
		auto target = std::dynamic_pointer_cast<LoopTake>(result.TriggerTargetTake.lock());
		ASSERT_NE(nullptr, target);
		station->CommitChanges();
		EXPECT_EQ(a->RecordingMasterLengthSamps(), target->RecordingMasterLengthSamps());
		EXPECT_EQ(a->RecordingGeometry().Bpi, target->RecordingGeometry().Bpi);
		target->BeginCaptureAudioBoundary(0u, 0u, 0u);
		target->EndMultiWrite(20u, true, base::Audible::AUDIOSOURCE_ADC);
		target->BeginCaptureAudioBoundary(20u, 20u, 20u); target->PunchIn();
		target->EndMultiWrite(5u, true, base::Audible::AUDIOSOURCE_ADC);
		EXPECT_TRUE(target->RecordMidiEvent(MidiEvent::MakeNoteOn(25u, 3u, 62u, 100u), "Keys", 25u));
		target->EndMultiWrite(5u, true, base::Audible::AUDIOSOURCE_ADC);
		EXPECT_TRUE(target->RecordMidiEvent(MidiEvent::MakeNoteOff(30u, 3u, 62u), "Keys", 30u));
		target->EndMultiWrite(10u, true, base::Audible::AUDIOSOURCE_ADC);
		target->BeginCaptureAudioBoundary(40u, 40u, 40u); target->PunchOut();
		if (mixed)
		{
			// This branch verifies admitted mixed construction/preview. The real audio
			// capture history/completion pipeline is exercised by AudioFlow's A/B fixture.
			ASSERT_EQ(2u, target->GetLoops().size());
			JobAction update; update.JobActionType = JobAction::JOB_UPDATELOOPS;
			target->OnAction(update);
		}
		else
		{
			target->Play(0u, 100u, 0u); station->CompleteMidiIngressPump(4510u);
		}
		ASSERT_EQ(16u, target->GetMidiLoops().size());
		bool sourceNote = false, newNote = false, laterNote = false;
		for (std::size_t i = 0u; i < target->GetMidiLoops()[3]->EventCount(); ++i)
		{
			MidiEvent event{}; ASSERT_TRUE(target->GetMidiLoops()[3]->TryGetEvent(i, event));
			if (event.IsNoteOn())
			{ sourceNote |= event.data1 == 60u; newNote |= event.data1 == 62u; laterNote |= event.data1 == 67u; }
		}
		EXPECT_TRUE(sourceNote); EXPECT_TRUE(newNote); EXPECT_FALSE(laterNote);
		EXPECT_EQ(aRevision, a->GetMidiLoops().front()->Revision());
		EXPECT_EQ(bRevision, b->GetMidiLoops().front()->Revision());
		for (std::size_t i = 0u; i < audioBefore.size(); ++i) EXPECT_EQ(audioBefore[i], a->GetLoops()[i]->ExportSamples());
	}
}

TEST(StationMidiInstrument, JamSaveReadsPluginOnUiOwnerOutsideSceneLockAndRejectsStaleReceipt)
{
	auto station = MakeStation("vst-save-receipt");
	auto plugin = AddPlugin(station, L"state-thread-fixture.dll");
	std::mutex sceneMutex;
	const auto uiThread = std::this_thread::get_id();
	auto readCount = 0u;
	plugin->ReadState = [&] {
		EXPECT_EQ(uiThread, std::this_thread::get_id());
		EXPECT_TRUE(std::async(std::launch::async, [&] {
			std::unique_lock lock(sceneMutex, std::try_to_lock);
			return lock.owns_lock();
		}).get());
		++readCount;
		return std::vector<std::uint8_t>{3u, 7u};
	};
	const std::vector<std::shared_ptr<Station>> stations{station};
	{
		vst::IVstPlugin::PluginCallGuard insideSdk(*plugin);
		ASSERT_TRUE(static_cast<bool>(insideSdk));
		EXPECT_FALSE(io::IoSessionExporter::CaptureVstStateOnUiThread(stations, sceneMutex));
		EXPECT_EQ(0u, readCount);
	}
	const auto receipt = io::IoSessionExporter::CaptureVstStateOnUiThread(stations, sceneMutex);
	ASSERT_TRUE(receipt);
	EXPECT_EQ(1u, readCount);

	struct Directory
	{
		std::filesystem::path Path;
		~Directory() { std::error_code ignored; std::filesystem::remove_all(Path, ignored); }
	} directory{TestPaths::FixtureDirectory() / utils::GetGuid()};
	ASSERT_TRUE(std::filesystem::create_directory(directory.Path));
	audio::AudioStreamParams stream{};
	stream.SampleRate = 44100u;
	stream.NumOutputChannels = 2u;
	engine::Quantiser quantiser;
	const auto save = [&] {
		return std::async(std::launch::async, [&] {
			return io::IoSessionExporter::ExportSessionVersionToDirectory(
				stations, {}, quantiser, io::JamFile::GlobalMidiQuantState::Off, 0.0, {}, stream,
				nullptr, sceneMutex, nullptr, directory.Path.wstring(), {}, {}, nullptr, receipt.get());
		}).get();
	};
	const auto saved = save();
	ASSERT_TRUE(saved.Success) << saved.Error;
	std::ifstream manifest(saved.Path);
	std::stringstream contents;
	contents << manifest.rdbuf();
	const auto jam = io::JamFile::FromStream(std::move(contents));
	ASSERT_TRUE(jam);
	EXPECT_EQ(std::vector<std::uint8_t>({3u, 7u}), jam->Stations.at(0).VstChain.at(0).DecodeState());
	EXPECT_EQ(1u, readCount);

	AddPlugin(station, L"changed-topology-fixture.dll");
	const auto stale = save();
	EXPECT_FALSE(stale.Success);
	EXPECT_NE(std::string::npos, stale.Error.find("VST racks changed"));
	EXPECT_EQ(1u, readCount);
}

TEST(CaptureHistory, RewindsPedalsPerSourceWithoutRewindingControllerNumbersAsNotes)
{
	midi::CaptureHistory history;
	history.Observe(MidiEvent::MakeNoteOn(1u, 2u, 64u, 95u), "A", 44100.f, true);
	history.Observe({2u, 0xb2u, 64u, 86u}, "A", 44100.f, true);
	history.Observe({3u, 0xb2u, 64u, 19u}, "B", 44100.f, true);
	history.Observe({4u, 0xb2u, 64u, 0u}, "B", 44100.f, true);
	history.Observe({4u, 0xb2u, 64u, 42u}, "A", 44100.f, true);
	const auto replay = history.PrepareReplay(4u);
	ASSERT_TRUE(replay);
	EXPECT_EQ(86u, replay->PedalFor("A", 2u));
	EXPECT_EQ(19u, replay->PedalFor("B", 2u));
	EXPECT_FALSE(replay->PedalFor("", 2u));
	EXPECT_FALSE(replay->PedalFor("", 2u, 0u));
	EXPECT_FALSE(replay->PedalFor("A", 1u));
	ASSERT_EQ(2u, replay->Events.size());
	EXPECT_EQ("B", replay->Events.front().Device);
	ASSERT_FALSE(replay->Held.empty());
	EXPECT_EQ(95u, replay->Held.front().second.Velocity[midi::MidiNote::NoteSlot(2u, 64u)]);
	history.LoseDevice("A");
	const auto remaining = history.PrepareReplay(5u);
	ASSERT_TRUE(remaining);
	EXPECT_FALSE(remaining->PedalFor("A", 2u));
	EXPECT_EQ(0u, remaining->PedalFor("", 2u));
}

TEST(StationMidiInstrument, ControllerHistoryAndIngressShareStreamWindowAndPreserveProtocolOrder)
{
	auto station = MakeStation("cc-record");
	station->ObservePhysicalMidiForRecording({50u, 0xb2u, 64u, 92u}, "Keys");
	station->ObservePhysicalMidiForRecording({99u, 0xb2u, 64u, 14u}, "Other");
	for (const auto cc : {99u, 98u, 6u, 6u})
		station->ObservePhysicalMidiForRecording({110u, 0xb2u, static_cast<std::uint8_t>(cc), 33u}, "Keys");
	station->ObservePhysicalMidiForRecording({110u, 0xb2u, 7u, 88u}, "Other");
	TriggerAction start;
	start.ActionType = TriggerAction::TRIGGER_REC_START;
	start.MidiSample = 100u;
	start.MidiInputDevices = {"Keys"};
	ASSERT_TRUE(station->OnAction(start).IsEaten);
	station->CommitChanges();
	ASSERT_FALSE(station->GetLoopTakes().empty());
	auto take = station->GetLoopTakes().back();
	station->ObservePhysicalMidiForRecording({120u, 0xb2u, 64u, 22u}, "Keys");
	station->ObservePhysicalMidiForRecording({120u, 0xb1u, 64u, 127u}, "Keys");
	station->ObservePhysicalMidiForRecording({121u, 0xb3u, 123u, 0u}, "Keys");
	take->Play(0u, 128u, 0u);
	station->ObservePhysicalMidiForRecording({228u, 0xb2u, 64u, 127u}, "Keys");
	station->CompleteMidiIngressPump(5000u);
	ASSERT_FALSE(take->MidiTriggerCapturePending());
	auto loop = take->GetMidiLoops().at(2u);
	const auto events = loop->ProjectPlaybackEvents();
	const std::array numbers{64u, 99u, 98u, 6u, 6u, 64u};
	ASSERT_EQ(numbers.size(), events.size());
	for (std::size_t i = 0; i < events.size(); ++i)
	{
		EXPECT_EQ(0xb2u, events[i].status);
		EXPECT_EQ(numbers[i], events[i].data1);
		EXPECT_EQ(i == 0 ? 0u : i == 5 ? 20u : 10u, events[i].sampleOffset);
		EXPECT_EQ(i == 0 ? 92u : i == 5 ? 22u : 33u, events[i].data2);
	}
	EXPECT_EQ(1u, take->GetMidiLoops().at(3u)->EventCount());
	EXPECT_EQ(0u, take->GetMidiLoops().at(0u)->EventCount());
	// The first observed press stays down through the end, but not across the recorded start.
	test::MidiLoopCapturingSink playback;
	take->GetMidiLoops().at(1u)->ReadBlock(0u, 129u, playback);
	ASSERT_EQ(3u, playback.events.size());
	for (const auto& event : playback.events) EXPECT_TRUE(event.IsSustain());
	EXPECT_EQ(0u, playback.events[0].sampleOffset);
	EXPECT_EQ(0u, playback.events[0].data2);
	EXPECT_EQ(20u, playback.events[1].sampleOffset);
	EXPECT_EQ(127u, playback.events[1].data2);
	EXPECT_EQ(128u, playback.events[2].sampleOffset);
	EXPECT_EQ(0u, playback.events[2].data2);
	midi::MidiLoop::ExportState saved;
	ASSERT_TRUE(loop->SnapshotForExport(saved));
	for (const auto& lane : saved.AutomationLanes) EXPECT_EQ(0u, lane.PointCount);
}

TEST(StationMidiInstrument, ArpPreservesInitialPedalAndAttackIdentityAfterPartialRemoval)
{
	auto station = MakeStation("arp-record");
	TriggerAction start;
	start.ActionType = TriggerAction::TRIGGER_REC_START;
	start.MidiSample = 100u;
	start.MidiInputDevices = {"Keys"};
	ASSERT_TRUE(station->OnAction(start).IsEaten);
	station->CommitChanges();
	auto take = station->GetLoopTakes().back();
	station->ObservePhysicalMidiForRecording({100u, 0xb0u, 64u, 81u}, "Keys");
	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(100, 1, 60, 90), "Keys");
	station->ObservePhysicalMidiForRecording({120u, 0xb1u, 64u, 95u}, "Keys");
	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOff(150, 1, 60), "Keys");
	take->Play(0, 1024, 0);
	station->CompleteMidiIngressPump(7000);
	station->CommitChanges();
	auto streams = take->GetMidiLoopSnapshot();
	ASSERT_EQ(16u, streams.size());
	MidiEvent event{};
	ASSERT_TRUE(streams[0]->TryGetEvent(0, event));
	EXPECT_EQ(81, event.data2);
	EXPECT_EQ(1u, streams[0]->EventCount());
	EXPECT_EQ(0u, streams[2]->EventCount());
	auto grid = take->MidiQuantisation();
	grid.GrainSamps = 1024;
	grid.Fraction = midi::MidiQuantisationFraction::Quarter;
	take->SetMidiQuantisation(grid);
	ASSERT_TRUE(take->FinishMidiRestore()); // Publish the pending grid before compiling the phrase.
	auto phrase = midi::ArpPattern::Rising(1);
	ASSERT_TRUE(streams[1]->SetArp(phrase));
	const auto generated = streams[1]->ProjectPlaybackEvents();
	EXPECT_TRUE(std::ranges::none_of(generated, [](const auto& e) { return e.IsSustain(); }));
	EXPECT_EQ(4, std::ranges::count_if(generated, [](const auto& e) { return e.IsNoteOn(); }));
	phrase.Enabled = false;
	ASSERT_TRUE(streams[1]->SetArp(phrase));
	test::MidiLoopCapturingSink playback;
	streams[1]->ReadBlock(0, 1025, playback);
	std::vector<unsigned> values;
	for (const auto& e : playback.events) if (e.IsSustain()) values.push_back(e.data2);
	EXPECT_EQ((std::vector<unsigned>{0, 95, 0}), values);

	auto edit = take->PrepareChildRemoval({}, {streams[0]});
	ASSERT_TRUE(edit);
	engine::Station::Removal batch;
	batch.Partial.emplace(take, &*edit);
	ASSERT_TRUE(station->PrepareRemoval(batch));
	station->AdoptRemovalAtAudioBoundary(batch);
	station->CommitRemoval(batch);
	station->FinishRemoval(batch);
	const auto rows = take->ArpStreams();
	ASSERT_EQ(15u, rows.size());
	EXPECT_EQ(streams[1], rows[0].Loop);
	EXPECT_EQ(100u, rows[0].Attack);
	EXPECT_FALSE(rows[1].Attack);
	EXPECT_EQ(phrase, rows[0].Loop->Arp());
}

TEST(CaptureHistory, WildcardFiltersChannelAndDenseTrafficFailsClosed)
{
	midi::CaptureHistory history;
	auto take = MakeMidiTake("wildcard-controller");
	take->Record({}, "station", {1u}, {});
	history.TrackTarget(take);
	history.Observe({1u, 0xb0u, 1u, 10u}, "A", 44100.f, true);
	history.Observe({2u, 0xb1u, 1u, 10u}, "A", 44100.f, true);
	history.Observe({3u, 0xb1u, 1u, 10u}, "B", 44100.f, true);
	EXPECT_EQ(2u, take->GetMidiLoops().front()->EventCount());
	for (auto i = 0u; i < 4096u; ++i)
		history.Observe({4u + i, 0xb0u, 11u, 78u}, "A", 44100.f, true);
	EXPECT_FALSE(history.PrepareReplay(1u));
	history.CompletePump(4100u, true);
	EXPECT_TRUE(take->IsCaptureCancelled());
	EXPECT_FALSE(history.PrepareReplay(4100u));
}
