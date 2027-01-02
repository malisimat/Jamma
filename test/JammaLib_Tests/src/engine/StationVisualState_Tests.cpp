#include "gtest/gtest.h"
#include <atomic>
#include <thread>

#include "actions/TriggerAction.h"
#include "engine/LoopTake.h"
#include "engine/Station.h"
#include "engine/Trigger.h"
#include "midi/MidiLoop.h"
#include "../midi/MidiTestSinks.h"
#include "gui/ArpControls.h"
#include "utils/Timer.h"

using actions::TriggerAction;
using engine::Station;
using engine::StationParams;
using engine::StationVisualState;
using engine::Trigger;
using engine::TriggerParams;

static std::shared_ptr<Station> MakeStation(const std::string& name)
	{
	StationParams params;
	params.Name = name;
	params.Size = { 100u, 100u };
	audio::MergeMixBehaviourParams merge;
	return std::make_shared<Station>(params, Station::GetMixerParams(params.Size, merge));
}

static TriggerAction MakeTriggerAction(TriggerAction::TriggerActionType type,
	unsigned long sampleCount = 0u)
{
	TriggerAction action;
	action.ActionType = type;
	action.SampleCount = sampleCount;
	return action;
}

TEST(StationVisualState, StartsDefault)
{
	auto station = MakeStation("station");

	EXPECT_EQ(StationVisualState::STATIONSTATE_DEFAULT, station->GetVisualState());
}

TEST(StationVisualState, RecordingEndRemainsVisibleUntilTheTakeFinishes)
{
	auto station = MakeStation("station");
	io::UserConfig config{};
	auto start = MakeTriggerAction(TriggerAction::TRIGGER_REC_START);
	start.InputChannels = { 0u };
	const auto started = station->OnAction(start);
	station->CommitChanges();

	EXPECT_EQ(StationVisualState::STATIONSTATE_RECORDING, station->GetVisualState());

	auto end = MakeTriggerAction(TriggerAction::TRIGGER_REC_END, 64u);
	end.TargetId = started.TargetId;
	end.SetUserConfig(config);
	station->OnAction(end);
	EXPECT_EQ(StationVisualState::STATIONSTATE_ENDRECORDING, station->GetVisualState());
	ASSERT_EQ(1u, station->GetLoopTakes().size());
	EXPECT_EQ(engine::LoopTake::STATE_PLAYINGRECORDING, station->GetLoopTakes()[0]->TakeState());
}

TEST(StationVisualState, MidiOnlyRecordingFinishesAfterMidiCoverageWithoutAudioTailDelay)
{
	auto station = MakeStation("station");
	station->SetAllowedMidiChannels({ 1 });
	io::UserConfig config{};
	ASSERT_GT(config.EndRecordingSamps(0), 0u);
	auto start = MakeTriggerAction(TriggerAction::TRIGGER_REC_START);
	start.MidiSample = 0u;
	start.MidiInputDevices = { "Keys" };
	const auto started = station->OnAction(start);
	station->CommitChanges();
	ASSERT_EQ(1u, station->GetLoopTakes().size());
	const auto take = station->GetLoopTakes()[0];
	ASSERT_TRUE(take->GetLoops().empty());
	ASSERT_FALSE(take->GetMidiLoops().empty());

	auto end = MakeTriggerAction(TriggerAction::TRIGGER_REC_END, 64u);
	end.MidiSample = 64u;
	end.TargetId = started.TargetId;
	end.SetUserConfig(config);
	station->OnAction(end);
	EXPECT_TRUE(take->MidiTriggerCapturePending());
	station->CompleteMidiIngressPump(64u + 4410u);
	EXPECT_FALSE(take->MidiTriggerCapturePending());

	EXPECT_EQ(engine::LoopTake::STATE_PLAYING, take->TakeState());
	EXPECT_EQ(StationVisualState::STATIONSTATE_DEFAULT, station->GetVisualState());
	for (const auto& loop : take->GetMidiLoops())
	{
		EXPECT_EQ(midi::MidiLoopState::Playing, loop->State());
		EXPECT_EQ(64u, loop->LoopLengthSamps());
	}
}

TEST(StationVisualState, MixedRecordingPreservesAudioTailAfterMidiCoverageFinishes)
{
	auto station = MakeStation("station");
	station->SetAllowedMidiChannels({ 1 });
	io::UserConfig config{};
	auto start = MakeTriggerAction(TriggerAction::TRIGGER_REC_START);
	start.InputChannels = { 0u };
	start.MidiSample = 0u;
	start.MidiInputDevices = { "Keys" };
	const auto started = station->OnAction(start);
	station->CommitChanges();
	ASSERT_EQ(1u, station->GetLoopTakes().size());
	const auto take = station->GetLoopTakes()[0];
	ASSERT_FALSE(take->GetLoops().empty());
	ASSERT_FALSE(take->GetMidiLoops().empty());

	auto end = MakeTriggerAction(TriggerAction::TRIGGER_REC_END, 64u);
	end.MidiSample = 64u;
	end.TargetId = started.TargetId;
	end.SetUserConfig(config);
	station->OnAction(end);
	EXPECT_TRUE(take->MidiTriggerCapturePending());
	station->CompleteMidiIngressPump(64u + 4410u);
	EXPECT_FALSE(take->MidiTriggerCapturePending());

	EXPECT_EQ(engine::LoopTake::STATE_PLAYINGRECORDING, take->TakeState());
	EXPECT_EQ(StationVisualState::STATIONSTATE_ENDRECORDING, station->GetVisualState());
	for (const auto& loop : take->GetMidiLoops())
		EXPECT_EQ(midi::MidiLoopState::Playing, loop->State());
}

TEST(StationVisualState, MidiOnlyOverdubFinishesImmediatelyWithAnAudioTailConfigured)
{
	auto station = MakeStation("station");
	auto source = station->AddTake();
	source->Record({}, station->Name(), { 0u });
	source->Play(0u, 64u, 0u);
	auto take = station->AddTake();
	take->Overdub({}, station->Name(), { 0u }, {}, source);
	station->CommitChanges();
	ASSERT_EQ(engine::LoopTake::STATE_OVERDUBBING, take->TakeState());
	ASSERT_FALSE(take->GetMidiLoops().empty());

	take->Play(0u, 64u, 128u);

	EXPECT_EQ(engine::LoopTake::STATE_PLAYING, take->TakeState());
	for (const auto& loop : take->GetMidiLoops())
		EXPECT_EQ(midi::MidiLoopState::Playing, loop->State());
}

TEST(StationVisualState, MidiOnlyStopKeepsOtherAudioAndMixedRecordingTailsVisible)
{
	for (const bool mixed : { false, true })
	{
		SCOPED_TRACE(mixed ? "mixed tail" : "audio tail");
		auto station = MakeStation("station");
		station->SetAllowedMidiChannels({ 1 });
		io::UserConfig config{};
		auto audioStart = MakeTriggerAction(TriggerAction::TRIGGER_REC_START);
		audioStart.InputChannels = { 0u };
		if (mixed)
			audioStart.MidiInputDevices = { "Keys" };
		const auto audioStarted = station->OnAction(audioStart);
		station->CommitChanges();
		ASSERT_EQ(1u, station->GetLoopTakes().size());
		const auto audioTake = station->GetLoopTakes()[0];

		auto audioEnd = MakeTriggerAction(TriggerAction::TRIGGER_REC_END, 64u);
		audioEnd.TargetId = audioStarted.TargetId;
		audioEnd.SetUserConfig(config);
		station->OnAction(audioEnd);
		ASSERT_EQ(engine::LoopTake::STATE_PLAYINGRECORDING, audioTake->TakeState());

		auto midiStart = MakeTriggerAction(TriggerAction::TRIGGER_REC_START);
		midiStart.MidiInputDevices = { "Keys" };
		const auto midiStarted = station->OnAction(midiStart);
		station->CommitChanges();
		ASSERT_EQ(2u, station->GetLoopTakes().size());
		const auto midiTake = station->GetLoopTakes()[1];
		ASSERT_TRUE(midiTake->GetLoops().empty());
		ASSERT_FALSE(midiTake->GetMidiLoops().empty());

		auto midiEnd = MakeTriggerAction(TriggerAction::TRIGGER_REC_END, 64u);
		midiEnd.TargetId = midiStarted.TargetId;
		midiEnd.SetUserConfig(config);
		station->OnAction(midiEnd);
		EXPECT_EQ(engine::LoopTake::STATE_PLAYING, midiTake->TakeState());
		EXPECT_EQ(engine::LoopTake::STATE_PLAYINGRECORDING, audioTake->TakeState());
		EXPECT_EQ(StationVisualState::STATIONSTATE_ENDRECORDING, station->GetVisualState());
		audioTake->EndRecording();
		EXPECT_EQ(StationVisualState::STATIONSTATE_DEFAULT, station->GetVisualState());
	}
}

TEST(StationVisualState, AbsentTargetEndDoesNotInventARecordingTail)
{
	auto station = MakeStation("station");
	station->OnAction(MakeTriggerAction(TriggerAction::TRIGGER_REC_END, 64u));
	EXPECT_EQ(StationVisualState::STATIONSTATE_DEFAULT, station->GetVisualState());
}

TEST(StationVisualState, FirstRecordingReservesGeometryForAudioBoundaryActivation)
{
	auto station = MakeStation("station");
	auto clock = std::make_shared<utils::Timer>();
	station->SetClock(clock);
	ASSERT_EQ(0ul, clock->SeedSourceLength());
	ASSERT_FALSE(clock->IsQuantisable());

	io::UserConfig config{};
	audio::AudioStreamParams stream{};
	stream.SampleRate = 48000u;
	constexpr unsigned long recordedLength = 96000ul;
	auto expected = config.DeduceLoopTiming(recordedLength, stream.SampleRate);
	ASSERT_TRUE(expected.has_value());

	TriggerAction start = MakeTriggerAction(TriggerAction::TRIGGER_REC_START);
	start.SetUserConfig(config);
	start.SetAudioParams(stream);
	const auto startResult = station->OnAction(start);
	ASSERT_TRUE(startResult.IsEaten);

	TriggerAction end = MakeTriggerAction(TriggerAction::TRIGGER_REC_END, recordedLength);
	end.TargetId = startResult.TargetId;
	end.SetUserConfig(config);
	end.SetAudioParams(stream);
	const auto endResult = station->OnAction(end);
	ASSERT_TRUE(endResult.IsEaten);
	EXPECT_EQ(0ul, clock->SeedSourceLength());
	const auto seed = clock->PendingRecordingSeedOnOwner();
	ASSERT_TRUE(seed);
	EXPECT_EQ(expected->GrainSamps, seed->GrainSamps);
	EXPECT_EQ(static_cast<unsigned long>(expected->GrainSamps) * expected->LoopGrains,
		seed->LengthSamps);
}

TEST(StationVisualState, OverdubAndPunchInTrackTheirOwnTransitions)
{
	auto station = MakeStation("station");

	const auto started = station->OnAction(MakeTriggerAction(TriggerAction::TRIGGER_OVERDUB_START));
	EXPECT_EQ(StationVisualState::STATIONSTATE_OVERDUBBING, station->GetVisualState());

	auto punch = MakeTriggerAction(TriggerAction::TRIGGER_PUNCHIN_START);
	punch.TargetId = started.TargetId;
	station->OnAction(punch);
	EXPECT_EQ(StationVisualState::STATIONSTATE_PUNCHIN, station->GetVisualState());

	punch.ActionType = TriggerAction::TRIGGER_PUNCHIN_END;
	station->OnAction(punch);
	EXPECT_EQ(StationVisualState::STATIONSTATE_OVERDUBBING, station->GetVisualState());
}

TEST(StationVisualState, TriggerUpdatesOnlyItsReceivingStation)
{
	auto receivingStation = MakeStation("receiving");
	auto unrelatedStation = MakeStation("unrelated");
	TriggerParams triggerParams;
	triggerParams.Activate.emplace_back(engine::TriggerBinding(engine::TRIGGER_KEY, 'R', 1u),
		engine::TriggerBinding(engine::TRIGGER_KEY, 'R', 0u));
	auto trigger = std::make_shared<Trigger>(triggerParams);
	trigger->SetReceiver(receivingStation);

	base::Action action;
	EXPECT_TRUE(trigger->QueueExternalControlAction(true, true, action).IsEaten);
	trigger->OnTick(utils::Timer::GetTime(), 0u, std::nullopt, std::nullopt);
	trigger->ProcessStructuralActionsOnJob(std::nullopt, std::nullopt);
	trigger->OnTick(utils::Timer::GetTime(), 0u, std::nullopt, std::nullopt);

	EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
	EXPECT_EQ(StationVisualState::STATIONSTATE_RECORDING, receivingStation->GetVisualState());
	EXPECT_EQ(StationVisualState::STATIONSTATE_DEFAULT, unrelatedStation->GetVisualState());
}

TEST(StationVisualState, RetiresRemovedTakeAfterReplacementAudioBoundary)
{
	auto station = MakeStation("station");
	auto take = station->AddTake();
	const auto takeId = take->Id();
	std::weak_ptr<engine::LoopTake> retiredTake = take;
	station->CommitChanges();
	station->AcknowledgeAudioBoundary();
	station->CommitChanges();

	auto ditch = MakeTriggerAction(TriggerAction::TRIGGER_DITCH);
	ditch.TargetId = takeId;
	station->OnAction(ditch);
	take.reset();
	station->CommitChanges();
	EXPECT_FALSE(retiredTake.expired());
	EXPECT_EQ(1u, station->RetiredAudioStateCount());

	station->AcknowledgeAudioBoundary();
	station->ReleaseRetiredAudioStates();
	EXPECT_EQ(0u, station->RetiredAudioStateCount());
}

TEST(StationVisualState, LatestActiveModeWinsAndEndingNewestRevealsEarlierCapture)
{
	for (const bool recordFirst : { false, true })
	{
		SCOPED_TRACE(recordFirst);
		auto station = MakeStation("station");
		auto record = MakeTriggerAction(TriggerAction::TRIGGER_REC_START);
		record.InputChannels = { 0u };
		auto overdub = MakeTriggerAction(TriggerAction::TRIGGER_OVERDUB_START);
		overdub.InputChannels = { 0u };
		const auto older = station->OnAction(recordFirst ? record : overdub);
		station->CommitChanges();
		const auto newer = station->OnAction(recordFirst ? overdub : record);
		// New membership and accepted mode are visible before the UI commits.
		EXPECT_EQ(recordFirst ? StationVisualState::STATIONSTATE_OVERDUBBING
			: StationVisualState::STATIONSTATE_RECORDING, station->GetVisualState());
		station->CommitChanges(); // Materialize audio loops before exercising their tail.
		auto end = MakeTriggerAction(recordFirst ? TriggerAction::TRIGGER_OVERDUB_END
			: TriggerAction::TRIGGER_REC_END, 64u);
		end.TargetId = newer.TargetId;
		end.SetUserConfig(io::UserConfig{});
		station->OnAction(end);
		EXPECT_EQ(recordFirst ? StationVisualState::STATIONSTATE_RECORDING
			: StationVisualState::STATIONSTATE_OVERDUBBING, station->GetVisualState());
		auto ditch = MakeTriggerAction(TriggerAction::TRIGGER_DITCH);
		ditch.TargetId = older.TargetId;
		station->OnAction(ditch);
		EXPECT_EQ(StationVisualState::STATIONSTATE_ENDRECORDING, station->GetVisualState());
	}
}

TEST(StationVisualState, RepeatedAndAbsentPunchDoNotStealRecency)
{
	auto station = MakeStation("station");
	const auto overdub = station->OnAction(MakeTriggerAction(TriggerAction::TRIGGER_OVERDUB_START));
	auto punch = MakeTriggerAction(TriggerAction::TRIGGER_PUNCHIN_START);
	punch.TargetId = overdub.TargetId;
	punch.ApplyToTargetTake = false; // Audio punch is delayed, but logical mode is immediate.
	station->OnAction(punch);
	EXPECT_EQ(StationVisualState::STATIONSTATE_PUNCHIN, station->GetVisualState());
	const auto record = station->OnAction(MakeTriggerAction(TriggerAction::TRIGGER_REC_START));
	station->OnAction(punch);
	EXPECT_EQ(StationVisualState::STATIONSTATE_RECORDING, station->GetVisualState());
	punch.TargetId = "absent";
	station->OnAction(punch);
	EXPECT_EQ(StationVisualState::STATIONSTATE_RECORDING, station->GetVisualState());
	punch.TargetId = overdub.TargetId;
	punch.ActionType = TriggerAction::TRIGGER_PUNCHIN_END;
	station->OnAction(punch);
	EXPECT_EQ(StationVisualState::STATIONSTATE_OVERDUBBING, station->GetVisualState());
	auto ditch = MakeTriggerAction(TriggerAction::TRIGGER_DITCH);
	ditch.TargetId = overdub.TargetId;
	station->OnAction(ditch);
	EXPECT_EQ(StationVisualState::STATIONSTATE_RECORDING, station->GetVisualState());
	ditch.TargetId = record.TargetId;
	station->OnAction(ditch);
	EXPECT_EQ(StationVisualState::STATIONSTATE_DEFAULT, station->GetVisualState());
}

TEST(StationVisualState, EqualActiveModesAndDitchOlderKeepNewerVisible)
{
	auto station = MakeStation("station");
	const auto older = station->OnAction(MakeTriggerAction(TriggerAction::TRIGGER_REC_START));
	const auto newer = station->OnAction(MakeTriggerAction(TriggerAction::TRIGGER_REC_START));
	auto ditch = MakeTriggerAction(TriggerAction::TRIGGER_DITCH);
	ditch.TargetId = older.TargetId;
	station->OnAction(ditch);
	EXPECT_EQ(StationVisualState::STATIONSTATE_RECORDING, station->GetVisualState());
	ditch.TargetId = "absent";
	station->OnAction(ditch);
	EXPECT_EQ(StationVisualState::STATIONSTATE_RECORDING, station->GetVisualState());
	ditch.TargetId = newer.TargetId;
	station->OnAction(ditch);
	EXPECT_EQ(StationVisualState::STATIONSTATE_DEFAULT, station->GetVisualState());
}

TEST(StationVisualState, MidiOnlyPunchUsesLogicalModeAndCompletedContentFallsBackToDefault)
{
	auto station = MakeStation("station");
	station->SetAllowedMidiChannels({ 1 });
	auto start = MakeTriggerAction(TriggerAction::TRIGGER_OVERDUB_START);
	start.MidiInputDevices = { "Keys" };
	const auto started = station->OnAction(start);
	auto punch = MakeTriggerAction(TriggerAction::TRIGGER_PUNCHIN_START);
	punch.TargetId = started.TargetId;
	punch.ApplyToTargetAudio = false;
	station->OnAction(punch);
	EXPECT_EQ(StationVisualState::STATIONSTATE_PUNCHIN, station->GetVisualState());
	auto end = MakeTriggerAction(TriggerAction::TRIGGER_OVERDUB_END, 64u);
	end.TargetId = started.TargetId;
	end.SetUserConfig(io::UserConfig{});
	station->OnAction(end);
	EXPECT_EQ(StationVisualState::STATIONSTATE_DEFAULT, station->GetVisualState());
	EXPECT_EQ(1u, station->GetLoopTakeSnapshot().size());
	station->Reset();
	EXPECT_EQ(StationVisualState::STATIONSTATE_DEFAULT, station->GetVisualState());
}

TEST(StationVisualState, PresentationPublicationKeepsModeAndSerialCoherent)
{
	auto station = MakeStation("station");
	const auto take = station->AddTake();
	std::atomic<bool> begin{ false };
	std::atomic<bool> done{ false };
	std::atomic<bool> mismatched{ false };
	std::thread reader([&] {
		begin.store(true, std::memory_order_release);
		while (!done.load(std::memory_order_acquire))
		{
			const auto observed = take->GetPresentation();
			if (observed.Serial != 0u && observed.Mode != ((observed.Serial & 1u)
				? engine::LoopTake::PresentationMode::Record : engine::LoopTake::PresentationMode::Punch))
				mismatched.store(true, std::memory_order_relaxed);
			const auto display = station->GetVisualState();
			if (display != StationVisualState::STATIONSTATE_DEFAULT
				&& display != StationVisualState::STATIONSTATE_RECORDING
				&& display != StationVisualState::STATIONSTATE_PUNCHIN)
				mismatched.store(true, std::memory_order_relaxed);
		}
	});
	while (!begin.load(std::memory_order_acquire)) std::this_thread::yield();
	for (std::uint64_t serial = 1u; serial <= 10000u; ++serial)
		take->SetPresentation((serial & 1u) ? engine::LoopTake::PresentationMode::Record
			: engine::LoopTake::PresentationMode::Punch, serial);
	done.store(true, std::memory_order_release);
	reader.join();
	EXPECT_FALSE(mismatched.load());
}

TEST(StationVisualState, ImmutableMembershipRemainsSafeAcrossPendingAdditionAndRemoval)
{
	auto station = MakeStation("station");
	std::atomic<unsigned int> phase{ 0u };
	std::atomic<unsigned int> observed{ 0u };
	std::atomic<bool> wrong{ false };
	std::thread reader([&] {
		for (unsigned int next = 1u; next <= 3u; ++next)
		{
			while (phase.load(std::memory_order_acquire) < next) std::this_thread::yield();
			const auto display = station->GetVisualState();
			const auto expected = next == 2u ? StationVisualState::STATIONSTATE_RECORDING
				: StationVisualState::STATIONSTATE_DEFAULT;
			if (display != expected) wrong.store(true, std::memory_order_relaxed);
			observed.store(next, std::memory_order_release);
		}
	});
	phase.store(1u, std::memory_order_release);
	while (observed.load(std::memory_order_acquire) < 1u) std::this_thread::yield();
	const auto started = station->OnAction(MakeTriggerAction(TriggerAction::TRIGGER_REC_START));
	const auto oldMembership = station->GetLoopTakeSnapshot();
	phase.store(2u, std::memory_order_release);
	while (observed.load(std::memory_order_acquire) < 2u) std::this_thread::yield();
	auto ditch = MakeTriggerAction(TriggerAction::TRIGGER_DITCH);
	ditch.TargetId = started.TargetId;
	station->OnAction(ditch);
	phase.store(3u, std::memory_order_release);
	reader.join();
	EXPECT_FALSE(wrong.load());
	EXPECT_TRUE(station->GetLoopTakeSnapshot().empty());
	ASSERT_EQ(1u, oldMembership.size());
	EXPECT_EQ(started.TargetId, oldMembership.front()->Id());
	EXPECT_EQ(engine::LoopTake::PresentationMode::Inactive, oldMembership.front()->GetPresentation().Mode);
}

TEST(StationVisualState, ArpGridIsCompactAndCentredOnTheFullViewport)
{
	const auto large = gui::ArpControls::LessonBounds({1920, 1080});
	EXPECT_EQ(336, large.Right - large.Left);
	EXPECT_EQ(144, large.Top - large.Bottom);
	for (const auto size : {utils::Size2d{1920, 1080}, utils::Size2d{801, 601}, utils::Size2d{400, 300}})
	{
		const auto grid = gui::ArpControls::LessonBounds(size);
		EXPECT_NEAR(size.Width / 2., (grid.Left + grid.Right) / 2., .5);
		EXPECT_NEAR(size.Height / 2., (grid.Bottom + grid.Top) / 2., .5);
		EXPECT_GE((grid.Right - grid.Left) / 32, 6);
		EXPECT_GE(grid.Bottom, 23);
		const auto close = gui::ArpControls::LessonCloseBounds(size);
		EXPECT_EQ(grid.Right, close.Right);
		EXPECT_GT(close.Bottom, grid.Top);
		EXPECT_LE(close.Top, static_cast<int>(size.Height));
	}
}

TEST(StationVisualState, ArpFollowsFirstDrawnNoteAndEditsWithoutAKeyboard)
{
	const auto station = MakeStation("instrument");
	station->Init();
	station->SetSelectDepth(base::DEPTH_STATION);
	station->SetModelPosition({-.5f, 0, 0});
	auto start = MakeTriggerAction(TriggerAction::TRIGGER_REC_START);
	start.MidiInputDevices = {"offline"};
	start.MidiSample = 0u;
	const auto started = station->OnAction(start);
	ASSERT_TRUE(started.IsEaten);
	station->CommitChanges();
	auto stop = MakeTriggerAction(TriggerAction::TRIGGER_REC_END, 8000u);
	stop.MidiSample = 8000u;
	stop.TargetId = started.TargetId;
	ASSERT_TRUE(station->OnAction(stop).IsEaten);
	station->CompleteMidiIngressPump(13000u);
	const auto take = station->GetLoopTakes().front();
	const auto loop = take->GetMidiLoops().front();
	gui::ArpControls arp;
	std::mutex mutex;
	engine::RigSnapshot rig;
	auto pump = [&] { arp.Pump(mutex, {station}, rig, {}, false); };
	auto layout = [&] { return arp.LayoutButton(base::DEPTH_STATION, glm::mat4(1.f), {800, 600}, 550); };
	auto click = [&](utils::Rect2d rect) {
		actions::TouchAction press;
		press.Position = {rect.Left + 1, rect.Bottom + 1};
		EXPECT_TRUE(arp.Touch(press));
		press.State = actions::TouchAction::TOUCH_UP;
		EXPECT_TRUE(arp.Touch(press));
	};
	pump();
	EXPECT_TRUE(layout().IsEmpty());
	midi::MidiLoop::EditState edit;
	ASSERT_TRUE(loop->SnapshotForEdit(edit));
	edit.Events[0] = midi::MidiEvent::MakeNoteOn(100, 0, 60, 100);
	edit.Events[1] = midi::MidiEvent::MakeNoteOff(600, 0, 60);
	edit.EventCount = 2;
	ASSERT_TRUE(loop->PublishEdit(edit));
	const auto restingY = station->GetGuiRack()->GetMasterSlider()->Position().Y;
	pump();
	EXPECT_EQ(restingY, station->GetGuiRack()->GetMasterSlider()->Position().Y);
	EXPECT_TRUE(arp.ApplyRackRows({station}));
	EXPECT_FALSE(arp.ApplyRackRows({station}));
	const auto button = layout();
	ASSERT_FALSE(button.IsEmpty());
	const auto fader = station->GetGuiRack()->GetMasterSlider();
	const auto offset = fader->GlobalPosition() - station->GlobalPosition();
	EXPECT_NEAR((button.Left + button.Right) / 2., 200 + offset.X + fader->GetSize().Width / 2., .5);
	EXPECT_EQ(gui::GuiButtonParams::DefaultHeight, button.Top - button.Bottom);
	EXPECT_GE(button.Right - button.Left, button.Top - button.Bottom);
	EXPECT_EQ(300 + offset.Y - gui::GuiRack::ArpGap, button.Top);
	const auto low = arp.LayoutButton(base::DEPTH_STATION, glm::mat4(1.f), {800, 600}, 400);
	EXPECT_EQ(button.Left, low.Left);
	EXPECT_EQ(button.Top, low.Top);
	EXPECT_EQ(button.Left, layout().Left);
	click(button);
	pump();
	EXPECT_TRUE(arp.Reservation->Port.expired());
	EXPECT_NE(std::string::npos, arp.Feedback({}).find("No MIDI input"));
	const auto pinned = layout();
	const auto close = gui::ArpControls::LessonCloseBounds({800, 600});
	// The lesson covers the new below-fader position. Keep Finish accessible above it.
	EXPECT_FALSE(button.Intersected(gui::ArpControls::LessonBounds({800, 600})).IsEmpty());
	EXPECT_GT(pinned.Bottom, close.Top);
	EXPECT_TRUE(arp.ShortcutAt({pinned.Left + 1, pinned.Bottom + 1}));
	EXPECT_NE(std::string::npos, arp.Feedback({close.Left, close.Bottom}).find("Close"));
	station->SetModelPosition({.75f, 0, 0});
	EXPECT_GT(layout().Left, pinned.Left);
	click(close);
	station->SetModelPosition({-.5f, 0, 0});
	pump();
	EXPECT_EQ(button.Left, layout().Left);
	EXPECT_FALSE(loop->Arp());
	actions::ActionUndoHistory history;
	arp.TransferUndo(history);
	EXPECT_FALSE(history.Undo());
	const auto grid = gui::ArpControls::LessonBounds({800, 600});
	auto cell = [&](int col, int row, int columns) {
		layout();
		const int x = grid.Left + (grid.Right - grid.Left) * (2 * col + 1) / (2 * columns);
		const int y = grid.Bottom + (grid.Top - grid.Bottom) * (2 * row + 1) / 24;
		click({x - 1, y - 1, x + 1, y + 1});
	};
	click(layout());
	const auto finish = layout();
	cell(0, 1, 1);
	ASSERT_TRUE(loop->Arp());
	cell(0, 3, 2);
	EXPECT_EQ(5u, loop->Arp()->Steps[0].Mask);
	cell(0, 3, 2);
	cell(1, 0, 2);
	cell(2, 11, 3);
	EXPECT_EQ(3u, loop->Arp()->Count);
	click(finish);
	const auto phrase = loop->Arp();
	ASSERT_TRUE(phrase);
	EXPECT_EQ(3u, phrase->Count);
	EXPECT_EQ(80, phrase->Steps[0].Velocity[0]);
	EXPECT_EQ(1, phrase->Steps[0].Mask);
	EXPECT_EQ(0, phrase->Steps[1].Mask);
	EXPECT_EQ(1024, phrase->Steps[2].Mask);
	engine::LoopTake::MidiExportState saved;
	ASSERT_TRUE(take->SnapshotMidiForExport(saved));
	ASSERT_FALSE(saved.Streams.empty());
	EXPECT_EQ(phrase, saved.Streams.front().Arp);
	click(layout());
	auto drag = [&](utils::Position2d pos, int button, int dy) {
		layout();
		actions::TouchAction press;
		press.Position = pos;
		press.Index = button;
		ASSERT_TRUE(arp.Touch(press));
		actions::TouchMoveAction move;
		move.IsRelative = true;
		move.RelativeDelta.Y = dy;
		ASSERT_TRUE(arp.Move(move));
		press.State = actions::TouchAction::TOUCH_UP;
		ASSERT_TRUE(arp.Touch(press));
	};
	const auto startDivision = take->ResolvedMidiQuantisation().Fraction;
	drag({grid.Right-12, grid.Bottom-36}, 0, -midi::MidiQuantisationDragPixelsPerStep);
	EXPECT_EQ(midi::MidiQuantisation::ResolveDragFraction(startDivision, -midi::MidiQuantisationDragPixelsPerStep),
		take->MidiQuantisation().Fraction);
	EXPECT_EQ(phrase, loop->Arp());
	actions::TouchAction velocityPress;
	velocityPress.Index = 2;
	velocityPress.Position = {grid.Left+4, grid.Bottom+16};
	actions::TouchMoveAction velocityMove;
	velocityMove.IsRelative = true;
	velocityMove.RelativeDelta.Y = -40;
	ASSERT_TRUE(arp.Touch(velocityPress));
	auto unrelated = velocityPress;
	unrelated.State = actions::TouchAction::TOUCH_UP;
	unrelated.Index = 0;
	EXPECT_FALSE(arp.Touch(unrelated));
	unrelated.Touch = actions::TouchAction::TOUCH_FINGER;
	unrelated.Index = velocityPress.Index;
	EXPECT_FALSE(arp.Touch(unrelated));
	ASSERT_TRUE(arp.Move(velocityMove));
	EXPECT_EQ(70, loop->Arp()->Steps[0].Velocity[0]);
	auto cancelMove = velocityMove;
	cancelMove.Origin = actions::TouchMoveAction::Provenance::CaptureCancellation;
	ASSERT_TRUE(arp.Move(cancelMove));
	EXPECT_EQ(phrase, loop->Arp());
	ASSERT_TRUE(arp.Touch(velocityPress));
	ASSERT_TRUE(arp.Move(velocityMove));
	EXPECT_EQ(70, loop->Arp()->Steps[0].Velocity[0]);
	ASSERT_TRUE(arp.Move(velocityMove));
	EXPECT_EQ(60, loop->Arp()->Steps[0].Velocity[0]);
	velocityPress.State = actions::TouchAction::TOUCH_UP;
	ASSERT_TRUE(arp.Touch(velocityPress));
	ASSERT_TRUE(loop->Arp());
	EXPECT_EQ(60, loop->Arp()->Steps[0].Velocity[0]);
	velocityPress.State = actions::TouchAction::TOUCH_DOWN;
	ASSERT_TRUE(arp.Touch(velocityPress));
	ASSERT_TRUE(arp.Move(velocityMove));
	ASSERT_TRUE(arp.Move(cancelMove));
	cell(3, 2, 4);
	ASSERT_TRUE(loop->Arp());
	EXPECT_EQ(60, loop->Arp()->Steps[3].Velocity[1]);
	arp.TransferUndo(history);
	ASSERT_TRUE(history.Undo());
	EXPECT_EQ(3u, loop->Arp()->Count);
	click(close);
	EXPECT_EQ(60, loop->Arp()->Steps[0].Velocity[0]);
	arp.TransferUndo(history);
	ASSERT_TRUE(history.Undo());
	EXPECT_EQ(phrase, loop->Arp());
	click(layout());
	cell(0, 1, 4);
	ASSERT_TRUE(loop->Arp());
	EXPECT_EQ(0, loop->Arp()->Steps[0].Mask);
	cell(2, 11, 4);
	EXPECT_FALSE(loop->Arp());
	arp.TransferUndo(history);
	ASSERT_TRUE(history.Undo());
	const auto restored = loop->Arp();
	ASSERT_TRUE(restored);
	// Keep the same saved grid open through admission closure and Rig reorder.
	arp.Pump(mutex, {station}, rig, {}, false, false);
	rig.ReorderedFromRevision = rig.Revision;
	++rig.Revision;
	pump();
	click(layout());
	EXPECT_EQ(restored, loop->Arp());
	ASSERT_TRUE(history.Undo());
	EXPECT_EQ(phrase, loop->Arp());
	click(layout());
	station->SetModelPosition({0, 0, 0});
	const auto moved = layout();
	EXPECT_TRUE(grid.Intersected(moved).IsEmpty());
	actions::KeyAction back;
	back.KeyChar = VK_BACK;
	ASSERT_TRUE(arp.Key(back, false));
	back.KeyActionType = actions::KeyAction::KEY_UP;
	ASSERT_TRUE(arp.Key(back, false));
	click(moved);
	ASSERT_TRUE(loop->Arp());
	EXPECT_EQ(2u, loop->Arp()->Count);
	arp.TransferUndo(history);
	ASSERT_TRUE(history.Undo());
	EXPECT_EQ(phrase, loop->Arp());
	click(layout());
	const utils::Position2d length{close.Left - 20, close.Bottom+8};
	drag(length, 0, -40);
	EXPECT_FALSE(loop->Arp());
	// Empty has just one buffer column. Drag out four rests, then append notes.
	drag(length, 0, 40);
	cell(4, 1, 5);
	cell(5, 2, 6);
	click(layout());
	ASSERT_TRUE(loop->Arp());
	EXPECT_EQ(6u, loop->Arp()->Count);
	EXPECT_EQ(0, loop->Arp()->Steps[3].Mask);
	EXPECT_EQ(1, loop->Arp()->Steps[4].Mask);
	EXPECT_EQ(2, loop->Arp()->Steps[5].Mask);
	click(layout());
	for (int col = 6; col < 32; ++col) cell(col, 1, col + 1);
	cell(31, 2, 32);
	click(layout());
	ASSERT_TRUE(loop->Arp());
	EXPECT_EQ(32u, loop->Arp()->Count);
	EXPECT_EQ(3, loop->Arp()->Steps[31].Mask);
	arp.TransferUndo(history);
	ASSERT_TRUE(history.Undo());
	ASSERT_TRUE(history.Undo());
	click(layout());
	ASSERT_TRUE(loop->SnapshotForEdit(edit));
	edit.EventCount = 0;
	ASSERT_TRUE(loop->PublishEdit(edit));
	pump();
	EXPECT_TRUE(arp.ApplyRackRows({station}));
	EXPECT_EQ(restingY, station->GetGuiRack()->GetMasterSlider()->Position().Y);
	EXPECT_TRUE(layout().IsEmpty());
}

TEST(StationVisualState, PickerFeedbackAndClickIdentifyTheSameStreamAndRetireOnCancel)
{
	auto station = MakeStation("synth");
	station->SetAllowedMidiChannels({1, 2});
	auto start = MakeTriggerAction(TriggerAction::TRIGGER_REC_START);
	start.MidiInputDevices = {"Keys"};
	start.MidiSample = 0;
	const auto result = station->OnAction(start);
	ASSERT_TRUE(result.IsEaten);
	station->CommitChanges();
	auto take = station->GetLoopTakes().front();
	auto end = MakeTriggerAction(TriggerAction::TRIGGER_REC_END, 8000);
	end.TargetId = result.TargetId;
	end.MidiSample = 8000;
	ASSERT_TRUE(station->OnAction(end).IsEaten);
	for (std::uint8_t channel = 0; channel < 2; ++channel)
	{
		ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(100, channel, 60, 90), "Keys", 8000));
		ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(2000, channel, 60), "Keys", 8000));
	}
	station->CompleteMidiIngressPump(13000);
	std::mutex mutex;
	gui::ArpControls arp;
	engine::RigSnapshot rig;
	arp.Pump(mutex, {station}, rig, {}, false);
	auto present = [&](bool hidden) {
		arp.LayoutPresentation({800, 600}, {}, 550, base::DEPTH_STATION, glm::mat4(1.f), hidden);
	};
	auto click = [&](utils::Position2d position) {
		actions::TouchAction action;
		action.Position = position;
		const bool down = arp.Touch(action);
		action.State = actions::TouchAction::TOUCH_UP;
		EXPECT_EQ(down, arp.Touch(action));
		return down;
	};
	const auto button = arp.LayoutButton(base::DEPTH_STATION, glm::mat4(1.f), {800, 600}, 550);
	ASSERT_FALSE(button.IsEmpty());
	const utils::Position2d centre{(button.Left + button.Right)/2, (button.Top + button.Bottom)/2};
	present(true);
	EXPECT_FALSE(click(centre));
	present(false);
	ASSERT_TRUE(click(centre));
	present(false);
	const utils::Position2d second{415, 290};
	EXPECT_NE(std::string::npos, arp.Feedback({383, 290}).find("Keys ch 1"));
	EXPECT_NE(std::string::npos, arp.Feedback(second).find("Keys ch 2"));
	EXPECT_NE(std::string::npos, arp.Feedback(second).find("Take 1"));
	const auto sibling = station->AddTake();
	station->CommitChanges();
	ASSERT_EQ(2u, station->GetLoopTakesInDisplayOrder().size());
	ASSERT_TRUE(station->ReorderTakes(station->LoopTakeRevision(), station->TakeDisplayRevision(),
		{sibling->Id(), take->Id()}));
	arp.Pump(mutex, {station}, rig, {}, false);
	present(false);
	EXPECT_NE(std::string::npos, arp.Feedback(second).find("Take 2"));
	EXPECT_EQ(take, station->GetLoopTakes().front());
	ASSERT_TRUE(click(second));
	EXPECT_FALSE(click(second));
	present(false);
	const auto grid = gui::ArpControls::LessonBounds({800, 600});
	ASSERT_TRUE(click({grid.Left + 5, grid.Bottom + (grid.Top - grid.Bottom) / 8}));
	arp.Cancel();
	EXPECT_FALSE(click(second));
	// The picker filters empty channels. Capture retains all 16 streams.
	const auto streams = take->ArpStreams();
	ASSERT_EQ(16u, streams.size());
	for (const auto& stream : streams)
		EXPECT_EQ(stream.Channel == 1u, stream.Loop->Arp().has_value()) << stream.Channel;

	// A retained reader must not let undo resurrect a removed stream.
	actions::ActionUndoHistory history;
	arp.TransferUndo(history);
	const auto entry = history.NextUndo();
	ASSERT_TRUE(entry);
	EXPECT_FALSE(gui::ArpControls::IsStaleUndo(entry));
	const auto target = streams.at(1).Loop;
	const auto opened = arp.LayoutButton(base::DEPTH_LOOP, glm::mat4(1.f), {800, 600}, 550, target);
	ASSERT_FALSE(opened.IsEmpty());
	ASSERT_TRUE(click({opened.Left + 1, opened.Bottom + 1}));
	present(false);
	station->CommitChanges();
	auto removal = take->PrepareChildRemoval({}, {target});
	ASSERT_TRUE(removal && station->RemoveChildren(take, *removal));
	arp.Pump(mutex, {station}, rig, {}, false);
	EXPECT_TRUE(gui::ArpControls::IsStaleUndo(entry));
	EXPECT_FALSE(history.Undo());
	EXPECT_FALSE(arp.Covers({grid.Left + 5, grid.Bottom + 5}));
	EXPECT_TRUE(target->Arp());
}

TEST(StationVisualState, ArpButtonFollowsRecordedOrSelectedTakeAndPinsOneLesson)
{
	const auto older = MakeStation("older"), newer = MakeStation("newer");
	older->SetModelPosition({-.5f, 0, 0});
	newer->SetModelPosition({.5f, 0, 0});
	const auto keys = std::make_shared<midi::ArpInput>();
	gui::ArpControls arp;
	std::mutex mutex;
	engine::RigSnapshot rig;
	rig.Revision = 7;
	rig.InputDispatch.LiveMidi.push_back({"Keys", {newer, older}});
	auto pump = [&] { arp.Pump(mutex, {newer, older}, rig, {{"Keys", keys}}, false); };
	auto layout = [&](base::SelectDepth depth = base::DEPTH_STATION) {
		return arp.LayoutButton(depth, glm::mat4(1.f), {800, 600}, 550);
	};
	auto click = [&](utils::Rect2d rect) {
		actions::TouchAction press;
		press.Position = {rect.Left + 1, rect.Bottom + 1};
		const bool handled = arp.Touch(press);
		press.State = actions::TouchAction::TOUCH_UP;
		EXPECT_EQ(handled, arp.Touch(press));
		return handled;
	};
	pump();
	EXPECT_TRUE(layout().IsEmpty());
	for (const auto& station : {older, newer})
	{
		station->SetAllowedMidiChannels({1});
		auto start = MakeTriggerAction(TriggerAction::TRIGGER_REC_START);
		start.MidiSample = 0u;
		start.MidiInputDevices = {"Keys"};
		const auto result = station->OnAction(start);
		ASSERT_TRUE(result.IsEaten);
		station->CommitChanges();
		const auto take = station->GetLoopTakes().front();
		auto stop = MakeTriggerAction(TriggerAction::TRIGGER_REC_END, 8000u);
		stop.MidiSample = 8000u;
		stop.TargetId = result.TargetId;
		ASSERT_TRUE(station->OnAction(stop).IsEaten);
		pump();
		EXPECT_TRUE(layout().IsEmpty());
		ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(100, 0, 64, 80), "Keys", 8000));
		ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(2000, 0, 64), "Keys", 8000));
		station->CompleteMidiIngressPump(13000);
		pump();
	}
	const auto recent = layout();
	ASSERT_FALSE(recent.IsEmpty());
	EXPECT_GT(recent.Left, 400);
	newer->SetModelPosition({2.f, 0, 0});
	const auto edge = layout();
	ASSERT_FALSE(edge.IsEmpty());
	EXPECT_GT(edge.Left, recent.Left);
	EXPECT_LE(edge.Right, 800);
	EXPECT_FALSE(click(recent));
	const auto behind = arp.LayoutButton(base::DEPTH_STATION, glm::mat4(0.f), {800, 600}, 550);
	ASSERT_FALSE(behind.IsEmpty());
	EXPECT_LE(behind.Top, 550);
	newer->SetModelPosition({.5f, 0, 0});
	const auto selected = older->GetLoopTakes().front();
	selected->Select();
	older->SetSelectDepth(base::DEPTH_LOOPTAKE);
	const auto rack = selected->GetGuiRack();
	rack->SetPosition({150, 180});
	const auto slider = rack->GetMasterSlider();
	const auto attached = layout(base::DEPTH_LOOPTAKE);
	ASSERT_FALSE(attached.IsEmpty());
	EXPECT_EQ(slider->GlobalPosition().Y - gui::GuiRack::ArpGap, attached.Top);
	EXPECT_GE(attached.Right - attached.Left, attached.Top - attached.Bottom);
	EXPECT_EQ(gui::GuiButtonParams::DefaultHeight, attached.Top - attached.Bottom);
	EXPECT_NEAR((attached.Left + attached.Right) / 2.0,
		slider->GlobalPosition().X + slider->GetSize().Width / 2.0, .5);
	rack->SetPosition({150, 205});
	EXPECT_EQ(layout(base::DEPTH_LOOPTAKE).Bottom, attached.Bottom + 25);
	older->SetSelectDepth(base::DEPTH_STATION);
	// Keep this rack clear of the lesson so the pinned button can stay put.
	older->SetModelPosition({-.7f, 0, 0});
	const auto button = layout();
	ASSERT_FALSE(button.IsEmpty());
	EXPECT_LT(button.Right, 400);
	ASSERT_TRUE(click(button));
	selected->DeSelect();
	EXPECT_EQ(button.Left, layout().Left);
	EXPECT_EQ(button.Bottom, layout().Bottom);
	ASSERT_TRUE(keys->Divert(midi::MidiEvent::MakeNoteOn(0, 0, 60, 110), 7));
	ASSERT_TRUE(keys->Divert(midi::MidiEvent::MakeNoteOff(0, 0, 60), 7));
	pump();
	ASSERT_TRUE(click(gui::ArpControls::LessonCloseBounds({800, 600})));
	pump();
	EXPECT_FALSE(selected->GetMidiLoops().front()->Arp());
	selected->Select();
	ASSERT_TRUE(click(layout()));
	selected->DeSelect();
	ASSERT_TRUE(keys->Divert(midi::MidiEvent::MakeNoteOn(0, 0, 60, 110), 7));
	ASSERT_TRUE(keys->Divert(midi::MidiEvent::MakeNoteOff(0, 0, 60), 7));
	const auto grid = gui::ArpControls::LessonBounds({800, 600});
	layout();
	ASSERT_TRUE(click({grid.Left, grid.Top - 2, grid.Left + 2, grid.Top}));
	for (int i = 0; i < 4; ++i)
	{
		ASSERT_TRUE(keys->Divert(midi::MidiEvent::MakeNoteOn(0, 0, 62, 90), 7));
		if (i < 3) ASSERT_TRUE(keys->Divert(midi::MidiEvent::MakeNoteOff(0, 0, 62), 7));
	}
	pump();
	layout(); // The held fifth shape already has a spare column to its right.
	ASSERT_TRUE(keys->Divert(midi::MidiEvent::MakeNoteOff(0, 0, 62), 7));
	ASSERT_TRUE(click({grid.Right - 2, grid.Top - 2, grid.Right, grid.Top}));
	ASSERT_TRUE(click(layout()));
	pump();
	const auto phrase = selected->GetMidiLoops().front()->Arp();
	ASSERT_TRUE(phrase);
	EXPECT_EQ(110, phrase->Steps[0].Velocity[0]);
	EXPECT_EQ(80, phrase->Steps[0].Velocity[10]);
	EXPECT_EQ(6u, phrase->Count);
	EXPECT_EQ(90, phrase->Steps[4].Velocity[2]);
	EXPECT_EQ(80, phrase->Steps[5].Velocity[10]);
	EXPECT_FALSE(newer->GetLoopTakes().front()->GetMidiLoops().front()->Arp());
	EXPECT_EQ(recent.Left, layout().Left);

	// Reopening an existing phrase must leave the keyboard playing until Learn.
	selected->Select();
	pump();
	ASSERT_TRUE(click(layout()));
	layout();
	const auto on = midi::MidiEvent::MakeNoteOn(0, 0, 64, 90);
	const auto off = midi::MidiEvent::MakeNoteOff(0, 0, 64);
	EXPECT_FALSE(keys->Divert(on, 7));
	EXPECT_FALSE(keys->Divert(off, 7));
	const auto close = gui::ArpControls::LessonCloseBounds({800, 600});
	auto tool = [&](int index) {
		const int x = grid.Left + index * 32 + 4;
		return utils::Rect2d{x, close.Bottom, x+2, close.Top};
	};
	// The new notes and gate must both be included in the copy.
	ASSERT_TRUE(click({grid.Left, grid.Top - 2, grid.Left + 2, grid.Top}));
	ASSERT_TRUE(click(tool(2)));
	const auto shortcut = layout();
	actions::TouchAction copy;
	copy.Position = {shortcut.Left+1, shortcut.Bottom+1};
	copy.Index = 2;
	ASSERT_TRUE(arp.Touch(copy));
	copy.State = actions::TouchAction::TOUCH_UP;
	ASSERT_TRUE(arp.Touch(copy));
	ASSERT_TRUE(older->LiveArpeggiator().Settings());
	EXPECT_EQ(100u, older->LiveArpeggiator().Settings()->Pattern.Gate);
	EXPECT_EQ(1u, older->LiveArpeggiator().Settings()->Pattern.Steps[0].Mask);
	EXPECT_EQ(phrase->Steps[1], older->LiveArpeggiator().Settings()->Pattern.Steps[1]);
	EXPECT_TRUE(older->LiveArpeggiator().Settings()->Pattern.Retrigger);
	ASSERT_TRUE(click(tool(0)));
	EXPECT_TRUE(keys->Divert(on, 7));
	EXPECT_TRUE(keys->Divert(off, 7));
	layout();
	ASSERT_TRUE(click(tool(0)));
	pump();
	layout();
	EXPECT_FALSE(keys->Divert(on, 7));
	EXPECT_FALSE(keys->Divert(off, 7));
	ASSERT_TRUE(selected->GetMidiLoops().front()->Arp());
	EXPECT_EQ(1u, selected->GetMidiLoops().front()->Arp()->Count);
	EXPECT_EQ(6u, older->LiveArpeggiator().Settings()->Pattern.Count);
	ASSERT_TRUE(click(close));
}

TEST(StationVisualState, LiveArpShortcutFollowsTheStationFaderAndTogglesOnlyItsInput)
{
	const auto left = MakeStation("Left"), right = MakeStation("Right");
	for (const auto& station : {left, right})
	{
		station->Init();
		station->SetVisible(true);
		station->SetRackVisibility(true, false);
		station->GetGuiRack()->SetPosition({station == left ? 300 : 950, 350});
	}
	engine::RigSnapshot rig;
	rig.Revision = 7;
	rig.InputDispatch.LiveMidi.push_back({"Keys", {left, right}});
	rig.InputDispatch.LiveMidi.push_back({"Pads", {right}});
	const auto pads = std::make_shared<midi::ArpInput>();
	gui::ArpControls arp;
	std::mutex mutex;
	const auto keys = std::make_shared<midi::ArpInput>();
	keys->Bind(rig.Revision, 81);
	auto pump = [&] { arp.Pump(mutex, {left, right}, rig, {{"Keys", keys}, {"Pads", pads}}, false); };
	pump();
	const auto rack = right->GetGuiRack();
	const auto slider = rack->GetMasterSlider();
	const auto name = rack->StationLabel();
	ASSERT_TRUE(slider && name);
	arp.LayoutStationLabel(right);
	auto click = [&](utils::Position2d position, int button = 0) {
		arp.LayoutPresentation({1600, 1200}, {}, 1150, base::DEPTH_STATION, glm::mat4(1.f), false);
		actions::TouchAction press;
		press.Touch = actions::TouchAction::TOUCH_MOUSE;
		press.Index = button;
		press.Position = position;
		const auto handled = arp.Touch(press);
		press.State = actions::TouchAction::TOUCH_UP;
		EXPECT_EQ(handled, arp.Touch(press));
		return handled;
	};
	const utils::Position2d centre{slider->GlobalPosition().X + int(slider->GetSize().Width)/2,
		name->GlobalPosition().Y - 24};
	EXPECT_GT(centre.Y - 18, slider->GlobalPosition().Y + int(slider->GetSize().Height));
	ASSERT_TRUE(click(centre));
	ASSERT_TRUE(arp.Active());
	rack->SetMasterControlsVisible(false);
	// The grid may cover the old shortcut. Its replacement must be reachable
	// even when the fader's parent is hidden.
	const auto active = arp.LayoutButton(base::DEPTH_STATION, glm::mat4(1.f), {1600, 1200}, 1150);
	ASSERT_FALSE(active.IsEmpty());
	EXPECT_TRUE(active.Intersected(gui::ArpControls::LessonBounds({1600, 1200})).IsEmpty());
	const utils::Position2d finish{(active.Left + active.Right) / 2, (active.Bottom + active.Top) / 2};
	arp.LayoutPresentation({1600, 1200}, {}, 1150, base::DEPTH_STATION, glm::mat4(1.f), false);
	EXPECT_TRUE(arp.ShortcutAt(finish));
	EXPECT_FALSE(arp.ShortcutAt({finish.X + 44, finish.Y}));
	ASSERT_TRUE(click(finish));
	EXPECT_FALSE(arp.Active());
	rack->SetMasterControlsVisible(true);
	ASSERT_TRUE(click(centre, 2));
	EXPECT_TRUE(arp.Active());
	ASSERT_TRUE(right->LiveArpeggiator().Settings());
	EXPECT_TRUE(right->LiveArpeggiator().Settings()->Pattern.Enabled);
	ASSERT_TRUE(left->LiveArpeggiator().Settings());
	EXPECT_FALSE(left->LiveArpeggiator().Settings()->Pattern.Enabled);
	ASSERT_TRUE(keys->Divert({0, 0xb0, 81, 127}, 7));
	ASSERT_TRUE(keys->Divert({0, 0xb0, 81, 0}, 7));
	pump();
	EXPECT_EQ(midi::ArpInput::Idle, keys->State());
	const auto on = midi::MidiEvent::MakeNoteOn(0, 0, 64, 90);
	const auto off = midi::MidiEvent::MakeNoteOff(0, 0, 64);
	EXPECT_FALSE(keys->Divert(on, 7));
	EXPECT_FALSE(keys->Divert(off, 7));
	const auto grid = gui::ArpControls::LessonBounds({1600, 1200});
	const auto close = gui::ArpControls::LessonCloseBounds({1600, 1200});
	const utils::Position2d learn{grid.Left + 5, close.Bottom + 5};
	auto& live = right->LiveArpeggiator();
	test::MidiLoopCapturingOutputSink sink;
	live.Begin({0, 400}, 0, 1, sink);
	for (int pitch : {60, 64, 67})
		ASSERT_TRUE(live.Accept(midi::MidiEvent::MakeNoteOn(0, 0, pitch, 90), live.InputRevision("Keys", 0), sink));
	live.End(100, sink);
	ASSERT_EQ(3u, live.Settings()->ResolvedPattern().Count);
	// The fourth quarter of the grid is the spare column for a three-step phrase.
	ASSERT_TRUE(click({grid.Left + 260, grid.Top - 3}, 2));
	EXPECT_EQ(4u, right->LiveArpeggiator().Settings()->Pattern.Count);
	EXPECT_FALSE(right->LiveArpeggiator().Settings()->Pattern.HasOverrides());
	EXPECT_EQ(1024u, right->LiveArpeggiator().Settings()->Pattern.Steps[3].Mask);
	actions::TouchAction remove;
	remove.Position = {grid.Left+90, grid.Top-3};
	remove.Modifiers = base::Action::MODIFIER_ALT;
	arp.LayoutButton(base::DEPTH_STATION, glm::mat4(1.f), {1600, 1200}, 1150);
	ASSERT_TRUE(arp.Touch(remove));
	remove.State = actions::TouchAction::TOUCH_UP;
	ASSERT_TRUE(arp.Touch(remove));
	EXPECT_EQ(3u, right->LiveArpeggiator().Settings()->Pattern.Count);
	EXPECT_EQ(4u, right->LiveArpeggiator().Settings()->Pattern.Steps[1].Mask);
	const auto initialDivision = right->LiveArpeggiator().Settings()->Fraction;
	ASSERT_TRUE(click({grid.Left + 3, grid.Bottom - 32}));
	EXPECT_EQ(initialDivision, right->LiveArpeggiator().Settings()->Fraction);
	ASSERT_TRUE(click({grid.Left + 3, grid.Top - 3}));
	EXPECT_EQ(48, right->LiveArpeggiator().Settings()->Pattern.Steps[0].Velocity[10]);
	const auto beforeDrag = right->LiveArpeggiator().Settings();
	actions::TouchAction accent;
	accent.Index = 2;
	accent.Position = {grid.Left + 3, grid.Top - 3};
	ASSERT_TRUE(arp.Touch(accent));
	actions::TouchMoveAction accentMove;
	accentMove.IsRelative = true;
	accentMove.RelativeDelta.Y = 64;
	ASSERT_TRUE(arp.Move(accentMove));
	EXPECT_EQ(64, right->LiveArpeggiator().Settings()->Pattern.Steps[0].Velocity[10]);
	accentMove.RelativeDelta.Y = -64;
	ASSERT_TRUE(arp.Move(accentMove));
	accent.State = actions::TouchAction::TOUCH_UP;
	ASSERT_TRUE(arp.Touch(accent));
	EXPECT_EQ(beforeDrag->Pattern, right->LiveArpeggiator().Settings()->Pattern);
	EXPECT_EQ(1025u, right->LiveArpeggiator().Settings()->Pattern.Steps[0].Mask);
	// A completed right-drag becomes the draw velocity, even after a cancelled preview.
	accent.State = actions::TouchAction::TOUCH_DOWN;
	ASSERT_TRUE(arp.Touch(accent));
	accentMove.RelativeDelta.Y = 64;
	ASSERT_TRUE(arp.Move(accentMove));
	accent.State = actions::TouchAction::TOUCH_UP;
	ASSERT_TRUE(arp.Touch(accent));
	accent.State = actions::TouchAction::TOUCH_DOWN;
	ASSERT_TRUE(arp.Touch(accent));
	ASSERT_TRUE(arp.Move(accentMove));
	accentMove.Origin = actions::TouchMoveAction::Provenance::CaptureCancellation;
	ASSERT_TRUE(arp.Move(accentMove));
	const utils::Position2d nextNote{grid.Left + 90, grid.Top - 3};
	ASSERT_TRUE(click(nextNote));
	EXPECT_EQ(64, right->LiveArpeggiator().Settings()->Pattern.Steps[1].Velocity[10]);
	ASSERT_TRUE(click(nextNote));
	actions::TouchAction edit;
	edit.Modifiers = base::Action::MODIFIER_SHIFT;
	edit.Position = {grid.Left + 3, grid.Top - 3};
	ASSERT_TRUE(arp.Touch(edit));
	edit.State = actions::TouchAction::TOUCH_UP;
	ASSERT_TRUE(arp.Touch(edit));
	EXPECT_EQ(100, right->LiveArpeggiator().Settings()->Pattern.Steps[0].Gate[10]);
	ASSERT_TRUE(click(edit.Position, 2));
	EXPECT_EQ(25, right->LiveArpeggiator().Settings()->Pattern.Steps[0].Gate[10]);
	EXPECT_EQ(0, right->LiveArpeggiator().Settings()->Pattern.Steps[0].Gate[0]);
	ASSERT_TRUE(click({grid.Left + 36, close.Bottom + 5}));
	EXPECT_FALSE(right->LiveArpeggiator().Settings()->Pattern.HasOverrides());
	EXPECT_EQ(100u, right->LiveArpeggiator().Settings()->Pattern.Gate);
	actions::TouchAction division;
	division.Position = {grid.Right - 30, grid.Bottom - 32};
	ASSERT_TRUE(arp.Touch(division));
	actions::TouchMoveAction slide;
	slide.IsRelative = true;
	slide.RelativeDelta.Y = -midi::MidiQuantisationDragPixelsPerStep;
	ASSERT_TRUE(arp.Move(slide));
	EXPECT_EQ(midi::MidiQuantisation::ResolveDragFraction(initialDivision, slide.RelativeDelta.Y),
		right->LiveArpeggiator().Settings()->Fraction);
	slide.RelativeDelta.Y = 400;
	ASSERT_TRUE(arp.Move(slide));
	division.State = actions::TouchAction::TOUCH_UP;
	ASSERT_TRUE(arp.Touch(division));
	EXPECT_EQ(midi::MidiQuantisationFraction::Whole, right->LiveArpeggiator().Settings()->Fraction);
	EXPECT_TRUE(right->LiveArpeggiator().Settings()->Matches("Pads", 0));
	ASSERT_TRUE(click(learn));
	ASSERT_TRUE(pads->Divert(midi::MidiEvent::MakeNoteOn(5, 0, 60, 90), 7));
	ASSERT_TRUE(pads->Divert(midi::MidiEvent::MakeNoteOff(6, 0, 60), 7));
	ASSERT_TRUE(keys->Divert(on, 7));
	ASSERT_TRUE(keys->Divert(off, 7));
	ASSERT_TRUE(click(learn));
	pump();
	EXPECT_FALSE(keys->Divert(on, 7));
	EXPECT_FALSE(keys->Divert(off, 7));
	EXPECT_EQ(2u, right->LiveArpeggiator().Settings()->Pattern.Count);
	EXPECT_EQ(16u, right->LiveArpeggiator().Settings()->Pattern.Steps[0].Mask);
	EXPECT_EQ(1u, right->LiveArpeggiator().Settings()->Pattern.Steps[1].Mask);
	ASSERT_TRUE(click({close.Left + 2, close.Bottom + 2}));
	EXPECT_TRUE(right->LiveArpeggiator().Settings()->Pattern.Enabled);
	EXPECT_TRUE(click(centre, 2));
	ASSERT_TRUE(keys->Divert({0, 0xb0, 81, 127}, 7));
	ASSERT_TRUE(keys->Divert({0, 0xb0, 81, 0}, 7));
	EXPECT_TRUE(click({close.Left + 2, close.Bottom + 2}));
	EXPECT_EQ(midi::ArpInput::Idle, keys->State());
	rack->SetPosition({1150, 350});
	EXPECT_FALSE(click(centre));
	const auto moved = centre + utils::Position2d{200, 0};
	EXPECT_TRUE(click(moved));
	EXPECT_FALSE(right->LiveArpeggiator().Settings()->Pattern.Enabled);
	EXPECT_TRUE(click(moved, 2));
	EXPECT_FALSE(right->LiveArpeggiator().Settings()->Pattern.Enabled);
	ASSERT_TRUE(click(moved));
	arp.LayoutButton(base::DEPTH_STATION, glm::mat4(1.f), {1600, 1200}, 1150);
	actions::TouchAction length;
	length.Position = {close.Left - 20, close.Bottom + 8};
	ASSERT_TRUE(arp.Touch(length));
	actions::TouchMoveAction move;
	move.IsRelative = true;
	move.RelativeDelta.Y = -40;
	ASSERT_TRUE(arp.Move(move));
	length.State = actions::TouchAction::TOUCH_UP;
	ASSERT_TRUE(arp.Touch(length));
	EXPECT_EQ(0u, right->LiveArpeggiator().Settings()->Pattern.Count);
	EXPECT_TRUE(right->LiveArpeggiator().Settings()->Pattern.Enabled);
	ASSERT_TRUE(click({close.Left + 2, close.Bottom + 2}));
	EXPECT_FALSE(right->LiveArpeggiator().Settings()->Pattern.Enabled);
}

TEST(StationVisualState, OfflineLiveArpRetainsSessionPhraseDivisionAndTap)
{
	auto station = MakeStation("synth");
	engine::RigSnapshot rig;
	gui::ArpControls controls;
	std::mutex mutex;
	auto& arp = station->LiveArpeggiator();
	auto settings = midi::LiveArpSettings::Rising("Keys");
	settings.ReplacePattern(midi::ArpPattern::Rising(5));
	settings.Fraction = midi::MidiQuantisationFraction::Third;
	arp.Set(settings);
	arp.Tap(0, 10000);
	controls.Pump(mutex, {station}, rig, {}, false);
	ASSERT_TRUE(arp.Settings());
	EXPECT_TRUE(arp.Settings()->Devices.empty());
	rig.InputDispatch.LiveMidi.push_back({"Keys", {station}});
	controls.Pump(mutex, {station}, rig, {}, false);
	ASSERT_TRUE(arp.Settings());
	EXPECT_TRUE(arp.Settings()->Matches("Keys", 0));
	EXPECT_EQ(settings.Pattern, arp.Settings()->ResolvedPattern());
	EXPECT_EQ(settings.Fraction, arp.Settings()->Fraction);
	EXPECT_EQ(10000., arp.Preview(20000, 48000).SamplesPerBeat);
}

TEST(StationVisualState, FirstRecordedArpReplacesPreviewPhaseWithMasterZero)
{
	auto station = MakeStation("synth");
	auto clock = std::make_shared<utils::Timer>();
	station->SetClock(clock);
	auto& live = station->LiveArpeggiator();
	auto settings = midi::LiveArpSettings::Rising("Keys");
	settings.Pattern.Count = 1;
	live.Set(settings);
	live.Tap(0, 4000);
	test::MidiLoopCapturingOutputSink sink;
	live.Begin(live.Preview(0, 44100), 0, 1, sink);
	live.End(450, sink);

	auto start = MakeTriggerAction(TriggerAction::TRIGGER_REC_START);
	start.MidiInputDevices = {"Keys"};
	start.MidiSample = 450;
	const auto result = station->OnAction(start);
	ASSERT_TRUE(result.IsEaten);
	station->CommitChanges();
	const auto take = station->GetLoopTakes().front();
	auto stop = MakeTriggerAction(TriggerAction::TRIGGER_REC_END, 8000);
	stop.MidiSample = 8450;
	stop.TargetId = result.TargetId;
	ASSERT_TRUE(station->OnAction(stop).IsEaten);
	ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(550, 0, 60, 81), "Keys", 8450));
	ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(2950, 0, 60), "Keys", 8450));
	station->CompleteMidiIngressPump(14000);
	ASSERT_TRUE(clock->PendingRecordingSeedOnOwner());
	EXPECT_EQ(4000u, clock->PendingRecordingSeedOnOwner()->GrainSamps);
	const auto& loop = take->GetMidiLoops().front();
	ASSERT_TRUE(loop->Arp());
	std::vector<unsigned> ticks;
	for (const auto& event : loop->ProjectPlaybackEvents())
		if (event.IsNoteOn()) ticks.push_back(event.sampleOffset);
	EXPECT_EQ((std::vector<unsigned>{1000, 2000}), ticks);
}

TEST(StationVisualState, LiveArpCopiesOnlyTheArmedStreamAtRecordStart)
{
	const auto station = MakeStation("synth");
	auto settings = midi::LiveArpSettings::Rising("Keys");
	settings.Channel = 2;
	settings.Fraction = midi::MidiQuantisationFraction::Third;
	station->LiveArpeggiator().Set(settings);
	auto start = MakeTriggerAction(TriggerAction::TRIGGER_REC_START);
	start.MidiInputDevices = {"Keys"};
	start.MidiSample = 0;
	const auto result = station->OnAction(start);
	ASSERT_TRUE(result.IsEaten);
	station->CommitChanges();
	const auto take = station->GetLoopTakes().front();
	settings.Pattern.Gate = 25;
	station->LiveArpeggiator().Set(settings);
	auto stop = MakeTriggerAction(TriggerAction::TRIGGER_REC_END, 8000);
	stop.MidiSample = 8000;
	stop.TargetId = result.TargetId;
	ASSERT_TRUE(station->OnAction(stop).IsEaten);
	for (unsigned char ch : {0, 1})
	{
		ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(100, ch, 64, 81), "Keys", 8000));
		ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(2000, ch, 64), "Keys", 8000));
	}
	station->CompleteMidiIngressPump(13000);
	EXPECT_FALSE(take->GetMidiLoops()[0]->Arp());
	const auto& recorded = take->GetMidiLoops()[1];
	ASSERT_TRUE(recorded->Arp());
	EXPECT_EQ(75u, recorded->Arp()->Gate);
	EXPECT_TRUE(recorded->Arp()->Retrigger);
	EXPECT_EQ(2u, recorded->EventCount());
	EXPECT_EQ(settings.Fraction, take->MidiQuantisation().Fraction);
	EXPECT_TRUE(station->LiveArpeggiator().Settings()->Pattern.Enabled);
	EXPECT_EQ(25u, station->LiveArpeggiator().Settings()->Pattern.Gate);
}

TEST(StationVisualState, QuickArpPinsClosingPartThroughLateIngressAndYieldsToNewRecording)
{
	const auto older = MakeStation("older"), newer = MakeStation("newer");
	const auto keys = std::make_shared<midi::ArpInput>();
	gui::ArpControls arp;
	std::mutex mutex;
	engine::RigSnapshot rig;
	rig.Revision = 7;
	keys->Bind(rig.Revision, 81);
	rig.InputDispatch.LiveMidi.push_back({"Keys", {newer, older}});
	auto pump = [&] { arp.Pump(mutex, {newer, older}, rig, {{"Keys", keys}}, false); };
	auto pedal = [&] {
		EXPECT_TRUE(keys->Divert({0, 0xb0, 81, 127}, 7));
		EXPECT_TRUE(keys->Divert({0, 0xb0, 81, 0}, 7));
	};
	auto start = MakeTriggerAction(TriggerAction::TRIGGER_REC_START);
	start.MidiSample = 0u;
	start.MidiInputDevices = {"Keys"};
	for (const auto& bus : {older, newer})
	{
		bus->SetArpReservation(arp.Reservation);
		const auto result = bus->OnAction(start);
		ASSERT_TRUE(result.IsEaten);
		bus->CommitChanges();
		const auto length = bus == older ? 4000u : 8000u;
		auto stop = MakeTriggerAction(TriggerAction::TRIGGER_REC_END, length);
		stop.MidiSample = length;
		stop.TargetId = result.TargetId;
		ASSERT_TRUE(bus->OnAction(stop).IsEaten);
	}
	pump();
	pedal();
	const auto tap = midi::MidiEvent::MakeNoteOn(0, 3, 60, 117);
	ASSERT_TRUE(keys->Divert(tap, 7));
	pedal();
	ASSERT_TRUE(keys->Divert(midi::MidiEvent::MakeNoteOff(0, 3, 60), 7));
	EXPECT_FALSE(keys->Divert(midi::MidiEvent::MakeNoteOn(0, 4, 67, 90), 7));
	EXPECT_FALSE(keys->Divert(midi::MidiEvent::MakeNoteOff(0, 4, 67), 7));
	pump();
	for (const auto& bus : {newer, older})
	{
		const auto take = bus->GetLoopTakes().front();
		ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(100, 3, 64, 80), "Keys", 8000));
		ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(2000, 3, 64), "Keys", 8000));
		bus->CompleteMidiIngressPump(13000);
		pump();
	}
	const auto stream = newer->GetLoopTakes().front()->GetMidiLoops()[3];
	ASSERT_TRUE(stream->Arp());
	EXPECT_EQ(117, stream->Arp()->Steps[0].Velocity[0]);
	EXPECT_FALSE(older->GetLoopTakes().front()->GetMidiLoops()[3]->Arp());
	actions::ActionUndoHistory history;
	arp.TransferUndo(history);
	ASSERT_TRUE(history.Undo());
	EXPECT_FALSE(stream->Arp());
	ASSERT_TRUE(history.Redo());
	ASSERT_TRUE(stream->Arp());
	EXPECT_EQ(117, stream->Arp()->Steps[0].Velocity[0]);
	pump();
	actions::KeyAction quick;
	quick.KeyChar = VK_F11;
	EXPECT_FALSE(arp.Key(quick, false));
	quick.KeyChar = VK_F12;
	EXPECT_FALSE(arp.Key(quick, false));
	quick.KeyChar = VK_F10;
	quick.IsSystem = true;
	EXPECT_FALSE(arp.Key(quick, true));
	EXPECT_TRUE(arp.Key(quick, false));
	EXPECT_TRUE(arp.Key(quick, false)); // Repeat cannot finish the lesson.
	quick.KeyActionType = actions::KeyAction::KEY_UP;
	EXPECT_TRUE(arp.Key(quick, true));
	EXPECT_TRUE(keys->Divert(tap, 7));
	start.MidiSample = 15000;
	ASSERT_TRUE(older->OnAction(start).IsEaten);
	EXPECT_TRUE(keys->Divert(midi::MidiEvent::MakeNoteOff(0, 3, 60), 7));
	EXPECT_FALSE(keys->Divert(tap, 7));
}
