
#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <thread>
#include "gtest/gtest.h"
#include "AudioCaptureSink.h"
#include "../vst/InertVstPlugin.h"
#include "vst/ControllerEdits.h"
#include "resources/ResourceLib.h"
#include "utils/StringUtils.h"
#include "engine/Station.h"
#include "engine/Scene.h"
#include "graphics/Window.h"
#include "gui/FxPanel.h"
#include "engine/LoopTake.h"
#include "engine/Loop.h"
#include "engine/PerformanceGroupService.h"
#include "engine/RigSnapshot.h"
#include "engine/Trigger.h"
#include "audio/ChannelMixer.h"
#include "audio/AudioMixer.h"
#include "audio/AudioHost.h"
#include "ninjam/NinjamTimingCoordinator.h"
#include "midi/MidiLoop.h"
#include "actions/TriggerAction.h"
#include "actions/GuiAction.h"
#ifdef _DEBUG
#include <crtdbg.h>
#endif

using engine::Station;
using engine::StationParams;
using engine::LoopTake;
using engine::LoopTakeParams;
using engine::Loop;
using engine::LoopParams;
using engine::Trigger;
using engine::TriggerParams;
using audio::ChannelMixer;
using audio::ChannelMixerParams;
using audio::AudioMixerParams;
using audio::MergeMixBehaviourParams;
using audio::WireMixBehaviourParams;
using base::Audible;
using base::AudioWriteRequest;
using actions::TriggerAction;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static constexpr auto READBLOCK_SOURCE = Audible::AUDIOSOURCE_MIXER;

// Creates a Station managed by shared_ptr (required for shared_from_this).
static std::shared_ptr<Station> MakeStation(unsigned int numChans)
{
	StationParams stationParams;
	stationParams.Size = { 200, 200 };
	stationParams.FadeSamps = constants::DefaultFadeSamps;

	MergeMixBehaviourParams mergeParams;
	auto mixerParams = Station::GetMixerParams(stationParams.Size, mergeParams);
	auto station = std::make_shared<Station>(stationParams, mixerParams);

	station->SetNumBusChannels(numChans);
	station->SetNumDacChannels(numChans);

	return station;
}

// Creates a LoopTake managed by shared_ptr.
static std::shared_ptr<LoopTake> MakeTake()
{
	LoopTakeParams takeParams;
	takeParams.Size = { 100, 100 };
	takeParams.FadeSamps = constants::DefaultFadeSamps;

	MergeMixBehaviourParams mergeParams;
	auto mixerParams = LoopTake::GetMixerParams(takeParams.Size, mergeParams);
	return std::make_shared<LoopTake>(takeParams, mixerParams);
}

// Creates a ChannelMixer with N input and output channels.
static ChannelMixer MakeChannelMixer(unsigned int numChans, unsigned int bufSize)
{
	ChannelMixerParams p;
	p.InputBufferSize = bufSize;
	p.OutputBufferSize = bufSize;
	p.NumInputChannels = numChans;
	p.NumOutputChannels = numChans;
	return ChannelMixer(p);
}

// Deterministic pseudo-random sample in the range (-1.0, 1.0).
// Uses a simple LCG-style hash to avoid depending on rand() state.
static float TestSample(unsigned int index, unsigned int multiplier = 7)
{
	const auto wrapped = static_cast<int>(((index + 1u) * multiplier) % 2000u);
	return static_cast<float>(wrapped - 1000) / 1001.0f;
}

// Fills an interleaved buffer with deterministic non-zero test data.
// buf must have space for numChans * numSamps floats.
static void FillTestData(float* buf, unsigned int numChans, unsigned int numSamps,
	unsigned int blockIndex = 0)
{
	for (unsigned int s = 0; s < numSamps; s++)
	{
		for (unsigned int c = 0; c < numChans; c++)
		{
			auto globalIndex = blockIndex * numSamps + s;
			buf[s * numChans + c] = TestSample(globalIndex, (c + 1) * 7);
		}
	}
}

// Write one block through the ADC -> Station pipeline.
static void WriteBlock(ChannelMixer& chanMixer,
	const std::shared_ptr<Station>& station,
	float* inBuf, unsigned int numChans, unsigned int numSamps)
{
	chanMixer.FromAdc(inBuf, numChans, numSamps);
	chanMixer.InitPlay(0, numSamps);
	chanMixer.WriteToSink(
		std::dynamic_pointer_cast<base::MultiAudioSink>(station), numSamps);
	chanMixer.Source()->EndMultiPlay(numSamps);
	station->EndMultiWrite(numSamps, true, Audible::AUDIOSOURCE_ADC);
}

// Read one block from the Station -> DAC pipeline.
static void ReadBlock(ChannelMixer& chanMixer,
	const std::shared_ptr<Station>& station,
	float* outBuf, unsigned int numChans, unsigned int numSamps)
{
	station->Zero(numSamps, READBLOCK_SOURCE);
	chanMixer.Sink()->Zero(numSamps, READBLOCK_SOURCE);
	station->WriteBlock(chanMixer.Sink(), nullptr, 0, numSamps);
	chanMixer.ToDac(outBuf, numChans, numSamps);
	chanMixer.Sink()->EndMultiWrite(numSamps, true, READBLOCK_SOURCE);
	station->EndMultiPlay(numSamps);
}

static void SetRackLevel(base::ActionReceiver& receiver, unsigned int index, double level)
{
	actions::GuiAction action;
	action.ElementType = actions::GuiAction::ACTIONELEMENT_RACK;
	action.Index = index;
	action.Data = actions::GuiAction::GuiDouble(level);
	receiver.OnAction(action);
}

static void SetRackRoutes(base::ActionReceiver& receiver,
	const std::vector<std::pair<unsigned int, unsigned int>>& connections)
{
	actions::GuiAction action;
	action.ElementType = actions::GuiAction::ACTIONELEMENT_RACK;
	action.Index = 0;
	action.Data = actions::GuiAction::GuiConnections{ connections };
	receiver.OnAction(action);
}

static AudioWriteRequest MakeLoopWriteRequest(const std::vector<float>& samples)
{
	AudioWriteRequest writeReq;
	writeReq.samples = samples.data();
	writeReq.numSamps = static_cast<unsigned int>(samples.size());
	writeReq.stride = 1;
	writeReq.fadeCurrent = 0.0f;
	writeReq.fadeNew = 1.0f;
	writeReq.source = Audible::AUDIOSOURCE_ADC;
	return writeReq;
}

static void WriteLoopSamples(Loop& loop, const std::vector<float>& samples)
{
	const auto writeReq = MakeLoopWriteRequest(samples);
	loop.OnBlockWrite(writeReq, 0);
	loop.EndWrite(writeReq.numSamps, true);
}

static void WriteLoopSamples(const std::shared_ptr<Loop>& loop, const std::vector<float>& samples)
{
	WriteLoopSamples(*loop, samples);
}

static std::vector<float> MakeLoopRamp(unsigned long loopLength, float step)
{
	std::vector<float> samples(constants::MaxLoopFadeSamps + loopLength, 0.0f);
	for (unsigned long i = 0; i < loopLength; ++i)
		samples[constants::MaxLoopFadeSamps + i] = static_cast<float>(i + 1u) * step;
	return samples;
}

static bool HasNonZero(const float* buf, unsigned int count)
{
	for (unsigned int i = 0; i < count; i++)
	{
		if (buf[i] != 0.0f)
			return true;
	}
	return false;
}

static bool IsAllZero(const float* buf, unsigned int count)
{
	return !HasNonZero(buf, count);
}

// ===========================================================================
// Write-path tests
// ===========================================================================

// 1. Single channel: write one block through ADC -> Station -> Take -> Loop,
//    verify that samples are recorded.
TEST(AudioFlow, SingleChannel_WriteBlockReachesLoop)
{
	const unsigned int numChans = 1;
	const unsigned int blockSize = 512;

	auto station = MakeStation(numChans);
	auto take = MakeTake();
	station->AddTake(take);
	take->Record({ 0 }, "test");
	station->CommitChanges();

	auto chanMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);

	std::vector<float> inBuf(numChans * blockSize);
	FillTestData(inBuf.data(), numChans, blockSize);

	WriteBlock(chanMixer, station, inBuf.data(), numChans, blockSize);

	ASSERT_EQ(take->NumRecordedSamps(), blockSize);
}

// 2. Single channel: write multiple blocks, verify cumulative recording.
TEST(AudioFlow, SingleChannel_WriteMultiBlockAccumulates)
{
	const unsigned int numChans = 1;
	const unsigned int blockSize = 512;
	const unsigned int numBlocks = 4;

	auto station = MakeStation(numChans);
	auto take = MakeTake();
	station->AddTake(take);
	take->Record({ 0 }, "test");
	station->CommitChanges();

	auto chanMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);

	std::vector<float> inBuf(numChans * blockSize);
	for (unsigned int b = 0; b < numBlocks; b++)
	{
		FillTestData(inBuf.data(), numChans, blockSize, b);
		WriteBlock(chanMixer, station, inBuf.data(), numChans, blockSize);
	}

	ASSERT_EQ(take->NumRecordedSamps(),
		static_cast<unsigned long>(blockSize) * numBlocks);
}

TEST(AudioFlow, TriggerPunchActionsMuteSourceTakeAndToggleTargetState)
{
	const unsigned int numChans = 1;

	auto station = MakeStation(numChans);
	auto sourceTake = station->AddTake();
	auto targetTake = station->AddTake();
	station->CommitChanges();

	targetTake->Overdub({ 0u }, "test");
	ASSERT_EQ(LoopTake::STATE_OVERDUBBING, targetTake->TakeState());
	ASSERT_FALSE(sourceTake->IsMuted());

	TriggerAction punchIn;
	punchIn.ActionType = TriggerAction::TRIGGER_PUNCHIN_START;
	punchIn.SourceId = sourceTake->Id();
	punchIn.TargetId = targetTake->Id();

	auto punchInResult = station->OnAction(punchIn);
	ASSERT_TRUE(punchInResult.IsEaten);
	EXPECT_EQ(LoopTake::STATE_PUNCHEDIN, targetTake->TakeState());
	EXPECT_TRUE(sourceTake->IsMuted());

	TriggerAction punchOut;
	punchOut.ActionType = TriggerAction::TRIGGER_PUNCHIN_END;
	punchOut.SourceId = sourceTake->Id();
	punchOut.TargetId = targetTake->Id();

	auto punchOutResult = station->OnAction(punchOut);
	ASSERT_TRUE(punchOutResult.IsEaten);
	EXPECT_EQ(LoopTake::STATE_OVERDUBBING, targetTake->TakeState());
	EXPECT_FALSE(sourceTake->IsMuted());
}

TEST(AudioFlow, TriggerBounceRoutesSourceLoopsToMatchingTargetChannels)
{
	const unsigned int numChans = 2u;
	const unsigned int blockSize = 16u;
	const unsigned long loopLength = 64ul;
	const unsigned long totalRecord = constants::MaxLoopFadeSamps + loopLength;

	auto sourceTake = MakeTake();
	sourceTake->SetNumBusChannels(numChans);
	sourceTake->Record({}, "test");
	auto sourceLoop0 = sourceTake->AddLoop(0u, "test");
	auto sourceLoop1 = sourceTake->AddLoop(1u, "test");
	sourceLoop0->Record();
	sourceLoop1->Record();
	sourceTake->CommitChanges();

	std::vector<float> sourceData0(totalRecord, 0.0f);
	std::vector<float> sourceData1(totalRecord, 0.0f);
	for (unsigned long i = constants::MaxLoopFadeSamps; i < totalRecord; ++i)
	{
		auto sampleIndex = static_cast<float>((i - constants::MaxLoopFadeSamps) + 1ul);
		sourceData0[i] = sampleIndex * 0.01f;
		sourceData1[i] = sampleIndex * 0.02f;
	}

	WriteLoopSamples(sourceLoop0, sourceData0);
	WriteLoopSamples(sourceLoop1, sourceData1);
	sourceTake->Play(constants::MaxLoopFadeSamps, loopLength, 0u);

	auto targetTake = MakeTake();
	targetTake->SetNumBusChannels(numChans);
	targetTake->Overdub({ 0u, 1u }, "test");
	targetTake->CommitChanges();

	// Align writes to the playable loop region [MaxLoopFadeSamps, ...).
	targetTake->EndMultiWrite(constants::MaxLoopFadeSamps, true, Audible::AUDIOSOURCE_BOUNCE);

	TriggerParams trigParams;
	trigParams.InputChannels = { 0u };
	auto trigger = std::make_shared<Trigger>(trigParams);

	sourceTake->WriteBlock(targetTake, trigger, 0, blockSize);
	targetTake->EndMultiWrite(blockSize, true, Audible::AUDIOSOURCE_BOUNCE);
	targetTake->Play(constants::MaxLoopFadeSamps, loopLength, 0u);

	auto sink = std::make_shared<test::MultiChannelCaptureSink>(2u, blockSize);
	targetTake->WriteBlock(sink, nullptr, 0, blockSize);
	targetTake->EndMultiPlay(blockSize);

	for (unsigned int s = 0u; s < blockSize; ++s)
	{
		ASSERT_FLOAT_EQ(sink->Samples(0u)[s], static_cast<float>(s + 1u) * 0.01f);
		ASSERT_FLOAT_EQ(sink->Samples(1u)[s], static_cast<float>(s + 1u) * 0.02f);
	}
}

TEST(AudioFlow, LinkedOverdubBouncesDrySlotsAndAppliesInheritedGainOnce)
{
	const unsigned int numChans = 2u;
	const unsigned int blockSize = 16u;
	const unsigned long loopLength = 64ul;
	const unsigned long totalRecord = constants::MaxLoopFadeSamps + loopLength;

	auto sourceTake = MakeTake();
	sourceTake->SetNumBusChannels(numChans);
	sourceTake->Record({}, "test");
	auto sourceLoop0 = sourceTake->AddLoop(0u, "test");
	auto sourceLoop1 = sourceTake->AddLoop(1u, "test");
	sourceLoop0->Record();
	sourceLoop1->Record();
	sourceTake->CommitChanges();

	std::vector<float> sourceData0(totalRecord, 0.0f);
	std::vector<float> sourceData1(totalRecord, 0.0f);
	for (unsigned long i = constants::MaxLoopFadeSamps; i < totalRecord; ++i)
	{
		auto sampleIndex = static_cast<float>((i - constants::MaxLoopFadeSamps) + 1ul);
		sourceData0[i] = sampleIndex * 0.01f;
		sourceData1[i] = sampleIndex * -.03f;
	}

	WriteLoopSamples(sourceLoop0, sourceData0);
	WriteLoopSamples(sourceLoop1, sourceData1);
	sourceTake->Play(constants::MaxLoopFadeSamps, loopLength, 0u);

	ASSERT_TRUE(sourceTake->ToggleStereoLink(0));
	ASSERT_TRUE(sourceTake->SetChannelControl(0, .75));
	ASSERT_TRUE(sourceTake->SetChannelControl(1, -.5));
	sourceLoop0->Mixer()->Offset(4096);
	sourceLoop1->Mixer()->Offset(4096);
	auto targetTake = MakeTake();
	targetTake->SetNumBusChannels(numChans);
	targetTake->Overdub({ 0u, 1u }, "test", {}, {}, sourceTake);
	targetTake->CommitChanges();
	ASSERT_EQ(targetTake->GetStereoLinks(), sourceTake->GetStereoLinks());
	for (auto& loop : targetTake->GetLoops()) loop->Mixer()->Offset(4096);

	// Align writes to the playable loop region [MaxLoopFadeSamps, ...).
	targetTake->EndMultiWrite(constants::MaxLoopFadeSamps, true, Audible::AUDIOSOURCE_BOUNCE);

	TriggerParams trigParams;
	trigParams.InputChannels = { 0u };
	auto trigger = std::make_shared<Trigger>(trigParams);

	sourceTake->WriteBlock(targetTake, trigger, 0, blockSize);
	targetTake->EndMultiWrite(blockSize, true, Audible::AUDIOSOURCE_BOUNCE);
	targetTake->Play(constants::MaxLoopFadeSamps, loopLength, 0u);

	auto sink = std::make_shared<test::MultiChannelCaptureSink>(2u, blockSize);
	targetTake->WriteBlock(sink, nullptr, 0, blockSize);
	targetTake->EndMultiPlay(blockSize);

	for (unsigned int s = 0u; s < blockSize; ++s)
	{
		ASSERT_FLOAT_EQ(sink->Samples(0u)[s], static_cast<float>(s + 1u) * 0.01f * .75f);
		ASSERT_FLOAT_EQ(sink->Samples(1u)[s], static_cast<float>(s + 1u) * -.03f * .375f);
	}
}

TEST(AudioFlow, OverdubPreservesSourceSlotsAfterInputRouteShrinks)
{
	const unsigned int blockSize = 16u;
	const unsigned long loopLength = 64ul;
	const unsigned long totalRecord = constants::MaxLoopFadeSamps + loopLength;

	auto sourceTake = MakeTake();
	sourceTake->Record({}, "test");
	auto sourceLoop0 = sourceTake->AddLoop(0u, "test");
	auto sourceLoop1 = sourceTake->AddLoop(1u, "test");
	sourceLoop0->Record();
	sourceLoop1->Record();
	sourceTake->CommitChanges();
	std::vector<float> sourceData0(totalRecord, 0.0f);
	std::vector<float> sourceData1(totalRecord, 0.0f);
	std::fill(sourceData0.begin() + constants::MaxLoopFadeSamps, sourceData0.end(), 0.25f);
	std::fill(sourceData1.begin() + constants::MaxLoopFadeSamps, sourceData1.end(), 0.5f);
	WriteLoopSamples(sourceLoop0, sourceData0);
	WriteLoopSamples(sourceLoop1, sourceData1);
	sourceTake->Play(constants::MaxLoopFadeSamps, loopLength, 0u);

	auto targetTake = MakeTake();
	targetTake->Overdub({ 4u }, "test", {}, {}, sourceTake);
	targetTake->CommitChanges();
	ASSERT_EQ(2u, targetTake->GetLoops().size());
	targetTake->EndMultiWrite(constants::MaxLoopFadeSamps, true, Audible::AUDIOSOURCE_BOUNCE);
	auto trigger = std::make_shared<Trigger>(TriggerParams{});
	sourceTake->WriteBlock(targetTake, trigger, 0, blockSize);
	targetTake->EndMultiWrite(blockSize, true, Audible::AUDIOSOURCE_BOUNCE);

	targetTake->TriggerPunchInAudio();
	std::vector<float> adcSamples(blockSize, 0.75f);
	AudioWriteRequest adcRequest;
	adcRequest.samples = adcSamples.data();
	adcRequest.numSamps = blockSize;
	adcRequest.stride = 1u;
	adcRequest.fadeNew = 1.0f;
	adcRequest.source = Audible::AUDIOSOURCE_ADC;
	targetTake->OnBlockWriteChannel(0u, adcRequest, 0);
	targetTake->OnBlockWriteChannel(4u, adcRequest, 0);
	targetTake->EndMultiWrite(blockSize, true, Audible::AUDIOSOURCE_ADC);
	targetTake->Play(constants::MaxLoopFadeSamps, loopLength, 0u);

	const auto firstSlot = targetTake->GetLoops()[0]->ExportSamples();
	const auto secondSlot = targetTake->GetLoops()[1]->ExportSamples();
	ASSERT_EQ(loopLength, firstSlot.size());
	ASSERT_EQ(loopLength, secondSlot.size());
	for (auto sample = 0u; sample < blockSize; ++sample)
	{
		EXPECT_FLOAT_EQ(0.25f, firstSlot[sample]);
		EXPECT_FLOAT_EQ(0.5f, secondSlot[sample]);
		EXPECT_FLOAT_EQ(0.75f, firstSlot[blockSize + sample]);
		EXPECT_FLOAT_EQ(0.0f, secondSlot[blockSize + sample]);
	}
}

// Deterministic additive overdub writer. The production capture routing, cursor,
// coverage, completion and render paths below remain unchanged by the fixture.
class AudioFlowAdditiveBounceWriter final : public base::BounceWriter
{
public:
	void WriteBlock(const std::shared_ptr<base::MultiAudioSink> dest,
		const float* samples, unsigned int count, unsigned int channel) override
	{
		AudioWriteRequest request;
		request.samples = samples; request.numSamps = count; request.stride = 1u;
		request.fadeNew = 1.0f; request.fadeCurrent = 1.0f;
		request.source = Audible::AUDIOSOURCE_BOUNCE;
		dest->OnBlockWriteChannel(channel, request, 0);
	}
};

TEST(AudioFlow, RetainedEmptyStationCapturesAudioAndAdvancesPlaybackButFirstCompletedBlockIsSilent)
{
	constexpr auto block=16u; constexpr auto length=128u;
	auto station=MakeStation(1u); station->SetupBuffers(block); station->Mute(); auto take=station->AddTake(); take->Record({0u},"muted-capture"); station->CommitChanges();
	constexpr auto captureBlock=block;
	auto mixer=MakeChannelMixer(1u,constants::MaxBlockSize); std::vector<float> input(captureBlock,0.25f);
	const auto total=constants::MaxLoopFadeSamps+length;
	for (auto at=0u; at<total; at+=captureBlock) WriteBlock(mixer,station,input.data(),1u,std::min(captureBlock,total-at));
	EXPECT_EQ(total,take->NumRecordedSamps()); take->Play(constants::MaxLoopFadeSamps,length,0u); station->CommitChanges(); take->UnMute();
	const auto loop=take->GetLoops().front(); EXPECT_TRUE(take->IsMuted()); EXPECT_TRUE(loop->IsMuted());
	EXPECT_FALSE(take->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED); EXPECT_FALSE(loop->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED);
	std::array<float,block> output{}; const auto before=loop->BodyPlayIndex(); ReadBlock(mixer,station,output.data(),1u,block);
	EXPECT_TRUE(std::all_of(output.begin(),output.end(),[](float value){return value==0.0f;}));
	EXPECT_EQ((before+block)%length,loop->BodyPlayIndex());
	auto bounced=std::make_shared<test::MultiChannelCaptureSink>(block); take->WriteBlock(bounced,std::make_shared<AudioFlowAdditiveBounceWriter>(),0,block);
	EXPECT_TRUE(HasNonZero(bounced->Samples().data(),block)); // Parent gate does not alter captured/bounce source samples.
	for (auto frame=0u; frame<8u; ++frame)
	{ output.fill(0.0f); ReadBlock(mixer,station,output.data(),1u,block); EXPECT_FALSE(HasNonZero(output.data(),block)); }
	station->UnMute(); ASSERT_FALSE(take->IsMuted()); ASSERT_FALSE(loop->IsMuted()); bool audible=false;
	for (auto frame=0u; frame<16u; ++frame)
	{ output.fill(0.0f); ReadBlock(mixer,station,output.data(),1u,block); audible |= HasNonZero(output.data(),block); }
	EXPECT_TRUE(audible);
}

TEST(AudioFlow, RetainedParentSurvivesOverdubPunchCompletionAndReplacementAudition)
{
	auto station=MakeStation(1u); station->Mute(); auto source=station->AddTake(); auto target=station->AddTake(); station->CommitChanges();
	target->Overdub({0u},"parent-overdub"); TriggerAction in; in.ActionType=TriggerAction::TRIGGER_PUNCHIN_START; in.SourceId=source->Id(); in.TargetId=target->Id();
	ASSERT_TRUE(station->OnAction(in).IsEaten); EXPECT_EQ(LoopTake::STATE_PUNCHEDIN,target->TakeState());
	TriggerAction out; out.ActionType=TriggerAction::TRIGGER_PUNCHIN_END; out.SourceId=source->Id(); out.TargetId=target->Id();
	ASSERT_TRUE(station->OnAction(out).IsEaten); EXPECT_EQ(LoopTake::STATE_OVERDUBBING,target->TakeState());
	EXPECT_TRUE(source->IsMuted()); source->UnMute(); target->UnMute(); EXPECT_TRUE(source->IsMuted()); EXPECT_TRUE(target->IsMuted());
	target->AcquireReplacementSourceMute(source); source->UnMute(); EXPECT_TRUE(source->IsMuted()); EXPECT_FALSE(source->IsUserOrSourceMuted());
	target->Play(0u,128u,0u); target->UnMute(); EXPECT_TRUE(target->IsMuted()); EXPECT_TRUE(station->RetainedMuted());
	station->UnMute(); EXPECT_FALSE(source->IsMuted()); EXPECT_FALSE(target->IsMuted());
}

class AudioFlowTemporaryPlaybackRegression
{
public:
	struct Result
	{
		std::vector<float> Exported, Dac;
		bool ExplicitSourceAccepted = false, OtherMaterialUnchanged = false;
		bool SourceAndNewMidi = false, LaterMidiUnchanged = false;
		bool RightCaptureComplete = false;
		std::vector<float> SecondChannel;
		std::vector<bool> Complete;
		std::vector<unsigned int> CompletionEdges;
		unsigned int HistoryReads = 0u;
		bool DelayedPunchOpened = false, DelayedPunchClosed = false;
	};

	static Result CapturePunch(bool temporary, int delay, bool productionTrigger = false, bool explicitSource = false, bool mixedStereo = false)
	{
		constexpr unsigned int trigger = 1024u, length = 2048u;
		constexpr unsigned int inputLatency = 11u, outputLatency = 23u, block = 128u;
		io::UserConfig config;
		config.Audio.SampleRate = 48000u;
		const auto age = config.TriggerLoopAlignmentSamps(48000u);
		constexpr unsigned int punchStart = trigger + 333u, punchEnd = trigger + 1031u;
		const auto seam = delay > 0 ? static_cast<unsigned int>(delay + (productionTrigger ? 480 : 10)) : 0u;
		const auto deadline = trigger + length - seam + age;
		const auto channels = mixedStereo ? 2u : 1u;
		auto station = MakeStation(channels);
		auto source = MakeTake(); source->SetNumBusChannels(channels);
		source->Record({}, "old", mixedStereo ? std::vector<unsigned int>{3u} : std::vector<unsigned int>{},
			mixedStereo ? std::vector<std::string>{"Keys"} : std::vector<std::string>{});
		auto sourceLoop = source->AddLoop(0u, "old"); sourceLoop->Record();
		std::vector<float> old(constants::MaxLoopFadeSamps + length, 0.0f);
		old[constants::MaxLoopFadeSamps + 77u] = 0.25f;
		WriteLoopSamples(sourceLoop, old);
		std::shared_ptr<Loop> secondSourceLoop;
		std::vector<float> secondBefore;
		if (mixedStereo)
		{
			secondSourceLoop = source->AddLoop(1u, "old-stereo"); secondSourceLoop->Record();
			std::vector<float> second(constants::MaxLoopFadeSamps + length, 0.0f);
			std::fill(second.begin() + constants::MaxLoopFadeSamps, second.end(), 0.375f);
			WriteLoopSamples(secondSourceLoop, second);
			source->EndMultiWrite(length, true, Audible::AUDIOSOURCE_ADC);
			EXPECT_TRUE(source->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(10u, 3u, 60u, 100u), "Keys", length));
			EXPECT_TRUE(source->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(90u, 3u, 60u), "Keys", length));
			station->SetAllowedMidiChannels({4u});
		}
		source->Play(constants::MaxLoopFadeSamps, length, 0u); source->CommitChanges();
		if (mixedStereo)
		{
			secondBefore = secondSourceLoop->ExportSamples();
			EXPECT_EQ(length, secondBefore.size());
			EXPECT_EQ(1u, secondSourceLoop->LoopChannel());
			EXPECT_TRUE(HasNonZero(secondBefore.data(), static_cast<unsigned int>(secondBefore.size())))
				<< "Completed source A right channel must contain authored material before trigger admission";
			auto probe = std::make_shared<test::MultiChannelCaptureSink>(2u, block);
			source->WriteBlock(probe, std::make_shared<AudioFlowAdditiveBounceWriter>(), 0, block);
			EXPECT_TRUE(HasNonZero(probe->Samples(1u).data(), block))
				<< "Source A must actually bounce its right slot before delayed mixed capture";
		}
		std::shared_ptr<LoopTake> target;
		station->AddTake(source);
		std::shared_ptr<LoopTake> latest;
		std::vector<float> latestBefore;
		if (explicitSource)
		{
			latest = MakeTake(); latest->Record({0u}, "latest-B",
				mixedStereo ? std::vector<unsigned int>{3u} : std::vector<unsigned int>{},
				mixedStereo ? std::vector<std::string>{"Keys"} : std::vector<std::string>{}); latest->CommitChanges();
			std::vector<float> other(constants::MaxLoopFadeSamps + length * 2u, 0.0f);
			std::fill(other.begin() + constants::MaxLoopFadeSamps, other.end(), 0.875f);
			WriteLoopSamples(latest->GetLoops().front(), other);
			if (mixedStereo)
			{
				latest->EndMultiWrite(length * 2u, true, Audible::AUDIOSOURCE_ADC);
				EXPECT_TRUE(latest->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(10u, 3u, 67u, 100u), "Keys", length * 2u));
				EXPECT_TRUE(latest->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(90u, 3u, 67u), "Keys", length * 2u));
			}
			latest->Play(constants::MaxLoopFadeSamps, length * 2u, 0u);
			station->AddTake(latest);
			latestBefore = latest->GetLoops().front()->ExportSamples();
		}
		if (!productionTrigger)
		{
			target = MakeTake(); target->SetNumBusChannels(1u);
			target->ConfigureTriggerCapture({trigger, delay, 256u, age, seam});
			target->Overdub({0u}, "new", {}, {}, source); target->CommitChanges();
			target->SetActiveBounce(source, std::make_shared<AudioFlowAdditiveBounceWriter>());
			station->AddTake(target);
		}
		station->SetVisible(true); station->SetEnabled(true); station->CommitChanges();
		auto mixer = MakeChannelMixer(channels, age + 2u * block);
		audio::AudioStreamParams stream;
		stream.SampleRate = 48000u; stream.InputLatency = inputLatency; stream.OutputLatency = outputLatency;
		engine::DualBinding activate, ditch;
		activate.SetDown(engine::TriggerBinding(engine::TRIGGER_KEY, 49u, 1u), true);
		ditch.SetRelease(engine::TriggerBinding(engine::TRIGGER_KEY, 50u, 0u), true);
		TriggerParams triggerParams;
		triggerParams.Activate = {activate}; triggerParams.Ditch = {ditch};
		if (mixedStereo) triggerParams.MidiInputDevices = {"Keys"};
		triggerParams.InputChannels = {0u}; triggerParams.PreDelayMs = static_cast<double>(delay) / 48.0;
		auto realTrigger = std::make_shared<Trigger>(triggerParams); realTrigger->SetReceiver(station);
		if (mixedStereo) source->BeginCaptureAudioBoundary(0u, 0u, 0u);
		if (explicitSource && !realTrigger->BindNextOverdubSource(station, source)) return {};
		const auto key = [&](unsigned int value, unsigned int down) {
			base::Action action; action.SetUserConfig(config); action.SetAudioParams(stream);
			realTrigger->OnEvent(engine::TRIGGER_KEY, value, down, action);
		};
		Result result;
		// Split physical and delayed edges inside nominal blocks. Real-trigger
		// mode schedules both target state and writer fades through OnTick.
		for (unsigned int start = 0u; start < deadline + 2u * block;)
		{
			unsigned int end = (std::min)(start + block, deadline + 2u * block);
			for (const auto edge : {trigger, trigger + 1u, trigger + length, punchStart, punchEnd,
				punchStart + age, punchEnd + age, punchStart + 16u, punchStart + 32u, deadline})
				if (edge > start && edge < end) end = edge;
			const auto count = end - start;
			if (productionTrigger)
			{
				station->BeginCaptureAudioBoundary(start, start, start);
				if (start == trigger)
				{
					key(50u, 1u); key(49u, 1u);
					target = station->GetLoopTakes().back(); station->CommitChanges();
					if (target == source) return {};
				}
				if (start == trigger + 1u) key(49u, 0u);
				if (start == punchStart) key(49u, 1u);
				if (start == punchEnd) key(49u, 0u);
				if (start == trigger + length) { key(50u, 1u); key(49u, 1u); }
			}
			if (start >= trigger) target->BeginCaptureAudioBoundary(start, start, start);
			if (mixedStereo && start == punchStart + 16u)
				EXPECT_TRUE(target->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(start, 3u, 62u, 100u), "Keys", start));
			if (mixedStereo && start == punchStart + 32u)
				EXPECT_TRUE(target->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(start, 3u, 62u), "Keys", start));
			if (!productionTrigger && start == punchStart + age) target->TriggerPunchInAudio();
			if (!productionTrigger && start == punchEnd + age) target->TriggerPunchOutAudio();
			if (start == punchStart + age) result.DelayedPunchOpened = target->IsPunchInActive();
			if (start == punchEnd + age) result.DelayedPunchClosed = !target->IsPunchInActive();
			if (!productionTrigger && start == trigger + length)
			{
				target->Play(constants::MaxLoopFadeSamps, length, 0u, 0, false, outputLatency);
			}
			std::array<float, block * 2u> input{};
			for (auto i = 0u; i < count; ++i)
			{
				const auto physical = static_cast<std::int64_t>(start) + i - inputLatency;
				if (physical == punchStart || physical == punchEnd - 1u || physical == punchStart + 350u) input[i * channels] = 0.75f;
				if (physical == punchStart - 1u || physical == punchEnd) input[i * channels] = 9.0f;
			}
			mixer.FromAdc(input.data(), channels, count);
			audio::DacRenderContext dac{mixer.ObserveInputHistory(start, count, inputLatency, true)};
			dac.History.ReadCount = &result.HistoryReads;
			mixer.InitPlay(age - inputLatency, count);
			mixer.Source()->SetSourceType(Audible::AUDIOSOURCE_ADC);
			if (start >= trigger)
			{
				mixer.WriteToSink(station, count);
				station->OnBounce(count, config, stream);
				station->EndMultiWrite(count, true, Audible::AUDIOSOURCE_BOUNCE);
			}
			mixer.Source()->EndMultiPlay(count);
			station->Zero(count, Audible::AUDIOSOURCE_LOOPS);
			mixer.Sink()->Zero(count, Audible::AUDIOSOURCE_LOOPS);
			station->WriteBlock(mixer.Sink(), nullptr, 0, count, start, temporary ? &dac : nullptr);
			std::array<float, block * 2u> output{}; mixer.ToDac(output.data(), channels, count);
			result.Dac.insert(result.Dac.end(), output.begin(), output.begin() + count * channels);
			station->EndMultiPlay(count);
			mixer.Sink()->EndMultiWrite(count, true, Audible::AUDIOSOURCE_LOOPS);
			if (productionTrigger) realTrigger->OnTick(utils::Timer::GetTime(), count, config, stream);
			if (start >= trigger)
			{
				result.Complete.push_back(target->GetLoops().front()->TriggerCaptureComplete());
				for (const auto& job : target->CommitChanges())
				{
					if (job.JobActionType == actions::JobAction::JOB_ENDRECORDING)
						result.CompletionEdges.push_back(end);
					target->OnAction(job);
				}
			}
			start = end;
		}
		if (mixedStereo) station->CompleteMidiIngressPump(deadline + 2u * block);
		result.Exported = target->GetLoops().front()->ExportSamples();
		if (explicitSource)
		{
			const auto history = realTrigger->GetTakes();
			result.ExplicitSourceAccepted = !history.empty() && history.back().SourceTakeId == source->Id()
				&& !realTrigger->HasExplicitNextOverdubSource();
			result.OtherMaterialUnchanged = latest->GetLoops().front()->ExportSamples() == latestBefore
				&& sourceLoop->ExportSamples() == std::vector<float>(old.begin() + constants::MaxLoopFadeSamps, old.end());
		}
		if (mixedStereo)
		{
			EXPECT_EQ(2u, target->GetLoops().size());
			if (target->GetLoops().size() > 1u) result.RightCaptureComplete = target->GetLoops()[1]->TriggerCaptureComplete();
			if (target->GetLoops().size() > 1u) result.SecondChannel = target->GetLoops()[1]->ExportSamples();
			bool oldNote = false, newNote = false, wrongNote = false;
			for (const auto& loop : target->GetMidiLoops())
				for (std::size_t i = 0u; i < loop->EventCount(); ++i)
				{
					midi::MidiEvent event{};
					if (loop->TryGetEvent(i, event) && event.IsNoteOn())
					{ oldNote |= event.data1 == 60u; newNote |= event.data1 == 62u; wrongNote |= event.data1 == 67u; }
				}
			result.SourceAndNewMidi = oldNote && newNote && !wrongNote;
			result.OtherMaterialUnchanged &= secondSourceLoop->ExportSamples() == secondBefore;
			midi::MidiEvent b{};
			result.LaterMidiUnchanged = latest->GetMidiLoops().front()->TryGetEvent(0u, b) && b.data1 == 67u;
		}
		return result;
	}
};

TEST(AudioFlow, TemporaryDacContextPreservesDelayedSignedPunchCaptureAndCompletion)
{
	for (const int delay : {-97, 0, 97})
	{
		SCOPED_TRACE(delay);
		const auto disabled = AudioFlowTemporaryPlaybackRegression::CapturePunch(false, delay);
		const auto enabled = AudioFlowTemporaryPlaybackRegression::CapturePunch(true, delay);
		ASSERT_EQ(2048u, enabled.Exported.size());
		EXPECT_EQ(disabled.Exported, enabled.Exported);
		EXPECT_EQ(disabled.Dac, enabled.Dac);
		EXPECT_EQ(disabled.Complete, enabled.Complete);
		EXPECT_EQ(disabled.CompletionEdges, enabled.CompletionEdges);
		EXPECT_EQ(0u, enabled.HistoryReads);
		ASSERT_EQ(1u, enabled.CompletionEdges.size());
		io::UserConfig config;
		EXPECT_EQ(1024u + 2048u + config.TriggerLoopAlignmentSamps(48000u) - (delay > 0 ? delay + 10 : 0), enabled.CompletionEdges.front());
		const auto phase = [delay](int elapsed) { return static_cast<unsigned int>((elapsed + delay + 2048) % 2048); };
		EXPECT_FLOAT_EQ(0.75f, enabled.Exported[phase(333)]);
		EXPECT_FLOAT_EQ(0.75f, enabled.Exported[phase(1030)]);
		EXPECT_FLOAT_EQ(0.0f, enabled.Exported[phase(332)]);
		EXPECT_FLOAT_EQ(0.0f, enabled.Exported[phase(1031)]);
		EXPECT_EQ(enabled.Exported.end(), std::find(enabled.Exported.begin(), enabled.Exported.end(), 9.0f));
	}
}

TEST(AudioFlow, RealTriggerDelayedPunchWriterAndStationRoutingMatchWithTemporaryPlayback)
{
	for (const int delay : {-97, 0, 97})
	{
		SCOPED_TRACE(delay);
		const auto disabled = AudioFlowTemporaryPlaybackRegression::CapturePunch(false, delay, true);
		const auto enabled = AudioFlowTemporaryPlaybackRegression::CapturePunch(true, delay, true);
		ASSERT_EQ(2048u, enabled.Exported.size());
		EXPECT_EQ(disabled.Exported, enabled.Exported);
		EXPECT_EQ(disabled.Dac, enabled.Dac);
		EXPECT_EQ(disabled.Complete, enabled.Complete);
		EXPECT_EQ(disabled.CompletionEdges, enabled.CompletionEdges);
		EXPECT_TRUE(enabled.DelayedPunchOpened);
		EXPECT_TRUE(enabled.DelayedPunchClosed);
		EXPECT_EQ(0u, enabled.HistoryReads);
		ASSERT_EQ(1u, enabled.CompletionEdges.size());
		io::UserConfig config;
		const auto seam = delay > 0 ? delay + 480u : 0u;
		EXPECT_EQ(1024u + 2048u + config.TriggerLoopAlignmentSamps(48000u) - seam, enabled.CompletionEdges.front());
		EXPECT_GT(*std::max_element(enabled.Exported.begin(), enabled.Exported.end()), 0.25f);
		EXPECT_EQ(enabled.Exported.end(), std::find(enabled.Exported.begin(), enabled.Exported.end(), 9.0f));
	}
}

TEST(AudioFlow, BounceCannotBorrowTemporarySamplesFromOrdinaryAdcSourceStillCapturing)
{
	constexpr unsigned int trigger = 1024u, length = 2048u, count = 16u;
	constexpr unsigned int age = 512u;
	for (const bool temporary : {false, true})
	{
		LoopTakeParams params; params.Size = {100, 100}; params.FadeSamps = 0u;
		MergeMixBehaviourParams merge;
		auto source = std::make_shared<LoopTake>(params, LoopTake::GetMixerParams(params.Size, merge));
		source->SetNumBusChannels(1u);
		source->ConfigureTriggerCapture({trigger, 0, 256u, age, 0u});
		source->Record({0u}, "finishing"); source->CommitChanges();
		std::array<float, 128u> delayedInput{}; delayedInput.fill(0.25f);
		for (auto start = trigger; start < trigger + length; start += 128u)
		{
			source->BeginCaptureAudioBoundary(start, start, start);
			AudioWriteRequest request;
			request.samples = delayedInput.data(); request.numSamps = 128u; request.stride = 1u;
			request.fadeNew = 1.0f; request.fadeCurrent = 1.0f;
			request.source = Audible::AUDIOSOURCE_ADC;
			source->OnBlockWriteChannel(0u, request, 0);
			source->EndMultiWrite(128u, true, Audible::AUDIOSOURCE_ADC);
		}
		source->BeginCaptureAudioBoundary(trigger + length, trigger + length, trigger + length);
		source->Play(constants::MaxLoopFadeSamps, length, 0u);
		source->BeginCaptureAudioBoundary(trigger + length, trigger + length, trigger + length);
		source->GetLoops().front()->SetBodyPlayIndex(length - 32u);
		ASSERT_EQ(LoopTake::STATE_PLAYINGRECORDING, source->TakeState());
		ASSERT_FALSE(source->AudioCaptureReady(count));
		std::array<float, length> samples{}; samples.fill(0.75f);
		audio::InputHistoryChannel channel{samples.data(), length, 0u};
		audio::DacRenderContext dac{{&channel, 1u, length, 0u, trigger + length + count, trigger}};
		unsigned int historyReads = 0u;
		dac.History.ReadCount = &historyReads;
		auto target = MakeTake(); target->Overdub({0u}, "target", {}, {}, source); target->CommitChanges();
		auto writer = std::make_shared<AudioFlowAdditiveBounceWriter>();
		// Even an explicit context at this shared API must be rejected by bounce.
		source->WriteBlock(target, writer, 0, count, temporary ? &dac : nullptr);
		EXPECT_EQ(0u, historyReads);
		EXPECT_FALSE(source->AudioCaptureReady(count));
		EXPECT_FALSE(source->GetLoops().front()->TriggerCaptureComplete());
		auto capture = std::make_shared<test::MultiChannelCaptureSink>(count);
		source->Zero(count, Audible::AUDIOSOURCE_LOOPS);
		source->WriteBlock(capture, nullptr, 0, count, temporary ? &dac : nullptr);
		EXPECT_EQ(temporary, HasNonZero(capture->Samples().data(), count));
		EXPECT_EQ(temporary ? count : 0u, historyReads);
		target->Play(constants::MaxLoopFadeSamps, length, 0u);
		target->EndRecording();
		const auto exported = target->GetLoops().front()->ExportSamples();
		ASSERT_EQ(length, exported.size());
		EXPECT_EQ(exported.end(), std::find(exported.begin(), exported.end(), 0.75f));
	}
}

TEST(AudioFlow, Delly9FirstMasterUsesOriginalStereoPassBeforeDelayedCaptureArrives)
{
	// Actual Mic settings and admitted trigger stamps from delly9. The structural
	// boundaries model its delayed job publication without replacing trigger time.
	constexpr unsigned int rate = 44100u, block = 64u, inputLatency = 177u;
	constexpr unsigned int trigger = 116295u, stop = 180313u;
	constexpr unsigned int publishStart = 117312u, publishStop = 182336u;
	constexpr unsigned int length = stop - trigger;
	const auto signal = [](unsigned int physical, unsigned int channel) {
		return 0.01f + static_cast<float>(channel) * 0.1f
			+ static_cast<float>(physical % 251u) / 4096.0f;
	};
	for (const bool enabled : {false, true})
	{
		SCOPED_TRACE(enabled);
		io::UserConfig config;
		config.Audio.SampleRate = rate; config.Audio.BufSize = block;
		config.Audio.NumChannelsIn = 8u; config.Audio.NumChannelsOut = 8u;
		config.Loop.FadeSamps = 800u; config.Loop.SeedGrainMinMs = 300u;
		config.Loop.SeedGrainTargetMaxMs = 3000u; config.Loop.SeedBpmMin = 80u;
		config.Loop.SeedUsesPowers = true;
		audio::AudioStreamParams stream;
		stream.SampleRate = rate; stream.InputLatency = inputLatency;
		stream.OutputLatency = 177u; stream.NumInputChannels = 8u; stream.NumOutputChannels = 8u;
		StationParams params; params.Name = "Mic"; params.Size = {200, 200}; params.FadeSamps = 800u;
		MergeMixBehaviourParams merge;
		auto station = std::make_shared<Station>(params, Station::GetMixerParams(params.Size, merge));
		station->SetVisible(true); station->SetEnabled(true);
		station->SetNumBusChannels(2u); station->SetNumDacChannels(2u);
		// Production prepares both station and subsequently created take rings at
		// the device block size. Larger default rings would add one stale block
		// at each of the take and station Delay(block) reads in this fixture.
		station->SetupBuffers(block);
		auto clock = std::make_shared<utils::Timer>(); station->SetClock(clock);
		station->CommitChanges();
		const auto age = config.TriggerLoopAlignmentSamps(rate);
		ASSERT_EQ(78820u, age);
		ChannelMixer mixer({config.AdcBufferDelay(inputLatency, rate) + block, block, 8u, 2u});
		std::shared_ptr<LoopTake> take;
		TriggerAction start;
		start.ActionType = TriggerAction::TRIGGER_REC_START;
		start.MidiSample = trigger; start.PreDelayMs = 86.0; start.InputChannels = {1u, 0u};
		start.SetUserConfig(config); start.SetAudioParams(stream);
		unsigned int reads = 0u, renderedBlocks = 0u;
		for (unsigned int current = 0u; current < publishStop + 4u * block; current += block)
		{
			SCOPED_TRACE(::testing::Message() << "device block=" << current);
			if (current == publishStart)
			{
				station->BeginCaptureAudioBoundary(current, clock->SceneSamplePos(), clock->AbsoluteSamplePos());
				const auto admitted = station->OnAction(start);
				ASSERT_TRUE(admitted.IsEaten);
				take = station->GetLoopTakes().back(); station->CommitChanges();
				ASSERT_EQ(2u, take->GetLoops().size());
				ASSERT_TRUE(take->GetMidiLoops().empty());
				EXPECT_EQ(3793, take->CaptureTiming().DelaySamps);
				EXPECT_EQ(4234u, take->CaptureTiming().SeamSamps);
			}
			if (current == publishStop)
			{
				station->BeginCaptureAudioBoundary(current, clock->SceneSamplePos(), clock->AbsoluteSamplePos());
				auto end = start; end.ActionType = TriggerAction::TRIGGER_REC_END;
				end.MidiSample = stop; end.TargetId = take->Id(); end.SampleCount = 59328u;
				ASSERT_TRUE(station->OnAction(end).IsEaten);
				station->CommitChanges();
				ASSERT_TRUE(take->FirstMasterActivationPending());
			}
			// Match AudioHost: install the first master before capture-boundary
			// activation, ingest ADC, render, and advance exactly once.
			station->ApplyFirstMasterRecordingAtAudioBoundary(*clock, current);
			station->BeginCaptureAudioBoundary(current, clock->SceneSamplePos(), clock->AbsoluteSamplePos());
			std::array<float, block * 8u> input{};
			for (auto frame = 0u; frame < block; ++frame)
				for (auto channel = 0u; channel < 8u; ++channel)
					input[frame * 8u + channel] = signal(current + frame - inputLatency, channel);
			mixer.FromAdc(input.data(), 8u, block);
			mixer.InitPlay(config.AdcBufferDelay(inputLatency, rate), block);
			mixer.Source()->SetSourceType(Audible::AUDIOSOURCE_ADC);
			mixer.WriteToSink(station, block);
			station->EndMultiWrite(block, true, Audible::AUDIOSOURCE_ADC);
			audio::DacRenderContext dac{mixer.ObserveInputHistory(current, block, inputLatency, true)};
			dac.History.ReadCount = &reads;
			mixer.Source()->EndMultiPlay(block);
			if (current >= publishStop)
			{
				ASSERT_FALSE(take->FirstMasterActivationPending());
				EXPECT_EQ(length, clock->SeedSourceLength());
				EXPECT_EQ(32009u, clock->QuantiseSamps());
				ASSERT_EQ(LoopTake::STATE_PLAYINGRECORDING, take->TakeState());
				ASSERT_FALSE(take->AudioCaptureReady(block));
				const auto phase = (current - trigger + 3793u) % length;
				for (auto slot = 0u; slot < 2u; ++slot)
				{
					const auto loop = take->GetLoops()[slot];
					EXPECT_EQ(length, loop->LoopLength());
					EXPECT_EQ(phase, loop->BodyPlayIndex());
					EXPECT_FALSE(loop->TriggerCaptureComplete());
					std::array<float, block> direct{};
					const auto count = loop->ReadBlock(direct.data(), 0, block,
						enabled ? &dac : nullptr, trigger, 3793, 1u - slot);
					EXPECT_EQ(enabled ? block : 0u, count);
					if (enabled) for (auto frame = 0u; frame < block; ++frame)
						EXPECT_FLOAT_EQ(signal(trigger + phase + frame - 3793u, 1u - slot), direct[frame]);
					if (enabled && current == publishStop)
					{
						// A block containing even the last unproved prefix sample
						// retains recorded-only readiness; the next phase is safe.
						std::array<float, block> seamOutput{};
						const auto before = reads;
						EXPECT_EQ(0u, loop->ReadBlock(seamOutput.data(),
							static_cast<int>(length - 442u - phase), block, &dac, trigger, 3793, 1u - slot));
						EXPECT_EQ(before, reads);
						ASSERT_EQ(block, loop->ReadBlock(seamOutput.data(),
							static_cast<int>(length - 441u - phase), block, &dac, trigger, 3793, 1u - slot));
						for (auto frame = 0u; frame < block; ++frame)
							EXPECT_NEAR(signal(trigger - 4234u + frame, 1u - slot), seamOutput[frame], 1e-6f);
					}
				}
			}
			station->Zero(block, Audible::AUDIOSOURCE_LOOPS);
			mixer.Sink()->Zero(block, Audible::AUDIOSOURCE_LOOPS);
			station->WriteBlock(mixer.Sink(), nullptr, 0, block, current, enabled ? &dac : nullptr);
			std::array<float, block * 2u> output{}; mixer.ToDac(output.data(), 2u, block);
			if (current >= publishStop)
			{
				EXPECT_EQ(enabled, HasNonZero(output.data(), static_cast<unsigned int>(output.size())));
				// All mixer gains begin at settled unity. With production-sized
				// rings the existing Delay(block) reads select this callback's
				// samples, without an extra software block at either hierarchy.
				const auto phase = (current - trigger + 3793u) % length;
				for (auto frame = 0u; frame < block; ++frame)
					for (auto channel = 0u; channel < 2u; ++channel)
						EXPECT_FLOAT_EQ(enabled ? signal(trigger + phase + frame - 3793u, 1u - channel) : 0.0f,
							output[frame * 2u + channel]) << "frame=" << frame << " DAC channel=" << channel;
				if (enabled) ++renderedBlocks;
			}
			station->EndMultiPlay(block);
			mixer.Sink()->EndMultiWrite(block, true, Audible::AUDIOSOURCE_LOOPS);
			clock->Tick(block, 0u);
		}
		EXPECT_EQ(enabled ? 4u : 0u, renderedBlocks);
		if (enabled) EXPECT_GT(reads, 0u); else EXPECT_EQ(0u, reads);
	}
}

// 3. Two channels: write to both channels, verify both loops record.
TEST(AudioFlow, TwoChannel_WriteReachesBothLoops)
{
	const unsigned int numChans = 2;
	const unsigned int blockSize = 512;

	auto station = MakeStation(numChans);
	auto take = MakeTake();
	station->AddTake(take);
	take->Record({ 0, 1 }, "test");
	station->CommitChanges();

	auto chanMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);

	std::vector<float> inBuf(numChans * blockSize);
	FillTestData(inBuf.data(), numChans, blockSize);

	WriteBlock(chanMixer, station, inBuf.data(), numChans, blockSize);

	ASSERT_EQ(take->NumRecordedSamps(), blockSize);
	ASSERT_EQ(take->NumInputChannels(Audible::AUDIOSOURCE_ADC), 2u);
}

TEST(AudioFlow, SparseInputConfig_RecordUsesSequentialLoopSlots)
{
	const unsigned int numInputChans = 5;
	const unsigned int numLoopChans = 2;
	const unsigned int blockSize = 512;
	const unsigned long loopLength = 2048ul;
	const unsigned long totalRecord = constants::MaxLoopFadeSamps + loopLength;
	const unsigned int totalBlocks =
		static_cast<unsigned int>((totalRecord + blockSize - 1) / blockSize);

	auto station = MakeStation(numLoopChans);
	auto take = MakeTake();
	station->AddTake(take);
	take->Record({ 2u, 4u }, "test");
	station->CommitChanges();

	auto chanMixer = MakeChannelMixer(numInputChans, constants::MaxBlockSize);
	std::vector<float> inBuf(numInputChans * blockSize);
	std::vector<float> writtenCh0;
	std::vector<float> writtenCh1;
	writtenCh0.reserve(totalBlocks * blockSize);
	writtenCh1.reserve(totalBlocks * blockSize);

	for (unsigned int block = 0; block < totalBlocks; ++block)
	{
		FillTestData(inBuf.data(), numInputChans, blockSize, block);
		WriteBlock(chanMixer, station, inBuf.data(), numInputChans, blockSize);

		for (unsigned int sample = 0; sample < blockSize; ++sample)
		{
			writtenCh0.push_back(inBuf[sample * numInputChans + 2u]);
			writtenCh1.push_back(inBuf[sample * numInputChans + 4u]);
		}
	}

	take->Play(constants::MaxLoopFadeSamps, loopLength, 0u);
	const auto& loops = take->GetLoops();
	ASSERT_EQ(2u, loops.size());
	ASSERT_EQ(0u, loops[0]->LoopChannel());
	ASSERT_EQ(1u, loops[1]->LoopChannel());

	auto loop0Samples = loops[0]->ExportSamples();
	auto loop1Samples = loops[1]->ExportSamples();
	ASSERT_EQ(static_cast<size_t>(loopLength), loop0Samples.size());
	ASSERT_EQ(static_cast<size_t>(loopLength), loop1Samples.size());

	for (unsigned long sample = 0; sample < loopLength; ++sample)
	{
		const auto expectedIndex = constants::MaxLoopFadeSamps + sample;
		ASSERT_LT(expectedIndex, writtenCh0.size());
		ASSERT_LT(expectedIndex, writtenCh1.size());
		ASSERT_FLOAT_EQ(writtenCh0[expectedIndex], loop0Samples[sample]);
		ASSERT_FLOAT_EQ(writtenCh1[expectedIndex], loop1Samples[sample]);
	}
}

// ===========================================================================
// Read-path tests
// ===========================================================================

// 4. Single channel: record a loop directly, play back through
//    Station -> DAC, verify non-zero output.
TEST(AudioFlow, SingleChannel_LoopPlaybackProducesOutput)
{
	const unsigned int numChans = 1;
	const unsigned int blockSize = 512;
	const unsigned long loopLength = 1000ul;
	const unsigned long totalRecord = constants::MaxLoopFadeSamps + loopLength;

	auto station = MakeStation(numChans);
	auto take = MakeTake();
	station->AddTake(take);

	take->Record({}, "test");
	auto loop0 = take->AddLoop(0, "test");
	loop0->Record();
	station->CommitChanges();

	// Fill the loop's buffer bank directly with non-zero data.
	std::vector<float> recordData(totalRecord);
	for (unsigned long i = 0; i < totalRecord; i++)
		recordData[i] = TestSample(static_cast<unsigned int>(i));

	WriteLoopSamples(loop0, recordData);

	// Transition to playing.
	take->Play(constants::MaxLoopFadeSamps, loopLength, 0);

	auto chanMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);
	std::vector<float> outBuf(numChans * blockSize, 0.0f);

	ReadBlock(chanMixer, station, outBuf.data(), numChans, blockSize);

	ASSERT_TRUE(HasNonZero(outBuf.data(), numChans * blockSize));
}

// 5. Two channels: record two loops directly, play back through
//    Station -> DAC, verify both channels have non-zero output.
TEST(AudioFlow, TwoChannel_LoopPlaybackProducesOutput)
{
	const unsigned int numChans = 2;
	const unsigned int blockSize = 512;
	const unsigned long loopLength = 1000ul;
	const unsigned long totalRecord = constants::MaxLoopFadeSamps + loopLength;

	auto station = MakeStation(numChans);
	auto take = MakeTake();
	station->AddTake(take);

	take->Record({}, "test");
	auto loop0 = take->AddLoop(0, "test");
	auto loop1 = take->AddLoop(1, "test");
	loop0->Record();
	loop1->Record();
	station->CommitChanges();

	// Fill both loops with deterministic non-zero data.
	std::vector<float> recordData0(totalRecord);
	std::vector<float> recordData1(totalRecord);
	for (unsigned long i = 0; i < totalRecord; i++)
	{
		recordData0[i] = TestSample(static_cast<unsigned int>(i), 7);
		recordData1[i] = TestSample(static_cast<unsigned int>(i), 13);
	}

	WriteLoopSamples(loop0, recordData0);
	WriteLoopSamples(loop1, recordData1);

	// Transition to playing.
	take->Play(constants::MaxLoopFadeSamps, loopLength, 0);

	auto chanMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);
	std::vector<float> outBuf(numChans * blockSize, 0.0f);

	ReadBlock(chanMixer, station, outBuf.data(), numChans, blockSize);

	// Check that channel 0 has non-zero output.
	bool ch0NonZero = false;
	bool ch1NonZero = false;
	for (unsigned int s = 0; s < blockSize; s++)
	{
		if (outBuf[s * numChans + 0] != 0.0f) ch0NonZero = true;
		if (outBuf[s * numChans + 1] != 0.0f) ch1NonZero = true;
	}
	ASSERT_TRUE(ch0NonZero);
	ASSERT_TRUE(ch1NonZero);
}

TEST(AudioFlow, LoopPlaybackUsesSequentialLoopSlots)
{
	const unsigned int numChans = 2;
	const unsigned int blockSize = 32;
	const unsigned long loopLength = 64ul;

	auto take = MakeTake();
	take->SetNumBusChannels(numChans);

	take->Record({ 2u, 4u }, "test");
	take->CommitChanges();

	const auto& loops = take->GetLoops();
	ASSERT_EQ(2u, loops.size());
	ASSERT_EQ(0u, loops[0]->LoopChannel());
	ASSERT_EQ(1u, loops[1]->LoopChannel());
	auto loop0 = loops[0];
	auto loop1 = loops[1];

	const auto recordData0 = MakeLoopRamp(loopLength, 0.01f);
	const auto recordData1 = MakeLoopRamp(loopLength, 0.02f);
	WriteLoopSamples(loop0, recordData0);
	WriteLoopSamples(loop1, recordData1);
	take->Play(constants::MaxLoopFadeSamps, loopLength, 0u);

	auto sink = std::make_shared<test::MultiChannelCaptureSink>(2u, blockSize);
	take->WriteBlock(sink, nullptr, 0, blockSize);
	take->EndMultiPlay(blockSize);

	for (unsigned int sample = 0; sample < blockSize; ++sample)
	{
		ASSERT_FLOAT_EQ(sink->Samples(0u)[sample], static_cast<float>(sample + 1u) * 0.01f);
		ASSERT_FLOAT_EQ(sink->Samples(1u)[sample], static_cast<float>(sample + 1u) * 0.02f);
	}
}

// ===========================================================================
// Round-trip tests
// ===========================================================================

// 6. Single channel: write data through full pipeline, transition to playing,
//    read back and verify output contains the written data.
TEST(AudioFlow, SingleChannel_WriteReadRoundtrip)
{
	const unsigned int numChans = 1;
	const unsigned int blockSize = 512;
	const unsigned long loopLength = 2048ul;
	const unsigned long totalRecord = constants::MaxLoopFadeSamps + loopLength;
	const unsigned int totalBlocks =
		static_cast<unsigned int>((totalRecord + blockSize - 1) / blockSize);

	auto station = MakeStation(numChans);
	auto take = MakeTake();
	station->AddTake(take);
	take->Record({ 0 }, "test");
	station->CommitChanges();

	auto chanMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);

	// ----- Write phase: push test data through ADC -> Loop -----
	std::vector<float> allWritten;
	allWritten.reserve(totalBlocks * blockSize);
	std::vector<float> inBuf(numChans * blockSize);

	for (unsigned int b = 0; b < totalBlocks; b++)
	{
		auto sampsThisBlock = blockSize;
		FillTestData(inBuf.data(), numChans, sampsThisBlock, b);
		WriteBlock(chanMixer, station, inBuf.data(), numChans, sampsThisBlock);

		for (unsigned int s = 0; s < sampsThisBlock; s++)
			allWritten.push_back(inBuf[s * numChans]);
	}

	// ----- Transition to playing -----
	take->Play(constants::MaxLoopFadeSamps, loopLength, 0);

	// ----- Read phase: pull data from Loop -> DAC -----
	// Use a fresh channel mixer for read to avoid ADC buffer state interference.
	auto readMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);
	const unsigned int readBlocks = 4;
	std::vector<float> allRead;
	allRead.reserve(readBlocks * blockSize);

	for (unsigned int b = 0; b < readBlocks; b++)
	{
		std::vector<float> outBuf(numChans * blockSize, 0.0f);
		ReadBlock(readMixer, station, outBuf.data(), numChans, blockSize);

		for (unsigned int s = 0; s < blockSize; s++)
			allRead.push_back(outBuf[s * numChans]);
	}

	// Verify: output must contain non-zero samples matching the
	// loop region of the written data. Due to the 2-block internal
	// mixing buffer delay, the first matching block may be offset.
	ASSERT_TRUE(HasNonZero(allRead.data(), static_cast<unsigned int>(allRead.size())));

	// Compare a contiguous steady-state window against the written loop region.
	// The read path is delayed by 2 blocks (LoopTake + Station intermediate
	// AudioBuffers), so skip startup and align by that fixed delay.
	const unsigned int steadyStateDelaySamps = 2u * blockSize;
	ASSERT_GT(allRead.size(), steadyStateDelaySamps);

	for (unsigned int i = steadyStateDelaySamps; i < allRead.size(); i++)
	{
		auto loopIndex = static_cast<unsigned long>((i - steadyStateDelaySamps) % loopLength);
		auto expectedIndex = constants::MaxLoopFadeSamps + loopIndex;
		ASSERT_LT(expectedIndex, allWritten.size());
		ASSERT_FLOAT_EQ(allRead[i], allWritten[expectedIndex]);
	}
}

// 7. Two channels: write and read round-trip, verify both channels produce output.
TEST(AudioFlow, TwoChannel_WriteReadRoundtrip)
{
	const unsigned int numChans = 2;
	const unsigned int blockSize = 512;
	const unsigned long loopLength = 2048ul;
	const unsigned long totalRecord = constants::MaxLoopFadeSamps + loopLength;
	const unsigned int totalBlocks =
		static_cast<unsigned int>((totalRecord + blockSize - 1) / blockSize);

	auto station = MakeStation(numChans);
	auto take = MakeTake();
	station->AddTake(take);
	take->Record({ 0, 1 }, "test");
	station->CommitChanges();

	auto chanMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);
	std::vector<float> allWrittenCh0;
	std::vector<float> allWrittenCh1;
	allWrittenCh0.reserve(totalBlocks * blockSize);
	allWrittenCh1.reserve(totalBlocks * blockSize);
	std::vector<float> inBuf(numChans * blockSize);

	// ----- Write phase -----
	for (unsigned int b = 0; b < totalBlocks; b++)
	{
		FillTestData(inBuf.data(), numChans, blockSize, b);
		WriteBlock(chanMixer, station, inBuf.data(), numChans, blockSize);

		for (unsigned int s = 0; s < blockSize; s++)
		{
			allWrittenCh0.push_back(inBuf[s * numChans + 0]);
			allWrittenCh1.push_back(inBuf[s * numChans + 1]);
		}
	}

	// ----- Transition to playing -----
	take->Play(constants::MaxLoopFadeSamps, loopLength, 0);

	// ----- Read phase -----
	auto readMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);
	const unsigned int readBlocks =
		static_cast<unsigned int>((loopLength + blockSize - 1) / blockSize) + 8;
	std::vector<float> allReadCh0;
	std::vector<float> allReadCh1;
	allReadCh0.reserve(readBlocks * blockSize);
	allReadCh1.reserve(readBlocks * blockSize);

	for (unsigned int b = 0; b < readBlocks; b++)
	{
		std::vector<float> outBuf(numChans * blockSize, 0.0f);
		ReadBlock(readMixer, station, outBuf.data(), numChans, blockSize);

		for (unsigned int s = 0; s < blockSize; s++)
		{
			allReadCh0.push_back(outBuf[s * numChans + 0]);
			allReadCh1.push_back(outBuf[s * numChans + 1]);
		}
	}

	ASSERT_TRUE(HasNonZero(allReadCh0.data(), static_cast<unsigned int>(allReadCh0.size())));
	ASSERT_TRUE(HasNonZero(allReadCh1.data(), static_cast<unsigned int>(allReadCh1.size())));

	// Compare directly against written loop data. In steady state, the
	// read path is delayed by 2 blocks (LoopTake + Station intermediate
	// AudioBuffers), so skip startup and align by that delay.
	const unsigned int steadyStateDelaySamps = 2u * blockSize;
	ASSERT_GT(allReadCh0.size(), steadyStateDelaySamps);
	ASSERT_GT(allReadCh1.size(), steadyStateDelaySamps);

	// Skip both crossfade regions: the last FadeSamps samples before the wrap
	// point (fade-out into next iteration) and the first FadeSamps samples
	// after the wrap point (fade-in from previous iteration). Both regions
	// are blended and won't match the raw written samples.
	const auto fadeSamps = static_cast<unsigned long>(constants::DefaultFadeSamps);
	constexpr auto epsilon = 1e-5f;

	for (unsigned int i = steadyStateDelaySamps; i < allReadCh0.size(); i++)
	{
		auto loopIndex = static_cast<unsigned long>((i - steadyStateDelaySamps) % loopLength);
		if (loopIndex < fadeSamps || loopIndex >= loopLength - fadeSamps)
			continue;

		auto expectedIndex = constants::MaxLoopFadeSamps + loopIndex;
		ASSERT_LT(expectedIndex, allWrittenCh0.size());
		ASSERT_LT(expectedIndex, allWrittenCh1.size());

		auto w0 = allWrittenCh0[expectedIndex];
		auto w1 = allWrittenCh1[expectedIndex];
		auto r0 = allReadCh0[i];
		auto r1 = allReadCh1[i];
		ASSERT_LT(std::abs(r0 - w0), epsilon) << "loopIndex=" << loopIndex << " i=" << i;
		ASSERT_LT(std::abs(r1 - w1), epsilon) << "loopIndex=" << loopIndex << " i=" << i;
	}
}

// ===========================================================================
// Edge-case / state tests
// ===========================================================================

// 8. Verify writes are ignored when take is inactive (not recording).
TEST(AudioFlow, InactiveState_WriteIgnored)
{
	const unsigned int numChans = 1;
	const unsigned int blockSize = 512;

	auto station = MakeStation(numChans);
	auto take = MakeTake();
	station->AddTake(take);
	// Deliberately do NOT call take->Record(...). Take remains inactive.
	station->CommitChanges();

	auto chanMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);
	std::vector<float> inBuf(numChans * blockSize);
	FillTestData(inBuf.data(), numChans, blockSize);

	// Write through the pipeline.
	WriteBlock(chanMixer, station, inBuf.data(), numChans, blockSize);

	// Take should have recorded nothing.
	ASSERT_EQ(take->NumRecordedSamps(), 0u);
}

// 9. Verify that reading an empty/inactive loop produces silence.
TEST(AudioFlow, ReadEmptyLoop_ProducesSilence)
{
	const unsigned int numChans = 1;
	const unsigned int blockSize = 512;

	auto station = MakeStation(numChans);
	auto take = MakeTake();
	station->AddTake(take);
	// Do NOT record anything. Take and loops are inactive.
	station->CommitChanges();

	auto chanMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);
	std::vector<float> outBuf(numChans * blockSize, 0.0f);

	ReadBlock(chanMixer, station, outBuf.data(), numChans, blockSize);

	ASSERT_TRUE(IsAllZero(outBuf.data(), numChans * blockSize));
}

// ===========================================================================
// Per-sample value verification
// ===========================================================================

// 10. Write a known ascending sequence to a loop via OnBlockWrite, read back
//     through Loop::WriteBlock -> mock sink, and verify every sample matches.
//     This validates that sample values pass through the mixer path unchanged
//     (WireMixBehaviour, fade = 1.0).
TEST(AudioFlow, WriteToLoop_ReadBackExactValues)
{
	const unsigned int loopLength = 64;
	const unsigned int blockSize = 32;

	// Create a loop with WireMixBehaviour routing to channel 0.
	WireMixBehaviourParams wireBehaviour;
	wireBehaviour.Channels = { 0 };
	auto mixerParams = Loop::GetMixerParams({ 80, 80 }, wireBehaviour);

	LoopParams loopParams;
	loopParams.Wav = "test";
	loopParams.FadeSamps = constants::DefaultFadeSamps;

	Loop loop(loopParams, mixerParams);
	loop.Record();

	// Write a known ascending sequence using block API.
	const auto recordData = MakeLoopRamp(loopLength, 0.01f);
	WriteLoopSamples(loop, recordData);

	// Transition to playing: _playIndex = MaxLoopFadeSamps.
	loop.Play(constants::MaxLoopFadeSamps, loopLength, false);

	// Read one block via Loop::WriteBlock into a capturing mock sink.
	auto sink = std::make_shared<test::MultiChannelCaptureSink>(blockSize);
	loop.WriteBlock(sink, nullptr, 0, blockSize);
	loop.EndMultiPlay(blockSize);

	// Verify exact per-sample values. The mixer fade is 1.0 (Jump +
	// SetTarget in Record/Reset), so samples pass through unchanged.
	const auto& captured = sink->Samples();
	for (unsigned int s = 0; s < blockSize; s++)
	{
		float expected = static_cast<float>(s + 1) * 0.01f;
		ASSERT_FLOAT_EQ(captured[s], expected) << "Mismatch at sample " << s;
	}
}

// 11. Write a known ascending sequence through the full ADC → ChannelMixer →
//     Station → LoopTake → Loop write pipeline, then read back from the loop
//     directly and verify every sample matches.
TEST(AudioFlow, WriteViaStation_PerSampleVerification)
{
	const unsigned int numChans = 1;
	const unsigned int loopLength = 64;
	const unsigned int blockSize = 512;
	const unsigned long totalRecord = constants::MaxLoopFadeSamps + loopLength;
	const unsigned int totalBlocks =
		static_cast<unsigned int>((totalRecord + blockSize - 1) / blockSize);

	auto station = MakeStation(numChans);
	auto take = MakeTake();
	station->AddTake(take);

	// Use AddLoop to get a reference to the loop for later verification.
	take->Record({}, "test");
	auto loop0 = take->AddLoop(0, "test");
	loop0->Record();
	station->CommitChanges();

	auto chanMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);

	// Write an ascending sequence through the full pipeline.
	// The loop region [MaxLoopFadeSamps, totalRecord) gets values
	// (k+1)*0.01f where k is the position within the loop region.
	std::vector<float> inBuf(numChans * blockSize, 0.0f);
	for (unsigned int b = 0; b < totalBlocks; b++)
	{
		for (unsigned int s = 0; s < blockSize; s++)
		{
			unsigned long globalIndex =
				static_cast<unsigned long>(b) * blockSize + s;
			inBuf[s] = (globalIndex >= constants::MaxLoopFadeSamps)
				? static_cast<float>(
					(globalIndex - constants::MaxLoopFadeSamps) + 1) * 0.01f
				: 0.0f;
		}
		WriteBlock(chanMixer, station, inBuf.data(), numChans, blockSize);
	}

	// Transition to playing: _playIndex = MaxLoopFadeSamps.
	loop0->Play(constants::MaxLoopFadeSamps, loopLength, false);

	// Read one block directly from the loop into a capturing mock sink.
	const unsigned int readBlock = 32;
	auto sink = std::make_shared<test::MultiChannelCaptureSink>(readBlock);
	loop0->WriteBlock(sink, nullptr, 0, readBlock);
	loop0->EndMultiPlay(readBlock);

	// Verify exact per-sample values. Samples pass through the
	// pipeline unchanged: FromAdc writes with fade(0,1), AudioBuffer
	// reads with fade(1,1) into Loop whose buffer bank starts at 0,
	// and all mixer fades are exactly 1.0.
	const auto& captured = sink->Samples();
	for (unsigned int s = 0; s < readBlock; s++)
	{
		float expected = static_cast<float>(s + 1) * 0.01f;
		ASSERT_FLOAT_EQ(captured[s], expected) << "Mismatch at sample " << s;
	}
}

// 12. Write a known ascending sequence directly to a loop, then read through
//     the full Loop → LoopTake → Station → ChannelMixer → DAC read pipeline
//     and verify every sample matches.
TEST(AudioFlow, ReadViaStation_PerSampleVerification)
{
	const unsigned int numChans = 1;
	const unsigned int loopLength = 64;
	const unsigned int blockSize = 32;

	auto station = MakeStation(numChans);
	auto take = MakeTake();
	station->AddTake(take);

	take->Record({}, "test");
	auto loop0 = take->AddLoop(0, "test");
	loop0->Record();
	station->CommitChanges();

	// Write a known ascending sequence directly to the loop using block API.
	// The loop region starts at MaxLoopFadeSamps; we write (k+1)*0.01f
	// for position k within the loop region; the fade-in region is zero.
	const auto recordData = MakeLoopRamp(loopLength, 0.01f);
	WriteLoopSamples(loop0, recordData);

	// Transition take (and its loops) to playing.
	take->Play(constants::MaxLoopFadeSamps, loopLength, 0);

	// Read one block through the full Station → ChannelMixer → DAC pipeline.
	auto chanMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);
	std::vector<float> outBuf(numChans * blockSize, 0.0f);
	ReadBlock(chanMixer, station, outBuf.data(), numChans, blockSize);

	// Verify exact per-sample values. On the first block the intermediate
	// AudioBuffers have _sampsRecorded == 0 so Delay returns 0 and data
	// flows through without latency. All mixer fades are 1.0.
	for (unsigned int s = 0; s < blockSize; s++)
	{
		float expected = static_cast<float>(s + 1) * 0.01f;
		ASSERT_FLOAT_EQ(outBuf[s], expected) << "Mismatch at sample " << s;
	}
}

TEST(AudioFlow, LoopTakeRouterReRoutesLoopOutputs)
{
	const unsigned int numChans = 2;
	const unsigned int blockSize = 32;
	const unsigned long loopLength = 64;

	auto take = MakeTake();
	take->SetNumBusChannels(numChans);
	take->Record({}, "test");
	auto loop0 = take->AddLoop(0, "test");
	auto loop1 = take->AddLoop(1, "test");
	loop0->Record();
	loop1->Record();
	take->CommitChanges();

	const auto recordData0 = MakeLoopRamp(loopLength, 0.01f);
	const auto recordData1 = MakeLoopRamp(loopLength, 0.02f);
	const auto writeReq0 = MakeLoopWriteRequest(recordData0);
	const auto writeReq1 = MakeLoopWriteRequest(recordData1);
	loop0->OnBlockWrite(writeReq0, 0);
	loop1->OnBlockWrite(writeReq1, 0);
	loop0->EndWrite(writeReq0.numSamps, true);
	loop1->EndWrite(writeReq1.numSamps, true);
	loop0->Play(constants::MaxLoopFadeSamps, loopLength, false);
	loop1->Play(constants::MaxLoopFadeSamps, loopLength, false);

	auto sink = std::make_shared<test::MultiChannelCaptureSink>(2u, blockSize);

	SetRackRoutes(*take, { {0, 1}, {1, 0} });

	take->WriteBlock(sink, nullptr, 0, blockSize);
	take->EndMultiPlay(blockSize);

	for (unsigned int s = 0; s < blockSize; s++)
	{
		ASSERT_FLOAT_EQ(sink->Samples(0)[s], static_cast<float>(s + 1) * 0.02f);
		ASSERT_FLOAT_EQ(sink->Samples(1)[s], static_cast<float>(s + 1) * 0.01f);
	}
}

TEST(AudioFlow, StationRouterReRoutesBusOutputsToDac)
{
	const unsigned int numChans = 2;
	const unsigned int blockSize = 32;
	const unsigned long loopLength = 64;

	auto station = MakeStation(numChans);
	auto take = MakeTake();
	station->AddTake(take);
	take->Record({}, "test");
	auto loop0 = take->AddLoop(0, "test");
	auto loop1 = take->AddLoop(1, "test");
	loop0->Record();
	loop1->Record();
	station->CommitChanges();

	const auto recordData0 = MakeLoopRamp(loopLength, 0.01f);
	const auto recordData1 = MakeLoopRamp(loopLength, 0.02f);
	const auto writeReq0 = MakeLoopWriteRequest(recordData0);
	const auto writeReq1 = MakeLoopWriteRequest(recordData1);
	loop0->OnBlockWrite(writeReq0, 0);
	loop1->OnBlockWrite(writeReq1, 0);
	loop0->EndWrite(writeReq0.numSamps, true);
	loop1->EndWrite(writeReq1.numSamps, true);
	take->Play(constants::MaxLoopFadeSamps, loopLength, 0);

	SetRackRoutes(*station, { {0, 1}, {1, 0} });

	auto chanMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);
	std::vector<float> outBuf(numChans * blockSize, 0.0f);
	ReadBlock(chanMixer, station, outBuf.data(), numChans, blockSize);

	for (unsigned int s = 0; s < blockSize; s++)
	{
		ASSERT_FLOAT_EQ(outBuf[(s * numChans) + 0], static_cast<float>(s + 1) * 0.02f);
		ASSERT_FLOAT_EQ(outBuf[(s * numChans) + 1], static_cast<float>(s + 1) * 0.01f);
	}
}

TEST(AudioFlow, StationMasterRackLevelReducesOverallOutput)
{
	const unsigned int numChans = 1;
	const unsigned int blockSize = 256;
	const unsigned long loopLength = 512;

	auto station = MakeStation(numChans);
	auto take = MakeTake();
	station->AddTake(take);
	take->Record({}, "test");
	auto loop0 = take->AddLoop(0, "test");
	loop0->Record();
	station->CommitChanges();

	const auto recordData = MakeLoopRamp(loopLength, 0.01f);
	WriteLoopSamples(loop0, recordData);
	take->Play(constants::MaxLoopFadeSamps, loopLength, 0);

	auto chanMixer = MakeChannelMixer(numChans, constants::MaxBlockSize);
	std::vector<float> baseline(numChans * blockSize, 0.0f);
	ReadBlock(chanMixer, station, baseline.data(), numChans, blockSize);

	SetRackLevel(*station, 0, 0.2);

	std::vector<float> settling(numChans * blockSize, 0.0f);
	ReadBlock(chanMixer, station, settling.data(), numChans, blockSize);

	std::vector<float> reduced(numChans * blockSize, 0.0f);
	ReadBlock(chanMixer, station, reduced.data(), numChans, blockSize);

	ASSERT_TRUE(HasNonZero(baseline.data(), numChans * blockSize));
	ASSERT_TRUE(HasNonZero(reduced.data(), numChans * blockSize));

	for (unsigned int s = 0; s < blockSize; s++)
	{
		ASSERT_LT(std::abs(reduced[s]), std::abs(baseline[s]));
	}
}

#ifdef _DEBUG
namespace audio
{
	class AudioHostRealtimeTestAccess
	{
	public:
        static void ApplyMaster(AudioHost& host,const std::vector<std::shared_ptr<Station>>& stations,utils::Timer* clock) noexcept
        { host.ApplyLocalMasterTimingAtAudioBoundary(stations,clock); }
		static std::uint64_t StageSendEdge(SendGain& send, float level, std::uint32_t sample, bool manual = true)
		{
			const auto committed = send._latest.load();
			send.Schedule(level, sample, false, 0, manual);
			return send._latest.exchange(committed);
		}
		static void CommitSendEdge(SendGain& send, std::uint64_t next) { send._latest.store(next); }
		static bool Enter(AudioHost& host) noexcept { return host.TryEnterCallback(); }
		static void Leave(AudioHost& host) noexcept { host.LeaveCallback(); }
		static void PresentStream(AudioHost& host, const AudioStreamParams& params)
		{
			host._publishedStreamParams.store(std::make_shared<const AudioStreamParams>(params));
		}
		static void Prepare(AudioHost& host,
			std::shared_ptr<const std::vector<std::shared_ptr<Station>>> stations,
			const AudioStreamParams& params)
		{
			host._preparedStreamParams = params;
			host._callbackOutputChannels.store(params.NumOutputChannels, std::memory_order_release);
			host._liveInputMonitor.Prepare(params.NumOutputChannels, constants::MaxBlockSize);
			host._channelMixer = std::make_shared<ChannelMixer>(ChannelMixerParams{
				params.BufSize, ChannelMixer::DefaultBufferSize,
				params.NumInputChannels, params.NumOutputChannels });
			for (const auto& station : *stations)
			{
				station->SetupBuffers(params.BufSize);
				station->SetSampleRate(static_cast<float>(params.SampleRate));
				station->SetNumAdcChannels(params.NumInputChannels);
				station->SetNumDacChannels(params.NumOutputChannels);
			}
			host.SetStations(std::move(stations));
		}

		static void TryStream(AudioHost& host, const AudioStreamParams& params, bool accepted)
		{
			host.PrepareStream(params);
			host.FinishFirstOpen(accepted);
		}

		static void PrepareDuplexCapture(AudioHost& host,
			std::shared_ptr<const std::vector<std::shared_ptr<Station>>> stations,
			const AudioStreamParams& params)
		{
			Prepare(host, std::move(stations), params);
			host.PrepareStream(params);
		}

        static void PrepareRateClock(AudioHost& host, const std::shared_ptr<utils::Timer>& clock,
            unsigned int sampleRate)
        {
            host._playbackRate.Configure(sampleRate);
            host._playbackRateHistory.Prepare(1024u);
            host._rateHistoryWindow = 512u;
            host.SetTimingClock(clock);
            host._tickCallback = [clock](Time, unsigned int frames,
                const std::optional<io::UserConfig>&, const std::optional<AudioStreamParams>&)
            { AudioHost::AdvanceBlock(clock.get(), frames); };
        }

		static void SetTickCallback(AudioHost& host, AudioHost::TickCallback tick)
		{
			host._tickCallback = std::move(tick);
		}

        static void LimitRateHistory(AudioHost& host, std::size_t segments)
        { host._playbackRateHistory.Prepare(segments); }

		static void PrepareRecordingMetronome(AudioHost& host)
		{
			auto clock = std::make_shared<utils::Timer>();
			clock->SetSeedSourceLength(24000u);
			clock->SetMasterBeatsPerInterval(4u);
			PrepareRateClock(host, clock, 48000u);
			host._ninjamMetronome.Configure(48000u);
			host.SetNinjamMetronomeEnabled(true);
		}

		static int InvokeCallback(AudioHost& host, float* output, float* input,
			unsigned int frames) noexcept
		{
			return AudioHost::AudioCallback(output, input, frames, 0.0, 0u, &host);
		}

		static void PrepareScene(engine::Scene& scene, const AudioStreamParams& params,
			bool& tickCallbackCalled)
		{
			auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(
				scene.SnapshotStations());
			auto& host = *scene._audioEngine;
			host.CloseCallbackAdmission();
			ASSERT_TRUE(host.CallbackAdmissionIsQuiescent());
			Prepare(host, std::move(stations), params);
			host._tickCallback = [&scene, &tickCallbackCalled](Time streamTime,
				unsigned int numSamps, const std::optional<io::UserConfig>& cfg,
				const std::optional<AudioStreamParams>& streamParams)
			{
				tickCallbackCalled = true;
				scene.OnTick(streamTime, numSamps, cfg, streamParams);
			};
			ASSERT_TRUE(host.ReopenCallbackAdmission());
		}
		static std::unique_lock<std::mutex> ExcludeSceneJob(engine::Scene& scene)
		{ return std::unique_lock(scene._operation.LifecycleMutex()); }

		static int InvokeSceneCallback(engine::Scene& scene, float* output,
			unsigned int frames) noexcept
		{
			return AudioHost::AudioCallback(output, nullptr, frames, 0.0, 0u,
				scene._audioEngine.get());
		}

		static std::uint64_t SceneSampleCounter(const engine::Scene& scene) noexcept
		{
			return scene._audioEngine->GetAudioSampleCounter();
		}

		static std::size_t SceneCallbackStationCount(const engine::Scene& scene) noexcept
		{
			return scene._audioEngine->AudioStationsForCallback().size();
		}
	};
}

TEST(AudioHostInputMeter, EightChannelInterleavedCaptureReportsPhysicalInputPeaks)
{
	audio::AudioHost host(io::UserConfig{});
	const audio::AudioStreamParams params{ "Primary ASIO device", 44100u, 2u, 64u, 0u, 0u, 8u, 8u };
	auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>();
	audio::AudioHostRealtimeTestAccess::Prepare(host, stations, params);
	std::array<float, 64u * 8u> input{};
	std::array<float, 64u * 8u> output{};
	input[3u * 8u] = -0.5f; // Physical input 1.
	input[7u * 8u + 1u] = 0.25f; // Physical input 2.
	ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), input.data(), 64u));
	EXPECT_FLOAT_EQ(0.5f, host.GetAdcPeak(0u));
	EXPECT_FLOAT_EQ(0.25f, host.GetAdcPeak(1u));
	for (unsigned int channel = 2u; channel < 8u; ++channel)
		EXPECT_FLOAT_EQ(0.0f, host.GetAdcPeak(channel));
}

class OutputRecordingCaptureSink final : public io::OutputRecordingSink
{
public:
	explicit OutputRecordingCaptureSink(std::vector<float>& samples) : _samples(samples) {}
	io::OutputRecordingResult Open(io::FloatWaveFormat) override { return {}; }
	bool Write(std::span<const float> samples) override
	{
		_samples.insert(_samples.end(), samples.begin(), samples.end());
		return true;
	}
	io::OutputRecordingResult Close(bool, bool, std::string) override { return {}; }
private:
	std::vector<float>& _samples;
};

static bool WaitForOutputRecording(audio::OutputRecorder& recorder)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (recorder.Current() == audio::OutputRecorder::State::Starting && std::chrono::steady_clock::now() < deadline)
	{
		recorder.Pump();
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return recorder.Current() == audio::OutputRecorder::State::Recording;
}

TEST(AudioHostOutputGain, RestoredLevelAppliesFromFirstCallbackWithoutUnityRamp)
{
	std::array<float, 128> reference{};
	for (const float gain : {1.f, 0.37f, 0.f})
	{
		audio::AudioHost host(io::UserConfig{});
		host.RestoreOutputGain(gain);
		const audio::AudioStreamParams params{"Test", 48000u, 2u, 64u, 0u, 0u, 0u, 2u};
		audio::AudioHostRealtimeTestAccess::Prepare(host,
			std::make_shared<const std::vector<std::shared_ptr<Station>>>(), params);
		audio::AudioHostRealtimeTestAccess::PrepareRecordingMetronome(host);
		std::array<float, 128> output{};
		ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, 64u));
		if (gain == 1.f)
		{
			reference = output;
			ASSERT_TRUE(std::ranges::any_of(reference, [](float sample) { return sample != 0.f; }));
		}
		for (std::size_t i = 0; i < output.size(); ++i)
			EXPECT_FLOAT_EQ(output[i], reference[i] * gain);
	}
}

TEST(AudioHostOutputRecording, CapturesSilenceAndFinalMetronomeMixAndSkipsRejectedAndNullOutput)
{
	std::vector<float> captured;
	audio::AudioHost host(io::UserConfig{});
	const audio::AudioStreamParams params{ "Test", 48000u, 2u, 64u, 0u, 0u, 0u, 3u };
	audio::AudioHostRealtimeTestAccess::Prepare(host,
		std::make_shared<const std::vector<std::shared_ptr<Station>>>(), params);
	auto& recorder = host.Recording();
	recorder.Start({params.SampleRate, params.NumOutputChannels}, params.BufSize,
		[&] { return std::make_unique<OutputRecordingCaptureSink>(captured); });
	ASSERT_TRUE(WaitForOutputRecording(recorder));
	std::array<float, 9> output;
	output.fill(1.0f);
	host.SetOutputGain(0.5f);
	ASSERT_EQ(audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, 3u), 0);
	EXPECT_EQ(output, (std::array<float, 9>{}));
	audio::AudioHostRealtimeTestAccess::PrepareRecordingMetronome(host);
	std::array<float, 64u * 3u> mix{};
	ASSERT_EQ(audio::AudioHostRealtimeTestAccess::InvokeCallback(host, mix.data(), nullptr, 64u), 0);
	EXPECT_TRUE(std::ranges::any_of(mix, [](float sample) { return sample != 0.0f; }));
	ASSERT_EQ(audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 3u), 0);
	ASSERT_TRUE(audio::AudioHostRealtimeTestAccess::Enter(host));
	EXPECT_EQ(audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, 3u), 0);
	audio::AudioHostRealtimeTestAccess::Leave(host);
	recorder.Join();
	std::vector<float> expected(output.size(), 0.0f);
	// Every DAC hears the attenuated click. The recording retains its original level.
	for (float sample : mix) expected.push_back(sample * 2.f);
	EXPECT_EQ(captured, expected);
}

TEST(AudioHostQuiescence, AdmissionClosesAndDrainsExistingCallback)
{
	audio::AudioHost host(io::UserConfig{});
	ASSERT_TRUE(audio::AudioHostRealtimeTestAccess::Enter(host));
	host.CloseCallbackAdmission();
	EXPECT_FALSE(host.CallbackAdmissionIsQuiescent());
	EXPECT_FALSE(audio::AudioHostRealtimeTestAccess::Enter(host));
	std::atomic_bool started{false}, completed{false};
	audio::AudioHost::QuiescenceState state;
	std::string error;
	std::thread owner([&] {
		started.store(true, std::memory_order_release);
		EXPECT_TRUE(host.BeginQuiescence(state, error));
		completed.store(true, std::memory_order_release);
	});
	while (!started.load(std::memory_order_acquire)) std::this_thread::yield();
	EXPECT_FALSE(completed.load(std::memory_order_acquire));
	audio::AudioHostRealtimeTestAccess::Leave(host);
	owner.join();
	EXPECT_TRUE(completed.load(std::memory_order_acquire));
	EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
	EXPECT_FALSE(state.AdmissionWasOpen);
	EXPECT_TRUE(host.EndQuiescence(state, error));
	EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
}

class AudioCallbackAllocationProbe
{
public:
	struct Counts
	{
		std::size_t Allocations = 0u;
		std::size_t Reallocations = 0u;
		std::size_t Frees = 0u;
	};

	class Scope
	{
	public:
		Scope()
		{
			CountsForThread = {};
			PreviousHook.store(_CrtSetAllocHook(&Hook), std::memory_order_release);
			ArmedForThread = true;
		}

		~Scope()
		{
			ArmedForThread = false;
			_CrtSetAllocHook(PreviousHook.load(std::memory_order_acquire));
		}

		Counts GetCounts() const noexcept { return CountsForThread; }

		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		static int Hook(int allocationType, void* userData, std::size_t size,
			int blockType, long requestNumber, const unsigned char* fileName,
			int lineNumber)
		{
			if (ArmedForThread)
			{
				if (allocationType == _HOOK_ALLOC)
					++CountsForThread.Allocations;
				else if (allocationType == _HOOK_REALLOC)
					++CountsForThread.Reallocations;
				else if (allocationType == _HOOK_FREE)
					++CountsForThread.Frees;
			}

			const auto previousHook = PreviousHook.load(std::memory_order_acquire);
			return previousHook
				? previousHook(allocationType, userData, size, blockType,
					requestNumber, fileName, lineNumber)
				: TRUE;
		}

		static thread_local bool ArmedForThread;
		static thread_local Counts CountsForThread;
		static std::atomic<_CRT_ALLOC_HOOK> PreviousHook;
	};
};

thread_local bool AudioCallbackAllocationProbe::Scope::ArmedForThread = false;
thread_local AudioCallbackAllocationProbe::Counts AudioCallbackAllocationProbe::Scope::CountsForThread{};
std::atomic<_CRT_ALLOC_HOOK> AudioCallbackAllocationProbe::Scope::PreviousHook{ nullptr };

class MidiAdoptionFixedSink final : public midi::IMidiSink
{
public:
	void OnEvent(const midi::MidiEvent& event) noexcept override { (void)TryOnEvent(event); }
	bool TryOnEvent(const midi::MidiEvent& event) noexcept override
	{
		if (RejectRelease && event.IsNoteOff()) return false;
		if (Count < Events.size()) Events[Count++] = event;
		return true;
	}
	std::array<midi::MidiEvent, 64> Events{};
	std::size_t Count = 0u;
	bool RejectRelease = false;
};

TEST(AudioCallbackRealtime, OrdinaryMidiAdoptionAndRejectedSelectiveRetryDoNotAllocateReallocateOrFree)
{
	auto loop = std::make_unique<midi::MidiLoop>();
	const std::array source{midi::MidiEvent::MakeNoteOn(10u, 0u, 60u, 100u), midi::MidiEvent::MakeNoteOn(10u, 0u, 64u, 90u),
		midi::MidiEvent::MakeNoteOff(80u, 0u, 60u), midi::MidiEvent::MakeNoteOff(90u, 0u, 64u)};
	loop->ReplaceRecordedEvents(source.data(), source.size(), 100u);
	MidiAdoptionFixedSink sink; loop->ReadBlock(0u, 31u, sink); sink.Count = 0u;
	auto edit = std::make_unique<midi::MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	edit->Events[2].sampleOffset = 25u;
	ASSERT_TRUE(loop->PublishEdit(*edit)); sink.RejectRelease = true;
	AudioCallbackAllocationProbe::Counts adoption, retry;
	{
		AudioCallbackAllocationProbe::Scope measured;
		loop->ReadBlock(31u, 1u, sink);
		adoption = measured.GetCounts();
	}
	sink.RejectRelease = false;
	{
		AudioCallbackAllocationProbe::Scope measured;
		loop->ReadBlock(32u, 1u, sink);
		retry = measured.GetCounts();
	}
	EXPECT_EQ(0u, adoption.Allocations); EXPECT_EQ(0u, adoption.Reallocations); EXPECT_EQ(0u, adoption.Frees);
	EXPECT_EQ(0u, retry.Allocations); EXPECT_EQ(0u, retry.Reallocations); EXPECT_EQ(0u, retry.Frees);
	ASSERT_EQ(1u, sink.Count); EXPECT_TRUE(sink.Events[0].IsNoteOff()); EXPECT_EQ(60u, sink.Events[0].data1);
	RecordProperty("MidiLoopBytes", std::to_string(sizeof(midi::MidiLoop)));
	RecordProperty("MidiEditStateBytes", std::to_string(sizeof(midi::MidiLoop::EditState)));
}

TEST(AudioCallbackRealtime, PreparedCallbackDoesNotAllocateOrFree)
{
	io::UserConfig config{};
	config.Audio.Name = std::string(192u, 'c');
	config.Audio.SampleRate = 48000u;
	config.Audio.BufSize = 128u;
	config.Audio.NumBuffers = 2u;
	config.Audio.NumChannelsIn = 1u;
	config.Audio.NumChannelsOut = 1u;
	config.Midi.Devices.push_back({ std::string(192u, 'm'), true });
	config.Midi.Devices.push_back({ std::string(192u, 'n'), false });
	config.Serial.Devices.push_back({ std::string(192u, 's'), std::string(192u, 'p'), 115200u, true });
	config.Serial.Devices.push_back({ std::string(192u, 't'), std::string(192u, 'q'), 57600u, false });

	audio::AudioHost host(config);
	const audio::AudioStreamParams params{
		std::string(192u, 'd'), 48000u, 2u, 128u, 0u, 0u, 1u, 1u };
	auto station = MakeStation(1u);
	auto take = MakeTake();
	station->AddTake(take);
	take->Record({}, "allocation-test");
	station->CommitChanges();
	auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(
		std::vector<std::shared_ptr<Station>>{ station });
	audio::AudioHostRealtimeTestAccess::Prepare(host, stations, params);

	std::array<float, 128u> input{};
	std::array<float, 128u> output{};
	input.fill(0.25f);
	output.fill(1.0f);
	int callbackResult = -1;
	AudioCallbackAllocationProbe::Counts counts;
	{
		AudioCallbackAllocationProbe::Scope probe;
		callbackResult = audio::AudioHostRealtimeTestAccess::InvokeCallback(
			host, output.data(), input.data(), static_cast<unsigned int>(input.size()));
		counts = probe.GetCounts();
	}

	EXPECT_EQ(0, callbackResult);
	EXPECT_EQ(128u, host.GetAudioSampleCounter());
	for (const auto sample : output)
		EXPECT_FLOAT_EQ(0.0f, sample);
	EXPECT_EQ(0u, counts.Allocations);
	EXPECT_EQ(0u, counts.Reallocations);
	EXPECT_EQ(0u, counts.Frees);
}

TEST(AudioCallbackRealtime, PlaybackRateTransitionAdvancesPhysicalClockAndSourceOnceWithoutHeap)
{
    io::UserConfig config;
    audio::AudioHost host(config);
    const audio::AudioStreamParams params{"rate-test", 48000u, 2u, 128u, 0u, 0u, 0u, 1u};
    auto station = MakeStation(1u);
    auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{station});
    audio::AudioHostRealtimeTestAccess::Prepare(host, stations, params);
    auto clock = std::make_shared<utils::Timer>();
    clock->SetQuantisation(24000u, utils::Timer::QUANTISE_MULTIPLE);
    clock->SetSeedSourceLength(168000u);
    clock->SetMasterBeatsPerInterval(7u);
    audio::AudioHostRealtimeTestAccess::PrepareRateClock(host, clock, params.SampleRate);
    std::array<float, 128u> output{};
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, 128u));
    ninjam::NinjamTimingCoordinator coordinator;
    const auto edit = coordinator.SetLocalPlaybackRate(0.5);
    ASSERT_TRUE(edit.DesiredTransport);
    host.PublishDesiredTiming(*edit.DesiredTransport);
    audio::PlaybackRate expected;
    ASSERT_TRUE(expected.Configure(48000u));
    ASSERT_TRUE(expected.SetTarget(0.5, edit.DesiredTransport->PlaybackRateRevision));
    double sourceAdvance = 128.0;
    for (unsigned int blockIndex = 0u; blockIndex < 8u; ++blockIndex)
    {
        const auto block = expected.DescribeBlock(128u);
        sourceAdvance += block.Advance(128u);
        ASSERT_TRUE(expected.Commit(block));
    }
    AudioCallbackAllocationProbe::Counts counts;
    int result = 0;
    {
        AudioCallbackAllocationProbe::Scope probe;
        for (unsigned int blockIndex = 0u; blockIndex < 8u; ++blockIndex)
            result |= audio::AudioHostRealtimeTestAccess::InvokeCallback(host,
                blockIndex % 2u ? nullptr : output.data(), nullptr, 128u);
        counts = probe.GetCounts();
    }
    EXPECT_EQ(0, result);
    EXPECT_EQ(9u * 128u, clock->SceneSamplePos());
    EXPECT_EQ(clock->SceneSamplePos(), host.GetAudioSampleCounter());
    EXPECT_NEAR(sourceAdvance, static_cast<double>(clock->AbsoluteSamplePos()) + clock->MusicalFractionAtAudioBoundary(), 1e-9);
    const auto receipt = host.ObservePlaybackRate();
    ASSERT_TRUE(receipt);
    EXPECT_DOUBLE_EQ(expected.Current(), receipt->Applied);
    EXPECT_EQ(168000u, receipt->MasterLength);
    EXPECT_EQ(24000u, receipt->Grain);
    EXPECT_EQ(7u, receipt->FullBpi);
    EXPECT_DOUBLE_EQ(120.0 * expected.Current(), receipt->Tempo);
    EXPECT_FALSE(receipt->Following);
    EXPECT_EQ(0u, counts.Allocations);
    EXPECT_EQ(0u, counts.Reallocations);
    EXPECT_EQ(0u, counts.Frees);
}

TEST(AudioCallbackRealtime, FullRateHistoryDefersLatestControlAndContinuesAcceptedRamp)
{
    audio::AudioHost host(io::UserConfig{});
    const audio::AudioStreamParams params{"rate-test", 48000u, 2u, 128u, 0u, 0u, 0u, 1u};
    auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>();
    audio::AudioHostRealtimeTestAccess::Prepare(host, stations, params);
    auto clock = std::make_shared<utils::Timer>();
    clock->SetQuantisation(24000u, utils::Timer::QUANTISE_MULTIPLE);
    clock->SetSeedSourceLength(168000u);
    clock->SetMasterBeatsPerInterval(7u);
    audio::AudioHostRealtimeTestAccess::PrepareRateClock(host, clock, params.SampleRate);
    audio::AudioHostRealtimeTestAccess::LimitRateHistory(host, 2u);
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    ninjam::NinjamTimingCoordinator coordinator;
    const auto slow = coordinator.SetLocalPlaybackRate(0.5);
    ASSERT_TRUE(slow.DesiredTransport);
    host.PublishDesiredTiming(*slow.DesiredTransport);
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    const auto before = host.ObservePlaybackRate();
    ASSERT_TRUE(before);
    const auto fast = coordinator.SetLocalPlaybackRate(2.0);
    ASSERT_TRUE(fast.DesiredTransport);
    host.PublishDesiredTiming(*fast.DesiredTransport);
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    const auto pending = host.ObservePlaybackRate();
    ASSERT_TRUE(pending);
    EXPECT_TRUE(pending->ControlPending);
    EXPECT_FALSE(pending->Settled());
    EXPECT_DOUBLE_EQ(2.0, pending->Target);
    EXPECT_LT(pending->Applied, before->Applied);
    EXPECT_EQ(before->Revision, pending->Revision);
    for (unsigned int block = 0; block < 6u; ++block)
        ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    const auto accepted = host.ObservePlaybackRate();
    ASSERT_TRUE(accepted);
    EXPECT_FALSE(accepted->ControlPending);
    EXPECT_EQ(fast.DesiredTransport->PlaybackRateRevision, accepted->Revision);
    EXPECT_GT(accepted->Applied, pending->Applied);
    EXPECT_EQ(1152u, clock->SceneSamplePos());
}

TEST(AudioCallbackRealtime, UnsupportedRemoteRateIsRejectedBeforeReplacingLocalGeometry)
{
    audio::AudioHost host(io::UserConfig{});
    const audio::AudioStreamParams params{"rate-test", 48000u, 2u, 128u, 0u, 0u, 0u, 1u};
    auto station = MakeStation(1u);
    station->AddTake(MakeTake());
    station->CommitChanges();
    auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{station});
    audio::AudioHostRealtimeTestAccess::Prepare(host, stations, params);
    auto clock = std::make_shared<utils::Timer>();
    clock->SetQuantisation(24000u, utils::Timer::QUANTISE_MULTIPLE);
    clock->SetSeedSourceLength(168000u);
    clock->SetMasterBeatsPerInterval(7u);
    audio::AudioHostRealtimeTestAccess::PrepareRateClock(host, clock, params.SampleRate);
    ninjam::NinjamDesiredTransportState desired;
    desired.Version = desired.Generation = desired.SessionEpoch = desired.FollowRevision = 1u;
    desired.Intent = ninjam::NinjamDesiredTimingIntent::Replacement;
    desired.LocalFollowPolicy = ninjam::NinjamLocalFollowPolicy::BlockSync;
    desired.HasRemoteTiming = desired.HasRemotePhaseDeviceSample = true;
    desired.SourceMasterIntervalLengthSamps = 64000u;
    desired.RemoteMasterIntervalLengthSamps = 100u;
    desired.RemoteGridStepSamps = 100u;
    desired.BeatsPerInterval = 1u;
    desired.TempoBpm = 120.0f;
    host.PublishDesiredTiming(desired);
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    EXPECT_EQ(168000u, clock->SeedSourceLength());
    EXPECT_EQ(7u, clock->MasterBeatsPerInterval());
    const auto receipt = host.ObservePlaybackRate();
    ASSERT_TRUE(receipt);
    EXPECT_TRUE(receipt->UnsupportedRemoteRate);
    EXPECT_FALSE(receipt->Following);
    EXPECT_EQ(128u, clock->SceneSamplePos());

    desired.Version = desired.Generation = 2u;
    desired.SourceMasterIntervalLengthSamps = 100u;
    desired.RemoteMasterIntervalLengthSamps = 64000u;
    host.PublishDesiredTiming(desired);
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    const auto slowReceipt = host.ObservePlaybackRate();
    ASSERT_TRUE(slowReceipt);
    EXPECT_TRUE(slowReceipt->UnsupportedRemoteRate);
    EXPECT_FALSE(slowReceipt->Following);
    EXPECT_EQ(168000u, clock->SeedSourceLength());
    EXPECT_EQ(256u, clock->SceneSamplePos());
}

TEST(AudioCallbackRealtime, ManualDetachRestoresWholeLocalMasterReference)
{
    audio::AudioHost host(io::UserConfig{});
    const audio::AudioStreamParams params{"rate-test", 48000u, 2u, 128u, 0u, 0u, 0u, 1u};
    auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>();
    audio::AudioHostRealtimeTestAccess::Prepare(host, stations, params);
    auto clock = std::make_shared<utils::Timer>();
    clock->SetQuantisation(24000u, utils::Timer::QUANTISE_MULTIPLE);
    clock->SetSeedSourceLength(168000u);
    clock->SetMasterBeatsPerInterval(7u);
    clock->SetMasterRecordingPlaybackRate(0.5);
    audio::AudioHostRealtimeTestAccess::PrepareRateClock(host, clock, params.SampleRate);
    ninjam::NinjamDesiredTransportState follow;
    follow.Version = follow.Generation = follow.SessionEpoch = follow.FollowRevision = 1u;
    follow.Intent = ninjam::NinjamDesiredTimingIntent::Replacement;
    follow.LocalFollowPolicy = ninjam::NinjamLocalFollowPolicy::BlockSync;
    follow.HasRemoteTiming = follow.HasRemotePhaseDeviceSample = true;
    follow.SourceMasterIntervalLengthSamps = 168000u;
    follow.RemoteMasterIntervalLengthSamps = 336000u;
    follow.RemoteGridStepSamps = 48000u;
    follow.BeatsPerInterval = 7u;
    follow.TempoBpm = 60.0f;
    follow.Quantisation = utils::Timer::QUANTISE_MULTIPLE;
    host.PublishDesiredTiming(follow);
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    ASSERT_EQ(336000u, clock->SeedSourceLength());
    auto local = follow;
    local.Version = 2u;
    local.FollowRevision = 2u;
    local.Intent = ninjam::NinjamDesiredTimingIntent::NoSync;
    local.LocalFollowPolicy = ninjam::NinjamLocalFollowPolicy::NoSync;
    local.HasRemoteTiming = false;
    local.PlaybackRate = 0.5;
    local.PlaybackRateRevision = 1u;
    host.PublishDesiredTiming(local);
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    EXPECT_EQ(168000u, clock->SeedSourceLength());
    EXPECT_EQ(24000u, clock->QuantiseSamps());
    EXPECT_EQ(7u, clock->MasterBeatsPerInterval());
    EXPECT_DOUBLE_EQ(0.5, clock->MasterRecordingPlaybackRate());
    EXPECT_EQ(256u, clock->SceneSamplePos());
    ASSERT_TRUE(host.ObservePlaybackRate());
    EXPECT_FALSE(host.ObservePlaybackRate()->Following);

    follow.Version = follow.Generation = follow.FollowRevision = 3u;
    host.PublishDesiredTiming(follow);
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    ASSERT_TRUE(host.ObservePlaybackRate()->Following);
    // Session reset is quiescent and must discard the remembered pre-follow master.
    clock->Clear();
    host.InitialisePlaybackRate(1.0);
    local.Version = local.FollowRevision = 4u;
    local.PlaybackRate = 1.0;
    local.PlaybackRateRevision = 2u;
    host.PublishDesiredTiming(local);
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    EXPECT_EQ(0u, clock->SeedSourceLength());
    ASSERT_TRUE(host.ObservePlaybackRate());
    EXPECT_DOUBLE_EQ(1.0, host.ObservePlaybackRate()->Applied);
    EXPECT_FALSE(host.ObservePlaybackRate()->Following);
}

TEST(AudioCallbackRealtime, PinnedHistoryKeepsRemoteProjectionUntilWholeDetachCanBeAdmitted)
{
    audio::AudioHost host(io::UserConfig{});
    const audio::AudioStreamParams params{"rate-test", 48000u, 2u, 128u, 0u, 0u, 0u, 1u};
    auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>();
    audio::AudioHostRealtimeTestAccess::Prepare(host, stations, params);
    auto clock = std::make_shared<utils::Timer>();
    clock->SetQuantisation(24000u, utils::Timer::QUANTISE_MULTIPLE);
    clock->SetSeedSourceLength(168000u);
    clock->SetMasterBeatsPerInterval(7u);
    audio::AudioHostRealtimeTestAccess::PrepareRateClock(host, clock, params.SampleRate);
    audio::AudioHostRealtimeTestAccess::LimitRateHistory(host, 2u);
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    ninjam::NinjamDesiredTransportState follow;
    follow.Version = follow.Generation = follow.SessionEpoch = follow.FollowRevision = 1u;
    follow.Intent = ninjam::NinjamDesiredTimingIntent::Replacement;
    follow.LocalFollowPolicy = ninjam::NinjamLocalFollowPolicy::BlockSync;
    follow.HasRemoteTiming = follow.HasRemotePhaseDeviceSample = true;
    follow.SourceMasterIntervalLengthSamps = 168000u;
    follow.RemoteMasterIntervalLengthSamps = 84000u;
    follow.RemoteGridStepSamps = 12000u;
    follow.BeatsPerInterval = 7u;
    follow.TempoBpm = 240.0f;
    follow.Quantisation = utils::Timer::QUANTISE_MULTIPLE;
    host.PublishDesiredTiming(follow);
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    ASSERT_EQ(84000u, clock->SeedSourceLength());
    auto phaseEdit = follow;
    phaseEdit.Version = phaseEdit.Generation = 2u;
    phaseEdit.Intent = ninjam::NinjamDesiredTimingIntent::PhaseDiscipline;
    phaseEdit.RemotePhaseDeviceSample = 256u;
    phaseEdit.RemoteMasterPhaseSamps = 10000u;
    const auto phaseBefore = clock->SampOffset();
    host.PublishDesiredTiming(phaseEdit);
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    ASSERT_TRUE(host.ObservePlaybackRate());
    EXPECT_TRUE(host.ObservePlaybackRate()->ControlPending);
    EXPECT_EQ(phaseBefore + 128u, clock->SampOffset());
    EXPECT_EQ(1u, host.ObservePlaybackRate()->AuthorityVersion);
    auto local = follow;
    local.Version = 3u;
    local.FollowRevision = 2u;
    local.Intent = ninjam::NinjamDesiredTimingIntent::NoSync;
    local.LocalFollowPolicy = ninjam::NinjamLocalFollowPolicy::NoSync;
    local.HasRemoteTiming = false;
    local.PlaybackRate = 0.5;
    local.PlaybackRateRevision = 1u;
    host.PublishDesiredTiming(local);
    ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    const auto pending = host.ObservePlaybackRate();
    ASSERT_TRUE(pending);
    EXPECT_TRUE(pending->ControlPending);
    EXPECT_FALSE(pending->Following);
    EXPECT_DOUBLE_EQ(1.0, pending->Applied);
    EXPECT_EQ(84000u, clock->SeedSourceLength());
    const auto history = host.RateHistory().DescribeAt(256u);
    ASSERT_TRUE(history);
    EXPECT_EQ(84000u, history->RemoteIntervalLengthSamps);
    host.PublishDesiredTiming(follow); // An in-flight older publication cannot resume authority.
    for (unsigned int block = 0; block < 6u; ++block)
        ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, nullptr, nullptr, 128u));
    const auto accepted = host.ObservePlaybackRate();
    ASSERT_TRUE(accepted);
    EXPECT_FALSE(accepted->ControlPending);
    EXPECT_FALSE(accepted->Following);
    EXPECT_DOUBLE_EQ(0.5, accepted->Target);
    EXPECT_LT(accepted->Applied, 1.0);
    EXPECT_EQ(168000u, clock->SeedSourceLength());
}

TEST(AudioCallbackRealtime, AllocationProbeDetectsHeapAllocationAndFree)
{
	AudioCallbackAllocationProbe::Counts counts;
	{
		AudioCallbackAllocationProbe::Scope probe;
		auto allocation = std::make_unique<unsigned char[]>(256u);
		allocation[0] = 42u;
		allocation.reset();
		counts = probe.GetCounts();
	}

	EXPECT_GE(counts.Allocations + counts.Reallocations, 1u);
	EXPECT_GE(counts.Frees, 1u);
}

// The functional MIDI fake grows vectors; this measured-callback fake retains
// only bounded events/counters and does no assertions or formatting in dispatch.
class CallbackMidiFixedPlugin final : public test::InertVstPlugin
{
public:
	bool Load(const std::wstring&, float, unsigned int, unsigned int channels, vst::HostedLayoutMode) override
	{ _loaded = true; _channels = channels; return true; }
	void Unload() override { _loaded = false; }
	void ProcessBlock(float*, int32_t) noexcept override { _processed = true; }
	void ProcessBlockStereo(float*, float*, int32_t) noexcept override { _processed = true; }
	void ProcessBlockMulti(float* const* channels, int32_t count, int32_t frames) noexcept override
	{
		_processed = true;
		++ProcessCalls;
		if (RenderNotes && count > 0 && frames > 0)
			for (auto i = _firstBlockEvent; i < _eventCount; ++i)
				if (_events[i].IsNoteOn()) channels[0][0] += 0.5f;
	}
	void BeginMidiBlock(std::uint32_t, std::uint32_t) noexcept override
	{ _processed = false; _firstBlockEvent = _eventCount; }
	void SendMidiEvent(const midi::MidiEvent& event, bool realtime) noexcept override { (void)TrySendMidiEvent(event, realtime); }
	bool TrySendMidiEvent(const midi::MidiEvent& event, bool) noexcept override
	{
		if (RejectSustainRelease && event.MessageType() == 0xb0u && event.data1 == 64u && event.data2 < 64u)
		{ ++RejectedReleases; return false; }
		if (_eventCount == _events.size()) { Overflow = true; return false; }
		_events[_eventCount++] = event;
		return true;
	}
	bool MidiBlockWasProcessed() const noexcept override { return _processed; }
	bool IsLoaded() const noexcept override { return _loaded; }
	const std::string& Name() const noexcept override { return _name; }
	void SetBypassed(bool bypassed) noexcept override { _bypassed = bypassed; }
	bool IsBypassed() const noexcept override { return _bypassed; }
	vst::RenderRole Role() const noexcept override { return vst::RenderRole::Instrument; }
	vst::MidiInputCapabilities MidiInput() const noexcept override { return {true, true, true}; }
	unsigned int HostedChannelCount() const noexcept override { return _channels; }
	std::size_t Count(std::uint8_t status, std::uint8_t data1, std::uint8_t data2) const
	{
		return std::count_if(_events.begin(), _events.begin() + _eventCount, [=](const auto& event) {
			return event.status == status && event.data1 == data1 && event.data2 == data2;
		});
	}
	bool HasNoteAt(std::uint8_t note, std::uint32_t sample) const
	{
		return std::any_of(_events.begin(), _events.begin() + _eventCount, [=](const auto& event) {
			return event.IsNoteOn() && event.data1 == note && event.sampleOffset == sample;
		});
	}
	bool RejectSustainRelease = false, Overflow = false;
	bool RenderNotes = false;
	unsigned int RejectedReleases = 0u, ProcessCalls = 0u;
private:
	std::array<midi::MidiEvent, 128u> _events{};
	std::size_t _eventCount = 0u;
	std::size_t _firstBlockEvent = 0u;
	std::string _name = "fixed-midi";
	unsigned int _channels = 0u;
	bool _loaded = false, _bypassed = false, _processed = false;
};

#endif

class ProgramDelay final : public test::InertVstPlugin
{
public:
	std::optional<Control> Describe(std::uint32_t id) const override
	{
		return Control{id, id ? "Attack" : "Cutoff", "fake"};
	}
	void Touch(unsigned id) { ObserveParameter(id, 0.f, true); EditorGesture(id); }
	void SetParameter(unsigned id, float value) noexcept override { ObserveParameter(id, value, true); }
	void SetPlaybackParameter(unsigned id, float value) noexcept override { ObserveParameter(id, value, false); }
	vst::RenderRole Role() const noexcept override { return vst::RenderRole::Effect; }
	unsigned int HostedChannelCount() const noexcept override { return 2u; }
	bool IsBypassed() const noexcept override { return Bypass; }
	int GetLatencySamples() const noexcept override { return Latency; }
	void ProcessBlockMulti(float* const* channels, int32_t, int32_t frames) noexcept override
	{
		++Calls;
		Pending = false;
		for (int i = 0; i < frames; ++i)
			for (unsigned int side = 0; side < 2; ++side)
				std::swap(channels[side][i], Previous[side]);
	}
	bool HasPendingEditorEdits() const noexcept override { return Pending; }
	bool Pending = true;
	float Previous[2]{};
	int Calls = 0, Latency = 0;
	bool Bypass = false;
};

TEST(PerformanceKnobs, FirstEligibleCcWiresAcrossPortsAndPreservesAdvancedControls)
{
	midi::PerformanceKnobs controls;
	audio::ProgramFx fx;
	auto plugin = std::make_shared<ProgramDelay>();
	plugin->SetStateId("echo");
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(plugin);
	ASSERT_TRUE(fx.Publish(chain, 48000, 64));
	controls.Bind(fx);
	io::RigFile rig;
	rig.Controls = {{"keys", 2, 5, midi::KnobInput::Mode::Offset64, true, 0.5f, "existing"}};
	controls.RestoreProfile(rig.Controls);
	controls.BeginSession();
	plugin->Touch(0);
	midi::KnobPort ports[2];
	for (unsigned i = 0; i < 2; ++i)
	{
		const auto device = i ? "right" : "left";
		auto& port = ports[i];
		auto& trigger = rig.Triggers.emplace_back();
		trigger.ControlBindings.Activate.push_back({io::RigFile::BindingSource::Midi, device,
			{33, 1, io::RigFile::CC, 2u}, {33, 0, io::RigFile::CC, 2u}});
		for (std::uint8_t cc = 0; cc < 16; ++cc)
		{
			controls.Wire();
			ASSERT_TRUE(controls.Wiring()) << controls.Status;
			auto capture = std::make_shared<std::atomic<unsigned>>(0);
			port.Configure(rig.Controls, device, &rig, capture, i);
			ports[1-i].Configure({}, "other", &rig, capture, 1-i);
			EXPECT_FALSE(port.Route({0, 0xb2, 33, 100}, *controls.Sequence(), false));
			EXPECT_FALSE(port.Route({0, 0xb2, 64, 100}, *controls.Sequence(), false));
			EXPECT_FALSE(port.Route({0, 0xb2, 122, 100}, *controls.Sequence(), false));
			EXPECT_TRUE(port.Events.Empty());
			EXPECT_EQ(capture->load(), 0u);
			EXPECT_TRUE(port.Route({0, 0xb2, cc, 100}, *controls.Sequence(), false));
			EXPECT_TRUE(port.Route({0, 0xb2, cc, 105}, *controls.Sequence(), false));
			EXPECT_FALSE(ports[1-i].Route({0, 0xb2, cc, 101}, *controls.Sequence(), false));
			midi::KnobPort::Tick tick;
			ASSERT_TRUE(port.Events.Pop(tick));
			EXPECT_TRUE(port.Events.Empty());
			controls.Receive(device, tick, &rig);
			ASSERT_TRUE(controls.Registration());
			EXPECT_EQ(controls.Profile(), rig.Controls);
			EXPECT_FALSE(fx.Configuration.Controls.contains(controls.Registration()->Id));
			rig.Controls.push_back(*controls.Registration());
			controls.SubmitRegistration(rig.Controls.size());
			controls.RestoreProfile(rig.Controls, rig.Controls.size());
			EXPECT_FALSE(controls.Wiring());
			EXPECT_FALSE(controls.Registration());
			EXPECT_EQ(controls.Jobs().back().Kind, midi::PerformanceKnobs::Job::Parameter);
			EXPECT_FALSE(plugin->ControlsPending());
		}
	}
	ASSERT_EQ(fx.Configuration.Controls.size(), 1u);
	EXPECT_TRUE(fx.Configuration.Controls.contains(rig.Controls.back().Id));
	EXPECT_EQ(controls.Jobs()[1].Kind, midi::PerformanceKnobs::Job::Off);
	EXPECT_EQ(controls.Profile().size(), 33u);
	EXPECT_EQ(controls.Profile().front().Encoding, midi::KnobInput::Mode::Offset64);
	EXPECT_NE(controls.Profile()[1].Id, controls.Profile()[17].Id);
	controls.Wire();
	controls.Receive("left", {{0, 0xb2, 19, 40}, ++*controls.Sequence()}, &rig);
	ASSERT_TRUE(controls.Registration());
	controls.RejectRegistration();
	EXPECT_FALSE(controls.Wiring());
	EXPECT_EQ(controls.Profile(), rig.Controls);
	controls.Wire();
	controls.ChangedPorts();
	EXPECT_FALSE(controls.Wiring());
	for (unsigned i = 0; i < 2; ++i)
	{
		ports[i].Configure(rig.Controls, i ? "right" : "left");
		EXPECT_TRUE(ports[i].Route({0, 0xb2, 15, 10}, *controls.Sequence(), false));
		EXPECT_FALSE(ports[i].Route({0, 0xb1, 15, 10}, *controls.Sequence(), false));
	}
}

TEST(PerformanceKnobs, StationSelectionIsFrozenAtArmAndEmptySelectionFollows)
{
	using Job = midi::PerformanceKnobs::Job;
	midi::PerformanceKnobs controls;
	audio::ProgramFx fx;
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(std::make_shared<ProgramDelay>());
	ASSERT_TRUE(fx.Publish(chain, 48000, 64));
	const auto a = MakeStation(2), b = MakeStation(2), c = MakeStation(2);
	midi::PerformanceKnobs::Stations stations{a,b,c};
	for (const auto& station : stations)
	{
		auto take = MakeTake();
		take->Record({}, station->Name(), {0u}, {"keys"});
		take->Play(0u, 1024u, 0u);
		station->AddTake(take);
		station->CommitChanges();
		station->DeSelect();
	}
	controls.Bind(fx, &stations);
	controls.BeginSession();
	controls.RestoreProfile({{"keys", 0, 7, {}, false, 1, "dial"}});
	const auto turn = [&](std::uint8_t value) {
		controls.Receive("keys", {{0, 0xb0, 7, value}, ++*controls.Sequence()}, nullptr);
	};
	controls.TouchSend(engine::SendSource::Whole(c), vst::IVstPlugin::NextGesture());
	controls.Wire();
	a->Select();
	turn(100);
	ASSERT_EQ(controls.Jobs()[0].Kind, Job::Send);
	controls.SelectSources({engine::SendSource::Whole(a)}, true);
	turn(0); turn(127);
	EXPECT_FLOAT_EQ(a->FxSend.Value(), 1);
	controls.SelectSources({engine::SendSource::Whole(b)}, true);
	turn(0); turn(64);
	EXPECT_GT(b->FxSend.Value(), 0);
	controls.Wire();
	turn(30);
	ASSERT_EQ(controls.Jobs()[0].StationId, a->Id());
	b->Select();
	controls.Wire();
	a->DeSelect(); b->DeSelect(); c->Select();
	controls.SelectSources({engine::SendSource::Whole(c)}, true);
	turn(80);
	const auto& binding = fx.Configuration.Controls.at("dial");
	ASSERT_EQ(binding.Type, Job::StationGroup);
	EXPECT_EQ(binding.StationIds, (std::vector<std::string>{a->Id(), b->Id()}));
	controls.Saved(controls.Session(), fx.Configuration.Controls);
	controls.RestoreJobs();
	controls.Insert(true);
	controls.Move(0, 0.5f, false, 1032, true);
	std::array<float, 64> envelope{};
	{
		midi::ControlBlock block(fx.Automation.Receipts, 1024, 64);
		for (const auto& station : stations) station->FxSend.Render(envelope.data(), 64, 4, 1024);
	}
	controls.Insert(false);
	fx.Automation.Begin();
	EXPECT_NE(fx.Automation.For(a->FxSend), nullptr);
	EXPECT_NE(fx.Automation.For(b->FxSend), nullptr);
	EXPECT_FLOAT_EQ(a->FxSend.Value(), 0.25f);
	EXPECT_FLOAT_EQ(b->FxSend.Value(), 0.25f);
	EXPECT_FLOAT_EQ(c->FxSend.Value(), 0);
	stations.erase(stations.begin());
	controls.Move(0, 1.f, false, 0, false);
	EXPECT_FLOAT_EQ(b->FxSend.Value(), 0.25f);
	EXPECT_FLOAT_EQ(c->FxSend.Value(), 0);
}

TEST(PerformanceKnobs, RestoredMasterParameterFollowsMomentaryCcAfterPickup)
{
	constexpr unsigned id = 1073733438;
	auto plugin = std::make_shared<ProgramDelay>();
	plugin->SetStateId("effect");
	plugin->SetParameter(id, 0.0157f);
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(plugin);
	audio::ProgramFx fx, master(true);
	ASSERT_TRUE(master.Publish(chain, 44100, 128));
	midi::PerformanceKnobs controls;
	controls.Bind(fx, nullptr, &master);
	fx.Configuration.Controls["peg"] = {midi::PerformanceKnobs::Job::Parameter,
		2.f / 127, 20.f / 127, id, "Attack", "fake", "effect", "master"};
	controls.BeginSession();
	controls.RestoreProfile({{"device", 0, 23, {}, false, 1, "peg"}});
	const auto move = [&](std::uint8_t value) {
		controls.Receive("device", {{0, 0xb0, 23, value}, ++*controls.Sequence()}, nullptr);
		plugin->ApplyControls();
	};
	move(80);
	move(0);
	EXPECT_FLOAT_EQ(*plugin->Observed(id), 0.0157f);
	move(80);
	EXPECT_NEAR(*plugin->Observed(id), (2.f + 18.f * 80 / 127) / 127, 1.e-6f);
	move(0);
	EXPECT_NEAR(*plugin->Observed(id), 2.f / 127, 1.e-6f);
}

TEST(PerformanceKnobs, LateThrowsRespectCurrentDeadlinesAcrossWrapAndReplacement)
{
	audio::SendGain send;
	std::array<float, 64> block{};
	for (std::uint32_t start : {1000u, 8u, 0xfffffff0u})
	{
		send.ClearAfterDrain();
		send.Schedule(1, start - 100, false);
		send.Schedule(0, start - 30, false);
		send.Schedule(0.5f, start + 12, false);
		send.Schedule(0, start + 64, false);
		send.Render(block.data(), 64, 1, start);
		EXPECT_EQ(block[0], 1.f);
		EXPECT_EQ(block[11], 1.f);
		EXPECT_EQ(block[12], 0.5f);
		EXPECT_EQ(block.back(), 0.5f);
		EXPECT_TRUE(send.Pending());
		send.Render(block.data(), 64, 1, start + 64);
		EXPECT_EQ(block.front(), 0.f);
	}
	send.ClearAfterDrain();
	send.Schedule(1.f, 0u, false);
	send.Render(block.data(), 64, 1, 0xfffffff0u);
	EXPECT_EQ(block[15], 0.f);
	EXPECT_EQ(block[16], 1.f);
	midi::PerformanceReceipts queue;
	const auto take = MakeTake();
	for (unsigned id = 1; id <= 3; ++id) queue.Pin(id, take, 100, 256);
	send.Schedule(0.f, 90, true, 1);
	send.Schedule(1.f, 110, true, 2);
	send.Schedule(0.f, 160, true, 3);
	{
		midi::ControlBlock receiptBlock(queue, 100, 64);
		send.Render(block.data(), 64, 1, 100);
	}
	for (const auto frame : {0, 10, 60})
	{
		midi::PerformanceReceipt receipt{};
		ASSERT_TRUE(queue.Pop(receipt));
		EXPECT_EQ(receipt.Frame, frame);
	}
	send.SeedAfterDrain(0.25f);
	for (unsigned i = 0; i < 80; ++i) send.Schedule(1, 480000 + i, true, i + 1);
	send.RestartAfterDrain(send.Value());
	EXPECT_EQ(send.SavedValue, 0.25f);
	EXPECT_FALSE(send.Pending());
	send.Schedule(0, 3, false);
	send.Render(block.data(), 64, 1, 0);
	EXPECT_EQ(block[2], 1.f);
	EXPECT_EQ(block[3], 0.f);
	EXPECT_FALSE(send.Pending());
}

TEST(PerformanceKnobs, FullPortRecoversAbsoluteClosureInOrderWithoutAnInsertTicket)
{
	midi::KnobPort port;
	midi::KnobProfile profile{{"device", 2, 20}, {"device", 2, 21, midi::KnobInput::Mode::Offset64}};
	port.Configure(profile, "device");
	std::atomic<std::uint64_t> sequence{0};
	for (unsigned i = 0; i < 255; ++i)
		ASSERT_TRUE(port.Route({1, 0xb2, 20, 127}, sequence, true));
	ASSERT_TRUE(port.Route({2, 0xb2, 20, 3}, sequence, true));
	ASSERT_TRUE(port.Route({3, 0xb2, 20, 0}, sequence, true));
	ASSERT_TRUE(port.Route({4, 0xb2, 21, 65}, sequence, true));
	EXPECT_EQ(port.Events.DroppedCount(), 3u);
	port.BeginPump(100);
	midi::KnobPort::Tick tick;
	for (unsigned i = 0; i < 255; ++i)
	{
		ASSERT_TRUE(port.Peek(tick));
		EXPECT_EQ(tick.Sequence, i + 1);
		port.Consume(tick);
	}
	ASSERT_TRUE(port.Route({101, 0xb2, 20, 90}, sequence, false));
	port.BeginPump(101);
	ASSERT_TRUE(port.Peek(tick));
	EXPECT_EQ(tick.Sequence, 257u);
	EXPECT_EQ(tick.Event.data2, 0);
	EXPECT_EQ(tick.Event.sampleOffset, 100u);
	EXPECT_FALSE(tick.Insert);
	port.Consume(tick);
	ASSERT_TRUE(port.Peek(tick));
	EXPECT_EQ(tick.Sequence, 259u);
	port.Consume(tick);
	EXPECT_FALSE(port.Peek(tick));

	for (unsigned i = 0; i < 256; ++i)
		ASSERT_TRUE(port.Route({102, 0xb2, 20, 30}, sequence, false));
	port.BeginPump(102);
	port.Configure(profile, "device");
	port.BeginPump(103);
	while (port.Peek(tick))
	{
		EXPECT_NE(tick.Revision, port.Revision);
		port.Consume(tick);
	}
}

TEST(PerformanceKnobs, PhysicalReservationsPickupGroupMovementAndShortThrow)
{
	midi::PerformanceKnobs controls;
	audio::ProgramFx fx;
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(std::make_shared<ProgramDelay>());
	ASSERT_TRUE(fx.Publish(chain, 48000, 512));
	controls.Bind(fx);
	io::RigFile rig;
	midi::KnobPort port;
	const auto seq = controls.Sequence();
	const auto cc = [](unsigned int code, unsigned int raw, unsigned int sample = 0) {
		return midi::MidiEvent{sample, 0xb2, static_cast<std::uint8_t>(code), static_cast<std::uint8_t>(raw)};
	};
	const auto turn = [&](midi::MidiEvent e) {
		ASSERT_TRUE(port.Route(e, *seq, false));
		midi::KnobPort::Tick tick;
		ASSERT_TRUE(port.Events.Pop(tick));
		controls.Receive("faders", tick, &rig);
	};
	EXPECT_FALSE(port.Route(cc(22, 0), *seq, false));
	fx.Configuration.Controls["send"] = {midi::PerformanceKnobs::Job::Send};
	controls.RestoreProfile({{"faders", 2, 22, {}, false, 1, "send"}});
	port.Configure(controls.Profile(), "faders");
	EXPECT_FALSE(port.Route({0, 0x92, 60, 100}, *seq, false));
	EXPECT_FALSE(port.Route({0, 0xb3, 22, 127}, *seq, false));
	auto keys = MakeStation(2), drums = MakeStation(2);
	// Selection admission reads the published DAC routes on every movement.
	keys->CommitChanges();
	drums->CommitChanges();
	controls.SelectSources({engine::SendSource::Whole(keys)}, true);
	turn(cc(22, 1));
	turn(cc(22, 80));
	EXPECT_EQ(keys->FxSend.Value(), 0.f);
	turn(cc(22, 0));
	turn(cc(22, 80));
	const auto held = keys->FxSend.Value();
	EXPECT_NEAR(held, 0.3968f, 0.0001f);
	// A pickup and movement already in flight belong to the prior selection.
	const auto pickup = ++*seq;
	const auto movement = ++*seq;
	controls.SelectSources({engine::SendSource::Whole(drums)}, true);
	controls.Receive("faders", {cc(22, 0), pickup}, &rig);
	controls.Receive("faders", {cc(22, 127), movement}, &rig);
	turn(cc(22, 81));
	EXPECT_EQ(drums->FxSend.Value(), 0.f);
	turn(cc(22, 0));
	turn(cc(22, 127, 1001));
	turn(cc(22, 0, 1010));
	std::array<float, 512> envelope{};
	drums->FxSend.Render(envelope.data(), 512, 240, 1000);
	EXPECT_FLOAT_EQ(envelope[0], 0.f);
	EXPECT_GT(envelope[9], 0.f);
	EXPECT_LT(envelope[10], envelope[9]);
	EXPECT_FLOAT_EQ(envelope.back(), 0.f);
	EXPECT_FLOAT_EQ(keys->FxSend.Value(), held);
	turn(cc(22, 90));
	controls.MoveSend(engine::SendSource::Whole(drums), 0.f, false);
	turn(cc(22, 89));
	EXPECT_EQ(drums->FxSend.Value(), 0.f);
	drums->FxSend.ClearAfterDrain();
	drums->FxSend.Admit(1, 10);
	drums->FxSend.Render(envelope.data(), 512, 240, 3000);
	EXPECT_EQ(*std::max_element(envelope.begin(), envelope.end()), 0.f);
	drums->FxSend.Admit(1, 11);
	drums->FxSend.Schedule(1, 3066, false);
	drums->FxSend.Schedule(0, 3074, false);
	drums->FxSend.Render(envelope.data(), 64, 4, 3000);
	EXPECT_FLOAT_EQ(envelope[63], 0.f);
	drums->FxSend.Render(envelope.data(), 64, 4, 3064);
	EXPECT_FLOAT_EQ(envelope[6], 1.f);
	EXPECT_FLOAT_EQ(envelope[63], 0.f);
	controls.SelectSources({engine::SendSource::Whole(keys), engine::SendSource::Whole(drums)}, true);
	controls.Move(0, 0.1f, true, 0, false);
	EXPECT_NEAR(std::sqrt(keys->FxSend.Value()), std::sqrt(held) + 0.1f, 1.e-6f);
	EXPECT_NEAR(drums->FxSend.Value(), 0.01f, 1.e-6f);
	controls.ChangedPorts();
	turn(cc(22, 127));
	EXPECT_NEAR(drums->FxSend.Value(), 0.01f, 1.e-6f);
	for (auto i = 0; i < 100; ++i) drums->FxSend.Set(1.f);
	drums->FxSend.Set(0.f);
	drums->FxSend.Render(envelope.data(), 512, 240, 2000);
	EXPECT_FLOAT_EQ(envelope.back(), 0.f);
}

#ifdef _DEBUG
TEST(PerformanceKnobs, UnpublishedDeadlineCannotCompressCommittedLateEdges)
{
	audio::SendGain send;
	std::array<float, 64> block{};
	send.Schedule(1.f, 50, false);
	send.Schedule(0.f, 65, false);
	// Reproduce the instant between publishing the ring tail and the serial.
	const auto next = audio::AudioHostRealtimeTestAccess::StageSendEdge(send, 0.5f, 101);
	send.Render(block.data(), 64, 1, 100);
	EXPECT_EQ(block[14], 1.f);
	EXPECT_EQ(block[15], 0.f);
	audio::AudioHostRealtimeTestAccess::CommitSendEdge(send, next);
	send.Render(block.data(), 64, 1, 164);
	EXPECT_EQ(block.front(), 0.5f);
}

TEST(PerformanceKnobs, OverflowPairsOnlyCommittedGainsAndDeadlinesEvenAtWrap)
{
	using Access = audio::AudioHostRealtimeTestAccess;
	std::array<float, 64> block{};
	for (const bool manual : {false, true})
	{
		audio::SendGain send;
		for (unsigned i = 0; i < 63; ++i) send.Set(0.25f);
		send.Schedule(1.f, 172, false);
		const auto next = Access::StageSendEdge(send, 0.5f, 181, manual);
		ASSERT_EQ(send.Drops(), 2u);
		send.Render(block.data(), 64, 1, 100);
		EXPECT_EQ(block.back(), 0.25f);
		EXPECT_TRUE(send.Pending());
		Access::CommitSendEdge(send, next);
		send.Render(block.data(), 64, 1, 164);
		EXPECT_EQ(block[16], manual ? 0.25f : 0.5f);
		EXPECT_EQ(block[17], 0.5f);
		EXPECT_FALSE(send.Pending());
	}

	// Both the serial and sample wrap to zero on the overflow edge.
	audio::SendGain send;
	Access::CommitSendEdge(send, 0xffffffc000000000ull);
	for (unsigned i = 0; i < 63; ++i) send.Schedule(1.f, 0xffffff80u + i, false);
	send.Schedule(0.5f, 0u, true, 1);
	midi::PerformanceReceipts queue;
	queue.Pin(1, MakeTake(), 0, 256);
	{
		midi::ControlBlock receipts(queue, 0xfffffff0u, 64);
		send.Render(block.data(), 64, 1, 0xfffffff0u);
	}
	EXPECT_EQ(block[15], 1.f);
	EXPECT_EQ(block[16], 0.5f);
	EXPECT_FALSE(send.Pending());
	midi::PerformanceReceipt receipt{};
	EXPECT_FALSE(queue.Pop(receipt));
}

TEST(FxPanel, SelectionSendReachesLiveMidiDelayWithoutOpeningPanel)
{
	constexpr unsigned frames = 256;
	audio::AudioHost host(io::UserConfig{});
	const auto station = MakeStation(1);
	station->SetAllowedMidiChannels({1});
	auto instrument = std::make_shared<CallbackMidiFixedPlugin>();
	instrument->RenderNotes = true;
	actions::JobAction job;
	job.JobActionType = actions::JobAction::JOB_LOADVST;
	job.VstPath = L"live-instrument.dll";
	job.PreInitPlugin = instrument;
	ASSERT_TRUE(station->StageVstJob(job));
	station->OnAction(job);
	station->CommitChanges();
	auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{station});
	using Access = audio::AudioHostRealtimeTestAccess;
	Access::Prepare(host, stations, {"test", 48000u, 2u, frames, 0u, 0u, 0u, 2u});
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(std::make_shared<ProgramDelay>());
	ASSERT_TRUE(host.Fx.Publish(chain, 48000, frames));
	host.Fx.Trim.Set(1.f);
	host.Fx.Configuration.Controls["send"] = {midi::PerformanceKnobs::Job::Send};
	midi::PerformanceKnobs knobs;
	knobs.Bind(host.Fx, stations.get(), &host.Master);
	knobs.BeginSession();
	knobs.RestoreProfile({{"midi-5", 1, 20, {}, false, 1, "send"}});
	std::mutex mutex;
	vst::VstEditorWindowManager editors;
	gui::VstRackControls::Host view{mutex, *stations, editors, [] { return true; }};
	auto panel = std::make_shared<gui::FxPanel>(view, host, knobs);
	panel->Init();
	station->Select();
	const auto turn = [&](std::uint8_t value) {
		panel->UpdateLocked(base::DEPTH_STATION, {1000u, 640u}, true, false);
		EXPECT_FALSE(panel->Expanded());
		knobs.Receive("midi-5", {{0, 0xb1, 20, value}, ++*knobs.Sequence()}, nullptr);
	};
	turn(64);
	EXPECT_FLOAT_EQ(station->FxSend.Value(), 0.f);
	turn(0);
	turn(127);
	ASSERT_FLOAT_EQ(station->FxSend.Value(), 1.f);
	std::array<float, frames * 2> output{};
	ASSERT_EQ(Access::InvokeCallback(host, output.data(), nullptr, frames), 0);
	ASSERT_TRUE(station->TryEnqueueImmediateLiveMidi(midi::MidiEvent::MakeNoteOn(0, 0, 60, 100)));
	ASSERT_EQ(Access::InvokeCallback(host, output.data(), nullptr, frames), 0);
	EXPECT_GT(output[0], 0.f);
	EXPECT_FLOAT_EQ(output[2], output[0]); // One-sample echo on the left channel.
	panel->DetachGuiOwnershipForRetirement();
}

TEST(AudioCallbackRealtime, SharedWetReturnSumsProgramRoutesOnceAndPreservesTailAndStem)
{
	constexpr auto frames = 257u;
	const audio::AudioStreamParams params{"Test", 48000u, 2u, frames, 0u, 0u, 0u, 3u};
	audio::AudioHost host(io::UserConfig{});
	auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(
		std::vector{MakeStation(3), MakeStation(3)});
	using Access = audio::AudioHostRealtimeTestAccess;
	Access::Prepare(host, stations, params);
	for (const auto& station : *stations)
	{
		auto take = station->AddTake();
		take->Record({}, "program");
		auto loop = take->AddLoop(0, "program");
		loop->Record();
		station->CommitChanges();
		WriteLoopSamples(loop, std::vector<float>(constants::MaxLoopFadeSamps + 4 * frames, 0.25f));
		take->Play(constants::MaxLoopFadeSamps, 4 * frames, 0);
		ASSERT_TRUE(station->RestoreAudioRoutes({{0u, 1u, 2u}, {2u}}));
		station->CommitChanges();
		station->FxSend.Set(1.f);
	}
	std::array<float, frames * 3> output{};
	const auto render = [&] { return Access::InvokeCallback(host, output.data(), nullptr, frames); };
	for (int i = 0; i < 8; ++i) ASSERT_EQ(render(), 0);
	const auto dry = output;
	ASSERT_FLOAT_EQ(dry[0], 0.5f);
	auto delay = std::make_shared<ProgramDelay>();
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(delay);
	ASSERT_TRUE(host.Fx.Publish(chain, params.SampleRate, frames));
	host.Fx.Current()->Enabled = false; // Deliver pending editor edits while explicitly bypassed.
	ASSERT_EQ(render(), 0);
	EXPECT_EQ(output, dry);
	EXPECT_FALSE(delay->Pending);
	delay->Calls = 0;
	EXPECT_FALSE(host.Fx.Publish(chain, 96000u, frames));
	host.Fx.Trim.Set(1.f);
	host.Fx.Current()->Enabled = true;
	AudioCallbackAllocationProbe::Counts counts;
	{
		AudioCallbackAllocationProbe::Scope probe;
		render();
		counts = probe.GetCounts();
	}
	EXPECT_EQ(counts.Allocations + counts.Reallocations + counts.Frees, 0u);
	EXPECT_EQ(delay->Calls, 1);
	EXPECT_FLOAT_EQ(output[3 * (frames - 1)], 1.f);
	EXPECT_FLOAT_EQ(output[3 * (frames - 1) + 1], 1.f);
	EXPECT_FLOAT_EQ(output.back(), dry.back());
	for (const auto& station : *stations) station->FxSend.Set(0.f);
	ASSERT_EQ(render(), 0);
	EXPECT_FLOAT_EQ(output[0], 1.f);
	EXPECT_FLOAT_EQ(output[3 * (frames - 1)], dry[3 * (frames - 1)]);
	delay->Bypass = true;
	ASSERT_EQ(render(), 0);
	EXPECT_EQ(output, dry);
	EXPECT_EQ(delay->Calls, 2);
	delay->Bypass = false;
	delay->Latency = 1;
	EXPECT_FALSE(host.Fx.Publish(chain, params.SampleRate, frames));
}

class ProgramLatencyProbe final : public test::InertVstPlugin
{
public:
	explicit ProgramLatencyProbe(unsigned delay, unsigned echo = 0) :
		Reported(delay), History(2 * (delay + echo)) {}
	vst::RenderRole Role() const noexcept override { return vst::RenderRole::Effect; }
	unsigned HostedChannelCount() const noexcept override { return 2; }
	int GetLatencySamples() const noexcept override { return Reported; }
	void SetParameter(unsigned id, float value) noexcept override { ObserveParameter(id, value, true); }
	bool ReconfigureAudioFormat(float rate, unsigned block) override
	{
		Rate = rate;
		Block = block;
		return !RejectFormat;
	}
	bool RejectFormat = false, Interrupted = false;
	int ChangeDuringProcess = -1;
	bool MidiBlockWasProcessed() const noexcept override { return !Interrupted; }
	void ProcessBlockMulti(float* const* channels, int32_t, int32_t frames) noexcept override
	{
		++Calls;
		if (ChangeDuringProcess >= 0) Reported = std::exchange(ChangeDuringProcess, -1);
		for (int i = 0; i < frames; ++i)
			for (int c = 0; c < 2; ++c)
			{
				if (!History.empty())
				{
					std::swap(History[Cursor], channels[c][i]);
					if (++Cursor == History.size()) Cursor = 0;
				}
				channels[c][i] *= Gain;
			}
	}
	int Reported;
	float Rate = 0, Gain = 1;
	unsigned Block = 0, Calls = 0;
	std::vector<float> History;
	size_t Cursor = 0;
};

TEST(PerformanceKnobs, MonitorFallbackUsesPickupOnlyForEmptyValidSelection)
{
	midi::PerformanceKnobs controls;
	audio::ProgramFx fx;
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(std::make_shared<ProgramDelay>());
	ASSERT_TRUE(fx.Publish(chain, 48000, 64));
	const auto station = MakeStation(2);
	station->CommitChanges();
	midi::PerformanceKnobs::Stations stations{station};
	controls.Bind(fx, &stations);
	auto& job = fx.Configuration.Controls["dial"];
	job.Type = midi::PerformanceKnobs::Job::Send;
	controls.BeginSession();
	controls.RestoreProfile({{"keys", 0, 7, {}, false, 1, "dial"}});
	const auto turn = [&](std::uint8_t value) {
		controls.Receive("keys", {{0, 0xb0, 7, value}, ++*controls.Sequence()}, nullptr);
	};
	turn(0); turn(127);
	EXPECT_EQ(0.f, fx.MonitorSend.Value());
	job.MonitorFallback = true;
	controls.BeginSession();
	turn(0); turn(127);
	EXPECT_EQ(1.f, fx.MonitorSend.Value());
	controls.SelectSources({engine::SendSource::Whole(station)}, true);
	turn(64);
	EXPECT_EQ(0.f, station->FxSend.Value());
	turn(0); turn(64);
	EXPECT_GT(station->FxSend.Value(), 0.f);
	controls.SelectSources({}, false);
	turn(127); turn(0);
	EXPECT_EQ(1.f, fx.MonitorSend.Value());
	controls.SelectSources({}, true);
	turn(32);
	EXPECT_EQ(1.f, fx.MonitorSend.Value());
	turn(127); turn(0);
	EXPECT_EQ(0.f, fx.MonitorSend.Value());
}

TEST(AudioHostOutputRecording, MonitorFeedsSharedReturnAndMasterOnceInBothRecordingModes)
{
	constexpr auto blockFrames = 64u;
	constexpr auto deviceChannels = 3u;
	constexpr auto roundTrip = 3u;
	const audio::AudioStreamParams params{
		"Test", 48000u, 2u, blockFrames, 1u, 2u, deviceChannels, deviceChannels };
	std::vector<float> captured;
	audio::AudioHost host(io::UserConfig{});
	auto playback = MakeStation(deviceChannels);
	auto monitor = MakeStation(deviceChannels);
	auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(
		std::vector{playback, monitor});
	audio::AudioHostRealtimeTestAccess::Prepare(host, stations, params);
	auto take = playback->AddTake();
	take->Record({}, "playback");
	auto loop = take->AddLoop(0, "playback");
	loop->Record();
	playback->CommitChanges();
	constexpr auto loopFrames = 4u * blockFrames;
	WriteLoopSamples(loop, std::vector<float>(constants::MaxLoopFadeSamps + loopFrames, 0.25f));
	take->Play(constants::MaxLoopFadeSamps, loopFrames, 0);
	ASSERT_TRUE(monitor->RestoreAudioRoutes({{0u, 1u}, {2u}}));
	ASSERT_TRUE(monitor->RestoreMixerLevels(0.5, {0.5, 1.0}));
	monitor->CommitChanges();
	auto rig = std::make_shared<engine::RigSnapshot>();
	rig->Revision = rig->Graph.Revision = 1u;
	rig->Stations = stations;
	rig->LiveInputRoutes = {{monitor.get(), 0u, 0u}, {monitor.get(), 2u, 0u}, {monitor.get(), 1u, 1u}};
	host.PublishPendingRigSnapshot(rig);

	std::array<float, blockFrames * deviceChannels> input{};
	std::array<float, blockFrames * deviceChannels> output{};
	// Let the Station's exponential gain ramps settle before comparing exact samples.
	for (auto block = 0u; block < 32u; ++block)
		ASSERT_EQ(audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), input.data(), blockFrames), 0);
	ASSERT_FLOAT_EQ(output.front(), 0.25f);
	auto chain = std::make_shared<vst::VstChain>();
	auto returnChain = std::make_shared<vst::VstChain>();
	returnChain->AddSlot(std::make_shared<ProgramLatencyProbe>(0));
	ASSERT_TRUE(host.Fx.Publish(returnChain, 48000, blockFrames, {deviceChannels, true}));
	host.Fx.Current()->Enabled = true;
	host.Fx.Trim.SeedAfterDrain(1.f);
	host.Fx.MonitorSend.SeedAfterDrain(0.5f);
	auto limiter = std::make_shared<ProgramLatencyProbe>(65);
	limiter->Gain = 2.f;
	chain->AddSlot(limiter);
	ASSERT_TRUE(host.Master.Publish(chain, 48000, blockFrames, {deviceChannels, true}));
	host.Master.Current()->Enabled = true;
	for (int i = 0; i < 8; ++i)
		ASSERT_EQ(audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), input.data(), blockFrames), 0);
	ASSERT_FLOAT_EQ(output.front(), 0.5f);
	const auto playbackOnly = output;

	constexpr auto micFrame = 6u;
	// Two ADCs share the same stereo send. The third goes directly to DAC 3.
	input[micFrame * deviceChannels] = 0.125f;
	input[micFrame * deviceChannels + 1u] = 0.75f;
	input[micFrame * deviceChannels + 2u] = 0.375f;
	auto expectedDac = playbackOnly;
	// 65 samples of Master latency shifts the previous block's pulse by one.
	const auto processed = micFrame + 1u;
	expectedDac[processed * deviceChannels] += 0.375f;
	expectedDac[processed * deviceChannels + 1u] += 0.375f;
	expectedDac[micFrame * deviceChannels + 2u] += 0.375f;

	auto& recorder = host.Recording();
	// The global fader follows the insert and auxiliary monitors, outside both capture modes.
	host.ConsumeOutputPeaks();
	host.SetOutputGain(0.5f);
	ASSERT_EQ(audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), input.data(), blockFrames), 0);
	EXPECT_GT(output.front(), 0.5f * playbackOnly.front());
	EXPECT_LT(output.front(), playbackOnly.front());
	EXPECT_FLOAT_EQ(host.ConsumeOutputPeaks()[0], output.front());
	EXPECT_FLOAT_EQ(output[micFrame * deviceChannels + 1u], 0.f);
	for (auto& sample : expectedDac) sample *= 0.5f;
	for (const bool stereo : {true, false})
	{
		const auto fileChannels = stereo ? 2u : deviceChannels;
		const audio::OutputRecordingInputs inputs = stereo
			? audio::OutputRecordingInputs{deviceChannels, roundTrip,
				audio::OutputRecordingMode::StereoPerformance, deviceChannels}
			: audio::OutputRecordingInputs{deviceChannels, roundTrip};
		captured.clear();
		recorder.Start({params.SampleRate, fileChannels}, blockFrames,
			[&] { return std::make_unique<OutputRecordingCaptureSink>(captured); }, inputs);
		ASSERT_TRUE(WaitForOutputRecording(recorder));
		AudioCallbackAllocationProbe::Counts counts;
		{
			AudioCallbackAllocationProbe::Scope probe;
			audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), input.data(), blockFrames);
			counts = probe.GetCounts();
		}
		EXPECT_EQ(output, expectedDac);
		// Left carries the processed loop and monitor, right only the monitor.
		// The louder third monitor channel must not leak into the right meter.
		const auto peaks = host.ConsumeOutputPeaks();
		EXPECT_FLOAT_EQ(peaks[0], 0.4375f);
		EXPECT_FLOAT_EQ(peaks[1], 0.1875f);
		EXPECT_EQ(host.ConsumeOutputPeaks(), (std::array<float, 2>{}));
		EXPECT_EQ(counts.Allocations, 0u);
		EXPECT_EQ(counts.Reallocations, 0u);
		EXPECT_EQ(counts.Frees, 0u);
		recorder.Join();
		ASSERT_TRUE(recorder.Result().Error.empty()) << recorder.Result().Error;

		const unsigned delay = stereo ? 0u : roundTrip;
		std::vector<float> expected((blockFrames + delay) * fileChannels, 0.0f);
		for (auto frame = 0u; frame < blockFrames; ++frame)
			std::copy_n(playbackOnly.data() + frame * deviceChannels, fileChannels,
				expected.data() + (frame + delay) * fileChannels);
		expected[(processed + delay) * fileChannels] += 0.375f;
		expected[(processed + delay) * fileChannels + 1u] += 0.375f;
		if (!stereo)
			expected[micFrame * fileChannels + 1u] += input[micFrame * deviceChannels + 1u];
		EXPECT_EQ(captured, expected);
	}
	host.SetOutputGain(0.f);
	for (int i = 0; i < 2; ++i)
		ASSERT_EQ(audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), input.data(), blockFrames), 0);
	EXPECT_TRUE(std::ranges::all_of(output, [](float sample) { return sample == 0.f; }));
	EXPECT_GT(host.ConsumeOutputPeaks()[0], 0.f); // The fade survived a silent block between UI polls.
	ASSERT_EQ(audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), input.data(), blockFrames), 0);
	EXPECT_EQ(host.ConsumeOutputPeaks(), (std::array<float, 2>{}));
}

TEST(AudioHostOutputRecording, CapturesRawInputsWithLiveVstiAndLoopWithoutChangingDac)
{
	struct TestOutput
	{
		std::filesystem::path Folder = std::filesystem::temp_directory_path() / ("Jamma-AudioFlow-" + utils::GetGuid());
		~TestOutput()
		{
			std::error_code error;
			if (!Path.empty()) std::filesystem::remove(Path, error);
			std::filesystem::remove(Folder, error);
		}
		std::filesystem::path Path;
	} recordingFile;
	audio::AudioHost host(io::UserConfig{});
	auto instrument = MakeStation(1u);
	auto playback = MakeStation(1u);
	instrument->SetAllowedMidiChannels({1});
	auto plugin = std::make_shared<CallbackMidiFixedPlugin>();
	plugin->RenderNotes = true;
	actions::JobAction job;
	job.JobActionType = actions::JobAction::JOB_LOADVST;
	job.VstPath = L"recording-live-instrument.dll";
	job.PreInitPlugin = plugin;
	ASSERT_TRUE(instrument->StageVstJob(job));
	instrument->OnAction(job);
	instrument->CommitChanges();
	const audio::AudioStreamParams params{"test", 48000u, 2u, 64u, 1u, 2u, 2u, 2u};
	auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(
		std::vector{instrument, playback});
	audio::AudioHostRealtimeTestAccess::Prepare(host, stations, params);

	auto take = MakeTake();
	playback->AddTake(take);
	take->Record({}, "recording-test");
	auto loop = take->AddLoop(0, "test");
	loop->Record();
	playback->CommitChanges();
	constexpr auto loopFrames = 128u;
	WriteLoopSamples(loop, std::vector<float>(constants::MaxLoopFadeSamps + loopFrames, 0.25f));
	take->Play(constants::MaxLoopFadeSamps, loopFrames, 0);
	// Input 2 reaches the recording leaf's MONITOR bus. That buffer drives the
	// waveform display, while the DAC still plays only the existing take and VSTi.
	auto recordingTake = playback->AddTake();
	recordingTake->Record({1u}, "monitor-capture");
	playback->CommitChanges();
	ASSERT_TRUE(instrument->TryEnqueueImmediateLiveMidi(midi::MidiEvent::MakeNoteOn(0, 0, 60, 100)));

	auto& recorder = host.Recording();
	recorder.Start({48000, 2}, 64, [&] { return std::make_unique<io::FloatWaveWriter>(recordingFile.Folder); }, {2, 3});
	ASSERT_TRUE(WaitForOutputRecording(recorder));
	std::array<float, 128> input{};
	input[6] = 0.125f;
	input[9] = -0.375f;
	std::array<float, 128> output{};
	AudioCallbackAllocationProbe::Counts counts;
	{
		AudioCallbackAllocationProbe::Scope probe;
		audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), input.data(), 64);
		counts = probe.GetCounts();
	}
	EXPECT_EQ(counts.Allocations, 0u);
	EXPECT_EQ(counts.Reallocations, 0u);
	EXPECT_EQ(counts.Frees, 0u);
	recorder.Join();
	recordingFile.Path = recorder.Result().Path;
	ASSERT_TRUE(recorder.Result().Error.empty()) << recorder.Result().Error;
	ASSERT_FALSE(recordingFile.Path.empty());
	ASSERT_EQ(plugin->Count(0x90u, 60u, 100u), 1u);
	EXPECT_FLOAT_EQ(output[0], 0.75f); // Live instrument impulse over the loop.
	EXPECT_FLOAT_EQ(output[1], 0.0f);
	EXPECT_FLOAT_EQ(output[6], 0.25f);
	EXPECT_FLOAT_EQ(output[8], 0.25f);
	EXPECT_FLOAT_EQ(output[9], 0.0f); // The MONITOR bus adds nothing to the DAC.

	std::vector<float> expected(6, 0.0f);
	expected.insert(expected.end(), output.begin(), output.end());
	expected[6] += input[6];
	expected[9] += input[9];
	std::vector<float> captured(expected.size());
	std::ifstream wav(recordingFile.Path, std::ios::binary);
	ASSERT_TRUE(wav.is_open());
	char riff[4]{};
	ASSERT_TRUE(wav.read(riff, sizeof(riff)));
	EXPECT_EQ(std::string_view(riff, sizeof(riff)), "RIFF");
	const auto sampleBytes = static_cast<std::streamsize>(captured.size() * sizeof(float));
	wav.seekg(-sampleBytes, std::ios::end);
	ASSERT_TRUE(wav.read(reinterpret_cast<char*>(captured.data()), sampleBytes));
	EXPECT_EQ(captured, expected);
}

TEST(AudioCallbackStationState, PublicationAfterRenderAwaitsTheNextCallback)
{
	constexpr auto blockFrames = 128u;
	const audio::AudioStreamParams params{ "test", 48000u, 2u, blockFrames, 0u, 0u, 0u, 1u };
	audio::AudioHost host(io::UserConfig{});
	auto station = MakeStation(1u);
	auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{ station });
	audio::AudioHostRealtimeTestAccess::Prepare(host, stations, params);
	std::array<float, blockFrames> output{};
	const auto render = [&] {
		return audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, blockFrames);
	};
	ASSERT_EQ(render(), 0);
	ASSERT_FALSE(station->HasUnacknowledgedAudioState());

	auto plugin = std::make_shared<CallbackMidiFixedPlugin>();
	actions::JobAction job;
	job.JobActionType = actions::JobAction::JOB_LOADVST;
	job.VstPath = L"fixed-late-publication.dll";
	job.PreInitPlugin = plugin;
	ASSERT_TRUE(station->StageVstJob(job));
	ASSERT_TRUE(station->OnAction(job).IsEaten);
	ASSERT_FALSE(station->HasUnacknowledgedAudioState());

	bool didPublish = false;
	bool pendingAtPublication = false;
	audio::AudioHostRealtimeTestAccess::SetTickCallback(host, [&](auto, auto, const auto&, const auto&) {
		if (didPublish) return;
		didPublish = true;
		// Model the owner publishing while the callback is paused after rendering.
		station->CommitChanges();
		pendingAtPublication = station->HasUnacknowledgedAudioState();
	});
	ASSERT_EQ(render(), 0);
	ASSERT_TRUE(pendingAtPublication);
	EXPECT_EQ(plugin->ProcessCalls, 0u);
	EXPECT_TRUE(station->HasUnacknowledgedAudioState());

	ASSERT_EQ(render(), 0);
	EXPECT_GT(plugin->ProcessCalls, 0u);
	EXPECT_FALSE(station->HasUnacknowledgedAudioState());
}

TEST(AudioCallbackRealtime, OrdinaryMidiDeliveryQueueReconciliationAndDrainDoNotUseHeap)
{
	using midi::MidiEvent;
	audio::AudioHost host(io::UserConfig{}); auto station = MakeStation(1u);
	auto plugin = std::make_shared<CallbackMidiFixedPlugin>();
	actions::JobAction job; job.JobActionType = actions::JobAction::JOB_LOADVST;
	job.VstPath = L"fixed-edit-queue.dll"; job.PreInitPlugin = plugin; if(!job.VstManaged) EXPECT_TRUE(station->StageVstJob(job)); station->OnAction(job); station->CommitChanges();
	const audio::AudioStreamParams params{"test", 48000u, 2u, 128u, 0u, 0u, 0u, 1u};
	auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{station});
	audio::AudioHostRealtimeTestAccess::Prepare(host, stations, params);
	std::array<float, 128u> output{};
	ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, 128u));
	auto take = MakeTake(); take->Record({}, station->Name(), {0u}, {"source"}); take->Play(0u, 1000u, 0u);
	auto loop = take->GetMidiLoops().at(0u);
	const std::array source{MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), MidiEvent::MakeNoteOff(80u, 0u, 60u, 23u)};
	loop->ReplaceRecordedEvents(source.data(), source.size(), 1000u); station->AddTake(take); station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	auto measured = [&] {
		AudioCallbackAllocationProbe::Counts counts; int result;
		{
			AudioCallbackAllocationProbe::Scope probe;
			result = audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, 128u);
			counts = probe.GetCounts();
		}
		EXPECT_EQ(0, result); EXPECT_EQ(0u, counts.Allocations); EXPECT_EQ(0u, counts.Reallocations); EXPECT_EQ(0u, counts.Frees);
	};
	measured(); // 128: source has accepted ON/OFF, both still waiting in the device queue.
	EXPECT_EQ(0u, plugin->Count(0x90u, 60u, 100u));
	auto edit = std::make_unique<midi::MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*edit));
	edit->Events[1].sampleOffset = 180u; ASSERT_TRUE(loop->PublishEdit(*edit));
	measured(); // 256: binary token lookup and queued release endpoint update.
	measured(); // 384: queued attack reaches the fixed plugin; old release at464 is gone.
	EXPECT_EQ(1u, plugin->Count(0x90u, 60u, 100u)); EXPECT_EQ(0u, plugin->Count(0x80u, 60u, 23u));
	measured(); // 512: extended endpoint564 releases once, despite source Held having cleared at80.
	EXPECT_EQ(1u, plugin->Count(0x80u, 60u, 23u)); EXPECT_FALSE(plugin->Overflow);
}

TEST(AudioCallbackRealtime, RetainedStationGroupApplicationAndHeldCleanupDoNotUseHeap)
{
	using midi::MidiEvent;
	audio::AudioHost host(io::UserConfig{}); auto station=MakeStation(1u); auto plugin=std::make_shared<CallbackMidiFixedPlugin>();
	actions::JobAction job; job.JobActionType=actions::JobAction::JOB_LOADVST; job.VstPath=L"fixed-parent-mute.dll"; job.PreInitPlugin=plugin; if(!job.VstManaged) EXPECT_TRUE(station->StageVstJob(job)); station->OnAction(job); station->CommitChanges();
	const audio::AudioStreamParams params{"test",48000u,2u,128u,0u,0u,0u,1u};
	auto stations=std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{station}); audio::AudioHostRealtimeTestAccess::Prepare(host,stations,params); std::array<float,128u> output{};
	ASSERT_EQ(0,audio::AudioHostRealtimeTestAccess::InvokeCallback(host,output.data(),nullptr,128u));
	auto take=MakeTake(); take->Record({},station->Name(),{0u},{"source"}); take->Play(0u,1000u,0u);
	const std::array source{MidiEvent{0u,0xb0u,64u,127u},MidiEvent::MakeNoteOn(10u,0u,60u,100u),MidiEvent::MakeNoteOff(900u,0u,60u),MidiEvent{950u,0xb0u,64u,0u}};
	take->GetMidiLoops().front()->ReplaceRecordedEvents(source.data(),source.size(),1000u); station->AddTake(take); station->CommitChanges();
	ASSERT_EQ(0,audio::AudioHostRealtimeTestAccess::InvokeCallback(host,output.data(),nullptr,128u)); ASSERT_EQ(1u,plugin->Count(0x90u,60u,100u));
	auto snapshot=engine::PerformanceGroupService::CaptureMuteConfiguration({station});
	for (auto& state : snapshot.Targets) if (state.Target.Kind==engine::GroupTargetKind::Station) state.Muted=true;
	auto application=engine::PerformanceGroupService::PrepareMuteApplication(snapshot,{station},1u); host.PublishGroupMuteApplication(application);
	AudioCallbackAllocationProbe::Counts counts; int result;
	{
		AudioCallbackAllocationProbe::Scope probe; result=audio::AudioHostRealtimeTestAccess::InvokeCallback(host,output.data(),nullptr,128u); counts=probe.GetCounts();
	}
	EXPECT_EQ(0,result); EXPECT_EQ(0u,counts.Allocations); EXPECT_EQ(0u,counts.Reallocations); EXPECT_EQ(0u,counts.Frees);
	EXPECT_EQ(1u,host.GroupMuteReceipt()); EXPECT_TRUE(station->RetainedMuted()); EXPECT_FALSE(take->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED);
	EXPECT_EQ(1u,plugin->Count(0x80u,60u,0u)); EXPECT_EQ(1u,plugin->Count(0xb0u,64u,0u)); EXPECT_FALSE(plugin->Overflow);
}

TEST(AudioCallbackRealtime, MidiPublicationCableCancellationAndRetirementRetryDoNotUseHeap)
{
	using midi::MidiEvent;
	audio::AudioHost host(io::UserConfig{});
	auto station = MakeStation(1u);
	const auto addPlugin = [&](const wchar_t* path) {
		auto plugin = std::make_shared<CallbackMidiFixedPlugin>();
		actions::JobAction job; job.JobActionType = actions::JobAction::JOB_LOADVST;
		job.VstPath = path; job.PreInitPlugin = plugin;
		if(!job.VstManaged) EXPECT_TRUE(station->StageVstJob(job)); station->OnAction(job); station->CommitChanges();
		return plugin;
	};
	auto removed = addPlugin(L"fixed-removed.dll"), survivor = addPlugin(L"fixed-survivor.dll");
	station->SetAllowedMidiChannels({1, 2});
	const audio::AudioStreamParams params{"test", 48000u, 2u, 128u, 0u, 0u, 0u, 1u};
	auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{station});
	audio::AudioHostRealtimeTestAccess::Prepare(host, stations, params);
	std::array<float, 128u> output{};
	ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, 128u)); // Warm host and plugins.
	ASSERT_GT(removed->ProcessCalls, 0u); ASSERT_GT(survivor->ProcessCalls, 0u);

	// All fixture storage, recorded material, topology publication and route edits
	// are prepared outside the measured full AudioHost callback invocations.
	auto take = MakeTake();
	take->Record({}, station->Name(), {0u}, {"source"}); take->Play(0u, 1000u, 0u);
	const std::array events{
		MidiEvent{0u, 0xb0u, 64u, 127u}, MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u),
		MidiEvent{0u, 0xb1u, 64u, 127u}, MidiEvent::MakeNoteOn(0u, 1u, 62u, 100u),
		MidiEvent{128u, 0xb0u, 64u, 0u}, MidiEvent::MakeNoteOff(512u, 0u, 60u),
		MidiEvent{512u, 0xb1u, 64u, 0u}, MidiEvent::MakeNoteOff(512u, 1u, 62u)};
	take->GetMidiLoops().at(0u)->ReplaceRecordedEvents(events.data(), events.size(), 1000u);
	station->AddTake(take); station->CommitChanges();
	ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{removed->StateId(), survivor->StateId()}}, station->RackRevision()));
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(256u));
	unsigned int measuredBlocks = 0u;
	const auto measuredCallback = [&] {
		AudioCallbackAllocationProbe::Counts counts;
		int result = -1;
		{
			AudioCallbackAllocationProbe::Scope probe;
			result = audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, 128u);
			counts = probe.GetCounts();
		}
		++measuredBlocks;
		EXPECT_EQ(0, result);
		EXPECT_EQ(0u, counts.Allocations); EXPECT_EQ(0u, counts.Reallocations); EXPECT_EQ(0u, counts.Frees);
	};
	measuredCallback(); // 128: newly published MIDI attacks wait for compensation.
	EXPECT_EQ(0u, removed->Count(0x90u, 60u, 100u)); EXPECT_EQ(0u, survivor->Count(0x90u, 60u, 100u));
	ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{survivor->StateId()}}, station->RackRevision()));
	measuredCallback(); // 256: cancel only the disconnected channel's future attacks.
	measuredCallback(); // 384: surviving delayed attacks reach both retained routes.
	EXPECT_EQ(0u, removed->Count(0x90u, 60u, 100u)); EXPECT_EQ(0u, removed->Count(0xb0u, 64u, 127u));
	EXPECT_TRUE(survivor->HasNoteAt(60u, 384u)); EXPECT_TRUE(removed->HasNoteAt(62u, 384u));
	removed->RejectSustainRelease = true;
	actions::JobAction unload; unload.JobActionType = actions::JobAction::JOB_UNLOADVST; unload.VstIdentity = removed->StateId();
	ASSERT_TRUE(station->StageVstJob(unload)); station->OnAction(unload); station->CommitChanges();
	ASSERT_FALSE(station->OwnsPlugin(removed.get())); ASSERT_TRUE(station->OwnsPlugin(survivor.get()));
	const auto activeCalls = removed->ProcessCalls;
	measuredCallback(); // 512: retired processor runs release recovery, rejecting pedal-up.
	EXPECT_GT(removed->RejectedReleases, 0u); EXPECT_EQ(activeCalls + 1u, removed->ProcessCalls);
	EXPECT_EQ(0u, removed->Count(0xb1u, 64u, 0u));
	removed->RejectSustainRelease = false;
	measuredCallback(); // 640: a later block retries and completes retirement.
	EXPECT_EQ(1u, removed->Count(0xb1u, 64u, 0u));
	const auto retiredCalls = removed->ProcessCalls;
	station->ReleaseRetiredAudioStates(); // Structural reclamation/publication stays off callback.
	measuredCallback(); // 768: released retired processor is no longer rendered.
	measuredCallback(); // 896: surviving channel's original release still arrives.
	EXPECT_EQ(retiredCalls, removed->ProcessCalls); EXPECT_EQ(1u, survivor->Count(0xb1u, 64u, 0u));
	EXPECT_EQ(1u, survivor->Count(0x81u, 62u, 0u));
	EXPECT_FALSE(removed->Overflow); EXPECT_FALSE(survivor->Overflow);
	EXPECT_EQ(7u, measuredBlocks); EXPECT_EQ(1024u, host.GetAudioSampleCounter());
}

TEST(AudioCallbackRealtime, PreparedCallbackWithSceneTickDoesNotAllocate)
{
	io::UserConfig config{};
	config.Audio.Name = "test-device";
	config.Audio.SampleRate = 48000u;
	config.Audio.BufSize = 128u;
	config.Audio.NumBuffers = 2u;
	config.Audio.NumChannelsIn = 1u;
	config.Audio.NumChannelsOut = 1u;

	io::JamFile jam{};
	io::JamFile::Station stationDesc{};
	stationDesc.Name = "Realtime";
	jam.Stations.push_back(std::move(stationDesc));
	io::RigFile rig{};
	rig.Name = "Realtime rig";
	rig.User = config;
	engine::SceneParams sceneParams({ "" }, {}, { 640u, 480u });
	auto sceneResult = engine::Scene::FromFile(sceneParams, std::move(jam),
		std::move(rig), L"");
	ASSERT_TRUE(sceneResult.has_value());
	auto scene = sceneResult.value();

	const audio::AudioStreamParams params{
		std::string(192u, 'd'), 48000u, 2u, 128u, 0u, 0u, 1u, 1u };
	bool tickCallbackCalled = false;
	// The real job can close admission while acknowledging freshly prepared
	// station state. Serialize this synthetic lifecycle and callback with it.
	auto excludeJob = audio::AudioHostRealtimeTestAccess::ExcludeSceneJob(*scene);
	audio::AudioHostRealtimeTestAccess::PrepareScene(*scene, params, tickCallbackCalled);
	std::array<float, 128u> output{};
	output.fill(1.0f);
	int callbackResult = -1;
	AudioCallbackAllocationProbe::Counts counts;
	{
		AudioCallbackAllocationProbe::Scope probe;
		callbackResult = audio::AudioHostRealtimeTestAccess::InvokeSceneCallback(
			*scene, output.data(), static_cast<unsigned int>(output.size()));
		counts = probe.GetCounts();
	}

	EXPECT_EQ(0, callbackResult);
	EXPECT_TRUE(tickCallbackCalled);
	EXPECT_EQ(128u, audio::AudioHostRealtimeTestAccess::SceneSampleCounter(*scene));
	EXPECT_EQ(1u, audio::AudioHostRealtimeTestAccess::SceneCallbackStationCount(*scene));
	for (const auto sample : output)
		EXPECT_FLOAT_EQ(0.0f, sample);
	EXPECT_EQ(0u, counts.Allocations);
	EXPECT_EQ(0u, counts.Reallocations);
	EXPECT_EQ(0u, counts.Frees);
	excludeJob.unlock();
	scene->Shutdown();
}

TEST(AudioCallbackRealtime, MembershipPublicationDuringPlaybackDoesNotAllocateOrFree)
{
 io::UserConfig cfg{};
 audio::AudioHost host(cfg);
 auto oldStation = MakeStation(1u), survivor = MakeStation(1u);
 const audio::AudioStreamParams params{"test", 48000u, 2u, 128u, 0u, 0u, 0u, 1u};
 auto original = std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{oldStation, survivor});
 audio::AudioHostRealtimeTestAccess::Prepare(host, original, params);
 std::array<float, 128u> output{};
 audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, 128u);
 auto candidate = std::make_shared<engine::RigSnapshot>();
 candidate->Revision = candidate->Graph.Revision = 2u;
 candidate->MembershipChange = true;
 candidate->TopologyRevision = 2u;
 candidate->Stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{survivor});
 // Exhaust station leases while retaining the original callback inventory.
 std::array<base::PublishedAudioSnapshot<const audio::StationInventory>::Lease, 7u> held;
 for (auto& lease : held) { lease = host.BorrowStationsSnapshot(); ASSERT_TRUE(lease.ReadSucceeded()); }
 host.PublishPendingRigSnapshot(candidate);
 AudioCallbackAllocationProbe::Counts counts;
 {
  AudioCallbackAllocationProbe::Scope probe;
  audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, 128u);
  counts = probe.GetCounts();
 }
 EXPECT_EQ(2u, host.AppliedRigRevision());
 EXPECT_EQ(1u, host.AudioStationsForCallback().size());
 EXPECT_EQ(0u, counts.Allocations); EXPECT_EQ(0u, counts.Reallocations); EXPECT_EQ(0u, counts.Frees);
 auto rigOnly = std::make_shared<engine::RigSnapshot>();
 rigOnly->Revision = rigOnly->Graph.Revision = 3u;
 rigOnly->TopologyRevision = candidate->TopologyRevision;
 rigOnly->Stations = candidate->Stations;
 host.PublishPendingRigSnapshot(rigOnly);
 audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, 128u);
 EXPECT_EQ(1u, host.AudioStationsForCallback().size()) << "Later rig edits must not revive the old inventory";
 for (auto& lease : held) lease.reset();
 host.SetStations(candidate->Stations, candidate->TopologyRevision);
 host.CollectRetiredSnapshots();
}
TEST(AudioCallbackRealtime, ActiveAudioShiftSeekDoesNotAllocateOrFree)
{
    io::UserConfig config{};
    audio::AudioHost host(config);
    const audio::AudioStreamParams params{"shift-test",48000u,2u,128u,0u,0u,0u,1u};
    auto station = MakeStation(1u);
    auto take = MakeTake();
    station->AddTake(take); take->Record({0u},"shift-allocation"); station->CommitChanges();
    ASSERT_EQ(1u,take->GetLoops().size());
    const auto loop = take->GetLoops().front();
    constexpr auto length = 4096ul;
    std::vector<float> recorded(constants::MaxLoopFadeSamps + length,0.25f);
    AudioWriteRequest request;
    request.samples=recorded.data(); request.numSamps=static_cast<unsigned int>(recorded.size());
    request.stride=1u; request.fadeCurrent=0.0f; request.fadeNew=1.0f; request.source=Audible::AUDIOSOURCE_ADC;
    loop->OnBlockWrite(request,0); loop->EndWrite(request.numSamps,true);
    take->Play(constants::MaxLoopFadeSamps,length,0u);
    station->CommitChanges();
    auto stations=std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{station});
    audio::AudioHostRealtimeTestAccess::Prepare(host,stations,params);
    std::array<float,128> output{};
    audio::AudioHostRealtimeTestAccess::InvokeCallback(host,output.data(),nullptr,128u);
    loop->SetPlaybackOffsetSamps(1024);
    audio::AudioHostRealtimeTestAccess::InvokeCallback(host,output.data(),nullptr,128u); // Prepare active ramp.
    AudioCallbackAllocationProbe::Counts counts;
    {
        AudioCallbackAllocationProbe::Scope probe;
        for (auto block=0u; block<8u; ++block)
            audio::AudioHostRealtimeTestAccess::InvokeCallback(host,output.data(),nullptr,128u);
        counts=probe.GetCounts();
    }
    EXPECT_GT(loop->AppliedPlaybackOffsetSamps(),0.0);
    EXPECT_LT(loop->AppliedPlaybackOffsetSamps(),1024.0);
    EXPECT_EQ(1024,loop->PlaybackOffsetSamps());
    EXPECT_EQ(0u,counts.Allocations); EXPECT_EQ(0u,counts.Reallocations); EXPECT_EQ(0u,counts.Frees);
    EXPECT_TRUE(std::any_of(output.begin(),output.end(),[](float sample){ return sample!=0.0f; }));
}
#endif

TEST(AudioFlow, ExplicitEarlierSourceCreatesItsAudioPlusNewPunchWithoutChangingLaterUnequalTake)
{
	for (const int delay : {-97, 0, 97})
	{
		SCOPED_TRACE(delay);
		const auto original = AudioFlowTemporaryPlaybackRegression::CapturePunch(false, delay, true);
		const auto selected = AudioFlowTemporaryPlaybackRegression::CapturePunch(false, delay, true, true);
		ASSERT_EQ(2048u, selected.Exported.size());
		EXPECT_TRUE(selected.ExplicitSourceAccepted);
		EXPECT_TRUE(selected.OtherMaterialUnchanged);
		EXPECT_EQ(original.Exported, selected.Exported);
		EXPECT_GT(*std::max_element(selected.Exported.begin(), selected.Exported.end()), 0.25f);
		EXPECT_EQ(selected.Exported.end(), std::find(selected.Exported.begin(), selected.Exported.end(), 0.875f));
		EXPECT_TRUE(selected.DelayedPunchOpened);
		EXPECT_TRUE(selected.DelayedPunchClosed);
	}
}

TEST(AudioFlow, ExplicitEarlierMixedStereoSourceCompletesAudioAndMidiPlusNewPunch)
{
	const auto selected = AudioFlowTemporaryPlaybackRegression::CapturePunch(false, 0, true, true, true);
	ASSERT_EQ(2048u, selected.Exported.size());
	ASSERT_EQ(2048u, selected.SecondChannel.size());
	EXPECT_TRUE(selected.ExplicitSourceAccepted);
	EXPECT_TRUE(selected.OtherMaterialUnchanged);
	EXPECT_TRUE(selected.SourceAndNewMidi);
	EXPECT_TRUE(selected.LaterMidiUnchanged);
	EXPECT_GT(*std::max_element(selected.Exported.begin(), selected.Exported.end()), 0.25f);
	EXPECT_GT(*std::max_element(selected.SecondChannel.begin(), selected.SecondChannel.end()), 0.0f);
	EXPECT_TRUE(selected.RightCaptureComplete);
	EXPECT_EQ(1u, selected.CompletionEdges.size());
	EXPECT_EQ(selected.Exported.end(), std::find(selected.Exported.begin(), selected.Exported.end(), 0.875f));
	EXPECT_TRUE(selected.DelayedPunchOpened); EXPECT_TRUE(selected.DelayedPunchClosed);
}

#ifdef _DEBUG
TEST(AudioCallbackRealtime, LocalMasterActivationAndCancellationDoNotAllocateReallocateOrFree)
{
    auto station=MakeStation(1u); auto take=MakeTake(); station->AddTake(take);
    take->Record({},"master allocation",{0u},{"Keys"}); take->EndMultiWrite(48000u,true,Audible::AUDIOSOURCE_ADC);
    take->Play(0u,48000u,0u); take->BeginCaptureAudioBoundary(0u,0u,0u); station->CommitChanges();
    const std::vector<std::shared_ptr<Station>> stations{station};
    auto clock=std::make_shared<utils::Timer>(); clock->SetQuantisation(6000u,utils::Timer::QUANTISE_POWER); clock->SetSeedSourceLength(24000u);
    audio::AudioHost host(io::UserConfig{});
    const auto version=host.PublishLocalMasterTiming(12000u,48000u,utils::Timer::QUANTISE_POWER,take.get(),nullptr);
    audio::AudioHostRealtimeTestAccess::ApplyMaster(host,stations,clock.get()); ASSERT_TRUE(host.LastPreparedLocalMasterTiming());
    ASSERT_TRUE(take->PrepareLocalMasterQuantisation(12000u,0u)); host.CommitLocalMasterTiming(version);
    AudioCallbackAllocationProbe::Counts counts;
    {
        AudioCallbackAllocationProbe::Scope probe;
        audio::AudioHostRealtimeTestAccess::ApplyMaster(host,stations,clock.get()); counts=probe.GetCounts();
    }
    EXPECT_EQ(version,host.LastActivatedLocalMasterTimingVersion()); EXPECT_EQ(48000ul,clock->SeedSourceLength());
    EXPECT_EQ(0u,counts.Allocations); EXPECT_EQ(0u,counts.Reallocations); EXPECT_EQ(0u,counts.Frees);
    const auto cancelled=host.PublishLocalMasterTiming(6000u,24000u,utils::Timer::QUANTISE_POWER,take.get(),nullptr);
    ASSERT_TRUE(host.CancelLocalMasterTiming(cancelled));
    {
        AudioCallbackAllocationProbe::Scope probe;
        audio::AudioHostRealtimeTestAccess::ApplyMaster(host,stations,clock.get()); counts=probe.GetCounts();
    }
    EXPECT_EQ(version,host.LastActivatedLocalMasterTimingVersion()); EXPECT_EQ(0u,counts.Allocations);
    EXPECT_EQ(0u,counts.Reallocations); EXPECT_EQ(0u,counts.Frees);
}
#endif

class AudioFlowRateGainPlugin final : public test::InertVstPlugin
{
public:
    void ProcessBlock(float* samples, int32_t count) noexcept override
    {
        ++ProcessCalls;
        Count = static_cast<unsigned int>(count);
        for (int32_t i = 0; i < count; ++i) { Input[i] = samples[i]; samples[i] *= 2.0f; }
    }
    void ProcessBlockStereo(float* left, float* right, int32_t count) noexcept override
    { ProcessBlock(left, count); for (int32_t i = 0; i < count; ++i) right[i] *= 2.0f; }
    void ProcessBlockMulti(float* const* channels, int32_t count, int32_t frames) noexcept override
    { for (int32_t i = 0; i < count; ++i) ProcessBlock(channels[i], frames); }
    const std::string& Name() const noexcept override { return _name; }
    void SetBypassed(bool bypassed) noexcept override { _bypassed = bypassed; }
    bool IsBypassed() const noexcept override { return _bypassed; }
    vst::RenderRole Role() const noexcept override { return vst::RenderRole::Effect; }
    std::array<float, constants::MaxBlockSize> Input{};
    unsigned int ProcessCalls = 0u;
    unsigned int Count = 0u;
private:
    std::string _name = "rate-gain";
    bool _bypassed = false;
};

#ifdef _DEBUG
TEST(AudioCallbackRealtime, DuplexCallbackBouncesActiveOverdubOncePerBlock)
{
	constexpr auto sampleRate = 48000u;
	constexpr auto sourceLength = 1024u;
	constexpr auto captureLength = 128u;
	constexpr auto dry = 0.25f;
	io::UserConfig config;
	const auto age = config.TriggerLoopAlignmentSamps(sampleRate);
	for (const auto blockSize : {32u, 64u})
	{
		SCOPED_TRACE(blockSize);
		const audio::AudioStreamParams params{ "Test", sampleRate, 2u, blockSize, 0u, 0u, 1u, 1u };
		audio::AudioHost host(config);
		auto station = MakeStation(1u);
		auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{station});
		audio::AudioHostRealtimeTestAccess::PrepareDuplexCapture(host, stations, params);
		auto source = station->AddTake();
		source->Record({0u}, "source");
		station->CommitChanges();
		auto sourceLoop = source->GetLoops().front();
		WriteLoopSamples(sourceLoop, std::vector<float>(constants::MaxLoopFadeSamps + sourceLength, dry));
		source->Play(constants::MaxLoopFadeSamps, sourceLength, 0u);
		auto plugin = std::make_shared<AudioFlowRateGainPlugin>();
		actions::JobAction load;
		load.JobActionType = actions::JobAction::JOB_LOADVST;
		load.VstPath = L"rate-gain.dll";
		load.PreInitPlugin = plugin;
		ASSERT_TRUE(sourceLoop->OnAction(load).IsEaten);
		station->CommitChanges();

		std::array<float, 64u> input{}, output{};
		// Start the target when the delayed input reaches its trigger sample.
		const auto firstBounce = ((age + 256u + blockSize - 1u) / blockSize) * blockSize;
		for (auto frame = 0u; frame < firstBounce; frame += blockSize)
			ASSERT_EQ(0, audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), input.data(), blockSize));
		ASSERT_FLOAT_EQ(2.0f * dry, output.front());

		auto target = station->AddTake();
		target->ConfigureTriggerCapture({firstBounce - age, 0, captureLength, age, 0u});
		target->Overdub({}, "target", {}, {}, source);
		auto bounceMixer = std::make_shared<audio::AudioMixer>(Trigger::GetOverdubMixerParams({0u}));
		target->SetActiveBounce(source, Trigger::CreateBounceWriter(bounceMixer));
		station->CommitChanges();
		const auto targetLoop = target->GetLoops().front();

		unsigned int completionJobs = 0u;
		for (auto frame = 0u; frame < captureLength; frame += blockSize)
		{
			SCOPED_TRACE(frame);
			plugin->ProcessCalls = 0u;
			int callbackResult;
			AudioCallbackAllocationProbe::Counts counts;
			{
				AudioCallbackAllocationProbe::Scope probe;
				callbackResult = audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), input.data(), blockSize);
				counts = probe.GetCounts();
			}
			ASSERT_EQ(0, callbackResult);
			EXPECT_EQ(2u, plugin->ProcessCalls); // One capture and one playback on the source.
			EXPECT_EQ(0u, counts.Allocations);
			EXPECT_EQ(0u, counts.Reallocations);
			EXPECT_EQ(0u, counts.Frees);
			ASSERT_TRUE(targetLoop->TriggerCaptureCoverageValid());

			if (frame == 0u)
				target->Play(constants::MaxLoopFadeSamps, captureLength, 0u);
			for (const auto& job : target->CommitChanges())
			{
				if (job.JobActionType == actions::JobAction::JOB_ENDRECORDING)
					++completionJobs;
				target->OnAction(job);
			}
		}
		EXPECT_EQ(1u, completionJobs);
		EXPECT_TRUE(targetLoop->TriggerCaptureComplete());
		EXPECT_EQ(LoopTake::STATE_PLAYING, target->TakeState());
		const auto captured = targetLoop->ExportSamples();
		ASSERT_EQ(captureLength, captured.size());
		for (const auto sample : captured)
			EXPECT_FLOAT_EQ(2.0f * dry, sample);
	}
}
#endif

TEST(AudioFlow, MappedOverdubPluginInputUsesCaptureHistoryWithLatencyAndChildShift)
{
    constexpr auto trigger = 256u, age = 37u, outputLatency = 23u + 65u, length = 4096u;
    for (const auto speed : {0.5, 1.0, 1.5, 0.0})
    {
        std::vector<float> partitionReference;
        for (const auto blockSize : {32u, 64u})
        {
            SCOPED_TRACE(speed);
            SCOPED_TRACE(blockSize);
            auto source = MakeTake(); source->ResetPlaybackRateHistoryForDevice(1000u);
            source->Record({0u}, "source"); source->CommitChanges();
            auto leaf = source->GetLoops().front();
            std::vector<float> body(constants::MaxLoopFadeSamps + length, 0.0f);
            for (unsigned int i = 0u; i < length; ++i)
                body[constants::MaxLoopFadeSamps + i] = static_cast<float>(0.0001 * i);
            WriteLoopSamples(leaf, body);
            source->Play(constants::MaxLoopFadeSamps, length, 0u); source->CommitChanges();
            source->RestoreRecordingPlaybackRate(1.0);
            leaf->SetPlaybackOffsetSamps(11);
            auto plugin = std::make_shared<AudioFlowRateGainPlugin>();
            actions::JobAction job; job.JobActionType = actions::JobAction::JOB_LOADVST;
            job.VstPath = L"rate-gain.dll"; job.PreInitPlugin = plugin;
            leaf->OnAction(job);
            leaf->CommitChanges();
            auto target = MakeTake(); target->ResetPlaybackRateHistoryForDevice(1000u);
            audio::PlaybackRateHistory history(64u);
            audio::PlaybackRateBlock rate{speed ? speed : 0.7, speed ? speed : 1.9, 480.0, blockSize, 1u};
            auto reference = rate.Cursor();
            std::array<double, 1025u> positions{};
            for (unsigned int i = 0u; i < 1024u; ++i) positions[i + 1u] = positions[i] + reference.Next();
            for (unsigned int start = 0u; start < 768u; start += blockSize)
            {
                ASSERT_TRUE(history.Append(start, rate));
                if (start == 320u) leaf->SetPlaybackOffsetSamps(31);
                source->BeginPlaybackRateBlock(rate, start, &history, false);
                if (start == trigger)
                {
                    target->ConfigureTriggerCapture({trigger, 0, length, age, 0u});
                    target->Overdub({}, "target", {}, {}, source); target->CommitChanges();
                    target->SetActiveBounce(source, std::make_shared<AudioFlowAdditiveBounceWriter>());
                    ASSERT_TRUE(target->GetLoops().front()->SetTriggerCaptureLength(128u));
                }
                if (start >= trigger)
                {
                    target->BeginPlaybackRateBlock(rate, start, &history, false);
                    target->BeginCaptureAudioBoundary(start, start, start);
                    std::array<float, 64u> normalRead{};
                    ASSERT_EQ(blockSize, leaf->ReadBlock(normalRead.data(), 0, blockSize));
                    plugin->Count = 0u;
#ifdef _DEBUG
                    AudioCallbackAllocationProbe::Counts counts;
                    {
                        AudioCallbackAllocationProbe::Scope probe;
                        target->ProcessActiveBounce(-static_cast<int>(age + outputLatency), blockSize);
                        counts = probe.GetCounts();
                    }
                    EXPECT_EQ(0u, counts.Allocations);
                    EXPECT_EQ(0u, counts.Reallocations);
                    EXPECT_EQ(0u, counts.Frees);
#else
                    target->ProcessActiveBounce(-static_cast<int>(age + outputLatency), blockSize);
#endif
                    ASSERT_EQ(blockSize, plugin->Count);
                    const auto pastOutput = positions[trigger] - positions[trigger - outputLatency];
                    for (unsigned int i = 0u; i < blockSize; ++i)
                    {
                        // A linear source exposes phase directly. Reuse the ordinary
                        // reader's SHFT motion instead of duplicating its recurrence.
                        const auto expected = normalRead[i] + 0.0001 *
                            (positions[start - age + i] - positions[start + i] - pastOutput);
                        EXPECT_NEAR(expected, plugin->Input[i], 1e-6) << start << "/" << i;
                    }
                    ASSERT_TRUE(target->GetLoops().front()->TriggerCaptureCoverageValid());
                    target->EndMultiWrite(blockSize, true, Audible::AUDIOSOURCE_BOUNCE);
                    target->EndMultiPlay(blockSize);
                }
                source->EndMultiPlay(blockSize);
                auto cursor = rate.Cursor();
                for (unsigned int i = 0u; i < blockSize; ++i) cursor.Next();
                rate.InitialRate = cursor.Current();
            }
            {
                ASSERT_TRUE(target->GetLoops().front()->TriggerCaptureComplete());
                // The shorter partition drops all output delay before Play.
                // Both captures must retain the same heard origin from admission.
                target->Play(constants::MaxLoopFadeSamps, 128u, 0u, 0, false, blockSize == 32u ? 0u : outputLatency);
                target->BeginCaptureAudioBoundary(768u, 768u, 768u);
                const auto expectedPhase = std::fmod(positions[768] - positions[trigger - outputLatency], 128.0);
                EXPECT_NEAR(expectedPhase, target->GetLoops().front()->FractionalBodyPlayIndex(), 1e-6);
                target->EndRecording();
                const auto captured = target->GetLoops().front()->ExportSamples();
                ASSERT_EQ(128u, captured.size());
                for (unsigned int i = 0u; i < 8u; ++i)
                    EXPECT_NEAR(2.0 * 0.0001 * (positions[trigger - outputLatency] - 11.0 + i), captured[i], 1e-6) << i;
                if (partitionReference.empty()) partitionReference = captured;
                else for (unsigned int i = 0u; i < captured.size(); ++i)
                    EXPECT_NEAR(partitionReference[i], captured[i], 1e-6) << i;
            }
            auto cancelled = MakeTake(); cancelled->ResetPlaybackRateHistoryForDevice(1000u);
            cancelled->ConfigureTriggerCapture({trigger, 0, length, age, 0u});
            cancelled->Overdub({}, "cancelled", {}, {}, source); cancelled->CommitChanges();
            cancelled->SetActiveBounce(source, std::make_shared<AudioFlowAdditiveBounceWriter>());
            cancelled->BeginPlaybackRateBlock(rate, 768u, &history, false);
            cancelled->BeginCaptureAudioBoundary(768u, 768u, 768u);
            ASSERT_TRUE(cancelled->IsArmed());
            cancelled->CancelRateCaptureBefore(10000u);
            ASSERT_EQ(LoopTake::STATE_OVERDUBBING, cancelled->TakeState());
            ASSERT_FALSE(cancelled->IsArmed());
            plugin->Count = 0u;
            cancelled->ProcessActiveBounce(-static_cast<int>(age + outputLatency), blockSize);
            EXPECT_EQ(0u, plugin->Count);
        }
    }
}

#ifdef _DEBUG
TEST(PerformanceKnobs, CoalescesByParameterAndRejectsStaleTiming)
{
	auto plugin = std::make_shared<ProgramDelay>();
	midi::PerformanceReceipts receipts;
	std::vector<std::shared_ptr<engine::LoopTake>> takes;
	for (unsigned i = 0; i < plugin->MaxPendingControls; ++i)
	{
		auto take = i < 24 ? MakeTake() : takes[i % 24];
		takes.push_back(take);
		receipts.Pin(i + 1, take, i, 1024);
		ASSERT_TRUE(plugin->QueueControl(i, 0.5f, i + 1));
	}
	EXPECT_FALSE(plugin->QueueControl(1000, 0.75f));
	receipts.Pin(101, takes.front(), 0, 1024);
	ASSERT_TRUE(plugin->QueueControl(0, 0.75f, 101));
	EXPECT_EQ(plugin->PendingControl(0), 0.75f);
	AudioCallbackAllocationProbe::Counts counts;
	{
		AudioCallbackAllocationProbe::Scope probe;
		midi::ControlBlock block(receipts, 64, 64);
		plugin->ApplyControls();
		counts = probe.GetCounts();
	}
	EXPECT_EQ(counts.Allocations + counts.Reallocations + counts.Frees, 0u);
	EXPECT_EQ(plugin->Observed(0), 0.75f);
	EXPECT_FALSE(plugin->ControlsPending());
	midi::PerformanceReceipt receipt{};
	for (unsigned i = 0; i < plugin->MaxPendingControls; ++i)
	{
		ASSERT_TRUE(receipts.Pop(receipt));
		EXPECT_EQ(receipt.Ticket, i ? i + 1 : 101);
		EXPECT_EQ(receipt.Frame, 127 - i);
	}
	receipts.Pin(1 + receipts.capacity, takes.back(), 80, 1024);
	receipts.Applied(1, 100, 1);
	receipts.Applied(1 + 2 * receipts.capacity, 100, 1);
	EXPECT_EQ(receipts.Missed.load(), 2u);
	EXPECT_TRUE(receipts.Empty());
}

#endif

TEST(PerformanceKnobs, WiringUsesNewestTouchAndRestoreOnlyChangesTheMap)
{
	using Job = midi::PerformanceKnobs::Job;
	midi::PerformanceKnobs controls;
	auto plugin = std::make_shared<ProgramDelay>();
	plugin->SetStateId("echo");
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(plugin);
	audio::ProgramFx fx;
	ASSERT_TRUE(fx.Publish(chain, 48000, 64));
	const auto station = MakeStation(2);
	station->CommitChanges();
	midi::PerformanceKnobs::Stations stations{station};
	controls.Bind(fx, &stations);
	fx.Configuration.Controls["offline"] = {Job::Trim};
	controls.BeginSession();
	controls.Wire();
	EXPECT_FALSE(controls.Wiring());
	EXPECT_NE(controls.Status.find("Touch"), std::string::npos);
	controls.RestoreProfile({{"faders", 0, 7, midi::KnobInput::Mode::TwosComplement, false, 1, "a"},
		{"faders", 0, 8, midi::KnobInput::Mode::TwosComplement, false, 1, "b"}});
	const auto tick = [&](std::uint8_t code, std::uint8_t delta) {
		controls.Receive("faders", {{0, 0xb0, code, delta}, ++*controls.Sequence(), false}, nullptr);
	};
	plugin->Touch(1);
	const auto source = engine::SendSource::Whole(station);
	station->Select();
	controls.TouchSend(source, vst::IVstPlugin::NextGesture());
	controls.Wire();
	ASSERT_TRUE(controls.Wiring()) << controls.Status;
	controls.SelectSources({engine::SendSource::Whole(station)}, true);
	tick(7, 4);
	ASSERT_EQ(controls.Jobs()[0].Kind, Job::FixedSend);
	EXPECT_EQ(station->FxSend.Value(), 0.f);
	const auto saved = fx.Configuration.Controls;
	controls.Saved(controls.Session(), saved);
	controls.SelectSources({}, true);
	tick(7, 32);
	const auto gain = station->FxSend.Value();
	EXPECT_GT(gain, 0.f);
	plugin->Touch(1);
	ProgramDelay otherEditor;
	controls.Wire(&otherEditor);
	EXPECT_FALSE(controls.Wiring());
	EXPECT_EQ(fx.Configuration.Controls, saved);
	for (auto cc : {7, 8})
	{
		controls.Wire();
		ASSERT_TRUE(controls.Wiring());
		tick(static_cast<std::uint8_t>(cc), 1);
		EXPECT_FALSE(plugin->ControlsPending());
	}
	EXPECT_FALSE(fx.Configuration.Controls.contains("a"));
	EXPECT_EQ(controls.Jobs()[0].Kind, Job::Off);
	tick(7, 6);
	EXPECT_FALSE(plugin->ControlsPending());

	// Imported aliases remain playable until an explicit successful rewire.
	auto& bindings = fx.Configuration.Controls;
	bindings["a"] = bindings.at("b");
	bindings["unplugged"] = bindings.at("b");
	bindings["otherRack"] = bindings.at("b");
	bindings["otherRack"].Scope = "master";
	controls.BeginSession();
	tick(8, 12);
	tick(7, 6);
	plugin->ApplyControls();
	EXPECT_NEAR(*plugin->Observed(1), 18.f / 127, 1.e-6f);
	tick(7, 5);
	tick(8, 2);
	plugin->ApplyControls();
	EXPECT_NEAR(*plugin->Observed(1), 25.f / 127, 1.e-6f);
	plugin->EditorGesture(1);
	controls.Wire(plugin.get());
	ASSERT_TRUE(controls.Wiring());
	controls.Wire();
	EXPECT_TRUE(bindings.contains("unplugged"));
	controls.Wire(plugin.get());
	tick(7, 3);
	EXPECT_FALSE(bindings.contains("b"));
	EXPECT_FALSE(bindings.contains("unplugged"));
	EXPECT_TRUE(bindings.contains("a"));
	EXPECT_TRUE(bindings.contains("otherRack"));
	controls.Saved(controls.Session(), saved);
	controls.Wire();
	controls.RestoreJobs();
	EXPECT_FALSE(controls.Wiring());
	EXPECT_EQ(fx.Configuration.Controls, saved);
	EXPECT_EQ(station->FxSend.Value(), gain);
	EXPECT_NEAR(*plugin->Observed(1), 25.f / 127, 1.e-6f);
	controls.Wire();
	plugin->Bypass = true;
	tick(7, 8);
	EXPECT_FALSE(controls.Wiring());
	EXPECT_EQ(fx.Configuration.Controls, saved);
	EXPECT_EQ(station->FxSend.Value(), gain);
	const auto oldSession = controls.Session();
	fx.Configuration.Controls.clear();
	controls.BeginSession();
	controls.Saved(oldSession, saved);
	controls.RestoreJobs();
	EXPECT_TRUE(fx.Configuration.Controls.empty());
}

TEST(PerformanceKnobs, ClearingCancelsOnlyMatchingPendingReceiptsAndReleasesSave)
{
	const auto station = MakeStation(2);
	auto take = MakeTake();
	take->Record({}, station->Name(), {0u}, {"keys"});
	take->Play(0u, 1024u, 0u);
	station->AddTake(take);
	station->CommitChanges();
	const auto loop = take->GetMidiLoops().at(0);
	midi::PerformanceKnobs::Stations stations{station};
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(std::make_shared<ProgramDelay>());
	audio::ProgramFx fx;
	ASSERT_TRUE(fx.Publish(chain, 48000, 64));
	midi::PerformanceKnobs controls;
	controls.Bind(fx, &stations);
	controls.SelectSources({engine::SendSource::Whole(station)}, true);
	fx.Configuration.Controls["send"] = {midi::PerformanceKnobs::Job::Send};
	fx.Configuration.Controls["trim"] = {midi::PerformanceKnobs::Job::Trim};
	controls.RestoreProfile({{"faders", 0, 21, {}, false, 1, "send"}, {"faders", 0, 22, {}, false, 1, "trim"}});
	controls.BeginSession();
	auto& receipts = fx.Automation.Receipts;
	const auto render = [&](unsigned start) {
		std::array<float, 64> block{};
		midi::ControlBlock live(receipts, start, 64);
		station->FxSend.Render(block.data(), 64, 1, start);
		fx.Trim.Render(block.data(), 64, 1, start);
	};
	controls.Insert(true);
	controls.Move(0, 1, false, 100, true);
	render(64);
	controls.Insert(false);
	ASSERT_EQ(loop->GetLane(0).Mapping.SavedTarget.Scope, "stationSend");
	controls.Insert(true);
	controls.Move(0, 0, false, 144, true);
	controls.Move(1, 0.25f, false, 148, true);
	controls.Insert(false);
	EXPECT_TRUE(station->FxSend.PendingInsertAfterDrain(receipts));
	EXPECT_TRUE(fx.Trim.PendingInsertAfterDrain(receipts));
	ASSERT_TRUE(controls.ClearLane(*loop, 0));
	EXPECT_FALSE(station->FxSend.PendingInsertAfterDrain(receipts));
	EXPECT_TRUE(fx.Trim.PendingInsertAfterDrain(receipts));
	render(128);
	controls.Drain();
	ASSERT_EQ(loop->GetLane(0).Mapping.SavedTarget.Scope, "trim");
	EXPECT_FALSE(loop->GetLane(1).Mapping.IsActive());
	EXPECT_FALSE(fx.Trim.PendingInsertAfterDrain(receipts));
	controls.Insert(true);
	controls.Move(1, 0.75f, false, 200, true);
	render(192);
	ASSERT_FALSE(receipts.Empty());
	ASSERT_TRUE(controls.ClearLane(*loop, 0));
	controls.Insert(false);
	EXPECT_FALSE(loop->GetLane(0).Mapping.IsActive());
	fx.Current()->Enabled = false;
	controls.Insert(true);
	controls.Move(1, 0.125f, false, 300, true);
	controls.Insert(false);
	EXPECT_FALSE(fx.Trim.PendingInsertAfterDrain(receipts));
	fx.Current()->Enabled = true;
	controls.Insert(true);
	controls.Move(1, 0.75f, false, 310, true);
	EXPECT_TRUE(fx.Trim.PendingInsertAfterDrain(receipts));
	controls.RestartClockAfterDrain();
	EXPECT_FALSE(fx.Trim.PendingInsertAfterDrain(receipts));
}

TEST(PerformanceKnobs, RecordsAppliedPulseAndIndependentParametersAcrossRewiring)
{
	const auto station = MakeStation(2);
	auto take = MakeTake();
	take->Record({}, station->Name(), {0u}, {"keys"});
	take->Play(0u, 1024u, 0u);
	station->AddTake(take);
	station->CommitChanges();
	const auto loop = take->GetMidiLoops().at(0);
	ASSERT_EQ(1024u, loop->CompletedLengthForEditor());
	midi::PerformanceKnobs::Stations stations{station};
	auto plugin = std::make_shared<ProgramDelay>();
	plugin->SetStateId("echo");
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(plugin);
	audio::ProgramFx fx, master(true);
	ASSERT_TRUE(fx.Publish(chain, 48000, 64));
	auto limiter = std::make_shared<ProgramDelay>();
	limiter->SetStateId("limiter");
	auto insert = std::make_shared<vst::VstChain>();
	insert->AddSlot(limiter);
	ASSERT_TRUE(master.Publish(insert, 48000, 64));
	midi::PerformanceKnobs controls;
	controls.Bind(fx, &stations, &master);
	controls.SelectSources({engine::SendSource::Whole(station)}, true);
	fx.Configuration.Controls["send"] = {midi::PerformanceKnobs::Job::Send};
	controls.RestoreProfile({{"faders", 0, 21, {}, false, 1, "send"}, {"faders", 0, 22, {}, false, 1, "dial"}});
	controls.BeginSession();
	controls.Insert(true);
	controls.Move(0, 1, false, 1032, true);
	controls.Move(0, 0, false, 1048, true);
	std::array<float, 64> live{}, replay{};
	{
		midi::ControlBlock block(fx.Automation.Receipts, 1024, 64);
		station->FxSend.Render(live.data(), 64, 4, 1024);
	}
	controls.Insert(false);
	controls.SelectSources({}, true);
	fx.Automation.Begin();
	const auto* route = fx.Automation.For(station->FxSend);
	ASSERT_NE(nullptr, route);
	audio::SendGain fresh;
	fresh.SeedAfterDrain(0.4f);
	ASSERT_TRUE(fresh.Replay(route, replay.data(), 64, 4, 2048));
	EXPECT_EQ(live, replay);
	EXPECT_FLOAT_EQ(replay[13], 1.f);
	EXPECT_FLOAT_EQ(replay[30], 0.f);
	controls.SelectSources({engine::SendSource::Whole(station)}, true);
	const auto tick = [&](std::uint8_t value) {
		controls.Receive("faders", {{0, 0xb0, 22, value}, ++*controls.Sequence(), false}, nullptr);
	};
	for (auto id : {0u, 1u})
	{
		plugin->Touch(id);
		controls.Wire();
		ASSERT_TRUE(controls.Wiring());
		tick(24);
		ASSERT_FALSE(controls.Wiring());
		EXPECT_EQ(controls.Jobs()[1].Index, id);
		EXPECT_EQ(controls.Jobs()[0].Kind, midi::PerformanceKnobs::Job::Send);
		controls.Insert(true);
		controls.Move(1, 0.25f + id * 0.5f, false, 2200, true);
		{
			midi::ControlBlock block(fx.Automation.Receipts, 2200, 64);
			plugin->ApplyControls();
		}
		controls.Insert(false);
		tick(20);
	}
	controls.RestoreJobs();
	EXPECT_EQ(controls.Jobs()[0].Kind, midi::PerformanceKnobs::Job::Send);
	limiter->Touch(0);
	controls.Wire();
	tick(30);
	ASSERT_EQ(controls.Jobs()[1].Scope, "master");
	controls.Insert(true);
	controls.Move(1, 0.6f, false, 2360, true);
	{
		midi::ControlBlock block(fx.Automation.Receipts, 2360, 64);
		limiter->ApplyControls();
	}
	controls.Insert(false);
	limiter->SetParameter(0, 0.f);
	for (auto id : {0u, 1u}) plugin->SetParameter(id, 0.f);
	fx.Automation.Begin();
	fx.Automation.Parameters(*chain, 50000, 64);
	fx.Automation.Parameters(*insert, 50000, 64);
	EXPECT_EQ(limiter->Observed(0), 0.6f);
	limiter->ControlMapChanged();
	limiter->SetParameter(0, 0.f);
	fx.Automation.Parameters(*insert, 50100, 64);
	EXPECT_EQ(limiter->Observed(0), 0.f);
	controls.Poll();
	fx.Automation.Begin();
	fx.Automation.Parameters(*insert, 50200, 64);
	EXPECT_EQ(limiter->Observed(0), 0.6f);
	EXPECT_EQ(plugin->Observed(0), 0.25f);
	EXPECT_EQ(plugin->Observed(1), 0.75f);

	// Queue a change while playback is covered by a print. It must wake
	// the print, survive a preceding bounce and remain with the original parameter.
	const auto revision = limiter->EditRevision();
	limiter->Pending = false;
	master.Configuration.Slots.resize(1);
	master.Configuration.Slots.front().Id = limiter->StateId();
	io::JamFile::Performance saved;
	ASSERT_TRUE(master.Capture(saved));
	controls.Move(1, 0.9f, false, 51000, false);
	EXPECT_FALSE(master.Capture(saved));
	EXPECT_GT(limiter->EditRevision(), revision);
	std::array<float, 64> audio{}, scratch{};
	insert->ProcessRackMono(audio.data(), scratch.data(), 64, false);
	EXPECT_EQ(limiter->Observed(0), 0.6f);
	ASSERT_TRUE(limiter->ControlsPending());
	controls.RestoreJobs();
	EXPECT_FALSE(fx.Configuration.Controls.contains("dial"));
	limiter->ApplyControls();
	EXPECT_EQ(limiter->Observed(0), 0.9f);
	EXPECT_FALSE(limiter->ControlsPending());
	EXPECT_TRUE(master.Capture(saved));

	// Keep the old callback lease while the Scene reuses its send lane.
	for (unsigned i = 0; i < midi::MidiLoop::MaxAutomationLanes; ++i)
	{
		auto& lane = loop->GetLane(i);
		if (lane.Mapping.SavedTarget.Scope != "stationSend") continue;
		loop->ClearAutomationLane(i);
		ASSERT_TRUE(lane.RecordFrame(1, 1024, 0.9f, {}));
	}
	ASSERT_NE(fx.Automation.For(station->FxSend), nullptr);
	EXPECT_FALSE(fresh.Replay(fx.Automation.For(station->FxSend), replay.data(), 64, 4, 51200));
}

#ifdef _DEBUG
TEST(AudioCallbackRealtime, AppliedSendReceiptsFollowTakeSourceRateBeforeAdvance)
{
	audio::AudioHost host(io::UserConfig{});
	const auto station = MakeStation(2);
	const audio::AudioStreamParams params{"rate-test", 48000u, 2u, 128u, 0u, 0u, 0u, 2u};
	auto owners = std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{station});
	audio::AudioHostRealtimeTestAccess::Prepare(host, owners, params);
	auto clock = std::make_shared<utils::Timer>();
	audio::AudioHostRealtimeTestAccess::PrepareRateClock(host, clock, params.SampleRate);
	host.InitialisePlaybackRate(2.0);
	auto take = MakeTake();
	take->Record({}, station->Name(), {0u}, {"keys"});
	take->Play(0u, 1024u, 0u);
	// An existing 1x recording at 2x transport advances two source samples
	// per frame. A fresh recording would inherit the 2x baseline instead.
	take->RestoreRecordingPlaybackRate(1.0);
	station->AddTake(take);
	station->CommitChanges();
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(std::make_shared<ProgramDelay>());
	ASSERT_TRUE(host.Fx.Publish(chain, 48000, 128));
	host.Fx.Current()->Enabled = true;
	host.Fx.Automation.Receipts.Pin(1, take, 0, 1024);
	station->FxSend.Schedule(1, 32, true, 1);
	std::array<float, 256> output{};
	AudioCallbackAllocationProbe::Counts counts;
	int result = 0;
	{
		AudioCallbackAllocationProbe::Scope probe;
		result = audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, 128);
		counts = probe.GetCounts();
	}
	EXPECT_EQ(result, 0);
	EXPECT_EQ(0u, counts.Allocations + counts.Reallocations + counts.Frees);
	midi::PerformanceReceipt receipt{};
	ASSERT_TRUE(host.Fx.Automation.Receipts.Pop(receipt));
	EXPECT_DOUBLE_EQ(64.0, receipt.Frame);
}

TEST(AudioCallbackRealtime, CompensatedWetImpulseKeepsStemsClickAndMusicalEchoSeparate)
{
	constexpr unsigned frames = 64;
	for (unsigned delay : {0, 1, 63, 64, 65, 129})
	{
		const auto echo = delay == 129 ? 11u : 0u;
		audio::ProgramFx fx;
		audio::SendGain send;
		send.Set(1.f);
		fx.Trim.Set(1.f);
		auto probe = std::make_shared<ProgramLatencyProbe>(delay, echo);
		auto chain = std::make_shared<vst::VstChain>();
		chain->AddSlot(probe);
		ASSERT_TRUE(fx.Publish(chain, 48000, frames, {3, true}));
		fx.Current()->Enabled = true;
		std::array<float, frames * 3> output{};
		std::array<float, frames> impulse{}, click{};
		const std::array<unsigned, 1> channel{0};
		const auto render = [&](bool fire) {
			output.fill(0);
			click.fill(0);
			impulse.fill(0);
			if (fire) { output[0] = impulse[0] = 1; output[2] = 3; click[0] = 4; }
			if (fx.Begin(3, frames, 48000, frames) && fx.BeginSource(send))
				fx.Tap(channel, impulse.data(), 1, frames, 0);
			fx.Finish(output.data(), {});
			fx.DelayClick(click.data(), frames);
		};
		for (int i = 0; i < 5; ++i) render(false);
		for (unsigned offset = 0; offset < 4 * frames; offset += frames)
		{
			AudioCallbackAllocationProbe::Counts counts;
			{
				AudioCallbackAllocationProbe::Scope scope;
				render(!offset);
				counts = scope.GetCounts();
			}
			EXPECT_EQ(0u, counts.Allocations + counts.Reallocations + counts.Frees);
			for (unsigned i = 0; i < frames; ++i)
			{
				const auto dry = offset + i == delay ? 1.f : 0.f;
				const auto wet = offset + i == delay + echo ? 1.f : 0.f;
				EXPECT_FLOAT_EQ(output[i * 3], dry + wet);
				EXPECT_FLOAT_EQ(output[i * 3 + 1], 0.f);
				EXPECT_FLOAT_EQ(output[i * 3 + 2], 3 * dry);
				EXPECT_FLOAT_EQ(click[i], 4 * dry);
			}
		}
		const auto calls = probe->Calls;
		++probe->Reported;
		render(true);
		EXPECT_FALSE(fx.Fault);
		EXPECT_EQ(delay + 1, fx.Latency());
		EXPECT_TRUE(fx.Current()->Enabled.load());
		EXPECT_EQ(calls + 1, probe->Calls);
		EXPECT_TRUE(fx.Publish(chain, 48000, frames, {3, false}));
		ASSERT_TRUE(fx.ReconfigureAfterDrain(44100, 127, 2));
		EXPECT_EQ(probe->Block, 127u);
		EXPECT_FLOAT_EQ(probe->Rate, 44100.f);
		probe->RejectFormat = true;
		EXPECT_FALSE(fx.ReconfigureAfterDrain(96000, 16, 2));
		probe->RejectFormat = false;
		ASSERT_TRUE(fx.ReconfigureAfterDrain(44100, 127, 2));
		EXPECT_EQ(probe->Block, 127u);
		EXPECT_FLOAT_EQ(probe->Rate, 44100.f);
		fx.Current()->Enabled = false;
		ASSERT_TRUE(fx.ReconfigureAfterDrain(44100, 127, 0));
		EXPECT_FALSE(fx.Current()->Enabled.load());
		EXPECT_EQ(0u, fx.Latency());
		probe->Reported = 262145;
		EXPECT_FALSE(fx.Publish(chain, 44100, 127, {2, true}));
	}
}

TEST(AudioCallbackRealtime, MasterAdoptsLatencyGrowthShrinkAndZeroWithoutAllocatingOrDisabling)
{
	constexpr unsigned frames = 64;
	audio::ProgramFx master(true);
	auto plugin = std::make_shared<ProgramLatencyProbe>(0);
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(plugin);
	ASSERT_TRUE(master.Publish(chain, 48000, frames, {3, true}));
	midi::PerformanceAutomation controls;
	std::array<float, frames * 3> output{};
	std::array<float, frames> click{};
	const auto render = [&] {
		output.fill(1.f);
		click.fill(1.f);
		master.Begin(3, frames, 48000, frames);
		master.FinishMaster(output.data(), {}, controls);
		master.DelayClick(click.data(), frames);
	};
	for (int i = 0; i < 12; ++i) render();
	for (const auto delay : {129, 1, 0, 65, 0})
	{
		plugin->Reported = delay;
		AudioCallbackAllocationProbe::Counts counts;
		{
			AudioCallbackAllocationProbe::Scope scope;
			render();
			counts = scope.GetCounts();
		}
		EXPECT_EQ(0u, counts.Allocations + counts.Reallocations + counts.Frees);
		EXPECT_EQ(master.Latency(), delay);
		EXPECT_FALSE(master.Fault.load());
		EXPECT_TRUE(master.Current()->Enabled.load());
		for (auto sample : output) EXPECT_FLOAT_EQ(sample, 1.f);
		for (auto sample : click) EXPECT_FLOAT_EQ(sample, 1.f);
		for (int i = 0; i < 12; ++i) render();
	}
	plugin->ChangeDuringProcess = 47;
	render();
	EXPECT_TRUE(master.Fault.load()); // The wet block used the previous timing.
	EXPECT_TRUE(master.Current()->Enabled.load());
	render();
	EXPECT_EQ(master.Latency(), 47u);
	EXPECT_FALSE(master.Fault.load());
	EXPECT_TRUE(master.Current()->Enabled.load());
	master.Current()->Enabled = false;
	plugin->Reported = 31;
	render();
	EXPECT_EQ(master.Latency(), 31u);
	EXPECT_FALSE(master.Current()->Enabled.load());
	EXPECT_FALSE(master.Fault.load());
}

TEST(AudioCallbackRealtime, MasterLatencyChangeReachesStreamTimingOnTheAdoptingBlock)
{
	constexpr unsigned frames = 64;
	audio::AudioHost host(io::UserConfig{});
	const auto station = MakeStation(2);
	const auto owners = std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{station});
	const audio::AudioStreamParams params{"dynamic-master", 48000, 2, frames, 0, 0, 0, 2};
	audio::AudioHostRealtimeTestAccess::Prepare(host, owners, params);
	auto plugin = std::make_shared<ProgramLatencyProbe>(0);
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(plugin);
	ASSERT_TRUE(host.Master.Publish(chain, 48000, frames, {2, true}));
	unsigned observedDelay = 0;
	audio::AudioHostRealtimeTestAccess::SetTickCallback(host, [&](auto, unsigned,
		const std::optional<io::UserConfig>&, const std::optional<audio::AudioStreamParams>& stream) {
		observedDelay = stream ? stream->ProgramDelay : 0;
	});
	std::array<float, frames * 2> output{};
	for (auto delay : {65, 0, 129, 1})
	{
		plugin->Reported = delay;
		AudioCallbackAllocationProbe::Counts counts;
		int result;
		{
			AudioCallbackAllocationProbe::Scope scope;
			result = audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, frames);
			counts = scope.GetCounts();
		}
		EXPECT_EQ(result, 0);
		EXPECT_EQ(0u, counts.Allocations + counts.Reallocations + counts.Frees);
		EXPECT_EQ(host.GetStreamParams().ProgramDelay, delay);
		EXPECT_EQ(observedDelay, delay);
		EXPECT_FALSE(host.Master.Fault.load());
		EXPECT_TRUE(host.Master.Current()->Enabled.load());
	}
}

TEST(AudioCallbackRealtime, ProgramLatencyTransfersBeforeStreamTimingAndKeepsProgramStemsAndClickAligned)
{
	constexpr unsigned frames = 256;
	audio::AudioHost host(io::UserConfig{});
	const auto owners = std::make_shared<const std::vector<std::shared_ptr<Station>>>();
	const audio::AudioStreamParams params{"program-transfer", 48000, 2, frames, 0, 0, 0, 3};
	audio::AudioHostRealtimeTestAccess::Prepare(host, owners, params);
	auto wet = std::make_shared<ProgramLatencyProbe>(12000);
	auto insert = std::make_shared<ProgramLatencyProbe>(10000);
	auto fxChain = std::make_shared<vst::VstChain>();
	fxChain->AddSlot(wet);
	auto masterChain = std::make_shared<vst::VstChain>();
	masterChain->AddSlot(insert);
	ASSERT_TRUE(host.Fx.Publish(fxChain, 48000, frames, {3, true}));
	ASSERT_TRUE(host.Master.Publish(masterChain, 48000, frames, {3, true}));
	host.Fx.Trim.Set(1.f);
	ASSERT_EQ(host.GetStreamParams().ProgramDelay, 22000u);
	unsigned observedDelay = 0;
	audio::AudioHostRealtimeTestAccess::SetTickCallback(host, [&](auto, unsigned,
		const std::optional<io::UserConfig>&, const std::optional<audio::AudioStreamParams>& stream) {
		observedDelay = stream ? stream->ProgramDelay : 0;
	});

	std::array<float, frames * 3> output{};
	std::array<float, frames> impulse{}, click{};
	const std::array<unsigned, 1> left{0};
	audio::SendGain send;
	send.Set(1.f);
	for (const auto& [f, m] : {std::pair{18000u, 3000u}, std::pair{3000u, 18000u}, std::pair{20000u, 0u}, std::pair{0u, 20000u}})
	{
		wet->Reported = f;
		wet->History.assign(2 * f, 0.f);
		wet->Cursor = 0;
		insert->Reported = m;
		insert->History.assign(2 * m, 0.f);
		insert->Cursor = 0;
		const bool bypass = f == 0;
		host.Master.Current()->Enabled = !bypass;
		AudioCallbackAllocationProbe::Counts counts;
		int result;
		{
			AudioCallbackAllocationProbe::Scope scope;
			result = audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, frames);
			counts = scope.GetCounts();
		}
		EXPECT_EQ(result, 0);
		EXPECT_EQ(0u, counts.Allocations + counts.Reallocations + counts.Frees);
		EXPECT_EQ(observedDelay, f + m);
		EXPECT_EQ(host.GetStreamParams().ProgramDelay, f + m);
		EXPECT_EQ(host.Fx.Latency(), f);
		EXPECT_EQ(host.Master.Latency(), m);
		EXPECT_FALSE(host.Fx.Fault.load());
		EXPECT_FALSE(host.Master.Fault.load());
		EXPECT_TRUE(host.Fx.Current()->Enabled.load());
		EXPECT_EQ(host.Master.Current()->Enabled.load(), !bypass);

		const auto render = [&](bool fire) {
			output.fill(0.f);
			click.fill(0.f);
			impulse.fill(0.f);
			if (fire) { output[0] = impulse[0] = 1.f; output[2] = 3.f; click[0] = 4.f; }
			if (host.Fx.BeginPair(3, frames, 48000, frames, 0) && host.Fx.BeginSource(send))
				host.Fx.Tap(left, impulse.data(), 1.f, frames, 0);
			host.Fx.Finish(output.data(), {});
			host.Master.FinishMaster(output.data(), {}, host.Fx.Automation);
			host.Fx.DelayClick(click.data(), frames);
			host.Master.DelayClick(click.data(), frames);
		};
		for (unsigned offset = 0; offset < f + m + 512; offset += frames) render(false);
		for (unsigned offset = 0; offset <= f + m; offset += frames)
		{
			render(!offset);
			for (unsigned i = 0; i < frames; ++i)
			{
				const auto pulse = offset + i == f + m ? 1.f : 0.f;
				EXPECT_FLOAT_EQ(output[i * 3], 2.f * pulse);
				EXPECT_FLOAT_EQ(output[i * 3 + 1], 0.f);
				EXPECT_FLOAT_EQ(output[i * 3 + 2], 3.f * pulse);
				EXPECT_FLOAT_EQ(click[i], 4.f * pulse);
			}
		}
	}
	wet->Reported = 21000;
	insert->Reported = 5000;
	ASSERT_EQ(audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, frames), 0);
	EXPECT_EQ(host.GetStreamParams().ProgramDelay, 20000u);
	EXPECT_EQ(observedDelay, 20000u);
	EXPECT_TRUE(host.Fx.Fault.load());
	EXPECT_TRUE(host.Master.Fault.load());
	EXPECT_FALSE(host.Fx.Current()->Enabled.load());
	EXPECT_FALSE(host.Master.Current()->Enabled.load());
}

TEST(AudioCallbackRealtime, DrainedProgramReopenUsesTheFinalPairAtUnchangedGeometry)
{
	audio::AudioHost host(io::UserConfig{});
	auto wet = std::make_shared<ProgramLatencyProbe>(12000);
	auto insert = std::make_shared<ProgramLatencyProbe>(10000);
	auto send = std::make_shared<vst::VstChain>();
	auto master = std::make_shared<vst::VstChain>();
	send->AddSlot(wet);
	master->AddSlot(insert);
	ASSERT_TRUE(host.Fx.Publish(send, 48000, 64, {2, true}));
	ASSERT_TRUE(host.Master.Publish(master, 48000, 64, {2, true}));
	wet->Reported = 18000;
	insert->Reported = 3000;
	ASSERT_TRUE(host.Fx.ReconfigurePairAfterDrain(48000, 64, 2).empty());
	EXPECT_EQ(host.GetStreamParams().ProgramDelay, 21000u);
	EXPECT_EQ(host.Fx.Latency(), 18000u);
	EXPECT_EQ(host.Master.Latency(), 3000u);
	wet->Reported = 3000;
	insert->Reported = 20000;
	ASSERT_TRUE(host.Fx.ReconfigurePairAfterDrain(48000, 64, 2).empty());
	EXPECT_EQ(host.GetStreamParams().ProgramDelay, 23000u);
	const auto previous = host.Fx.Current();
	wet->Reported = 4001;
	EXPECT_NE(std::string::npos, host.Fx.ReconfigurePairAfterDrain(48000, 64, 2).find("combined"));
	wet->Reported = 3000;
	insert->RejectFormat = true;
	EXPECT_NE(std::string::npos, host.Fx.ReconfigurePairAfterDrain(48000, 128, 2).find("Master rejected"));
	insert->RejectFormat = false;
	wet->RejectFormat = true;
	EXPECT_NE(std::string::npos, host.Fx.ReconfigurePairAfterDrain(48000, 128, 2).find("FX A rejected"));
	EXPECT_EQ(previous, host.Fx.Current());
	EXPECT_EQ(host.GetStreamParams().ProgramDelay, 23000u);
	wet->RejectFormat = false;
	ASSERT_TRUE(host.Fx.ReconfigurePairAfterDrain(48000, 64, 2).empty());
	EXPECT_EQ(64u, wet->Block);
	EXPECT_EQ(64u, insert->Block);
}

TEST(AudioCallbackRealtime, FirstAcceptedDeviceCanParkSavedRacksAfterFailedAttemptsButNotLiveEdits)
{
	audio::AudioHost host(io::UserConfig{});
	auto chain = std::make_shared<vst::VstChain>();
	auto effect = std::make_shared<ProgramLatencyProbe>(0);
	chain->AddSlot(effect);
	ASSERT_TRUE(host.Master.Publish(chain, 48000, 64, {2, true}));
	io::JamFile::VstEntry slot;
	slot.Id = utils::GetGuid();
	host.Master.SetSlots({slot});
	effect->RejectFormat = true;
	const audio::AudioStreamParams stream{"Test", 48000, 2, 128, 0, 0, 2, 2};
	using Access = audio::AudioHostRealtimeTestAccess;
	Access::TryStream(host, stream, false);
	ASSERT_TRUE(host.Master.Current());
	EXPECT_TRUE(host.Master.ParkedReason.empty());
	Access::TryStream(host, stream, true);
	EXPECT_FALSE(host.Master.Current());
	EXPECT_FALSE(host.Master.ParkedReason.empty());

	auto live = std::make_shared<vst::VstChain>();
	auto replacement = std::make_shared<ProgramLatencyProbe>(0);
	live->AddSlot(replacement);
	ASSERT_TRUE(host.Master.Publish(live, 48000, 128, {2, true}));
	replacement->RejectFormat = true;
	auto change = stream;
	change.BufSize = 256;
	EXPECT_THROW(Access::TryStream(host, change, true), std::runtime_error);
	EXPECT_TRUE(host.Master.Current());
	EXPECT_TRUE(host.Master.ParkedReason.empty());
}

TEST(AudioCallbackRealtime, InitialDeviceMismatchParksOnlyRejectedSavedRacks)
{
	for (unsigned scenario = 0; scenario < 4; ++scenario)
	{
		SCOPED_TRACE(scenario);
		audio::AudioHost host(io::UserConfig{});
		const bool combined = scenario == 3u;
		for (auto* bus : {&host.Fx, &host.Master})
		{
			const bool master = bus == &host.Master;
			auto processor = std::make_shared<ProgramLatencyProbe>(32);
			auto chain = std::make_shared<vst::VstChain>();
			chain->AddSlot(processor);
			ASSERT_TRUE(bus->Publish(chain, 48000, 64, {2, true}));
			io::JamFile::VstEntry slot;
			slot.Id = utils::GetGuid();
			slot.Path = master ? "master.vst3" : "return.vst3";
			slot.State = "AQI=";
			bus->SetSlots({slot});
			processor->RejectFormat = scenario == 2u || scenario == static_cast<unsigned>(master);
			if (combined) processor->Reported = 13000;
		}
		if (combined)
		{
			// A failed ASIO start may be followed by a format that fits both.
			ASSERT_TRUE(host.Fx.ReconfigurePairAfterDrain(48000, 128, 2, true).empty());
			EXPECT_FALSE(host.Fx.ParkedReason.empty());
			host.Fx.FinishLoadAfterDrain(false);
			host.Master.FinishLoadAfterDrain(false);
			ASSERT_TRUE(host.Fx.Current());
			EXPECT_TRUE(host.Fx.ParkedReason.empty());
			ASSERT_TRUE(host.Fx.ReconfigurePairAfterDrain(48000, 128, 2, true).empty());
			EXPECT_FALSE(host.Fx.ParkedReason.empty());
			ASSERT_TRUE(host.Fx.ReconfigurePairAfterDrain(96000, 128, 2, true).empty());
			EXPECT_TRUE(host.Fx.ParkedReason.empty());
			EXPECT_EQ(host.GetStreamParams().ProgramDelay, 26000u);
		}
		ASSERT_TRUE(host.Fx.ReconfigurePairAfterDrain(48000, 128, 2, true).empty());
		host.Fx.FinishLoadAfterDrain(true);
		host.Master.FinishLoadAfterDrain(true);
		for (auto* bus : {&host.Fx, &host.Master})
		{
			const bool master = bus == &host.Master;
			if (scenario == 2u || (master ? scenario == 1u : scenario == 0u || combined))
			{
				ASSERT_FALSE(bus->Current());
				EXPECT_FALSE(bus->ParkedReason.empty());
				io::JamFile::Performance saved;
				ASSERT_TRUE(bus->Capture(saved));
				ASSERT_EQ(1u, saved.Slots.size());
				EXPECT_TRUE(saved.Enabled);
				EXPECT_EQ(saved.Slots.front().State, "AQI=");
				EXPECT_EQ(saved.Slots.front().Path, master ? "master.vst3" : "return.vst3");
			}
			else
			{
				ASSERT_TRUE(bus->Current());
				EXPECT_TRUE(bus->Current()->Enabled);
				EXPECT_TRUE(bus->ParkedReason.empty());
				EXPECT_EQ(bus->Current()->Block, 128u);
			}
		}
		EXPECT_EQ(host.GetStreamParams().ProgramDelay, combined ? 13000u : scenario == 2u ? 0u : 32u);
	}
}

TEST(AudioCallbackRealtime, WideProgramHistorySharesBudgetIncludingBothRingFrames)
{
	constexpr unsigned channels = 256, frames = 32, rate = 96000;
	constexpr unsigned available = 32u * 1024u * 1024u / sizeof(float) / (channels + 1) - 2;
	audio::AudioHost host(io::UserConfig{});
	auto wet = std::make_shared<ProgramLatencyProbe>(0);
	auto insert = std::make_shared<ProgramLatencyProbe>(0);
	auto fxChain = std::make_shared<vst::VstChain>();
	fxChain->AddSlot(wet);
	auto masterChain = std::make_shared<vst::VstChain>();
	masterChain->AddSlot(insert);
	ASSERT_TRUE(host.Fx.Publish(fxChain, rate, frames, {channels, true}));
	ASSERT_TRUE(host.Master.Publish(masterChain, rate, frames, {channels, true}));
	const auto stored = [&] {
		const auto fx = host.Fx.Current()->Delay;
		const auto master = host.Master.Current()->Delay;
		return sizeof(float) * (fx->Dry.size() + fx->Click.size() + master->Dry.size() + master->Click.size());
	};
	EXPECT_LE(stored(), 32u * 1024u * 1024u);

	wet->Reported = available / 2;
	insert->Reported = available - wet->Reported;
	AudioCallbackAllocationProbe::Counts counts;
	bool begin;
	{
		AudioCallbackAllocationProbe::Scope scope;
		begin = host.Fx.BeginPair(channels, frames, rate, frames, 0);
		counts = scope.GetCounts();
	}
	EXPECT_TRUE(begin);
	EXPECT_EQ(0u, counts.Allocations + counts.Reallocations + counts.Frees);
	EXPECT_EQ(host.GetStreamParams().ProgramDelay, available);
	++insert->Reported;
	host.Fx.BeginPair(channels, frames, rate, frames, frames);
	EXPECT_EQ(host.GetStreamParams().ProgramDelay, available);
	EXPECT_TRUE(host.Master.Fault.load());
	EXPECT_FALSE(host.Fx.Fault.load());
	EXPECT_FALSE(host.Master.Publish(masterChain, rate, frames, {channels, true}));

	// A drained edit can make room for an asymmetric pair.
	insert->Reported = 1000;
	ASSERT_TRUE(host.Master.Publish(masterChain, rate, frames, {channels, true}));
	wet->Reported = available - 1000;
	ASSERT_TRUE(host.Fx.Publish(fxChain, rate, frames, {channels, true}));
	EXPECT_LE(stored(), 32u * 1024u * 1024u);
	EXPECT_EQ(host.GetStreamParams().ProgramDelay, available);

	// The first live Master edit cannot borrow the unused portion of the
	// send history after an asymmetric send shrinks its reported delay.
	host.Master.ClearAfterDrain();
	wet->Reported = 0;
	ASSERT_TRUE(host.Fx.BeginPair(channels, frames, rate, frames, 2u * frames));
	ASSERT_EQ(host.Fx.Latency(), 0u);
	auto firstLiveMaster = std::make_shared<vst::VstChain>();
	firstLiveMaster->AddSlot(std::make_shared<ProgramLatencyProbe>(0));
	ASSERT_TRUE(host.Master.Publish(firstLiveMaster, rate, frames, {channels, false}));
	EXPECT_LE(stored(), 32u * 1024u * 1024u);
}

TEST(AudioCallbackRealtime, FxReturnFadesAudiblyAfterPrimeEndsMidBlock)
{
	constexpr unsigned frames = 128, delay = 513, ramp = 240;
	audio::ProgramFx fx;
	auto plugin = std::make_shared<ProgramLatencyProbe>(0);
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(plugin);
	ASSERT_TRUE(fx.Publish(chain, 48000, frames, {2, true}));
	audio::SendGain send;
	send.Set(1.f);
	fx.Trim.Set(1.f);
	const std::array<unsigned, 1> left{0};
	std::array<float, frames> signal;
	signal.fill(1.f);
	std::array<float, frames * 2> output{};
	const auto render = [&] {
		output.fill(0.f);
		if (fx.Begin(2, frames, 48000, frames) && fx.BeginSource(send))
			fx.Tap(left, signal.data(), 1.f, frames, 0);
		fx.Finish(output.data(), {});
	};
	for (unsigned offset = 0; offset < 4 * frames; offset += frames) render();
	plugin->Reported = delay;
	plugin->History.assign(2 * delay, 0.f);
	plugin->Cursor = 0;
	for (unsigned offset = 0; offset < delay + ramp + frames; offset += frames)
	{
		render();
		for (unsigned i = 0; i < frames; ++i)
		{
			const auto age = static_cast<int>(offset + i) - static_cast<int>(delay);
			const auto expected = static_cast<float>(std::clamp(age + 1, 0, static_cast<int>(ramp))) / ramp;
			EXPECT_NEAR(output[i * 2], expected, 1.e-6f);
		}
	}
}

TEST(AudioCallbackRealtime, ParentAndIsolatedChildExchangeWetSendWithoutAUnityJump)
{
	constexpr unsigned ramp = 240, maxFrames = 256;
	for (const unsigned frames : {64u, maxFrames})
		for (const float childLevel : {1.f, 0.4f})
		{
			audio::ProgramFx fx;
			auto chain = std::make_shared<vst::VstChain>();
			chain->AddSlot(std::make_shared<ProgramLatencyProbe>(0));
			ASSERT_TRUE(fx.Publish(chain, 48000, frames, {2, true}));
			audio::ChildSend isolated;
			isolated.Prepare(1, 0, 0);
			audio::SendGain parent, child;
			parent.Set(1.f);
			std::array<float, maxFrames> parentPcm, childPcm;
			parentPcm.fill(1.f);
			childPcm.fill(childLevel);
			const auto render = [&] {
				fx.Begin(2, frames, 48000, frames);
				auto input = isolated.Begin(&fx, frames, 0);
				const audio::SendTap childTap{&fx, input.get(), nullptr, 1.f, fx.BeginSource(child)};
				if (childTap.Own) childTap.Write(0, childPcm.data(), 1.f, frames, 0, nullptr);
				const audio::SendTap parentTap{&fx, nullptr, input->Output(0), 1.f, fx.BeginSource(parent)};
				parentTap.Write(0, parentPcm.data(), 1.f, frames, 0, nullptr);
			};
			for (unsigned offset = 0; offset < ramp; offset += frames) render();
			float last = fx.ProgramChannel(0)[frames - 1];
			EXPECT_FLOAT_EQ(last, 1.f);
			for (bool toChild : {true, false})
			{
				parent.Set(toChild ? 0.f : 1.f);
				child.Set(toChild ? 1.f : 0.f);
				for (unsigned offset = 0; offset < ramp + frames; offset += frames)
				{
					render();
					for (unsigned i = 0; i < frames; ++i)
					{
						const auto level = fx.ProgramChannel(0)[i];
						EXPECT_LE(level, 1.f);
						EXPECT_NEAR(level, last, 2.f / ramp);
						last = level;
					}
				}
				EXPECT_FLOAT_EQ(last, toChild ? childLevel : 1.f);
			}
		}
}

TEST(AudioCallbackRealtime, ProgramAlignmentCrossfadesBothTimelinesAndSettlesAtExactDelay)
{
	audio::ProgramFx::Alignment alignment(0, 3, 256);
	std::array<float, 64 * 3> output{};
	std::array<float, 64> click{};
	// A ramp exposes a discontinuous tap jump that a constant signal hides.
	for (unsigned start = 0; start < 512; start += 64)
	{
		for (unsigned i = 0; i < 64; ++i)
		{
			click[i] = static_cast<float>(start + i);
			for (unsigned c = 0; c < 3; ++c) output[i * 3 + c] = click[i];
		}
		alignment.Process(output.data(), 64);
		alignment.DelayClick(click.data(), 64);
	}
	alignment.SetDelay(64, 240);
	for (unsigned i = 0; i < 64; ++i)
	{
		click[i] = 512.f + i;
		for (unsigned c = 0; c < 3; ++c) output[i * 3 + c] = click[i];
	}
	alignment.Process(output.data(), 64);
	alignment.DelayClick(click.data(), 64);
	for (unsigned i = 0; i < 64; ++i)
	{
		const auto expected = 512.f + i - 64.f * (i + 1) / 240.f;
		for (unsigned c = 0; c < 3; ++c) EXPECT_NEAR(output[i * 3 + c], expected, 0.0001f);
		EXPECT_NEAR(click[i], expected, 0.0001f);
	}
	for (const auto delay : {129u, 1u, 0u, 65u})
	{
		alignment.SetDelay(delay, 240);
		for (int i = 0; i < 8; ++i)
		{
			output.fill(0);
			click.fill(0);
			alignment.Process(output.data(), 64);
			alignment.DelayClick(click.data(), 64);
		}
		for (unsigned start = 0; start < 256; start += 64)
		{
			output.fill(0);
			click.fill(0);
			if (!start) { output[0] = 1; output[1] = 2; output[2] = 3; click[0] = 4; }
			alignment.Process(output.data(), 64);
			alignment.DelayClick(click.data(), 64);
			for (unsigned i = 0; i < 64; ++i)
			{
				const auto pulse = start + i == delay ? 1.f : 0.f;
				for (unsigned c = 0; c < 3; ++c) EXPECT_FLOAT_EQ(output[i * 3 + c], pulse * (c + 1));
				EXPECT_FLOAT_EQ(click[i], 4 * pulse);
			}
		}
	}
}

TEST(ControllerEdits, PausedEditorSweepsKeepOneFinalPointPerNativeId)
{
	vst::ControllerEdits queue;
	for (int i = 0; i <= 1024; ++i)
	{
		ASSERT_TRUE(queue.Push(0, i / 1024.f));
		ASSERT_TRUE(queue.Push(UINT32_MAX, 1.f - i / 1024.f));
	}
	std::vector<std::pair<unsigned, float>> received;
	const auto collect = [&](unsigned id, float value) { received.emplace_back(id, value); };
	ASSERT_TRUE(queue.Stage(collect));
	EXPECT_EQ(received, (std::vector<std::pair<unsigned, float>>{{0, 1.f}, {UINT32_MAX, 0.f}}));
	EXPECT_FALSE(queue.Empty());
	ASSERT_TRUE(queue.Push(0, 0.25f));
	received.clear();
	ASSERT_TRUE(queue.Stage(collect));
	EXPECT_EQ(received, (std::vector<std::pair<unsigned, float>>{{0, 0.25f}, {UINT32_MAX, 0.f}}));
	queue.Complete();
	EXPECT_TRUE(queue.Empty());
}

TEST(AudioCallbackRealtime, MasterKeepsProgramAlignedAcrossBypassAndFault)
{
	constexpr unsigned block = 64, f = 128, m = 960;
	audio::ProgramFx fx, master(true);
	auto wet = std::make_shared<vst::VstChain>();
	auto insert = std::make_shared<vst::VstChain>();
	auto echo = std::make_shared<ProgramLatencyProbe>(f, 11);
	auto limiter = std::make_shared<ProgramLatencyProbe>(m);
	limiter->Gain = 2.f;
	wet->AddSlot(echo);
	insert->AddSlot(limiter);
	ASSERT_TRUE(fx.Publish(wet, 48000, block, {3, true}));
	ASSERT_TRUE(master.Publish(insert, 48000, block, {3, true, f}));
	master.Current()->Enabled = true;
	fx.Current()->Enabled = true;
	fx.Trim.Set(1.f);
	audio::SendGain send;
	send.Set(1.f);
	const std::array<unsigned, 1> left{0};
	std::array<float, block * 3> output{};
	std::array<float, block> click{}, pulse{};
	const auto render = [&](bool fire) {
		pulse.fill(0);
		output.fill(0);
		click.fill(0);
		if (fire) { pulse[0] = output[0] = 1; output[1] = 3; output[2] = 5; click[0] = 7; }
		master.Begin(3, block, 48000, block);
		if (fx.Begin(3, block, 48000, block) && fx.BeginSource(send))
			fx.Tap(left, pulse.data(), 1.f, block, 0);
		fx.Finish(output.data(), {});
		master.FinishMaster(output.data(), {}, fx.Automation);
		fx.DelayClick(click.data(), block);
		master.DelayClick(click.data(), block);
	};
	limiter->Interrupted = true;
	limiter->QueueControl(7, 0.5f);
	render(false);
	EXPECT_TRUE(limiter->ControlsPending());
	EXPECT_TRUE(master.Current()->Enabled.load());
	limiter->Interrupted = false;
	render(false);
	EXPECT_FALSE(limiter->ControlsPending());
	EXPECT_TRUE(master.Current()->Enabled.load());
	for (unsigned pass = 0; pass < 3; ++pass)
	{
		master.Current()->Enabled = pass != 1;
		if (pass == 2) limiter->Reported = -1; // Invalid geometry still quarantines the rack.
		for (int i = 0; i < 24; ++i) render(false);
		const auto calls = limiter->Calls;
		for (unsigned offset = 0; offset < 20 * block; offset += block)
		{
			render(!offset);
			for (unsigned i = 0; i < block; ++i)
			{
				const auto dry = offset + i == f + m ? 1.f : 0.f;
				const auto repeat = offset + i == f + m + 11 ? 1.f : 0.f;
				const auto gain = pass ? 1.f : 2.f;
				EXPECT_FLOAT_EQ(output[i * 3], (dry + repeat) * gain);
				EXPECT_FLOAT_EQ(output[i * 3 + 1], dry * 3 * gain);
				EXPECT_FLOAT_EQ(output[i * 3 + 2], dry * 5);
				EXPECT_FLOAT_EQ(click[i], dry * 7);
			}
		}
		EXPECT_EQ(limiter->Calls - calls, pass == 2 ? 0u : 20u);
		EXPECT_EQ(master.Fault.load(), pass == 2);
		EXPECT_EQ(master.Latency(), m);
	}
	limiter->Reported = 24000;
	EXPECT_FALSE(master.ReconfigureAfterDrain(48000, block, 3, f));
	EXPECT_EQ(fx.Latency() + master.Latency(), f + m);
	limiter->Reported = m;
	ASSERT_TRUE(master.ReconfigureAfterDrain(48000, block, 3, f));
	EXPECT_EQ(fx.Latency() + master.Latency(), f + m);
}

TEST(AudioCallbackRealtime, PausedRackResetDropsPendingChildDelay)
{
	constexpr unsigned frames = 8;
	audio::ProgramFx fx;
	audio::ChildSend child;
	child.Prepare(1, frames, frames);
	const auto replace = [&] {
		auto chain = std::make_shared<vst::VstChain>();
		chain->AddSlot(std::make_shared<ProgramLatencyProbe>(0));
		if (!fx.Publish(chain, 48000, frames, {2, true})) return false;
		fx.Current()->Enabled = true;
		return fx.Begin(2, frames, 48000, frames);
	};
	ASSERT_TRUE(replace());
	{
		auto first = child.Begin(&fx, frames, frames);
		ASSERT_TRUE(first);
		first->Input(0)[0] = 1.f;
		EXPECT_FLOAT_EQ(first->Output(0)[0], 0.f);
	}
	// No intervening callback while the user clears and confirms the rack.
	ASSERT_TRUE(replace());
	auto resumed = child.Begin(&fx, frames, frames);
	ASSERT_TRUE(resumed);
	resumed->Input(0)[0] = 0.f;
	EXPECT_FLOAT_EQ(resumed->Output(0)[0], 0.f);
}

TEST(FxPanel, OnlyHandleIsActiveUntilOpenedAndShiftClickTogglesEachRack)
{
	audio::AudioHost audio(io::UserConfig{});
	audio::AudioHostRealtimeTestAccess::PresentStream(audio, {"FX", 48000, 2, 256, 0, 0, 0, 2});
	for (auto* bus : {&audio.Fx, &audio.Master})
	{
		auto chain = std::make_shared<vst::VstChain>();
		chain->AddSlot(std::make_shared<ProgramLatencyProbe>(0));
		ASSERT_TRUE(bus->Publish(chain, 48000, 256));
		bus->Current()->Enabled = false; // Exercise slot toggles from an explicit bypass.
		bus->Configuration.Slots.emplace_back().Id = utils::GetGuid();
	}
	std::mutex mutex;
	const std::vector<std::shared_ptr<Station>> stations;
	vst::VstEditorWindowManager editors;
	midi::PerformanceKnobs knobs;
	knobs.Bind(audio.Fx, &stations, &audio.Master);
	gui::VstRackControls::Host host{mutex, stations, editors, [] { return true; }};
	auto panel = std::make_shared<gui::FxPanel>(host, audio, knobs);
	panel->Init();
	const auto update = [&] { panel->UpdateLocked(base::DEPTH_STATION, {1000u, 640u}, true, false); };
	update();
	EXPECT_FALSE(panel->Expanded());
	EXPECT_EQ("Master out 0.0 dB", panel->Feedback(nullptr));
	EXPECT_FALSE(audio.Fx.Current()->Enabled);
	EXPECT_FALSE(audio.Master.Current()->Enabled);
	EXPECT_FALSE(panel->RouteHitTest({-100, 40}));
	auto handle = std::dynamic_pointer_cast<gui::GuiToggle>(panel->FindTopmostDescendant({32, 10}));
	ASSERT_TRUE(handle);
	const auto closedY = handle->GlobalPosition().Y;
	actions::TouchAction click;
	click.Position = {32, 10};
	ASSERT_EQ(handle, panel->OnAction(click).ActiveElement.lock());
	click.State = actions::TouchAction::TOUCH_UP;
	ASSERT_TRUE(handle->OnAction(click).IsEaten);
	update();
	ASSERT_TRUE(panel->Expanded());
	EXPECT_EQ(closedY, handle->GlobalPosition().Y);
	auto expandedFrame = panel->TryGetChild(0);
	ASSERT_TRUE(expandedFrame);
	EXPECT_EQ(gui::GuiStyle::StatusBarHeight + 8, expandedFrame->GlobalPosition().Y);
	EXPECT_LT(expandedFrame->GlobalPosition().Y, closedY + static_cast<int>(handle->GetSize().Height));
	EXPECT_EQ(40, expandedFrame->TryGetChild(0)->Position().X);
	EXPECT_EQ(handle, panel->FindTopmostDescendant({32, 10}));
	EXPECT_TRUE(panel->RouteHitTest({-100, 40}));
	for (unsigned i = 0; i < 2; ++i)
	{
		auto view = std::dynamic_pointer_cast<gui::GuiVstRack>(expandedFrame->TryGetChild(i));
		ASSERT_TRUE(view);
		const auto button = view->SlotButton(0);
		ASSERT_TRUE(button);
		actions::TouchAction toggle;
		toggle.Position = {10, 10};
		toggle.Modifiers = base::Action::MODIFIER_SHIFT;
		ASSERT_TRUE(button->OnAction(toggle).IsEaten);
		toggle.State = actions::TouchAction::TOUCH_UP;
		ASSERT_TRUE(button->OnAction(toggle).IsEaten);
		panel->Pump();
		update();
		EXPECT_TRUE(audio.Fx.Current()->Enabled);
		EXPECT_EQ(audio.Master.Current()->Enabled.load(), i == 1);
	}
	panel->UpdateLocked(base::DEPTH_STATION, {800u, 480u}, true, false, 472, 620);
	auto frame = panel->TryGetChild(0);
	ASSERT_TRUE(frame);
	for (unsigned char i = 0; i < 2; ++i)
	{
		auto view = std::dynamic_pointer_cast<gui::GuiVstRack>(frame->TryGetChild(i));
		ASSERT_TRUE(view);
		EXPECT_TRUE(view->IsPresented());
		EXPECT_GE(view->Position().X, 20);
		EXPECT_LE(view->Position().X + view->GetSize().Width, frame->GetSize().Width - 20u);
		const auto origin = view->AppendButton()->GlobalPosition();
		EXPECT_GE(origin.Y, gui::GuiStyle::StatusBarHeight);
		EXPECT_GE(origin.X, 472);
		EXPECT_LE(origin.X + static_cast<int>(view->AppendButton()->GetSize().Width), 620);
		ASSERT_TRUE(view->SlotButton(0));
	}
	auto output = std::dynamic_pointer_cast<gui::GuiSlider>(frame->TryGetChild(2));
	ASSERT_TRUE(output);
	const auto origin = output->GlobalPosition();
	auto meter = output->TryGetChild(1);
	ASSERT_TRUE(meter);
	EXPECT_GE(meter->GlobalPosition().Y, handle->GlobalPosition().Y + static_cast<int>(handle->GetSize().Height));
	EXPECT_LE(meter->GlobalPosition().Y + static_cast<int>(meter->GetSize().Height), origin.Y);
	EXPECT_EQ(meter->GetSize().Width, output->GetSize().Width);
	EXPECT_GE(origin.X, 472);
	EXPECT_LE(origin.X + static_cast<int>(output->GetSize().Width), 620);
	EXPECT_EQ(output, panel->FindTopmostDescendant(origin - panel->GlobalPosition() + utils::Position2d{10, 10}));
	EXPECT_DOUBLE_EQ(output->Value(), 1.);
	actions::TouchAction press;
	press.Position = {static_cast<int>(output->GetSize().Width) - 5, 10};
	ASSERT_TRUE(output->OnAction(press).IsEaten);
	actions::TouchMoveAction drag;
	drag.Position = {0, 10};
	ASSERT_TRUE(output->OnAction(drag).IsEaten);
	press.State = actions::TouchAction::TOUCH_UP;
	press.Position = drag.Position;
	ASSERT_TRUE(output->OnAction(press).IsEaten);
	EXPECT_FLOAT_EQ(audio.OutputGain(), 0.f);
	update(); // Return to the wide panel before starting the double-click.
	press.Position = {10, 10};
	for (int i = 0; i < 2; ++i)
	{
		press.State = actions::TouchAction::TOUCH_DOWN;
		ASSERT_TRUE(output->OnAction(press).IsEaten);
		press.State = actions::TouchAction::TOUCH_UP;
		ASSERT_TRUE(output->OnAction(press).IsEaten);
		update();
	}
	EXPECT_FLOAT_EQ(audio.OutputGain(), 1.f);
	output->SetValue(0.5);
	handle->Toggle();
	update();
	EXPECT_FALSE(panel->Expanded());
	EXPECT_FLOAT_EQ(audio.OutputGain(), 0.5f);
	EXPECT_TRUE(audio.Fx.Current()->Enabled);
	EXPECT_TRUE(audio.Master.Current()->Enabled);
	EXPECT_FALSE(panel->RouteHitTest({-100, 40}));
	panel->DetachGuiOwnershipForRetirement();
}

TEST(FxPanel, MinimumClientRoutesBothAddButtonsAndFirstRows)
{
	const auto viewport = graphics::Window::MinimumClientSize;
	const utils::Rect2d client{0, 0, static_cast<int>(viewport.Width), static_cast<int>(viewport.Height)};
	audio::AudioHost audio(io::UserConfig{});
	audio::AudioHostRealtimeTestAccess::PresentStream(audio, {"FX", 48000, 2, 256, 0, 0, 0, 2});
	std::mutex mutex;
	const std::vector<std::shared_ptr<Station>> stations;
	vst::VstEditorWindowManager editors;
	midi::PerformanceKnobs knobs;
	knobs.Bind(audio.Fx, &stations, &audio.Master);
	auto panel = std::make_shared<gui::FxPanel>(gui::VstRackControls::Host{mutex, stations, editors, [] { return true; }},
		audio, knobs);
	panel->Init();
	const auto update = [&] { panel->UpdateLocked(base::DEPTH_STATION, viewport, true, false, client.Right - 16, 32); };
	update();
	const auto handle = std::dynamic_pointer_cast<gui::GuiToggle>(panel->FindTopmostDescendant({32, 10}));
	ASSERT_TRUE(handle);
	handle->Toggle();
	update();
	ASSERT_TRUE(panel->Expanded());
	const auto frame = panel->TryGetChild(0);
	ASSERT_TRUE(frame);
	const auto centre = [](const base::GuiElement& element) {
		const auto size = element.GetSize();
		return element.GlobalPosition() + utils::Position2d{static_cast<int>(size.Width / 2u), static_cast<int>(size.Height / 2u)};
	};
	for (unsigned slots : {0u, audio::ProgramFx::MaxSlots - 1u, audio::ProgramFx::MaxSlots})
	{
		SCOPED_TRACE(slots);
		for (auto* bus : {&audio.Fx, &audio.Master})
		{
			auto chain = std::make_shared<vst::VstChain>();
			bus->Configuration.Slots.clear();
			for (unsigned slot = 0u; slot < slots; ++slot)
			{
				chain->AddSlot(std::make_shared<ProgramLatencyProbe>(0));
				bus->Configuration.Slots.emplace_back().Id = utils::GetGuid();
			}
			if (slots) ASSERT_TRUE(bus->Publish(chain, 48000, 256));
		}
		update();
		for (unsigned char index = 0; index < 2; ++index)
		{
			SCOPED_TRACE(index);
			const auto rack = std::dynamic_pointer_cast<gui::GuiVstRack>(frame->TryGetChild(index));
			ASSERT_TRUE(rack);
			const auto append = rack->AppendButton();
			ASSERT_TRUE(append->IsVisible());
			ASSERT_TRUE(client.Contains(centre(*append)));
			EXPECT_EQ(slots < audio::ProgramFx::MaxSlots, append->IsEnabled());
			if (append->IsEnabled())
			{
				actions::TouchAction click;
				click.Position = panel->GlobalToLocal(centre(*append));
				EXPECT_EQ(append, panel->FindTopmostDescendant(click.Position));
				ASSERT_EQ(append, panel->OnAction(click).ActiveElement.lock());
				click.State = actions::TouchAction::TOUCH_UP;
				click.Position = append->GlobalToLocal(centre(*append));
				EXPECT_TRUE(append->OnAction(click).IsEaten);
			}
			if (slots)
			{
				const auto first = rack->SlotButton(0);
				ASSERT_TRUE(first);
				EXPECT_FALSE(first->Text().empty());
				ASSERT_TRUE(client.Contains(centre(*first)));
				EXPECT_EQ(rack, panel->FindTopmostDescendant(panel->GlobalToLocal(centre(*first))));
			}
		}
	}
	panel->DetachGuiOwnershipForRetirement();
}

TEST(FxPanel, ExpandedSendsFollowTheStripWithoutRetargetingSelection)
{
	audio::AudioHost audio(io::UserConfig{});
	const auto station = MakeStation(2);
	auto take = station->AddTake();
	take->Record({}, "guitar", {0u}, {"keys"});
	auto left = take->AddLoop(0, "left");
	auto right = take->AddLoop(1, "right");
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(0));
	left->Select();
	right->DeSelect();
	std::mutex mutex;
	const std::vector stations{station};
	vst::VstEditorWindowManager editors;
	midi::PerformanceKnobs knobs;
	knobs.Bind(audio.Fx, &stations, &audio.Master);
	gui::VstRackControls::Host host{mutex, stations, editors, [] { return true; }};
	auto panel = std::make_shared<gui::FxPanel>(host, audio, knobs);
	panel->Init();
	const auto update = [&] { panel->UpdateLocked(base::DEPTH_LOOP, {1000u, 640u}, true, false); };
	auto rack = take->GetGuiRack();
	const auto& sends = rack->SendKnobs();
	ASSERT_EQ(3u, sends.size());
	ASSERT_EQ(1u, station->GetGuiRack()->SendKnobs().size());
	EXPECT_FALSE(sends[2]->RouteHitTest({10, 10}));
	rack->SetVisible(true);
	rack->SetRackState(gui::GuiRackParams::RACK_CHANNELS, true);
	update();
	ASSERT_TRUE(sends[2]->RouteHitTest({10, 10}));
	for (const auto& knob : sends)
	{
		const auto point = knob->GlobalPosition() + utils::Position2d{18, 20};
		EXPECT_EQ(knob, rack->FindTopmostDescendant(rack->GlobalToLocal(point)));
	}
	actions::TouchAction press;
	press.Position = {18, 20};
	ASSERT_TRUE(sends[2]->OnAction(press).IsEaten);
	actions::TouchMoveAction drag;
	drag.Position = {18, 100};
	ASSERT_TRUE(sends[2]->OnAction(drag).IsEaten);
	press.Position = drag.Position;
	press.State = actions::TouchAction::TOUCH_UP;
	ASSERT_TRUE(sends[2]->OnAction(press).IsEaten);
	update();
	EXPECT_EQ("Loop send 50%", panel->Feedback(sends[2].get()));
	EXPECT_FLOAT_EQ(.5f, right->FxSend.Value()) << panel->Feedback(nullptr);
	EXPECT_FLOAT_EQ(0.f, left->FxSend.Value());
	EXPECT_FLOAT_EQ(0.f, station->FxSend.Value());
	sends[0]->SetValue(.25);
	update();
	EXPECT_FLOAT_EQ(0.f, take->FxSend.Value());
	press.Position = {18, 20};
	for (int click = 0; click < 2; ++click)
	{
		press.State = actions::TouchAction::TOUCH_DOWN;
		ASSERT_TRUE(sends[2]->OnAction(press).IsEaten);
		press.State = actions::TouchAction::TOUCH_UP;
		ASSERT_TRUE(sends[2]->OnAction(press).IsEaten);
		update();
	}
	ASSERT_FLOAT_EQ(0.f, right->FxSend.Value());
	sends[0]->SetValue(.25);
	update();
	EXPECT_FLOAT_EQ(.25f, take->FxSend.Value()) << panel->Feedback(nullptr);
	EXPECT_TRUE(left->IsSelected());
	EXPECT_FALSE(right->IsSelected());
	rack->SetRackState(gui::GuiRackParams::RACK_MASTER, true);
	EXPECT_FALSE(sends[0]->RouteHitTest({10, 10}));
	auto buses = station->GetGuiRack();
	buses->SetRackState(gui::GuiRackParams::RACK_ROUTER, true);
	update();
	const auto& stationSend = buses->SendKnobs().front();
	stationSend->SetValue(.8);
	update();
	EXPECT_FLOAT_EQ(0.f, station->FxSend.Value());
	buses->SetRackState(gui::GuiRackParams::RACK_MASTER, true);
	rack->SetRackState(gui::GuiRackParams::RACK_CHANNELS, true);
	sends[0]->SetValue(0.);
	update();
	rack->SetRackState(gui::GuiRackParams::RACK_MASTER, true);
	buses->SetRackState(gui::GuiRackParams::RACK_CHANNELS, true);
	stationSend->SetValue(.8);
	update();
	EXPECT_FLOAT_EQ(.8f, station->FxSend.Value());
	// One presentation flush cannot resolve a pulse, even on a fast pointer.
	for (unsigned i = 0; i < 80; ++i)
	{
		stationSend->SetValue(1.);
		stationSend->SetValue(0.);
	}
	panel->FlushLocked();
	EXPECT_FLOAT_EQ(0.f, station->FxSend.Value());
	EXPECT_EQ(0u, station->FxSend.Drops());
	panel->DetachGuiOwnershipForRetirement();
}

TEST(AudioCallbackRealtime, DepthSendsIsolateSiblingsAndRecordAllSelectedLoopsTogether)
{
	constexpr unsigned frames = 256;
	audio::AudioHost host(io::UserConfig{});
	const auto station = MakeStation(2);
	const audio::AudioStreamParams params{"depth-test", 48000, 2, frames, 0, 0, 0, 2};
	auto owners = std::make_shared<const std::vector<std::shared_ptr<Station>>>(std::vector{station});
	audio::AudioHostRealtimeTestAccess::Prepare(host, owners, params);
	auto take = station->AddTake();
	take->Record({}, "guitar", {0u}, {"keys"});
	auto left = take->AddLoop(0, "left");
	auto right = take->AddLoop(1, "right");
	left->Record();
	right->Record();
	station->CommitChanges();
	WriteLoopSamples(left, std::vector<float>(constants::MaxLoopFadeSamps + 4 * frames, 0.125f));
	WriteLoopSamples(right, std::vector<float>(constants::MaxLoopFadeSamps + 4 * frames, 0.5f));
	take->Play(constants::MaxLoopFadeSamps, 4 * frames, 0);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(0));
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(std::make_shared<ProgramLatencyProbe>(0));
	ASSERT_TRUE(host.Fx.Publish(chain, 48000, frames));
	host.Fx.Current()->Enabled = true;
	host.Fx.Trim.Set(1.f);
	std::array<float, frames * 2> output{};
	const auto render = [&] { return audio::AudioHostRealtimeTestAccess::InvokeCallback(host, output.data(), nullptr, frames); };
	for (int i = 0; i < 8; ++i) ASSERT_EQ(0, render());
	const auto dry = output;
	ASSERT_FLOAT_EQ(dry[0], 0.125f);
	ASSERT_FLOAT_EQ(dry[1], 0.5f);
	left->Select();
	right->DeSelect();
	const auto selection = [&] { return engine::SendSelection::Resolve(*owners, base::DEPTH_LOOP, true); };
	const auto one = selection();
	ASSERT_TRUE(one.Reason.empty()) << one.Reason;
	ASSERT_EQ(one.Sources.size(), 1u);
	midi::PerformanceKnobs controls;
	controls.Bind(host.Fx, owners.get());
	controls.Depth = base::DEPTH_LOOP;
	host.Fx.Configuration.Controls["group"] = {midi::PerformanceKnobs::Job::Send};
	controls.RestoreProfile({{"keys", 0, 1, {}, false, 1, "group"}, {"keys", 0, 2, {}, false, 1, "fixed"}});
	controls.TouchSend(one.Sources.front(), vst::IVstPlugin::NextGesture());
	controls.Wire();
	ASSERT_TRUE(controls.Wiring());
	controls.Receive("keys", {{0, 0xb0, 2, 87}, ++*controls.Sequence(), false}, nullptr);
	const auto& fixed = host.Fx.Configuration.Controls.at("fixed");
	EXPECT_EQ(fixed.StationId, station->Id());
	EXPECT_EQ(fixed.TakeId, take->Id());
	EXPECT_EQ(fixed.LoopId, left->Id());
	controls.SelectSources({engine::SendSource::Whole(station)}, true);
	controls.Move(1, 1.f, false, 0, false);
	AudioCallbackAllocationProbe::Counts counts;
	{
		AudioCallbackAllocationProbe::Scope probe;
		render();
		counts = probe.GetCounts();
	}
	EXPECT_EQ(counts.Allocations + counts.Reallocations + counts.Frees, 0u);
	EXPECT_FLOAT_EQ(output[2 * frames - 2], 2 * dry[0]);
	EXPECT_FLOAT_EQ(output.back(), dry[1]);
	EXPECT_FALSE(engine::SendSelection::Resolve(*owners, base::DEPTH_LOOP, false).Reason.empty());
	right->Select();
	const auto both = selection();
	ASSERT_EQ(both.Sources.size(), 2u);
	ASSERT_TRUE(both.Reason.empty());
	controls.SelectSources(both.Sources, true);
	controls.Insert(true);
	controls.Move(0, 0.5f, false, 0, true);
	ASSERT_EQ(0, render());
	controls.Insert(false);
	ASSERT_EQ(0, render());
	EXPECT_FLOAT_EQ(output[0], dry[0] * 1.25f);
	EXPECT_FLOAT_EQ(output[1], dry[1] * 1.25f);
	ASSERT_NE(nullptr, host.Fx.Automation.For(left->FxSend));
	ASSERT_NE(nullptr, host.Fx.Automation.For(right->FxSend));
	EXPECT_NE(host.Fx.Automation.For(left->FxSend)->Lane, host.Fx.Automation.For(right->FxSend)->Lane);
	EXPECT_FLOAT_EQ(station->FxSend.Value(), 0.f);
	// The next recorded pulse owns the path even while both levels are zero.
	controls.Move(0, 0.f, false, 0, false);
	ASSERT_FLOAT_EQ(left->FxSend.Value(), 0.f);
	ASSERT_FLOAT_EQ(right->FxSend.Value(), 0.f);
	EXPECT_FALSE(engine::SendSelection::Resolve(*owners, base::DEPTH_LOOP, false).Reason.empty());
	for (int i = 0; i < 160; ++i) ASSERT_EQ(0, render());
	EXPECT_FLOAT_EQ(left->FxSend.Value(), 0.25f);
	EXPECT_FLOAT_EQ(right->FxSend.Value(), 0.25f);
	const auto timeline = take->GetMidiLoops().front();
	const auto lane = host.Fx.Automation.For(left->FxSend)->Lane;
	unsigned index = 0;
	while (index < midi::MidiLoop::MaxAutomationLanes && &timeline->GetLane(index) != lane) ++index;
	ASSERT_LT(index, midi::MidiLoop::MaxAutomationLanes);
	controls.Insert(true);
	controls.Move(0, 0.75f, false, static_cast<std::uint32_t>(host.GetAudioSampleCounter()), true);
	ASSERT_TRUE(left->FxSend.PendingInsertAfterDrain(host.Fx.Automation.Receipts));
	ASSERT_TRUE(controls.ClearLane(*timeline, index));
	EXPECT_FALSE(right->FxSend.PendingInsertAfterDrain(host.Fx.Automation.Receipts));
	ASSERT_EQ(0, render());
	controls.Insert(false);
	EXPECT_FALSE(timeline->GetLane(index).Mapping.IsActive());
}
#endif
