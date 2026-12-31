#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <variant>

#include "gtest/gtest.h"
#include "../engine/EngineTestBuilders.h"
#include "MidiTestSinks.h"
#include "engine/LoopTake.h"
#include "engine/Scene.h"
#include "engine/Station.h"
#include "io/UserConfig.h"
#include "midi/MidiEvent.h"
#include "midi/MidiIndexedOutputSink.h"
#include "midi/MidiLoop.h"
#include "audio/PlaybackRate.h"
#include "midi/MidiQuantisation.h"
#include "utils/Timer.h"

using engine::LoopTake;
using midi::MidiEvent;
using midi::MidiLoop;
using midi::MidiQuantisationFraction;
using midi::MidiQuantisationSettings;
using engine::Scene;
using engine::SceneParams;
using utils::Timer;
using base::Audible;
using test::MakeLoopTake;
using test::MakeTestStation;
using test::MidiLoopCapturingSink;
using test::MidiLoopCapturingOutputSink;

class MidiLoopRejectingSink : public MidiLoopCapturingSink
{
public:
	unsigned int RejectAttacks = 0u;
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
	ASSERT_TRUE(loop.RecordEvent({13u, 0xb0u, 64u, 89u}));
	ASSERT_TRUE(loop.MapRecordedCaptureSamples(history, 100u, origin->Coordinate, 1.0));
	MidiEvent event;
	ASSERT_TRUE(loop.TryGetEvent(0u, event));
	EXPECT_EQ(4u, event.sampleOffset);
	ASSERT_TRUE(loop.TryGetEvent(1u, event));
	EXPECT_EQ(16u, event.sampleOffset);
	ASSERT_TRUE(loop.TryGetEvent(2u, event));
	EXPECT_EQ(18u, event.sampleOffset);
	EXPECT_EQ(89u, event.data2);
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
	auto station = MakeTestStation("midi-master");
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
	auto station = MakeTestStation("predelay-grid");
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
	station->ObservePhysicalMidiForRecording({expectedRecordingOnset + 37u, 0xb0u, 74u, 38u}, "Keys");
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
	// The CC remains off-grid even though the attack is quantised.
	const auto stream = FindRecordedMidiStream(take, "Keys", 0u);
	ASSERT_TRUE(stream);
	MidiEvent rawController{};
	ASSERT_TRUE(stream->TryGetEvent(1u, rawController));
	ASSERT_TRUE(rawController.IsControlChange());
	EXPECT_EQ(expectedRecordingOnset + 37u - effective, rawController.sampleOffset);
	std::optional<std::uint32_t> previousController;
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
		const auto controller = std::find_if(output.events.begin(), output.events.end(),
			[](const auto& captured) { return captured.event.IsControlChange(); });
		ASSERT_NE(output.events.end(), controller);
		if (previousController) EXPECT_EQ(loopLength, controller->event.sampleOffset - *previousController);
		previousController = controller->event.sampleOffset;
		EXPECT_EQ(38u, controller->event.data2);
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
	auto station = MakeTestStation("midi-master");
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
	auto station = MakeTestStation("predelay-persisted-master");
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
	auto station = MakeTestStation("reserved-master");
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
	auto station = MakeTestStation();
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

TEST(LoopTakeMidiTiming, RetainedStationMuteFlushesExternalOutputRetriesAndAdvancesPhaseWithoutPastAttackChase)
{
	class RejectFirstOff final : public MidiLoopCapturingOutputSink
	{
	public:
		bool TryOnEvent(unsigned int index,const MidiEvent& event) noexcept override
		{ if (Reject && event.IsNoteOff()) { Reject=false; return false; } OnEvent(index,event); return true; }
		bool Reject=true;
	};
	auto station=MakeTestStation(); auto take=MakeLoopTake("station-external"); station->AddTake(take);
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
