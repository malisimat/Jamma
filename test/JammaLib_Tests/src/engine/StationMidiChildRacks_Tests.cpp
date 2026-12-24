#include "StationMidiInstrumentTestSupport.h"

#include "../../TestPaths.h"
#include <atomic>
#ifdef _DEBUG
#include <crtdbg.h>
#endif
#include <cmath>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <span>
#include <sstream>
#include "actions/TriggerAction.h"
#include "io/IoSessionExporter.h"
#include "midi/MidiDelivery.h"
#include "midi/MidiLoop.h"
#include "utils/StringUtils.h"

using actions::TriggerAction;
using namespace test::station_midi;

// These fixtures inject plugins through the production child load job so format,
// chain publication, exact ownership and parent notification are exercised too.
template<class Owner>
static std::shared_ptr<StationMidiInstrumentFakePlugin> AddChildMidiPlugin(
	const std::shared_ptr<Owner>& owner)
{
	auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
	JobAction load;
	load.JobActionType = JobAction::JOB_LOADVST;
	load.VstPath = L"fake-child-midi.dll";
	load.PreInitPlugin = plugin;
	owner->OnAction(load);
	owner->CommitChanges();
	return plugin;
}

static void RecordChildChannels(const std::shared_ptr<LoopTake>& take,
	const std::string& stationName, bool withAudioLeaf)
{
	take->Record(withAudioLeaf ? std::vector<unsigned int>{0u} : std::vector<unsigned int>{},
		stationName, {0u,1u,2u,3u,4u,5u}, {"Keys"});
	take->CommitChanges();
	for (auto channel = 0u; channel < 6u; ++channel)
		EXPECT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, channel,
			static_cast<std::uint8_t>(60u + channel), 80u), "Keys", 0u));
	take->Play(0u, 1024u, 0u);
}

TEST(StationMidiInstrument, ChildLiveAndRecordedMasksAreIndependentAtAllThreeDepths)
{
	for (const bool recorded : {false, true})
	{
		SCOPED_TRACE(recorded);
		auto station = MakeStation("three-depth-disjoint");
		auto take = MakeMidiTake("three-depth-take");
		RecordChildChannels(take, station->Name(), true);
		ASSERT_EQ(1u, take->GetLoops().size());
		auto leaf = take->GetLoops().front();
		auto stationPlugin = AddPlugin(station, L"station-disjoint.dll");
		auto takePlugin = AddChildMidiPlugin(take);
		auto leafPlugin = AddChildMidiPlugin(leaf);
		station->SetAllowedMidiChannels({4,5});
		take->SetAllowedMidiChannels({2,3});
		leaf->SetAllowedMidiChannels({1,6});
		if (!recorded) take->SetAllowedMidiChannels({2,3});
		station->AddTake(take); station->CommitChanges();
		if (!recorded)
		{
			take->Mute(); // Live monitoring still receives raw wired MIDI.
			for (auto channel = 0u; channel < 6u; ++channel)
				ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, channel,
					static_cast<std::uint8_t>(72u + channel), 100u)));
		}
		RenderStationBlock(station, 0u);
		for (const auto& plugin : {stationPlugin, takePlugin, leafPlugin})
		{
			EXPECT_EQ(1u, plugin->BeginCalls);
			EXPECT_EQ(1u, plugin->ProcessCalls);
			ASSERT_EQ(2u, plugin->Events.size());
		}
		EXPECT_EQ(3u, stationPlugin->Events[0].Channel()); EXPECT_EQ(4u, stationPlugin->Events[1].Channel());
		EXPECT_EQ(1u, takePlugin->Events[0].Channel()); EXPECT_EQ(2u, takePlugin->Events[1].Channel());
		EXPECT_EQ(0u, leafPlugin->Events[0].Channel()); EXPECT_EQ(5u, leafPlugin->Events[1].Channel());
	}
}

TEST(StationMidiInstrument, EmptyAncestorMasksAndAbsentStationRackDoNotGateChildSources)
{
	auto station = MakeStation("empty-ancestors"); station->SetAllowedMidiChannels({});
	auto take = MakeMidiTake("empty-parent-take");
	RecordChildChannels(take, station->Name(), true);
	take->SetAllowedMidiChannels({});
	auto leafPlugin = AddChildMidiPlugin(take->GetLoops().front());
	take->GetLoops().front()->SetAllowedMidiChannels({1,6});
	station->AddTake(take); station->CommitChanges();
	RenderStationBlock(station, 0u);
	ASSERT_EQ(2u, leafPlugin->Events.size());
	EXPECT_EQ(0u, leafPlugin->Events[0].Channel()); EXPECT_EQ(5u, leafPlugin->Events[1].Channel());
	EXPECT_FALSE(leafPlugin->RealtimeFlags.front());
}

TEST(StationMidiInstrument, PureMidiTakeRendersSameBlockAndTailWithGainAppliedOnce)
{
	auto station = MakeStation("pure-midi-child");
	auto stationPlugin = AddPlugin(station, L"velocity-observer.dll");
	auto take = MakeMidiTake("pure-midi-render");
	RecordChildChannels(take, station->Name(), false);
	take->SetAllowedMidiChannels({1}); station->SetAllowedMidiChannels({1, 2});
	auto plugin = AddChildMidiPlugin(take);
	plugin->RenderRole = vst::RenderRole::Instrument;
	plugin->RenderMidiImpulses = true;
	station->AddTake(take); station->CommitChanges();
	ASSERT_TRUE(take->RestoreMixerLevels(0.5, {}));
	const auto rendered = RenderStationAudioBlock(station, 0u, 128u);
	ASSERT_TRUE(std::any_of(rendered.begin(), rendered.end(), [](float value) { return value != 0.0f; }));
	ASSERT_EQ(1u, plugin->Events.size()); EXPECT_EQ(80u, plugin->Events.front().data2);
	ASSERT_EQ(1u, stationPlugin->Events.size()); EXPECT_EQ(70u, stationPlugin->Events.front().data2);
	EXPECT_EQ(1u, stationPlugin->Events.front().Channel());
	EXPECT_FALSE(plugin->RealtimeFlags.front());
	plugin->RenderMidiImpulses = false;
	plugin->ReplaceOutput = true; plugin->OutputValue = 0.25f;
	std::uint32_t nextBlock=128u;
	auto settledOutput = [&]() {
		std::vector<float> output;
		// Existing mixer gains deliberately fade. Observe the steady result after
		// that same bounded fade for both gain changes and mute.
		for (auto block=0u;block<32u;++block)
		{
			output=RenderStationAudioBlock(station,nextBlock,128u);
			nextBlock+=128u;
		}
		return output;
	};
	const auto half=settledOutput();
	ASSERT_TRUE(take->RestoreMixerLevels(1.0, {}));
	const auto full=settledOutput();
	EXPECT_NE(0.0f,full.back()); EXPECT_NEAR(full.back()*0.5f,half.back(),0.00001f);
	take->Mute();
	const auto muted=settledOutput();
	EXPECT_TRUE(std::all_of(muted.begin(),muted.end(),[](float value){return std::abs(value)<0.000001f;}));
	EXPECT_EQ(plugin->BeginCalls,plugin->ProcessCalls); EXPECT_GT(plugin->ProcessCalls,96u);
	EXPECT_TRUE(take->GetLoops().empty());
}

TEST(StationMidiInstrument, TakeMasterFaderUsesSliderTravelForRecordedVelocity)
{
	auto take = MakeMidiTake("velocity-fader");
	ASSERT_TRUE(take->RestoreMixerLevels(0.0, {}));
	EXPECT_FLOAT_EQ(0.0f, take->RecordedMidiVelocityScale());
	ASSERT_TRUE(take->RestoreMixerLevels(std::pow(10.0, -24.0 / 20.0), {}));
	EXPECT_NEAR(0.5f, take->RecordedMidiVelocityScale(), 0.0001f);
	ASSERT_TRUE(take->RestoreMixerLevels(1.0, {}));
	EXPECT_FLOAT_EQ(1.0f, take->RecordedMidiVelocityScale());
	ASSERT_TRUE(take->RestoreMixerLevels(2.0, {}));
	EXPECT_NEAR(1.90309f, take->RecordedMidiVelocityScale(), 0.0001f);
	ASSERT_TRUE(take->RestoreMixerLevels(std::pow(10.0, 10.0 / 20.0), {}));
	EXPECT_NEAR(2.5f, take->RecordedMidiVelocityScale(), 0.0001f);
	ASSERT_TRUE(take->RestoreMixerLevels(std::pow(10.0, 20.0 / 20.0), {}));
	EXPECT_FLOAT_EQ(4.0f, take->RecordedMidiVelocityScale());
}

TEST(StationMidiInstrument, DeepestLiveRackOwnsTheChannelAndReleasesItOnFallback)
{
	auto station = MakeStation("local-retirement");
	auto stationPlugin = AddPlugin(station, L"parent-retirement.dll");
	auto take = MakeMidiTake("retirement-take");
	auto takePlugin = AddChildMidiPlugin(take);
	station->AddTake(take); station->CommitChanges();
	station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u));
	station->TryEnqueueImmediateLiveMidi({0u,0xb0u,64u,127u});
	RenderStationBlock(station, 0u);
	EXPECT_TRUE(stationPlugin->Events.empty()); ASSERT_EQ(2u, takePlugin->Events.size());
	takePlugin->MaxAcceptedPerBlock = 0u;
	take->SetAllowedMidiChannels({}); station->CommitChanges();
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(128u, 0u, 61u, 100u)));
	RenderStationBlock(station, 128u);
	ASSERT_EQ(1u, stationPlugin->Events.size()); EXPECT_EQ(61u, stationPlugin->Events.front().data1);
	EXPECT_EQ(2u, takePlugin->Events.size());
	takePlugin->MaxAcceptedPerBlock = 64u; RenderStationBlock(station, 256u);
	EXPECT_EQ(1u, std::count_if(takePlugin->Events.begin(), takePlugin->Events.end(), [](const auto& event) { return event.IsNoteOff(); }));
	EXPECT_EQ(1u, std::count_if(takePlugin->Events.begin(), takePlugin->Events.end(), [](const auto& event) { return event.MessageType()==0xb0u && event.data1==64u && event.data2==0u; }));
}

TEST(StationMidiInstrument, ZeroLatencyBypassChangesLiveWinnerAndRestoresTheChildRoute)
{
	auto station = MakeStation("live-bypass-fallback");
	auto stationPlugin = AddPlugin(station, L"bypass-parent.dll");
	auto take = MakeMidiTake("bypass-child");
	auto takePlugin = AddChildMidiPlugin(take);
	take->SetAllowedMidiChannels({1});
	station->SetAllowedMidiChannels({1});
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->ResolveLiveRack(0u));
	EXPECT_EQ(base::DEPTH_LOOPTAKE, station->ResolveLiveRack(0u)->Depth);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u)));
	RenderStationBlock(station, 0u);
	ASSERT_EQ(1u, takePlugin->Events.size());
	EXPECT_TRUE(stationPlugin->Events.empty());

	takePlugin->SetBypassed(true);
	station->RefreshRackLatency();
	ASSERT_TRUE(station->ResolveLiveRack(0u));
	EXPECT_EQ(base::DEPTH_STATION, station->ResolveLiveRack(0u)->Depth);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(128u, 0u, 61u, 100u)));
	RenderStationBlock(station, 128u);
	ASSERT_EQ(1u, stationPlugin->Events.size());
	EXPECT_EQ(61u, stationPlugin->Events.front().data1);

	takePlugin->SetBypassed(false);
	station->RefreshRackLatency();
	ASSERT_TRUE(station->ResolveLiveRack(0u));
	EXPECT_EQ(base::DEPTH_LOOPTAKE, station->ResolveLiveRack(0u)->Depth);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(256u, 0u, 62u, 100u)));
	RenderStationBlock(station, 256u);
	EXPECT_EQ(1u, std::count_if(takePlugin->Events.begin(), takePlugin->Events.end(),
		[](const auto& event) { return event.IsNoteOn() && event.data1 == 62u; }));
	ASSERT_EQ(2u, stationPlugin->Events.size());
	EXPECT_TRUE(stationPlugin->Events.back().IsNoteOff());
	EXPECT_EQ(61u, stationPlugin->Events.back().data1);
}

TEST(StationMidiInstrument, TransientRackWinnersRetireQueuedLiveInputWithoutChangingRecordedRoutes)
{
	using Delivery = midi::MidiDelivery;
	Delivery delivery;
	auto stationPlugin = std::make_shared<StationMidiInstrumentFakePlugin>();
	auto takePlugin = std::make_shared<StationMidiInstrumentFakePlugin>();
	auto loopPlugin = std::make_shared<StationMidiInstrumentFakePlugin>();
	const auto makeChain = [](const auto& plugin) {
		EXPECT_TRUE(plugin->Load(L"", 44100.f, 128u, 2u));
		auto chain = std::make_shared<vst::VstChain>();
		chain->AddPlugin(plugin);
		return chain;
	};
	const auto stationChain = makeChain(stationPlugin);
	const auto takeChain = makeChain(takePlugin);
	const auto loopChain = makeChain(loopPlugin);
	auto take = MakeMidiTake("transient-routing");
	const std::vector<std::shared_ptr<LoopTake>> takes{take};
	const std::array sources{Delivery::SourceGroup{take, {std::make_shared<midi::MidiLoop>()}, {}}};
	const std::array racks{
		Delivery::PreparedRack{takeChain, nullptr, nullptr, 2u, 1u, {}, "take-group", base::DEPTH_LOOPTAKE},
		Delivery::PreparedRack{loopChain, nullptr, nullptr, 2u, 1u, {}, "loop-group", base::DEPTH_LOOP}
	};
	Delivery::PreparedState initial;
	initial.Generation = 1u;
	ASSERT_TRUE(delivery.Prepare(initial, nullptr, stationChain, takes, 3u, {}, 2u, racks, sources));
	ASSERT_TRUE(initial.LiveRackIndices[0]);
	EXPECT_EQ("loop-group", initial.Racks[*initial.LiveRackIndices[0]].GroupId);
	ASSERT_TRUE(initial.LiveRackIndices[1]);
	EXPECT_EQ(stationChain, initial.Racks[*initial.LiveRackIndices[1]].Chain);
	ASSERT_EQ(1u, initial.MidiPlaybackRoutes.size());
	ASSERT_EQ(1u, initial.MidiPlaybackRoutes.front().size());
	EXPECT_EQ(stationPlugin, initial.MidiPlaybackRoutes.front().front()->Destination->Plugin);
	ASSERT_TRUE(delivery.TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(128u, 0u, 60u, 100u), &initial));
	ASSERT_TRUE(delivery.TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(128u, 1u, 62u, 100u), &initial));

	Delivery::PreparedState fallback;
	fallback.Generation = 2u;
	ASSERT_TRUE(delivery.Prepare(fallback, &initial, stationChain, takes, 3u, {}, 2u, std::span(racks).first(1u), sources));
	ASSERT_TRUE(fallback.LiveRackIndices[0]);
	EXPECT_EQ("take-group", fallback.Racks[*fallback.LiveRackIndices[0]].GroupId);
	ASSERT_TRUE(delivery.TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(128u, 0u, 61u, 100u), &fallback));
	const std::atomic<bool> removing{false};
	std::array<float, 128> left{}, right{};
	const std::array scratch{left.data(), right.data()};
	Delivery::BeginRetiredBlock(fallback, 128u, 128u);
	delivery.ProcessBlock(fallback, scratch, removing, 128u, 128u, false);
	ASSERT_EQ(1u, takePlugin->Events.size());
	EXPECT_EQ(61u, takePlugin->Events.front().data1);
	ASSERT_EQ(1u, stationPlugin->Events.size());
	EXPECT_EQ(62u, stationPlugin->Events.front().data1);
	EXPECT_TRUE(loopPlugin->Events.empty());

	Delivery::PreparedState stationFallback;
	stationFallback.Generation = 3u;
	ASSERT_TRUE(delivery.Prepare(stationFallback, &fallback, stationChain, takes, 3u, {}, 2u, {}, sources));
	ASSERT_TRUE(stationFallback.LiveRackIndices[0]);
	EXPECT_EQ(stationChain, stationFallback.Racks[*stationFallback.LiveRackIndices[0]].Chain);
	EXPECT_EQ(initial.MidiPlaybackRoutes.front().front(), stationFallback.MidiPlaybackRoutes.front().front());
}

TEST(StationMidiInstrument, LiveRackRevivalRetiresOldOwnersAndKeepsNewOwnersAfterSourceLoss)
{
	using Delivery = midi::MidiDelivery;
	Delivery delivery;
	auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
	ASSERT_TRUE(plugin->Load(L"", 44100.f, 128u, 2u));
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddPlugin(plugin);
	const std::array racks{Delivery::PreparedRack{chain, nullptr, nullptr, 2u, 1u, {}, "loop-group", base::DEPTH_LOOP}};
	const std::atomic<bool> removing{false};
	auto dispatch = [&](const Delivery::PreparedState& state, std::uint32_t start) {
		chain->BeginMidiBlock(start, 128u);
		delivery.ProcessBlock(state, {}, removing, 128u, start, false);
	};
	Delivery::PreparedState initial;
	initial.Generation = 1u;
	ASSERT_TRUE(delivery.Prepare(initial, nullptr, nullptr, {}, 0u, {}, 2u, racks));
	ASSERT_TRUE(delivery.TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), &initial));
	ASSERT_TRUE(delivery.TryEnqueueImmediateLiveMidi({0u, 0xb0u, 64u, 127u}, &initial));
	dispatch(initial, 0u);
	ASSERT_EQ(2u, plugin->Events.size());
	const auto lostNote = delivery.LiveNoteOnRevision(midi::MidiNote::NoteSlot(0u, 60u));
	const auto lostPedal = delivery.LiveSustainRevision(0u);

	Delivery::PreparedState removed, revived;
	removed.Generation = 2u;
	revived.Generation = 3u;
	ASSERT_TRUE(delivery.Prepare(removed, &initial, nullptr, {}, 0u, {}, 2u));
	ASSERT_TRUE(delivery.Prepare(revived, &removed, nullptr, {}, 0u, {}, 2u, racks));
	EXPECT_EQ(initial.MidiDestinations.front(), revived.MidiDestinations.front());
	ASSERT_TRUE(delivery.TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(132u, 0u, 60u, 110u), &revived));
	ASSERT_TRUE(delivery.TryEnqueueImmediateLiveMidi({132u, 0xb0u, 64u, 127u}, &revived));
	dispatch(revived, 128u);
	ASSERT_EQ(6u, plugin->Events.size());
	EXPECT_EQ(0u, plugin->Events[2].data2);
	EXPECT_TRUE(plugin->Events[3].IsNoteOff());
	EXPECT_TRUE(plugin->Events[4].IsNoteOn());
	EXPECT_EQ(127u, plugin->Events[5].data2);

	ASSERT_TRUE(delivery.TryEnqueueSourceLossRelease(MidiEvent::MakeNoteOff(256u, 0u, 60u), lostNote));
	ASSERT_TRUE(delivery.TryEnqueueSourceLossRelease({256u, 0xb0u, 64u, 0u}, lostPedal));
	dispatch(revived, 256u);
	EXPECT_EQ(6u, plugin->Events.size());
}

TEST(StationMidiInstrument, StationGroupsKeepInstrumentAudioAndGeneratedMidiInTheirOwnLanes)
{
	auto station = MakeStation("parallel-station-racks");
	auto chain = std::make_shared<vst::VstChain>();
	std::array<std::shared_ptr<StationMidiInstrumentFakePlugin>, 2> effects;
	std::array<midi::MidiChannelRoute, 16> routes{};
	for (auto index = 0u; index < effects.size(); ++index)
	{
		const auto id = "group-" + std::to_string(index);
		auto instrument = std::make_shared<StationMidiInstrumentFakePlugin>();
		instrument->SetStateId(id + "-instrument");
		instrument->RenderRole = vst::RenderRole::Instrument;
		instrument->EchoGeneratedMidi = true;
		instrument->SetMidiEnabled(true);
		instrument->ReplaceOutput = true;
		instrument->OutputValue = static_cast<float>(index + 1u) * 0.1f;
		ASSERT_TRUE(instrument->Load(L"", 44100.f, 128u, 2u));
		effects[index] = std::make_shared<StationMidiInstrumentFakePlugin>();
		ASSERT_TRUE(effects[index]->Load(L"", 44100.f, 128u, 2u));
		chain->AddSlot(instrument, id);
		chain->AddSlot(effects[index], id);
		routes[index].PluginIds = {instrument->StateId()};
	}
	ASSERT_TRUE(station->PublishTestRack(chain, routes, 7u));
	EXPECT_FALSE(station->AcceptsLiveMidiChannel(2u));
	for (auto index = 0u; index < effects.size(); ++index)
		ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, index, 60u + index, 100u)));
	const auto audio = RenderStationAudioBlock(station, 0u, 128u);
	EXPECT_TRUE(std::any_of(audio.begin(), audio.end(), [](float value) { return value > 0.0f; }));
	for (auto index = 0u; index < effects.size(); ++index)
	{
		EXPECT_EQ(1u, effects[index]->ProcessCalls);
		EXPECT_FLOAT_EQ(static_cast<float>(index + 1u) * 0.1f, effects[index]->ObservedInput);
		ASSERT_EQ(1u, effects[index]->Events.size());
		EXPECT_EQ(60u + index, effects[index]->Events.front().data1);
	}
}

TEST(StationMidiInstrument, UnrecordedChildRendersThroughStationAndCompensatesLiveLatency)
{
	auto station = MakeStation("transient-playback-compensation");
	auto legacyFx = std::make_shared<StationMidiInstrumentFakePlugin>();
	legacyFx->OutputValue = 0.5f;
	ASSERT_TRUE(legacyFx->Load(L"", 44100.f, 128u, 2u));
	auto legacy = std::make_shared<vst::VstChain>();
	legacy->AddSlot(legacyFx);
	auto instrument = std::make_shared<StationMidiInstrumentFakePlugin>();
	instrument->SetStateId("transient-keys");
	instrument->RenderRole = vst::RenderRole::Instrument;
	instrument->RenderMidiImpulses = true;
	instrument->LatencySamps = 8;
	instrument->RenderAudioDelay = true;
	ASSERT_TRUE(instrument->Load(L"", 44100.f, 128u, 2u));
	auto live = std::make_shared<vst::VstChain>();
	live->AddSlot(instrument, "transient-group");
	station->SetTestLiveRack(base::DEPTH_LOOP, "transient-group", 1u, live);
	ASSERT_TRUE(station->PublishTestRack(legacy, {}, 0u));
	const auto winner = station->ResolveLiveRack(0u);
	ASSERT_TRUE(winner);
	EXPECT_EQ(base::DEPTH_LOOP, winner->Depth);
	EXPECT_TRUE(winner->Transient);
	EXPECT_EQ(live, winner->Chain);
	ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(20u));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(8u, 0u, 60u, 100u)));
	const auto audio = RenderStationAudioBlock(station, 0u, 128u);
	ASSERT_EQ(128u, audio.size());
	EXPECT_EQ(audio.begin() + 28, std::find_if(audio.begin(), audio.end(), [](float value) { return value != 0.0f; }));
	EXPECT_EQ(1u, instrument->ProcessCalls);
	EXPECT_EQ(1u, legacyFx->ProcessCalls);
}

TEST(StationMidiInstrument, RecordedAndArmedChildAudioFeedsOneStationEffectWithoutChildMidi)
{
	auto station = MakeStation("shared-parent-effect");
	auto effect = AddPlugin(station, L"parent-effect.dll");
	station->SetAllowedMidiChannels({1, 2, 3});
	for (auto channel : {0u, 1u})
	{
		auto take = MakeMidiTake("recorded-child-" + std::to_string(channel));
		take->Record({}, station->Name(), {channel}, {"Keys"});
		take->Play(0u, 128u, 0u);
		const auto note = MidiEvent::MakeNoteOn(16u + channel * 16u, channel, 60u + channel, 100u);
		take->GetMidiLoops().at(0)->ReplaceRecordedEvents(&note, 1u, 128u);
		auto instrument = AddChildMidiPlugin(take);
		instrument->RenderRole = vst::RenderRole::Instrument;
		instrument->RenderMidiImpulses = true;
		take->SetAllowedMidiChannels({static_cast<int>(channel + 1u)});
		station->AddTake(take);
	}
	auto armed = std::make_shared<StationMidiInstrumentFakePlugin>();
	armed->SetStateId("armed-child-instrument");
	armed->RenderRole = vst::RenderRole::Instrument;
	armed->RenderMidiImpulses = true;
	ASSERT_TRUE(armed->Load(L"", 44100.f, 128u, 2u));
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(armed, "armed-child");
	station->SetTestLiveRack(base::DEPTH_LOOP, "armed-child", 3u, chain);
	station->CommitChanges();

	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(48u, 2u, 62u, 100u)));
	const auto audible = RenderStationAudioBlock(station, 0u, 128u);
	for (auto offset : {16u, 32u, 48u})
		EXPECT_GT(audible.at(offset), 0.0f) << "sample " << offset;

	effect->ReplaceOutput = true;
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(176u, 2u, 63u, 100u)));
	const auto silenced = RenderStationAudioBlock(station, 128u, 128u);
	EXPECT_TRUE(std::all_of(silenced.begin(), silenced.end(), [](float value) { return value == 0.0f; }));
	EXPECT_EQ(2u, effect->ProcessCalls);
	EXPECT_TRUE(effect->Events.empty());
	ASSERT_EQ(2u, armed->ProcessedEvents.size());
}

TEST(StationMidiInstrument, ChildCablesRejectStaleGesturesAndUnknownSavedIdentityStaysSilent)
{
	auto station = MakeStation("child-cables");
	auto take = MakeMidiTake("child-cable-take");
	auto a = AddChildMidiPlugin(take), b = AddChildMidiPlugin(take);
	station->AddTake(take); station->CommitChanges();
	take->SetAllowedMidiChannels({});
	auto routes = take->MidiChannelRoutes(); routes[0].PluginIds = {a->StateId()};
	const auto revision = take->RackRevision();
	ASSERT_TRUE(take->SetMidiChannelRoutes(routes, revision));
	EXPECT_EQ((std::vector<int>{1}), take->AllowedMidiChannels());
	EXPECT_FALSE(take->SetMidiChannelRoutes({}, revision));
	station->CommitChanges();
	station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u)); RenderStationBlock(station, 0u);
	EXPECT_EQ(1u, a->Events.size()); EXPECT_TRUE(b->Events.empty());
	routes = take->MidiChannelRoutes(); routes[0].PluginIds = {"missing-child-destination"};
	ASSERT_TRUE(take->RestoreMidiRouting({1}, routes)); station->CommitChanges();
	station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(128u, 0u, 61u, 100u)); RenderStationBlock(station, 128u);
	EXPECT_EQ(1u, std::count_if(a->Events.begin(), a->Events.end(), [](const auto& event) { return event.IsNoteOn(); }));
	EXPECT_TRUE(b->Events.empty());
	take->SetAllowedMidiChannels({}); take->SetAllowedMidiChannels({1}); station->CommitChanges();
	station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(256u, 0u, 62u, 100u)); RenderStationBlock(station, 256u);
	EXPECT_TRUE(std::any_of(b->Events.begin(), b->Events.end(), [](const auto& event) { return event.IsNoteOn() && event.data1==62u; }));
}

TEST(StationMidiInstrument, AcceptedSourceMembershipDoesNotBorrowNewerTakeSnapshots)
{
	auto station = MakeStation("pinned-midi-sources");
	auto take = MakeMidiTake("pinned-midi-take");
	RecordChildChannels(take, station->Name(), false); take->SetAllowedMidiChannels({1});
	auto plugin = AddChildMidiPlugin(take);
	station->AddTake(take); station->CommitChanges();
	std::vector<decltype(take->HoldMidiSources())> sourceLeases;
	std::vector<decltype(take->HoldAudioState())> audioLeases;
	for (auto i=0u;i<8u;++i) { sourceLeases.push_back(take->HoldMidiSources()); audioLeases.push_back(take->HoldAudioState()); }
	RenderStationBlock(station, 0u);
	ASSERT_EQ(1u, plugin->Events.size());
	EXPECT_EQ(60u, plugin->Events.front().data1);
	EXPECT_EQ(1u, plugin->BeginCalls); EXPECT_EQ(1u, plugin->ProcessCalls);
}

TEST(StationMidiInstrument, BorrowFailureDropsAllStaleAttacksAcrossBoundedIngressDrains)
{
	auto station = MakeStation("borrow-recovery-pressure");
	auto take = MakeMidiTake("borrow-pressure-take");
	auto plugin = AddChildMidiPlugin(take);
	station->AddTake(take); station->CommitChanges();
	station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u,0u,60u,100u)); RenderStationBlock(station,0u);
	std::vector<decltype(station->HoldAudioState())> leases;
	for (auto i=0u;i<8u;++i) leases.push_back(station->HoldAudioState());
	for (auto i=0u;i<150u;++i) ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(128u,0u,61u,100u)));
	RenderStationBlock(station,128u); RenderStationBlock(station,256u);
	EXPECT_EQ(1u,plugin->Events.size()); leases.clear();
	for (auto block=384u;block<1024u;block+=128u) RenderStationBlock(station,block);
	EXPECT_EQ(0u,std::count_if(plugin->Events.begin(),plugin->Events.end(),[](const auto& event){return event.IsNoteOn()&&event.data1==61u;}));
	EXPECT_TRUE(std::any_of(plugin->Events.begin(),plugin->Events.end(),[](const auto& event){return event.IsNoteOff()&&event.data1==60u;}));
	station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(1024u,0u,62u,100u)); RenderStationBlock(station,1024u);
	EXPECT_TRUE(std::any_of(plugin->Events.begin(),plugin->Events.end(),[](const auto& event){return event.IsNoteOn()&&event.data1==62u;}));
}

TEST(StationMidiInstrument, RecordedRackPrecedenceIsPerSourceAndChannel)
{
	auto station = MakeStation("source-fanout"); station->SetAllowedMidiChannels({1, 2, 3});
	auto stationPlugin = AddPlugin(station, L"source-fanout-station.dll");
	auto stationPeer = AddPlugin(station, L"source-fanout-wildcard.dll");
	ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{stationPlugin->StateId()}}, station->RackRevision()));
	auto a = MakeMidiTake("fanout-A"), b = MakeMidiTake("fanout-B");
	for (const auto& take : {a,b})
	{
		take->Record({0u}, station->Name(), {0u, 1u, 2u}, {"Keys"}); take->CommitChanges();
		const auto note = take == a ? 60u : 72u;
		for (auto channel = 0u; channel < 3u; ++channel)
			ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u, channel, note + channel, 100u), "Keys", 0u));
		take->Play(0u,1024u,0u); take->SetAllowedMidiChannels({1, 3});
		take->GetLoops().front()->SetAllowedMidiChannels({1});
	}
	auto takeA = AddChildMidiPlugin(a), takeB = AddChildMidiPlugin(b);
	auto leafA = AddChildMidiPlugin(a->GetLoops().front()), leafB = AddChildMidiPlugin(b->GetLoops().front());
	auto leafBPeer = AddChildMidiPlugin(b->GetLoops().front());
	leafB->MaxAcceptedPerBlock = 0u;
	station->AddTake(a); station->AddTake(b); station->CommitChanges();
	RenderStationBlock(station,0u);
	for (const auto& plugin : {stationPlugin, stationPeer})
	{
		ASSERT_EQ(2u, plugin->Events.size());
		EXPECT_EQ(1u, plugin->Events[0].Channel()); EXPECT_EQ(61u, plugin->Events[0].data1);
		EXPECT_EQ(1u, plugin->Events[1].Channel()); EXPECT_EQ(73u, plugin->Events[1].data1);
	}
	ASSERT_EQ(1u,takeA->Events.size()); EXPECT_EQ(62u,takeA->Events.front().data1);
	ASSERT_EQ(1u,leafA->Events.size()); EXPECT_EQ(60u,leafA->Events.front().data1);
	ASSERT_EQ(1u,takeB->Events.size()); EXPECT_EQ(74u,takeB->Events.front().data1);
	ASSERT_EQ(1u,leafBPeer->Events.size()); EXPECT_EQ(72u,leafBPeer->Events.front().data1);
	EXPECT_TRUE(leafB->Events.empty());
	leafB->MaxAcceptedPerBlock = 64u; RenderStationBlock(station,128u);
	EXPECT_EQ(2u,stationPlugin->Events.size()); EXPECT_EQ(2u,stationPeer->Events.size());
	EXPECT_EQ(1u,takeA->Events.size()); EXPECT_EQ(1u,takeB->Events.size());
	EXPECT_EQ(1u,leafA->Events.size()); EXPECT_EQ(1u,leafBPeer->Events.size()); EXPECT_TRUE(leafB->Events.empty());
}

TEST(StationMidiInstrument, RecordedWinnerRoundTripRetiresOnlyTheChangedChannelAcrossSkippedPublications)
{
	auto station = MakeStation("skipped-recorded-route");
	auto parent = AddPlugin(station, L"recorded-parent.dll");
	station->SetAllowedMidiChannels({1, 2});
	auto take = MakeMidiTake("skipped-recorded-route-take");
	RecordChildChannels(take, station->Name(), false);
	auto child = AddChildMidiPlugin(take);
	take->SetAllowedMidiChannels({});
	station->AddTake(take);
	station->CommitChanges();
	RenderStationBlock(station, 0u);
	ASSERT_EQ(2u, parent->Events.size());
	EXPECT_TRUE(parent->Events[0].IsNoteOn());
	EXPECT_TRUE(parent->Events[1].IsNoteOn());

	take->SetAllowedMidiChannels({1});
	station->CommitChanges();
	take->SetAllowedMidiChannels({});
	station->CommitChanges();
	RenderStationBlock(station, 128u);

	ASSERT_EQ(3u, parent->Events.size());
	EXPECT_TRUE(parent->Events.back().IsNoteOff());
	EXPECT_EQ(0u, parent->Events.back().Channel());
	EXPECT_EQ(60u, parent->Events.back().data1);
	EXPECT_TRUE(child->Events.empty());
}

TEST(StationMidiInstrument, RecordedNoneResumeNoneRetainsDestinationReleaseLifecycle)
{
	auto station = MakeStation("recorded-none-cycle"); station->SetAllowedMidiChannels({});
	auto take = MakeMidiTake("recorded-none-take");
	take->Record({},station->Name(),{0u},{"Keys"});
	take->EndMultiWrite(1024u,true,base::Audible::AUDIOSOURCE_ADC);
	for (const auto& event : {MidiEvent::MakeNoteOn(0u,0u,60u,100u), MidiEvent{8u,0xb0u,64u,127u},
		MidiEvent::MakeNoteOff(300u,0u,60u), MidiEvent{310u,0xb0u,64u,0u},
		MidiEvent::MakeNoteOn(512u,0u,62u,100u), MidiEvent{520u,0xb0u,64u,127u}})
		ASSERT_TRUE(take->RecordMidiEvent(event,"Keys",1024u));
	take->Play(0u,1024u,0u); take->SetAllowedMidiChannels({1});
	auto plugin = AddChildMidiPlugin(take);
	station->AddTake(take); station->CommitChanges();
	RenderStationBlock(station,0u);
	plugin->MaxAcceptedPerBlock=0u; take->SetAllowedMidiChannels({}); station->CommitChanges(); RenderStationBlock(station,128u);
	plugin->MaxAcceptedPerBlock=64u; RenderStationBlock(station,256u);
	take->SetAllowedMidiChannels({1}); station->CommitChanges(); RenderStationBlock(station,384u); RenderStationBlock(station,512u);
	plugin->MaxAcceptedPerBlock=0u; take->SetAllowedMidiChannels({}); station->CommitChanges(); RenderStationBlock(station,640u);
	plugin->MaxAcceptedPerBlock=64u; RenderStationBlock(station,768u); RenderStationBlock(station,896u);
	EXPECT_EQ(2u,std::count_if(plugin->Events.begin(),plugin->Events.end(),[](const auto& event){return event.IsNoteOn();}));
	EXPECT_EQ(2u,std::count_if(plugin->Events.begin(),plugin->Events.end(),[](const auto& event){return event.IsNoteOff();}));
	EXPECT_EQ(2u,std::count_if(plugin->Events.begin(),plugin->Events.end(),[](const auto& event){return event.MessageType()==0xb0u&&event.data1==64u&&event.data2==0u;}));
}

#ifdef _DEBUG
class ChildMidiAllocationProbe
{
public:
	ChildMidiAllocationProbe()
	{
		Allocations=0u; Frees=0u;
		Previous.store(_CrtSetAllocHook(&Hook),std::memory_order_release);
		Armed=true;
	}
	~ChildMidiAllocationProbe() { Armed=false; _CrtSetAllocHook(Previous.load(std::memory_order_acquire)); }
	static thread_local std::size_t Allocations, Frees;
private:
	static thread_local bool Armed;
	static std::atomic<_CRT_ALLOC_HOOK> Previous;
	static int Hook(int type,void* data,std::size_t size,int block,long request,const unsigned char* file,int line)
	{
		if(Armed) { if(type==_HOOK_ALLOC||type==_HOOK_REALLOC) ++Allocations; if(type==_HOOK_FREE) ++Frees; }
		const auto previous=Previous.load(std::memory_order_acquire);
		return previous?previous(type,data,size,block,request,file,line):TRUE;
	}
};
thread_local bool ChildMidiAllocationProbe::Armed=false;
thread_local std::size_t ChildMidiAllocationProbe::Allocations=0u;
thread_local std::size_t ChildMidiAllocationProbe::Frees=0u;
std::atomic<_CRT_ALLOC_HOOK> ChildMidiAllocationProbe::Previous{nullptr};

TEST(StationMidiInstrument, OccupiedChildDeliveryAndRetirementDoNotAllocateOrDestroyOwnershipOnCallback)
{
	auto station=MakeStation("allocation-child-routing"); auto take=MakeMidiTake("allocation-child-take");
	RecordChildChannels(take,station->Name(),true);
	auto parent=AddPlugin(station,L"allocation-parent.dll"), child=AddChildMidiPlugin(take), leaf=AddChildMidiPlugin(take->GetLoops().front());
	take->SetAllowedMidiChannels({1, 2});
	take->GetLoops().front()->SetAllowedMidiChannels({1});
	station->AddTake(take); station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(160u));
	for(const auto& plugin:{parent,child,leaf})
	{
		plugin->Events.reserve(4096u); plugin->BlockEvents.reserve(1024u);
		plugin->ProcessedEvents.reserve(4096u); plugin->RealtimeFlags.reserve(4096u);
	}
	auto sink=std::make_shared<StationMidiInstrumentCaptureMultiSink>(2u,128u);
	station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u,1u,72u,100u));
	station->TryEnqueueImmediateLiveMidi({1u,0xb1u,64u,127u});
	std::size_t allocations=0u,frees=0u;
	{
		ChildMidiAllocationProbe probe;
		for(auto block:{0u,128u}) { station->Zero(128u,base::Audible::AUDIOSOURCE_LOOPS); station->WriteBlock(sink,nullptr,0,128u,block); station->EndMultiPlay(128u); }
		allocations=ChildMidiAllocationProbe::Allocations; frees=ChildMidiAllocationProbe::Frees;
	}
	EXPECT_EQ(0u,allocations); EXPECT_EQ(0u,frees);
	child->MaxAcceptedPerBlock=0u; take->SetAllowedMidiChannels({}); station->CommitChanges();
	{
		ChildMidiAllocationProbe probe;
		station->Zero(128u,base::Audible::AUDIOSOURCE_LOOPS); station->WriteBlock(sink,nullptr,0,128u,256u); station->EndMultiPlay(128u);
		allocations=ChildMidiAllocationProbe::Allocations; frees=ChildMidiAllocationProbe::Frees;
	}
	EXPECT_EQ(0u,allocations); EXPECT_EQ(0u,frees);
	child->MaxAcceptedPerBlock=64u;
	{
		ChildMidiAllocationProbe probe;
		station->Zero(128u,base::Audible::AUDIOSOURCE_LOOPS); station->WriteBlock(sink,nullptr,0,128u,384u); station->EndMultiPlay(128u);
		allocations=ChildMidiAllocationProbe::Allocations; frees=ChildMidiAllocationProbe::Frees;
	}
	EXPECT_EQ(0u,allocations); EXPECT_EQ(0u,frees);
	EXPECT_TRUE(std::any_of(child->Events.begin(),child->Events.end(),[](const auto& event){return event.IsNoteOff();}));
	EXPECT_FALSE(parent->Events.empty()); EXPECT_FALSE(leaf->Events.empty());
}
#endif

TEST(StationMidiInstrument, PureMidiOutputBusWidthAndLevelsAreIndependentOfCaptureStreamCount)
{
	auto station=MakeStation("four-channel-midi-bus"); station->SetNumBusChannels(4u); station->CommitChanges();
	auto take=MakeMidiTake("four-channel-midi-take");
	ASSERT_TRUE(take->RestoreMixerLevels(1.0,{0.25,0.5,0.75,1.0}));
	EXPECT_EQ((std::vector<double>{0.25,0.5,0.75,1.0}),take->BusLevelsForExport());
	auto plugin=AddChildMidiPlugin(take); EXPECT_EQ(4u,plugin->HostedChannels);
	plugin->RenderRole=vst::RenderRole::Instrument; plugin->ReplaceOutput=true; plugin->OutputValue=0.25f;
	station->AddTake(take); station->CommitChanges();
	const auto output=RenderStationAudioBlock(station,0u,128u);
	EXPECT_TRUE(std::any_of(output.begin(),output.end(),[](float value){return value!=0.0f;}));
	EXPECT_TRUE(take->GetLoops().empty()); EXPECT_EQ(1u,plugin->ProcessCalls);
	station->SetNumBusChannels(2u); station->CommitChanges();
	EXPECT_EQ(2u,take->BusLevelsForExport().size());
	const auto shrunk=RenderStationAudioBlock(station,128u,128u);
	EXPECT_TRUE(std::any_of(shrunk.begin(),shrunk.end(),[](float value){return value!=0.0f;}));
	EXPECT_TRUE(plugin->LastBlockProcessed); EXPECT_EQ(2u,plugin->ProcessCalls);
}

TEST(StationMidiInstrument, PendingChildChainDoesNotChangeAcceptedMaterialCompensation)
{
	auto station=MakeStation("accepted-child-latency");
	auto take=MakeMidiTake("accepted-latency-take");
	take->Record({0u},station->Name()); take->CommitChanges(); take->Play(0u,1024u,0u);
	station->AddTake(take); station->CommitChanges();
	auto plugin=AddChildMidiPlugin(take); plugin->LatencySamps=64;
	// Child chain is newer, but the Station has not accepted its delivery/render publication.
	EXPECT_EQ(64u,take->RecordedPlaybackLatencySamps());
	EXPECT_EQ(0u,station->RecordedPlaybackLatencySamps());
	EXPECT_TRUE(station->CanConfigureRecordedPlaybackCompensation(0u));
	EXPECT_TRUE(station->ConfigureRecordedPlaybackCompensation(0u));
	station->CommitChanges();
	EXPECT_EQ(64u,station->RecordedPlaybackLatencySamps());
	EXPECT_TRUE(station->ConfigureRecordedPlaybackCompensation(64u));
}

TEST(StationMidiInstrument, OneParentCommitPublishesCompletedChildAudioChainAndMidiSources)
{
	auto station=MakeStation("single-commit-child"); auto take=MakeMidiTake("single-commit-take");
	station->AddTake(take);
	take->Record({0u},station->Name(),{0u},{"Keys"});
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0u,0u,60u,100u),"Keys",0u));
	take->Play(0u,1024u,0u);
	auto plugin=std::make_shared<StationMidiInstrumentFakePlugin>();
	plugin->RenderRole=vst::RenderRole::Instrument; plugin->RenderMidiImpulses=true;
	JobAction job; job.JobActionType=JobAction::JOB_LOADVST; job.VstPath=L"single-commit-child.dll"; job.PreInitPlugin=plugin;
	take->OnAction(job); // Staged child chain and audio membership are still uncommitted.
	station->CommitChanges();
	const auto output=RenderStationAudioBlock(station,0u,128u);
	ASSERT_EQ(1u,plugin->Events.size()); EXPECT_EQ(60u,plugin->Events.front().data1);
	EXPECT_EQ(1u,plugin->BeginCalls); EXPECT_EQ(1u,plugin->ProcessCalls);
	EXPECT_TRUE(std::any_of(output.begin(),output.end(),[](float value){return value!=0.0f;}));
}

TEST(StationMidiInstrument, RetiredBindingAdmissionIsBoundedAndRejectsBeforeCancellingAcceptedRoutes)
{
	midi::MidiDelivery delivery;
	auto take=MakeMidiTake("retained-binding-budget");
	auto first=std::make_shared<midi::MidiLoop>(), second=std::make_shared<midi::MidiLoop>();
	auto plugin=std::make_shared<StationMidiInstrumentFakePlugin>();
	ASSERT_TRUE(plugin->Load(L"",44100.f,128u,2u));
	auto chain=std::make_shared<vst::VstChain>(); chain->AddSlot(plugin);
	std::vector<std::shared_ptr<LoopTake>> takes{take};
	std::array<midi::MidiChannelRoute,16> routes{};
	std::array<midi::MidiDelivery::SourceGroup,1> sources;
	sources[0].Take=take; sources[0].Audio=take->PrepareRenderState()->Audio;
	std::unique_ptr<midi::MidiDelivery::PreparedState> accepted;
	for (std::size_t replacement=0u;replacement<midi::MidiDelivery::MaxRetainedBindings;++replacement)
	{
		sources[0].Sources={replacement%2u?second:first};
		auto candidate=std::make_unique<midi::MidiDelivery::PreparedState>();
		ASSERT_TRUE(delivery.Prepare(*candidate,accepted.get(),chain,takes,0xffffu,routes,2u,{},sources));
		accepted=std::move(candidate);
		delivery.Collect(); // Unacknowledged synthetic releases retain their existing strong pin.
	}
	const auto binding=accepted->MidiPlaybackRoutes.front().front();
	ASSERT_TRUE(binding->RoutingActive.load()); ASSERT_FALSE(binding->ReleaseQueued);
	sources[0].Sources={first};
	midi::MidiDelivery::PreparedState rejected;
	EXPECT_FALSE(delivery.Prepare(rejected,accepted.get(),chain,takes,0xffffu,routes,2u,{},sources));
	EXPECT_TRUE(binding->RoutingActive.load()); EXPECT_FALSE(binding->ReleaseQueued);
	// Re-publishing the accepted identity needs no new binding and still fits at
	// the cap. Rejection cannot force the surviving processor into retirement.
	sources[0].Sources={second};
	midi::MidiDelivery::PreparedState same;
	ASSERT_TRUE(delivery.Prepare(same,accepted.get(),chain,takes,0xffffu,routes,2u,{},sources));
	EXPECT_EQ(binding,same.MidiPlaybackRoutes.front().front());
	EXPECT_TRUE(same.RetiredMidiDestinations.empty());
	RecordProperty("preparedDestinationBytes",static_cast<int>(sizeof(midi::MidiDelivery::MidiDestination)));
	RecordProperty("preparedBindingBytes",static_cast<int>(sizeof(midi::MidiDelivery::MidiPlaybackBinding)));
	delivery.ClearAfterReadersStopped();
}

TEST(StationMidiInstrument, AcceptedChildChainsRemainPolledWhileReplacementsAwaitParentPublication)
{
	auto station=MakeStation("accepted-child-polling"); auto take=MakeMidiTake("accepted-polling-take");
	take->Record({0u},station->Name()); take->CommitChanges();
	auto leaf=take->GetLoops().front();
	auto oldTake=AddChildMidiPlugin(take), oldLeaf=AddChildMidiPlugin(leaf);
	station->AddTake(take); station->CommitChanges();
	JobAction unload; unload.JobActionType=JobAction::JOB_UNLOADVST;
	unload.VstIdentity=oldTake->StateId(); take->OnAction(unload); take->CommitChanges();
	unload.VstIdentity=oldLeaf->StateId(); leaf->OnAction(unload); leaf->CommitChanges();
	auto newTake=AddChildMidiPlugin(take), newLeaf=AddChildMidiPlugin(leaf);
	for (const auto& plugin:{oldTake,oldLeaf,newTake,newLeaf}) plugin->PollCalls=0u;
	station->PollPlaybackPluginChanges();
	EXPECT_EQ(1u,oldTake->PollCalls); EXPECT_EQ(1u,oldLeaf->PollCalls);
	EXPECT_EQ(0u,newTake->PollCalls); EXPECT_EQ(0u,newLeaf->PollCalls);
	station->CommitChanges();
	for (const auto& plugin:{oldTake,oldLeaf,newTake,newLeaf}) plugin->PollCalls=0u;
	station->PollPlaybackPluginChanges();
	EXPECT_EQ(0u,oldTake->PollCalls); EXPECT_EQ(0u,oldLeaf->PollCalls);
	EXPECT_EQ(1u,newTake->PollCalls); EXPECT_EQ(1u,newLeaf->PollCalls);
}

TEST(StationMidiInstrument, IrrelevantLiveFloodDoesNotConsumeCapacityOrDispatchBudget)
{
	auto station = MakeStation("admission-flood");
	auto plugin = AddPlugin(station, L"admission.dll");
	station->SetAllowedMidiChannels({1});
	for (auto i = 0u; i < 2048u; ++i)
		EXPECT_FALSE(station->TryEnqueueImmediateLiveMidi({0u, 0xb1u, 1u, 100u}));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u)));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi({0u, 0xb0u, 64u, 127u}));
	RenderStationBlock(station, 0u);
	ASSERT_EQ(2u, plugin->Events.size());
	EXPECT_TRUE(plugin->Events.front().IsNoteOn());
	station->SetAllowedMidiChannels({});
	for (auto i = 0u; i < 2048u; ++i)
		EXPECT_FALSE(station->TryEnqueueImmediateLiveMidi({128u, 0xb1u, 1u, 100u}));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOff(128u, 0u, 60u)));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi({128u, 0xb0u, 64u, 0u}));
	RenderStationBlock(station, 128u);
	EXPECT_TRUE(std::any_of(plugin->Events.begin(), plugin->Events.end(), [](const auto& e) { return e.IsNoteOff(); }));
	EXPECT_TRUE(std::any_of(plugin->Events.begin(), plugin->Events.end(), [](const auto& e) { return e.MessageType() == 0xb0u && e.data1 == 64u && e.data2 == 0u; }));
}

TEST(StationMidiInstrument, NewlyEnabledChildInputWaitsForAcceptedGraphAndUsesLatestPublication)
{
	for (const bool forceBorrowFailure : {false, true})
	{
		SCOPED_TRACE(forceBorrowFailure);
		auto station = MakeStation("admission-publication");
		station->SetAllowedMidiChannels({});
		auto take = MakeMidiTake("admission-child");
		auto plugin = AddChildMidiPlugin(take);
		take->SetAllowedMidiChannels({});
		station->AddTake(take); station->CommitChanges();
		auto old = station->HoldAudioState();
		ASSERT_TRUE(old);
		take->SetAllowedMidiChannels({2}); station->CommitChanges();
		// Exhaust leases to exercise conservative admission on a bounded read failure.
		std::vector<decltype(station->HoldAudioState())> leases;
		if (forceBorrowFailure)
			for (auto i = 0u; i < 7u; ++i) leases.push_back(station->HoldAudioState());
		ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 1u, 62u, 100u)));
		// Deterministically model publication while the callback holds its old lease.
		station->DeliverPrepared(*old, 0u);
		EXPECT_TRUE(plugin->Events.empty());
		leases.clear();
		ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 1u, 61u, 100u)));
		// Supersede the enabling publication before callback adoption.
		take->SetAllowedMidiChannels({2,3}); station->CommitChanges();
		RenderStationBlock(station, 128u);
		ASSERT_EQ(2u, plugin->Events.size());
		EXPECT_EQ(62u, plugin->Events.front().data1);
		EXPECT_EQ(61u, plugin->Events.back().data1);
		EXPECT_TRUE(plugin->Events.front().IsNoteOn());
	}
}

TEST(StationMidiInstrument, PureMidiWithoutLocalRackSkipsTakeMixingAndRackRemovalRestoresFastPath)
{
	auto station = MakeStation("midi-fast-path");
	auto stationPlugin = AddPlugin(station, L"station-instrument.dll");
	auto take = MakeMidiTake("midi-fast-path-take");
	RecordChildChannels(take, station->Name(), false);
	station->AddTake(take); station->CommitChanges();
	auto sink = std::make_shared<StationMidiInstrumentCaptureMultiSink>(2u, 128u);
	auto renderTake = [&] {
		sink->InputRequests = 0u;
		auto prepared = take->PrepareRenderState();
		take->WriteBlock(sink, nullptr, 0, 128u, nullptr, prepared.get());
		return sink->InputRequests;
	};
	EXPECT_EQ(0u, renderTake());
	RenderStationBlock(station, 0u);
	EXPECT_EQ(6u, stationPlugin->Events.size());
	for (auto start = 128u; start <= 1024u; start += 128u) RenderStationBlock(station, start);
	EXPECT_GE(std::count_if(stationPlugin->Events.begin(), stationPlugin->Events.end(), [](const auto& e) { return e.IsNoteOn(); }), 12);
	auto plugin = AddChildMidiPlugin(take);
	plugin->ReplaceOutput = true; plugin->OutputValue = 0.25f;
	station->CommitChanges();
	EXPECT_GT(renderTake(), 0u);
	EXPECT_GT(plugin->ProcessCalls, 0u);
	JobAction unload; unload.JobActionType = JobAction::JOB_UNLOADVST; unload.VstIdentity = plugin->StateId();
	take->OnAction(unload); take->CommitChanges(); station->CommitChanges();
	RenderStationBlock(station, 1152u);
	EXPECT_EQ(0u, renderTake());
}

TEST(StationMidiInstrument, AcceptedChildRecordingKeepsThePlayingProcessorAndRearmsFromStoreWhenAvailable)
{
	for (const auto [depth, store] : {std::pair{base::DEPTH_LOOPTAKE, false},
		std::pair{base::DEPTH_LOOPTAKE, true}, std::pair{base::DEPTH_LOOP, false}, std::pair{base::DEPTH_LOOP, true}})
	{
		SCOPED_TRACE(static_cast<int>(depth));
		SCOPED_TRACE(store);
		auto station = MakeStation("recording-rack-admission");
		auto monitor = std::make_shared<StationMidiInstrumentFakePlugin>();
		monitor->SetStateId("live-rack-instrument");
		monitor->RenderRole = vst::RenderRole::Instrument;
		monitor->RenderMidiImpulses = true;
		monitor->Patch = 20u;
		ASSERT_TRUE(monitor->Load(L"", 44100.f, 128u, 2u));
		auto live = std::make_shared<vst::VstChain>();
		live->AddSlot(monitor, "live-rack");
		auto statelessEffect = std::make_shared<StationMidiInstrumentFakePlugin>();
		statelessEffect->SetStateId("stateless-rack-effect");
		statelessEffect->MidiCapabilities = {};
		ASSERT_TRUE(statelessEffect->Load(L"", 44100.f, 128u, 2u));
		live->AddSlot(statelessEffect, "live-rack");
		station->SetTestLiveRack(depth, "live-rack", 4u, live, true);
		auto stored = station->LiveRacks().ActiveRackTemplate()->Configuration.Entries;
		if (store)
		{
			ASSERT_TRUE(vst::RackState::CaptureEntries(*live, stored, vst::RackState::StateCapture::RackCopy));
			ASSERT_TRUE(station->LiveRacks().SetRackTemplate(stored));
		}
		monitor->Patch = 60u;
		ASSERT_TRUE(station->PublishTestRack(nullptr, {}, 0u));
		ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(32u));

		const auto note = MidiEvent::MakeNoteOn(0u, 3u, 60u, 100u);
		const auto sustain = MidiEvent{1u, 0xb3u, 64u, 127u};
		station->ObservePhysicalMidiForRecording(note, "Keys B");
		station->ObservePhysicalMidiForRecording(sustain, "Keys B");
		ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(note));
		ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(sustain));
		const auto liveOutput = RenderStationAudioBlock(station, 0u, 128u);
		ASSERT_GT(*std::ranges::max_element(liveOutput), 0.0f);
		ASSERT_EQ(2u, monitor->Events.size());

		TriggerAction start;
		start.ActionType = TriggerAction::TRIGGER_REC_START;
		start.MidiSample = 128u;
		start.MidiInputDevices = {"Keys A", "Keys B"};
		start.CaptureMidiSource = TriggerAction::MidiCaptureSource{3u, 1u};
		const auto result = station->OnAction(start);
		ASSERT_TRUE(result.IsEaten);
		const auto take = std::dynamic_pointer_cast<LoopTake>(result.TriggerTargetTake.lock());
		ASSERT_TRUE(take);
		station->CommitChanges();
		EXPECT_TRUE(station->LiveRacks().TakeRackGroupJobs().empty());
		EXPECT_TRUE(station->LiveRacks().TakeAutomaticRackLoadResults().empty());
		ASSERT_TRUE(station->LiveRacks().ActiveRackTemplate());
		EXPECT_EQ(live, station->LiveRacks().ActiveRackTemplate()->Chain);
		EXPECT_FALSE(station->LiveRacks().EditActiveRackTemplate({}));
		// The playing rack remains reserved for the accepted destination.
		ASSERT_TRUE(station->LiveRacks().SetRackMode(io::JamFile::VstRackMode::SharedStation));

		auto stop = start;
		stop.ActionType = TriggerAction::TRIGGER_REC_END;
		stop.TargetId = take->Id();
		stop.MidiSample = 256u;
		stop.SampleCount = 128u;
		ASSERT_TRUE(station->OnAction(stop).IsEaten);
		EXPECT_TRUE(station->LiveRacks().TakeRackGroupJobs().empty());
		station->CompleteMidiIngressPump(256u + 4410u);
		station->CommitChanges();
		ASSERT_TRUE(take->HasCompletedTimingMaterial());
		const auto stream = take->ResolveCapturedMidiStream(3u, std::string("Keys B"));
		ASSERT_TRUE(stream);
		// Let playback pass its first seam before the job pump claims the rack.
		// This monitor-only pulse is still in the delay when ownership changes.
		ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(264u, 3u, 65u, 100u)));
		RenderStationBlock(station, 256u, 16u);
		EXPECT_EQ(16u, take->MidiPlayIndex());

		auto jobs = station->LiveRacks().TakeRackGroupJobs();
		ASSERT_EQ(1u, jobs.size());
		const auto stateRead = jobs.front();
		if (depth == base::DEPTH_LOOPTAKE)
		{
			ASSERT_TRUE(stateRead.VstRackLoad->CaptureOnly);
			EXPECT_EQ(live, stateRead.VstRackLoad->CaptureChain);
			{
				vst::IVstPlugin::PluginCallGuard callsInProgress(*monitor);
				ASSERT_TRUE(static_cast<bool>(callsInProgress));
				EXPECT_FALSE(stateRead.VstRackLoad->PrepareOnUiThread());
				station->OnAction(stateRead);
			}
			jobs = station->LiveRacks().TakeRackGroupJobs();
			ASSERT_EQ(1u, jobs.size());
			ASSERT_EQ(stateRead.VstRackLoad, jobs.front().VstRackLoad);
			ASSERT_TRUE(stateRead.VstRackLoad->PrepareOnUiThread());
			station->OnAction(stateRead);
			jobs = station->LiveRacks().TakeRackGroupJobs();
			ASSERT_EQ(1u, jobs.size());
		}
		auto& load = *jobs.front().VstRackLoad;
		const bool copiesOutgoing = depth == base::DEPTH_LOOP && !store;
		EXPECT_EQ(copiesOutgoing ? live : nullptr, load.CaptureChain);
		EXPECT_EQ(base::DEPTH_STATION, load.Depth);
		EXPECT_NE(4u, load.Configuration.Channel);
		EXPECT_FALSE(station->LiveRacks().ActiveRackTemplate());
		EXPECT_FALSE(station->ResolveLiveRack(3u));
		if (depth == base::DEPTH_LOOP)
		{
			ASSERT_EQ(1u, take->MidiStreamRacks().size());
			EXPECT_EQ(stream, take->MidiStreamRacks().front().Stream);
			EXPECT_EQ(live, take->MidiStreamRacks().front().Chain);
		}
		else
		{
			EXPECT_EQ(monitor, take->GetVstPlugin(0u));
			EXPECT_EQ(stream->Id(), take->CapturedMidiStreamId());
		}
		const auto receipt = station->LiveRacks().TakeAutomaticRackLoadResults();
		ASSERT_EQ(1u, receipt.size());
		EXPECT_EQ(load.Result, receipt.front());
		EXPECT_EQ(vst::RackGroupLoadResult::Status::Pending, load.Result->State);

		if (copiesOutgoing)
		{
			vst::IVstPlugin::PluginCallGuard callsInProgress(*monitor);
			ASSERT_TRUE(static_cast<bool>(callsInProgress));
			EXPECT_FALSE(load.PrepareOnUiThread());
			station->OnAction(jobs.front());
			EXPECT_EQ(vst::RackGroupLoadResult::Status::Pending, load.Result->State);
			jobs = station->LiveRacks().TakeRackGroupJobs();
			ASSERT_EQ(1u, jobs.size());
			ASSERT_EQ(&load, jobs.front().VstRackLoad.get());
		}
		auto clone = std::make_shared<StationMidiInstrumentFakePlugin>();
		clone->RenderRole = vst::RenderRole::Instrument;
		clone->Patch = 35u;
		clone->RenderMidiImpulses = true;
		auto clonedEffect = std::make_shared<StationMidiInstrumentFakePlugin>();
		clonedEffect->MidiCapabilities = {};
		load.Processors = {clone, clonedEffect};
		ASSERT_TRUE(load.PrepareOnUiThread());
		const std::uint8_t nextPatch = store ? 20u : 60u;
		const auto& copied = copiesOutgoing ? load.CapturedEntries : load.Configuration.Entries;
		EXPECT_EQ((std::vector<std::uint8_t>{nextPatch}), copied.front().DecodeState());
		EXPECT_TRUE(copied.back().State.empty());
		EXPECT_NE(monitor->StateId(), clone->StateId());
		station->OnAction(jobs.front());
		ASSERT_EQ(vst::RackGroupLoadResult::Status::Ready, load.Result->State);
		ASSERT_TRUE(station->LiveRacks().ActiveRackTemplate());
		EXPECT_EQ(clone, station->LiveRacks().ActiveRackTemplate()->Chain->GetPlugin(0u));
		EXPECT_EQ(clonedEffect, station->LiveRacks().ActiveRackTemplate()->Chain->GetPlugin(1u));
		EXPECT_EQ(nextPatch, clone->Patch);
		EXPECT_EQ(60u, monitor->Patch);
		EXPECT_EQ(0u, monitor->RestoreCalls);
		ASSERT_EQ(store, station->LiveRacks().RackTemplate().has_value());
		if (store) EXPECT_EQ(stored.front().State, station->LiveRacks().RackTemplate()->front().State);

		ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(
			MidiEvent::MakeNoteOn(274u, static_cast<std::uint8_t>(load.Result->Channel - 1u), 67u, 100u)));
		const auto processCalls = monitor->ProcessCalls;
		const auto output = RenderStationAudioBlock(station, 272u, 128u);
		EXPECT_EQ(processCalls + 1u, monitor->ProcessCalls);
		EXPECT_GT(output.at(24u), 0.0f);
		EXPECT_FLOAT_EQ(*std::ranges::max_element(liveOutput), *std::ranges::max_element(output));
		EXPECT_EQ(0.0f, output.at(23u));
		EXPECT_EQ(0.0f, output.at(25u));
		const auto& events = monitor->BlockEvents;
		const auto release = std::find_if(events.begin(), events.end(),
			[](const auto& event) { return event.IsNoteOff() && event.data1 == 60u; });
		const auto pedalUp = std::find_if(events.begin(), events.end(),
			[](const auto& event) { return event.status == 0xb3u && event.data1 == 64u && event.data2 == 0u; });
		EXPECT_NE(events.end(), release);
		EXPECT_NE(events.end(), pedalUp);
		const auto restart = std::find_if(events.begin(), events.end(),
			[](const auto& event) { return event.IsNoteOn() && event.data1 == 60u; });
		ASSERT_NE(events.end(), restart);
		EXPECT_LT(restart->sampleOffset, 384u);
		EXPECT_LT(release, restart);
		EXPECT_LT(pedalUp, restart);
		ASSERT_EQ(1u, clone->Events.size());
		EXPECT_EQ(67u, clone->Events.front().data1);
	}
}

TEST(StationMidiInstrument, CancelledChildCaptureDoesNotConsumeItsArmedRack)
{
	auto station = MakeStation("cancelled-capture-rack");
	auto monitor = std::make_shared<StationMidiInstrumentFakePlugin>();
	monitor->RenderRole = vst::RenderRole::Instrument;
	monitor->SetStateId("live-instrument");
	ASSERT_TRUE(monitor->Load(L"", 44100.f, 128u, 2u));
	auto live = std::make_shared<vst::VstChain>();
	live->AddSlot(monitor, "live");
	station->SetTestLiveRack(base::DEPTH_LOOP, "live", 4u, live, true);
	ASSERT_TRUE(station->PublishTestRack(nullptr, {}, 0u));
	TriggerAction start;
	start.ActionType = TriggerAction::TRIGGER_REC_START;
	start.MidiInputDevices = {"Keys"};
	start.CaptureMidiSource = TriggerAction::MidiCaptureSource{3u, 0u};
	const auto started = station->OnAction(start);
	ASSERT_TRUE(started.IsEaten);
	const auto take = std::dynamic_pointer_cast<LoopTake>(started.TriggerTargetTake.lock());
	ASSERT_TRUE(take);
	station->CommitChanges();
	EXPECT_FALSE(station->LiveRacks().EditActiveRackTemplate({}));
	auto ditch = start;
	ditch.ActionType = TriggerAction::TRIGGER_DITCH;
	ditch.TargetId = take->Id();
	ASSERT_TRUE(station->OnAction(ditch).IsEaten);
	station->CommitChanges();
	EXPECT_TRUE(station->LiveRacks().TakeRackGroupJobs().empty());
	EXPECT_TRUE(station->LiveRacks().TakeAutomaticRackLoadResults().empty());
	EXPECT_TRUE(take->MidiStreamRacks().empty());
	ASSERT_TRUE(station->ResolveLiveRack(3u));
	EXPECT_EQ(live, station->ResolveLiveRack(3u)->Chain);
	const auto edit = station->LiveRacks().EditActiveRackTemplate({});
	ASSERT_TRUE(edit);
	const auto jobs = station->LiveRacks().TakeRackGroupJobs();
	ASSERT_EQ(1u, jobs.size());
	station->OnAction(jobs.front());
	EXPECT_EQ(vst::RackGroupLoadResult::Status::Ready, edit->State);
	EXPECT_FALSE(station->ResolveLiveRack(3u));
}

TEST(StationMidiInstrument, PerformanceDitchRearmsTheOriginalPatchAfterPendingReadyOrFailedSuccessor)
{
	using Status = vst::RackGroupLoadResult::Status;
	for (const auto successorStatus : {Status::Pending, Status::Ready, Status::Failed})
	{
		SCOPED_TRACE(static_cast<int>(successorStatus));
		auto station = MakeStation("return-ditched-rack");
		const std::vector<std::shared_ptr<Station>> stations{station};
		std::mutex sceneMutex;
		struct Directory
		{
			std::filesystem::path Path;
			~Directory() { std::error_code ignored; std::filesystem::remove_all(Path, ignored); }
		} directory{TestPaths::FixtureDirectory() / utils::GetGuid()};
		ASSERT_TRUE(std::filesystem::create_directory(directory.Path));
		engine::Quantiser quantiser;
		const audio::AudioStreamParams stream{"test", 44100u, 2u, 128u, 0u, 0u, 0u, 2u};
		const auto save = [&] {
			return io::IoSessionExporter::ExportSessionVersionToDirectory(
				stations, {}, quantiser, io::JamFile::GlobalMidiQuantState::Off, 0.0, {}, stream,
				nullptr, sceneMutex, nullptr, directory.Path.wstring(), {}, {});
		};
		const auto expectSaveBlocked = [&] {
			EXPECT_TRUE(station->LiveRacks().HasPendingRackWorkForSave());
			EXPECT_FALSE(io::IoSessionExporter::CaptureVstStateOnUiThread(stations, sceneMutex));
			const auto blocked = save();
			EXPECT_FALSE(blocked.Success);
			EXPECT_NE(blocked.Error.find("VST rack changes"), std::string::npos);
			EXPECT_TRUE(std::filesystem::is_empty(directory.Path));
		};
		auto fx = AddPlugin(station, L"parent-fx.dll");
		fx->OutputValue = 0.5f;
		auto instrument = std::make_shared<StationMidiInstrumentFakePlugin>();
		instrument->SetStateId("original");
		instrument->RenderRole = vst::RenderRole::Instrument;
		instrument->RenderMidiImpulses = true;
		instrument->Patch = 60u;
		ASSERT_TRUE(instrument->Load(L"", 44100.f, 128u, 2u));
		auto chain = std::make_shared<vst::VstChain>();
		chain->AddSlot(instrument, "original-group");
		station->SetTestLiveRack(base::DEPTH_LOOPTAKE, "original-group", 4u, chain, true);
		ASSERT_TRUE(station->SetMidiChannelRoutes(station->MidiChannelRoutes(), station->RackRevision()));
		ASSERT_TRUE(station->ResolveLiveRack(3u));
		auto stored = station->LiveRacks().ActiveRackTemplate()->Configuration.Entries;
		stored.front().State = io::JamFile::VstEntry::EncodeState({20u});
		ASSERT_TRUE(station->LiveRacks().SetRackTemplate(stored));
		ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(32u));

		auto otherStation = MakeStation("other-rack-owner");
		auto other = std::make_shared<StationMidiInstrumentFakePlugin>();
		other->SetStateId("other-instrument");
		other->RenderRole = vst::RenderRole::Instrument;
		ASSERT_TRUE(other->Load(L"", 44100.f, 128u, 2u));
		auto otherChain = std::make_shared<vst::VstChain>();
		otherChain->AddSlot(other, "other-group");
		otherStation->SetTestLiveRack(base::DEPTH_LOOPTAKE, "other-group", 4u, otherChain, true);
		ASSERT_TRUE(otherStation->PublishTestRack(nullptr, {}, 0u));

		for (auto cycle = 0u; cycle < 3u; ++cycle)
		{
			SCOPED_TRACE(cycle);
			const auto older = cycle == 0u ? station->AddTake() : nullptr;
			const auto origin = cycle * 8192u;
			const auto press = MidiEvent::MakeNoteOn(origin, 3u, 60u, 100u);
			const auto sustain = MidiEvent{origin + 1u, 0xb3u, 64u, 127u};
			station->ObservePhysicalMidiForRecording(press, "Keys");
			station->ObservePhysicalMidiForRecording(sustain, "Keys");
			ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(press));
			ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(sustain));
			RenderStationBlock(station, origin);

			TriggerAction start;
			start.ActionType = TriggerAction::TRIGGER_REC_START;
			start.MidiSample = origin + 128u;
			start.MidiInputDevices = {"Keys"};
			start.CaptureMidiSource = TriggerAction::MidiCaptureSource{3u, 0u};
			const auto take = std::dynamic_pointer_cast<LoopTake>(station->OnAction(start).TriggerTargetTake.lock());
			ASSERT_TRUE(take);
			station->CommitChanges();
			auto stop = start;
			stop.ActionType = TriggerAction::TRIGGER_REC_END;
			stop.TargetId = take->Id();
			stop.SampleCount = 128u;
			stop.MidiSample = origin + 256u;
			ASSERT_TRUE(station->OnAction(stop).IsEaten);
			station->CompleteMidiIngressPump(origin + 256u + 4410u);
			station->CommitChanges();
			auto jobs = station->LiveRacks().TakeRackGroupJobs();
			ASSERT_EQ(1u, jobs.size());
			ASSERT_TRUE(jobs.front().VstRackLoad->CaptureOnly);
			ASSERT_TRUE(jobs.front().VstRackLoad->PrepareOnUiThread());
			station->OnAction(jobs.front());
			jobs = station->LiveRacks().TakeRackGroupJobs();
			ASSERT_EQ(1u, jobs.size());
			const auto successorJob = jobs.front();
			if (cycle == 0u) expectSaveBlocked();
			auto successor = std::make_shared<StationMidiInstrumentFakePlugin>();
			successor->RenderRole = successorStatus == Status::Failed ? vst::RenderRole::Unknown : vst::RenderRole::Instrument;
			successorJob.VstRackLoad->Processors = {successor};
			if (successorStatus != Status::Pending)
			{
				EXPECT_EQ(successorStatus == Status::Ready, successorJob.VstRackLoad->PrepareOnUiThread());
				station->OnAction(successorJob);
				ASSERT_EQ(successorStatus, successorJob.VstRackLoad->Result->State);
			}
			if (successorStatus == Status::Ready)
			{
				EXPECT_EQ(20u, successor->Patch);
				const auto group = station->LiveRacks().ActiveRackTemplate()->Configuration.Entries.front().GroupId;
				ASSERT_TRUE(station->LiveRacks().SetActiveRackTemplateChannel(group, station->LiveRacks().ActiveRackTemplateRevision(), 9u));
				successor->Patch = 90u;
			}
			ASSERT_EQ(instrument, take->GetVstPlugin(0u));
			EXPECT_EQ(cycle, instrument->RestoreCalls);
			RenderStationBlock(station, origin + 256u);
			instrument->Patch = 80u; // The captured processor has diverged during playback.

			auto ditch = stop;
			ditch.ActionType = TriggerAction::TRIGGER_DITCH;
			if (older)
			{
				auto ditchOlder = ditch;
				ditchOlder.TargetId = older->Id();
				ASSERT_TRUE(station->OnAction(ditchOlder).IsEaten);
				EXPECT_EQ(instrument, take->GetVstPlugin(0u));
			}
			if (cycle == 2u)
			{
				if (successorStatus == Status::Ready)
				{
					ASSERT_TRUE(station->SetMidiChannelRoute(3u, {{fx->StateId()}}, station->RackRevision()));
					ASSERT_TRUE(station->OnAction(ditch).IsEaten);
					ASSERT_TRUE(station->ResolveLiveRack(8u));
					EXPECT_EQ(successor, station->ResolveLiveRack(8u)->Chain->GetPlugin(0u));
					EXPECT_TRUE(std::ranges::any_of(station->LiveRacks().TakeAutomaticRackLoadResults(), [](const auto& result) {
						return result->Diagnostic.find("MIDI ch 4: the channel is occupied") != std::string::npos;
					}));
				}
				else if (successorStatus == Status::Pending)
				{
					ditch.IsSourceLossCancellation = true;
					ASSERT_TRUE(station->OnAction(ditch).IsEaten);
					ASSERT_TRUE(successorJob.VstRackLoad->PrepareOnUiThread());
					station->OnAction(successorJob);
					EXPECT_EQ(Status::Ready, successorJob.VstRackLoad->Result->State);
				}
				else
					EXPECT_TRUE(station->DitchTake(take));
				station->CommitChanges();
				EXPECT_TRUE(station->GetLoopTakes().empty());
				EXPECT_FALSE(station->LiveRacks().TemplateChannelReserved(3u));
				EXPECT_TRUE(station->LiveRacks().TakeRackGroupJobs().empty());
				break;
			}
			ASSERT_TRUE(station->OnAction(ditch).IsEaten);
			EXPECT_FALSE(take->GetVstPlugin(0u));
			EXPECT_TRUE(station->LiveRacks().TemplateChannelReserved(3u));
			if (cycle == 0u) expectSaveBlocked();
			EXPECT_TRUE(station->LiveRacks().TakeRackGroupJobs().empty());
			if (successorStatus == Status::Pending)
			{
				ASSERT_TRUE(successorJob.VstRackLoad->PrepareOnUiThread());
				station->OnAction(successorJob);
			}
			station->CommitChanges();
			RenderStationBlock(station, origin + 384u);
			station->AcknowledgeAudioBoundary();
			EXPECT_TRUE(std::ranges::any_of(instrument->Events,
				[](const auto& event) { return event.IsNoteOff() && event.Channel() == 3u; }));
			EXPECT_TRUE(std::ranges::any_of(instrument->Events,
				[](const auto& event) { return event.status == 0xb3u && event.data1 == 64u && event.data2 == 0u; }));
			jobs = station->LiveRacks().TakeRackGroupJobs();
			ASSERT_EQ(1u, jobs.size());
			EXPECT_EQ(chain, jobs.front().VstRackLoad->ReturnedChain);
			ASSERT_TRUE(jobs.front().VstRackLoad->PrepareOnUiThread());
			station->OnAction(jobs.front());

			ASSERT_TRUE(station->ResolveLiveRack(3u));
			EXPECT_EQ(chain, station->ResolveLiveRack(3u)->Chain);
			EXPECT_EQ(60u, instrument->Patch);
			EXPECT_EQ(cycle + 1u, instrument->RestoreCalls);
			EXPECT_TRUE(station->GetLoopTakes().empty());
			EXPECT_EQ(stored.front().State, station->LiveRacks().RackTemplate()->front().State);
			if (cycle == 0u)
			{
				EXPECT_FALSE(station->LiveRacks().HasPendingRackWorkForSave());
				const auto saved = save();
				ASSERT_TRUE(saved.Success) << saved.Error;
				std::ifstream manifest(saved.Path);
				std::stringstream contents;
				contents << manifest.rdbuf();
				const auto jam = io::JamFile::FromStream(std::move(contents));
				ASSERT_TRUE(jam);
				ASSERT_TRUE(jam->Stations.at(0).ActiveRack);
				const auto& active = *jam->Stations.at(0).ActiveRack;
				EXPECT_EQ(4u, active.Channel);
				ASSERT_EQ(1u, active.Entries.size());
				EXPECT_EQ("original-group", active.Entries.front().GroupId);
				EXPECT_EQ((std::vector<std::uint8_t>{60u}), active.Entries.front().DecodeState());
			}
			const auto calls = instrument->ProcessCalls;
			ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(origin + 512u, 3u, 65u, 100u)));
			const auto returned = RenderStationAudioBlock(station, origin + 512u, 128u);
			EXPECT_EQ(calls + 1u, instrument->ProcessCalls);
			EXPECT_GT(*std::ranges::max_element(returned), 0.0f);
			ASSERT_FALSE(instrument->BlockEvents.empty());
			EXPECT_EQ(65u, instrument->BlockEvents.back().data1);
			ASSERT_TRUE(otherStation->ResolveLiveRack(3u));
			EXPECT_EQ(otherChain, otherStation->ResolveLiveRack(3u)->Chain);
			EXPECT_EQ(0u, other->RestoreCalls);
		}
	}
}

TEST(StationMidiInstrument, TemplateChannelMigrationRetiresOldNotesPedalAndQueuedInput)
{
	auto station = MakeStation("template-midi-rewire");
	auto instrument = std::make_shared<StationMidiInstrumentFakePlugin>();
	instrument->SetStateId("instrument");
	instrument->RenderRole = vst::RenderRole::Instrument;
	ASSERT_TRUE(instrument->Load(L"", 44100.f, 128u, 2u));
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(instrument, "template");
	station->SetTestLiveRack(base::DEPTH_LOOPTAKE, "template", 4u, chain, true);
	ASSERT_TRUE(station->PublishTestRack(nullptr, {}, 0u));
	const auto revision = station->LiveRacks().ActiveRackTemplateRevision();
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(0u, 3u, 60u, 100u)));
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi({1u, 0xb3u, 64u, 127u}));
	RenderStationBlock(station, 0u);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(128u, 3u, 61u, 100u)));
	ASSERT_TRUE(station->LiveRacks().SetActiveRackTemplateChannel("template", revision, 7u));
	EXPECT_FALSE(station->LiveRacks().SetActiveRackTemplateChannel("template", revision, 8u));
	EXPECT_FALSE(station->ResolveLiveRack(3u));
	ASSERT_TRUE(station->ResolveLiveRack(6u));
	EXPECT_EQ(chain, station->ResolveLiveRack(6u)->Chain);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(129u, 6u, 62u, 100u)));
	RenderStationBlock(station, 128u);
	const auto& heard = instrument->BlockEvents;
	const auto newAttack = std::ranges::find_if(heard, [](const auto& event) { return event.IsNoteOn() && event.data1 == 62u; });
	ASSERT_NE(heard.end(), newAttack);
	EXPECT_NE(newAttack, std::find_if(heard.begin(), newAttack,
		[](const auto& event) { return event.IsNoteOff() && event.Channel() == 3u && event.data1 == 60u; }));
	EXPECT_NE(newAttack, std::find_if(heard.begin(), newAttack,
		[](const auto& event) { return event.status == 0xb3u && event.data1 == 64u && event.data2 == 0u; }));
	EXPECT_FALSE(std::ranges::any_of(heard, [](const auto& event) { return event.IsNoteOn() && event.data1 == 61u; }));
}

TEST(StationMidiInstrument, RawSharedChannelRecordingLeavesAnUnrelatedChildRackArmed)
{
	auto station = MakeStation("mixed-raw-recording-routes");
	auto shared = AddPlugin(station, L"shared.dll");
	shared->RenderRole = vst::RenderRole::Instrument;
	station->SetAllowedMidiChannels({});
	std::array<midi::MidiChannelRoute, 16> routes{};
	routes[0].PluginIds = {shared->StateId()};
	ASSERT_TRUE(station->SetMidiChannelRoutes(routes, station->RackRevision()));

	auto child = std::make_shared<StationMidiInstrumentFakePlugin>();
	child->RenderRole = vst::RenderRole::Instrument;
	child->SetStateId("child-instrument");
	ASSERT_TRUE(child->Load(L"", 44100.f, 128u, 2u));
	auto childRack = std::make_shared<vst::VstChain>();
	childRack->AddSlot(child, "child");
	station->SetTestLiveRack(base::DEPTH_LOOPTAKE, "child", 4u, childRack);
	ASSERT_TRUE(station->SetMidiChannelRoutes(routes, station->RackRevision()));

	station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "Keys");
	TriggerAction start;
	start.ActionType = TriggerAction::TRIGGER_REC_START;
	start.MidiSample = 128u;
	start.MidiInputDevices = {"Keys"};
	const auto started = station->OnAction(start);
	ASSERT_TRUE(started.IsEaten);
	const auto take = std::dynamic_pointer_cast<LoopTake>(started.TriggerTargetTake.lock());
	ASSERT_TRUE(take);
	station->CommitChanges();
	auto stop = start;
	stop.ActionType = TriggerAction::TRIGGER_REC_END;
	stop.TargetId = take->Id();
	stop.MidiSample = 256u;
	stop.SampleCount = 128u;
	ASSERT_TRUE(station->OnAction(stop).IsEaten);
	station->CompleteMidiIngressPump(256u + 4410u);
	station->CommitChanges();
	ASSERT_TRUE(take->HasCompletedTimingMaterial());
	EXPECT_TRUE(station->LiveRacks().TakeRackGroupJobs().empty());
	EXPECT_TRUE(station->LiveRacks().TakeAutomaticRackLoadResults().empty());
	EXPECT_FALSE(take->GetVstPlugin(0u));
	ASSERT_TRUE(station->ResolveLiveRack(3u));
	EXPECT_EQ(childRack, station->ResolveLiveRack(3u)->Chain);
	RenderStationBlock(station, 256u);
	EXPECT_TRUE(std::any_of(shared->Events.begin(), shared->Events.end(),
		[](const auto& event) { return event.IsNoteOn() && event.data1 == 60u; }));
	EXPECT_TRUE(child->Events.empty());
}

TEST(StationMidiInstrument, RearmFailureOrFullChannelGridKeepsTheAcceptedOriginalRack)
{
	for (const bool channelsFull : {false, true})
	{
		auto station = MakeStation("failed-capture-rearm");
		auto monitor = std::make_shared<StationMidiInstrumentFakePlugin>();
		monitor->RenderRole = vst::RenderRole::Instrument;
		monitor->SetStateId("live-instrument");
		ASSERT_TRUE(monitor->Load(L"", 44100.f, 128u, 2u));
		auto live = std::make_shared<vst::VstChain>();
		live->AddSlot(monitor, "live");
		station->SetTestLiveRack(base::DEPTH_LOOPTAKE, "live", 4u, live, true);
		if (channelsFull)
		{
			const auto shared = AddPlugin(station, L"shared.dll");
			std::array<midi::MidiChannelRoute, 16> routes{};
			for (unsigned int channel = 0u; channel < routes.size(); ++channel)
				if (channel != 3u) routes[channel].PluginIds = {shared->StateId()};
			ASSERT_TRUE(station->SetMidiChannelRoutes(routes, station->RackRevision()));
		}
		else ASSERT_TRUE(station->PublishTestRack(nullptr, {}, 0u));

		station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(0u, 3u, 60u, 100u), "Keys");
		TriggerAction start;
		start.ActionType = TriggerAction::TRIGGER_REC_START;
		start.MidiSample = 128u;
		start.MidiInputDevices = {"Keys"};
		start.CaptureMidiSource = TriggerAction::MidiCaptureSource{3u, 0u};
		const auto started = station->OnAction(start);
		ASSERT_TRUE(started.IsEaten);
		const auto take = std::dynamic_pointer_cast<LoopTake>(started.TriggerTargetTake.lock());
		ASSERT_TRUE(take);
		station->CommitChanges();

		auto stop = start;
		stop.ActionType = TriggerAction::TRIGGER_REC_END;
		stop.TargetId = take->Id();
		stop.MidiSample = 256u;
		stop.SampleCount = 128u;
		ASSERT_TRUE(station->OnAction(stop).IsEaten);
		station->CompleteMidiIngressPump(256u + 4410u);
		station->CommitChanges();
		ASSERT_TRUE(take->HasCompletedTimingMaterial());
		auto jobs = station->LiveRacks().TakeRackGroupJobs();
		ASSERT_EQ(1u, jobs.size());
		ASSERT_TRUE(jobs.front().VstRackLoad->CaptureOnly);
		ASSERT_TRUE(jobs.front().VstRackLoad->PrepareOnUiThread());
		station->OnAction(jobs.front());
		jobs = station->LiveRacks().TakeRackGroupJobs();
		ASSERT_EQ(1u, jobs.size());
		auto& load = *jobs.front().VstRackLoad;
		auto successor = std::make_shared<StationMidiInstrumentFakePlugin>();
		successor->RenderRole = channelsFull ? vst::RenderRole::Instrument : vst::RenderRole::Unknown;
		load.Processors = {successor};
		EXPECT_EQ(channelsFull, load.PrepareOnUiThread());
		station->OnAction(jobs.front());
		const auto receipt = station->LiveRacks().TakeAutomaticRackLoadResults();
		ASSERT_EQ(1u, receipt.size());
		using Status = vst::RackGroupLoadResult::Status;
		EXPECT_EQ(channelsFull ? Status::Ready : Status::Failed, receipt.front()->State);
		EXPECT_FALSE(receipt.front()->Diagnostic.empty());
		EXPECT_EQ(monitor, take->GetVstPlugin(0u));
		ASSERT_TRUE(station->LiveRacks().ActiveRackTemplate());
		EXPECT_EQ(channelsFull ? successor : nullptr, station->LiveRacks().ActiveRackTemplate()->Chain
			? station->LiveRacks().ActiveRackTemplate()->Chain->GetPlugin(0u) : nullptr);
		if (channelsFull)
		{
			EXPECT_EQ(0u, station->LiveRacks().ActiveRackTemplate()->Configuration.Channel);
			auto routes = station->MidiChannelRoutes();
			routes[4].PluginIds.clear();
			ASSERT_TRUE(station->SetMidiChannelRoutes(std::move(routes), station->RackRevision()));
			EXPECT_TRUE(station->LiveRacks().TakeRackGroupJobs().empty());
			EXPECT_EQ(5u, station->LiveRacks().ActiveRackTemplate()->Configuration.Channel);
		}
		EXPECT_FALSE(station->LiveRacks().CanRetryCapturedRacks(take));
		RenderStationBlock(station, 256u);
		EXPECT_TRUE(std::any_of(monitor->Events.begin(), monitor->Events.end(),
			[](const auto& event) { return event.IsNoteOn() && event.data1 == 60u; }));
	}
}

TEST(StationMidiInstrument, SharedCaptureKeepsItsOriginalRackWhenChildCaptureCopiesIt)
{
	auto station = MakeStation("shared-before-child");
	auto original = std::make_shared<StationMidiInstrumentFakePlugin>();
	original->RenderRole = vst::RenderRole::Instrument;
	original->SetStateId("shared-template-instrument");
	original->ReadState = [] { return std::vector<std::uint8_t>{42u}; };
	ASSERT_TRUE(original->Load(L"", 44100.f, 128u, 2u));
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(original, "shared-template");
	station->SetTestLiveRack(base::DEPTH_STATION, "shared-template", 4u, chain, true);
	auto stored = station->LiveRacks().ActiveRackTemplate()->Configuration.Entries;
	stored.front().State = io::JamFile::VstEntry::EncodeState({20u});
	ASSERT_TRUE(station->LiveRacks().SetRackTemplate(stored));
	ASSERT_TRUE(station->PublishTestRack(nullptr, {}, 0u));

	const auto record = [&](unsigned int sample, std::uint8_t pitch) -> std::shared_ptr<LoopTake> {
		station->ObservePhysicalMidiForRecording(MidiEvent::MakeNoteOn(sample - 1u, 3u, pitch, 100u), "Keys");
		TriggerAction trigger;
		trigger.ActionType = TriggerAction::TRIGGER_REC_START;
		trigger.MidiSample = sample;
		trigger.MidiInputDevices = {"Keys"};
		trigger.CaptureMidiSource = TriggerAction::MidiCaptureSource{3u, 0u};
		const auto started = station->OnAction(trigger);
		if (!started.IsEaten) return {};
		const auto take = std::dynamic_pointer_cast<LoopTake>(started.TriggerTargetTake.lock());
		if (!take) return {};
		station->CommitChanges();
		trigger.ActionType = TriggerAction::TRIGGER_REC_END;
		trigger.TargetId = take->Id();
		trigger.MidiSample = sample + 128u;
		trigger.SampleCount = 128u;
		if (!station->OnAction(trigger).IsEaten) return {};
		station->CompleteMidiIngressPump(sample + 128u + 4410u);
		station->CommitChanges();
		return take->HasCompletedTimingMaterial() ? take : nullptr;
	};

	const auto sharedTake = record(128u, 60u);
	ASSERT_TRUE(sharedTake);
	const auto sharedStream = sharedTake->ResolveCapturedMidiStream(3u, std::string("Keys"));
	ASSERT_TRUE(sharedStream);
	EXPECT_EQ("shared-template", station->SharedTemplateRoutes().at(sharedStream->Id()));
	EXPECT_TRUE(station->LiveRacks().TakeRackGroupJobs().empty());
	EXPECT_EQ(chain, station->LiveRacks().ActiveRackTemplate()->Chain);
	ASSERT_TRUE(station->LiveRacks().SetActiveRackTemplateChannel("shared-template", station->LiveRacks().ActiveRackTemplateRevision(), 7u));
	EXPECT_FALSE(station->ResolveLiveRack(3u));
	ASSERT_TRUE(station->ResolveLiveRack(6u));
	RenderStationBlock(station, 256u);
	EXPECT_TRUE(std::ranges::any_of(original->Events, [](const auto& event) {
		return event.IsNoteOn() && event.Channel() == 3u && event.data1 == 60u;
	}));
	ASSERT_TRUE(station->LiveRacks().SetActiveRackTemplateChannel("shared-template", station->LiveRacks().ActiveRackTemplateRevision(), 4u));

	ASSERT_TRUE(station->LiveRacks().SetRackMode(io::JamFile::VstRackMode::NewRackPerTake));
	EXPECT_TRUE(station->LiveRacks().TakeRackGroupJobs().empty());
	EXPECT_EQ(chain, station->LiveRacks().ActiveRackTemplate()->Chain);
	const auto childTake = record(6144u, 62u);
	ASSERT_TRUE(childTake);
	const auto childStream = childTake->ResolveCapturedMidiStream(3u, std::string("Keys"));
	ASSERT_TRUE(childStream);

	auto jobs = station->LiveRacks().TakeRackGroupJobs();
	ASSERT_EQ(1u, jobs.size());
	auto bad = std::make_shared<StationMidiInstrumentFakePlugin>();
	bad->RenderRole = vst::RenderRole::Unknown;
	jobs.front().VstRackLoad->Processors = {bad};
	EXPECT_FALSE(jobs.front().VstRackLoad->PrepareOnUiThread());
	station->OnAction(jobs.front());
	ASSERT_TRUE(station->LiveRacks().ActiveRackTemplate());
	EXPECT_EQ(chain, station->LiveRacks().ActiveRackTemplate()->Chain);
	EXPECT_FALSE(childTake->GetVstPlugin(0u));
	EXPECT_TRUE(station->LiveRacks().CanRetryCapturedRacks(childTake));

	ASSERT_TRUE(station->LiveRacks().RetryCapturedRacks(childTake));
	jobs = station->LiveRacks().TakeRackGroupJobs();
	ASSERT_EQ(1u, jobs.size());
	auto copied = std::make_shared<StationMidiInstrumentFakePlugin>();
	copied->RenderRole = vst::RenderRole::Instrument;
	jobs.front().VstRackLoad->Processors = {copied};
	ASSERT_TRUE(jobs.front().VstRackLoad->PrepareOnUiThread());
	EXPECT_EQ((std::vector<std::uint8_t>{42u}), jobs.front().VstRackLoad->CapturedEntries.front().DecodeState());
	station->OnAction(jobs.front());
	EXPECT_EQ(original, station->GetVstPlugin(0u));
	EXPECT_FALSE(sharedTake->GetVstPlugin(0u));
	EXPECT_EQ(copied, childTake->GetVstPlugin(0u));
	EXPECT_EQ(childStream->Id(), childTake->CapturedMidiStreamId());
	EXPECT_EQ((std::vector<std::string>{original->StateId()}), station->MidiChannelRoutes()[3u].PluginIds);
	EXPECT_TRUE(station->ResolveLiveRack(3u));

	jobs = station->LiveRacks().TakeRackGroupJobs();
	ASSERT_EQ(1u, jobs.size());
	auto next = std::make_shared<StationMidiInstrumentFakePlugin>();
	next->RenderRole = vst::RenderRole::Instrument;
	jobs.front().VstRackLoad->Processors = {next};
	ASSERT_TRUE(jobs.front().VstRackLoad->PrepareOnUiThread());
	station->OnAction(jobs.front());
	ASSERT_TRUE(station->LiveRacks().ActiveRackTemplate());
	EXPECT_EQ(5u, station->LiveRacks().ActiveRackTemplate()->Configuration.Channel);
	EXPECT_EQ(next, station->LiveRacks().ActiveRackTemplate()->Chain->GetPlugin(0u));
	EXPECT_EQ(20u, next->Patch);
	EXPECT_EQ(42u, copied->Patch);
	EXPECT_EQ(0u, original->RestoreCalls);
}

TEST(StationMidiInstrument, LegacyRestoreAdoptsFirstAvailableRackAndRetainsOtherGroups)
{
	auto station = MakeStation("legacy-rack-adoption");
	using Mode = io::JamFile::VstRackMode;
	const auto legacy = [](unsigned int channel, std::string id) {
		io::JamFile::VstEntry entry;
		entry.Path = "test-legacy.dll";
		entry.Id = id + "-slot";
		entry.GroupId = std::move(id);
		return io::JamFile::VstRackGroup{channel, {std::move(entry)}};
	};
	station->RestoreRackTemplates({}, {legacy(4u, "missing"), legacy(6u, "chosen"), legacy(8u, "extra")}, {},
		Mode::NewRackPerTake);
	auto jobs = station->LiveRacks().TakeRackGroupJobs();
	ASSERT_EQ(3u, jobs.size());
	auto absent = std::make_shared<StationMidiInstrumentFakePlugin>();
	absent->RenderRole = vst::RenderRole::Unknown;
	auto chosen = std::make_shared<StationMidiInstrumentFakePlugin>();
	chosen->RenderRole = vst::RenderRole::Instrument;
	auto extra = std::make_shared<StationMidiInstrumentFakePlugin>();
	extra->RenderRole = vst::RenderRole::Instrument;
	const auto complete = [&](std::size_t index, const auto& plugin) {
		jobs[index].VstRackLoad->Processors = {plugin};
		EXPECT_EQ(index != 0u, jobs[index].VstRackLoad->PrepareOnUiThread());
		station->OnAction(jobs[index]);
	};
	// Later SDK completions cannot overtake earlier descriptors in saved order.
	complete(2u, extra);
	complete(1u, chosen);
	EXPECT_FALSE(station->LiveRacks().ActiveRackTemplate());
	complete(0u, absent);
	ASSERT_TRUE(station->LiveRacks().ActiveRackTemplate());
	EXPECT_EQ(6u, station->LiveRacks().ActiveRackTemplate()->Configuration.Channel);
	EXPECT_EQ(chosen, station->LiveRacks().ActiveRackTemplate()->Chain->GetPlugin(0u));
	const auto& remaining = station->LiveRacks().LiveRackGroups(base::DEPTH_LOOPTAKE);
	ASSERT_EQ(2u, remaining.size());
	EXPECT_EQ(4u, remaining[0].Configuration.Channel);
	EXPECT_FALSE(remaining[0].Chain);
	EXPECT_EQ(8u, remaining[1].Configuration.Channel);
	EXPECT_EQ(extra, remaining[1].Chain->GetPlugin(0u));
	EXPECT_TRUE(station->LiveRacks().TakeRackGroupJobs().empty());
}
