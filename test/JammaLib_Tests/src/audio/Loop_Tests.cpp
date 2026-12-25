
#include "gtest/gtest.h"
#include "AudioCaptureSink.h"
#include "../CallbackAllocationProbe.h"
#include "../vst/InertVstPlugin.h"
#include "vst/RackFreeze.h"
#include <array>
#include <limits>
#include "resources/ResourceLib.h"
#include "engine/Loop.h"
#include "engine/Trigger.h"

using resources::ResourceLib;
using engine::Loop;
using engine::LoopParams;
using audio::WireMixBehaviourParams;
using audio::AudioMixerParams;
using base::AudioSource;
using base::AudioSourceParams;
using base::AudioWriteRequest;
using test::MultiChannelCaptureSink;

// Exposes Loop's protected play index for boundary regression tests.
class LoopProbe : public Loop
{
public:
    using Loop::Loop;

    unsigned long PlayIndex() const
    {
        return _playIndex;
    }
};

// -- Helpers ----------------------------------------------------------------

static Loop MakeLoop()
{
WireMixBehaviourParams mixBehaviour;
mixBehaviour.Channels = { 0 };
AudioMixerParams mixerParams;
mixerParams.Size = { 160, 320 };
mixerParams.Position = { 6, 6 };
mixerParams.Behaviour = mixBehaviour;

LoopParams loopParams;
loopParams.Wav = "hh";
loopParams.Size = { 80, 80 };
loopParams.Position = { 10, 22 };

return Loop(loopParams, mixerParams);
}

static LoopProbe MakeLoopProbe()
{
    WireMixBehaviourParams mixBehaviour;
    mixBehaviour.Channels = { 0 };
    AudioMixerParams mixerParams;
    mixerParams.Size = { 160, 320 };
    mixerParams.Position = { 6, 6 };
    mixerParams.Behaviour = mixBehaviour;

    LoopParams loopParams;
    loopParams.Wav = "hh";
    loopParams.Size = { 80, 80 };
    loopParams.Position = { 10, 22 };

    return LoopProbe(loopParams, mixerParams);
}

// Write loopLength samples of `value` into `loop` using block API.
static void WriteData(Loop& loop,
unsigned long loopLength,
float value = 1.0f)
{
const auto totalRecordSamps = constants::MaxLoopFadeSamps + loopLength;

std::vector<float> data(totalRecordSamps, value);
AudioWriteRequest request;
request.samples = data.data();
request.numSamps = static_cast<unsigned int>(totalRecordSamps);
request.stride = 1;
request.fadeCurrent = 0.0f;
request.fadeNew = 1.0f;
request.source = base::Audible::AUDIOSOURCE_ADC;
loop.OnBlockWrite(request, 0);
loop.EndWrite(static_cast<unsigned int>(totalRecordSamps), true);
}

static void WriteData(Loop& loop,
unsigned long loopLength,
base::Audible::AudioSourceType source,
float value)
{
const auto totalRecordSamps = constants::MaxLoopFadeSamps + loopLength;

std::vector<float> data(totalRecordSamps, value);
AudioWriteRequest request;
request.samples = data.data();
request.numSamps = static_cast<unsigned int>(totalRecordSamps);
request.stride = 1;
request.fadeCurrent = 0.0f;
request.fadeNew = 1.0f;
request.source = source;
loop.OnBlockWrite(request, 0);
loop.EndWrite(static_cast<unsigned int>(totalRecordSamps), true);
}

// Record loopLength samples then transition to PLAYING or PLAYINGRECORDING.
static void RecordAndPlay(Loop& loop,
unsigned long loopLength,
bool continueRecording,
float value = 1.0f)
{
loop.Record();
WriteData(loop, loopLength, value);
loop.Play(constants::MaxLoopFadeSamps, loopLength, continueRecording);
}

// Play one block through `loop` into `sink` and advance indices.
static void PlayOneBlock(Loop& loop,
    std::shared_ptr<MultiChannelCaptureSink> sink,
    unsigned int blockSize)
{
    sink->Zero(blockSize, base::Audible::AUDIOSOURCE_ADC);
    loop.WriteBlock(sink, std::shared_ptr<base::BounceWriter>(), 0, blockSize);
    loop.EndMultiPlay(blockSize);
    sink->EndMultiWrite(blockSize, true, base::Audible::AUDIOSOURCE_ADC);
}

static bool HasNonZeroSample(const std::vector<float>& samples)
{
for (auto sample : samples)
if (sample != 0.0f)
return true;
return false;
}

// -- Initial playback tests -------------------------------------------------

TEST(Loop, PlayWrapsAround) {
    auto bufSize = 100;
    auto blockSize = 11;

    auto sink = std::make_shared<MultiChannelCaptureSink>(bufSize);

    WireMixBehaviourParams mixBehaviour;
    mixBehaviour.Channels = { 0 };
    AudioMixerParams mixerParams;
    mixerParams.Size = { 160, 320 };
    mixerParams.Position = { 6, 6 };
    mixerParams.Behaviour = mixBehaviour;

    LoopParams loopParams;
    loopParams.Wav = "hh";
    loopParams.Size = { 80, 80 };
    loopParams.Position = { 10, 22 };

    engine::TriggerParams trigParams;
    trigParams.Index = 0;

    auto trigger = std::make_shared<engine::Trigger>(trigParams);

    auto loop = Loop(loopParams, mixerParams);

    // Initialize loop with audio data so _loopLength > 0 before playback.
    const auto loopLength = 50ul;
    const auto totalRecordSamps = constants::MaxLoopFadeSamps + loopLength;

    loop.Record();

    // Write data using block API
    std::vector<float> recordData(totalRecordSamps, 1.0f);
    AudioWriteRequest writeReq;
    writeReq.samples = recordData.data();
    writeReq.numSamps = static_cast<unsigned int>(totalRecordSamps);
    writeReq.stride = 1;
    writeReq.fadeCurrent = 0.0f;
    writeReq.fadeNew = 1.0f;
    writeReq.source = base::Audible::AUDIOSOURCE_ADC;
    loop.OnBlockWrite(writeReq, 0);
    loop.EndWrite(static_cast<unsigned int>(totalRecordSamps), true);

    loop.Play(constants::MaxLoopFadeSamps, loopLength, false);

    auto numBlocks = (bufSize * 2) / blockSize;

    for (int i = 0; i < numBlocks; i++)
    {
        PlayOneBlock(loop, sink, blockSize);
    }

    ASSERT_TRUE(sink->IsFilled());
}

// -- State-transition tests -------------------------------------------------

TEST(Loop, StateTransition_InactiveToRecording)
{
auto loop = MakeLoop();
ASSERT_EQ(Loop::STATE_INACTIVE, loop.PlayState());
loop.Record();
ASSERT_EQ(Loop::STATE_RECORDING, loop.PlayState());
}

TEST(Loop, EndMultiPlayWrapsAtExactBufferBoundary)
{
    auto loop = MakeLoopProbe();
    const auto loopLength = 32ul;

    RecordAndPlay(loop, loopLength, false);

    // RecordAndPlay starts playback at the first sample of the loop body.
    ASSERT_EQ(static_cast<unsigned long>(constants::MaxLoopFadeSamps), loop.PlayIndex());

    loop.EndMultiPlay(static_cast<unsigned int>(loopLength));

    // Advancing by exactly one loop length should wrap back to the same start index.
    ASSERT_EQ(static_cast<unsigned long>(constants::MaxLoopFadeSamps), loop.PlayIndex());
}

TEST(Loop, StateTransition_RecordIgnoredWhenNotInactive)
{
auto loop = MakeLoop();
loop.Record();
ASSERT_EQ(Loop::STATE_RECORDING, loop.PlayState());
loop.Record();  // already active - must be ignored
ASSERT_EQ(Loop::STATE_RECORDING, loop.PlayState());
}

TEST(Loop, StateTransition_RecordingToPlaying)
{
auto loop = MakeLoop();
const auto loopLength = 50ul;
RecordAndPlay(loop, loopLength, false);
ASSERT_EQ(Loop::STATE_PLAYING, loop.PlayState());
}

TEST(Loop, StateTransition_RecordingToPlayingRecording)
{
auto loop = MakeLoop();
const auto loopLength = 50ul;
RecordAndPlay(loop, loopLength, true);
ASSERT_EQ(Loop::STATE_PLAYINGRECORDING, loop.PlayState());
}

TEST(Loop, StateTransition_PlayingRecordingToPlaying)
{
auto loop = MakeLoop();
const auto loopLength = 50ul;
RecordAndPlay(loop, loopLength, true);
ASSERT_EQ(Loop::STATE_PLAYINGRECORDING, loop.PlayState());
loop.EndRecording();
ASSERT_EQ(Loop::STATE_PLAYING, loop.PlayState());
}

TEST(Loop, StateTransition_InactiveToOverdubbing)
{
auto loop = MakeLoop();
loop.Overdub();
ASSERT_EQ(Loop::STATE_OVERDUBBING, loop.PlayState());
}

TEST(Loop, StateTransition_OverdubbingIgnoredWhenNotInactive)
{
auto loop = MakeLoop();
loop.Record();  // RECORDING state
loop.Overdub(); // must be ignored
ASSERT_EQ(Loop::STATE_RECORDING, loop.PlayState());
}

TEST(Loop, StateTransition_OverdubbingToPunchedIn)
{
auto loop = MakeLoop();
loop.Overdub();
loop.PunchIn();
ASSERT_EQ(Loop::STATE_PUNCHEDIN, loop.PlayState());
}

TEST(Loop, StateTransition_PunchInIgnoredWhenNotOverdubbing)
{
auto loop = MakeLoop();
loop.PunchIn(); // INACTIVE - must be ignored
ASSERT_EQ(Loop::STATE_INACTIVE, loop.PlayState());
}

TEST(Loop, StateTransition_PunchedInToOverdubbing)
{
auto loop = MakeLoop();
loop.Overdub();
loop.PunchIn();
loop.PunchOut();
ASSERT_EQ(Loop::STATE_OVERDUBBING, loop.PlayState());
}

TEST(Loop, StateTransition_PunchOutIgnoredWhenNotPunchedIn)
{
auto loop = MakeLoop();
loop.Overdub();
loop.PunchOut(); // OVERDUBBING, not PUNCHEDIN - must be ignored
ASSERT_EQ(Loop::STATE_OVERDUBBING, loop.PlayState());
}

TEST(Loop, StateTransition_OverdubbingToOverdubbingRecording)
{
auto loop = MakeLoop();
const auto loopLength = 50ul;
loop.Overdub();
WriteData(loop, loopLength);
loop.Play(constants::MaxLoopFadeSamps, loopLength, true);
ASSERT_EQ(Loop::STATE_OVERDUBBINGRECORDING, loop.PlayState());
}

TEST(Loop, StateTransition_PunchedInToOverdubbingRecording)
{
auto loop = MakeLoop();
const auto loopLength = 50ul;
loop.Overdub();
loop.PunchIn();
WriteData(loop, loopLength);
loop.Play(constants::MaxLoopFadeSamps, loopLength, true);
ASSERT_EQ(Loop::STATE_OVERDUBBINGRECORDING, loop.PlayState());
}

TEST(Loop, StateTransition_OverdubbingRecordingToPlaying)
{
auto loop = MakeLoop();
const auto loopLength = 50ul;
loop.Overdub();
WriteData(loop, loopLength);
loop.Play(constants::MaxLoopFadeSamps, loopLength, true);
loop.EndRecording();
ASSERT_EQ(Loop::STATE_PLAYING, loop.PlayState());
}

TEST(Loop, StateTransition_DitchResetsFromRecording)
{
auto loop = MakeLoop();
loop.Record();
loop.Ditch();
ASSERT_EQ(Loop::STATE_INACTIVE, loop.PlayState());
}

TEST(Loop, StateTransition_DitchResetsFromPlaying)
{
auto loop = MakeLoop();
const auto loopLength = 50ul;
RecordAndPlay(loop, loopLength, false);
loop.Ditch();
ASSERT_EQ(Loop::STATE_INACTIVE, loop.PlayState());
}

TEST(Loop, StateTransition_DitchIgnoredWhenInactive)
{
auto loop = MakeLoop();
loop.Ditch(); // already INACTIVE - must be ignored
ASSERT_EQ(Loop::STATE_INACTIVE, loop.PlayState());
}

// -- Recording-behaviour tests ----------------------------------------------

TEST(Loop, Recording_DoesNotWriteDataWhenInactive)
{
const auto loopLength = 50ul;

auto loop = MakeLoop();
// Attempt to write without entering a recording state
WriteData(loop, loopLength, 1.0f);

// Buffer is empty so Play() must reset to INACTIVE
loop.Play(constants::MaxLoopFadeSamps, loopLength, false);
ASSERT_EQ(Loop::STATE_INACTIVE, loop.PlayState());
}

TEST(Loop, Overdub_IgnoresAdcUntilPunchIn)
{
const auto loopLength = 50ul;
const auto blockSize = 11u;

auto sink = std::make_shared<MultiChannelCaptureSink>(blockSize);

auto loop = MakeLoop();
loop.Overdub();
WriteData(loop, loopLength, base::Audible::AUDIOSOURCE_ADC, 1.0f);
loop.Play(constants::MaxLoopFadeSamps, loopLength, true);
ASSERT_EQ(Loop::STATE_OVERDUBBINGRECORDING, loop.PlayState());

PlayOneBlock(loop, sink, blockSize);

ASSERT_FALSE(HasNonZeroSample(sink->Samples()));
}

TEST(Loop, PunchedIn_MixesBounceWithAdc)
{
const auto loopLength = 50ul;
const auto blockSize = 11u;
const auto adcValue = 0.25f;
const auto bounceValue = 0.5f;
const auto totalRecordSamps = constants::MaxLoopFadeSamps + loopLength;

auto sink = std::make_shared<MultiChannelCaptureSink>(blockSize);

auto loop = MakeLoop();
loop.Overdub();
loop.PunchIn();

std::vector<float> adcData(totalRecordSamps, adcValue);
AudioWriteRequest adcRequest;
adcRequest.samples = adcData.data();
adcRequest.numSamps = static_cast<unsigned int>(totalRecordSamps);
adcRequest.stride = 1;
adcRequest.fadeCurrent = 0.0f;
adcRequest.fadeNew = 1.0f;
adcRequest.source = base::Audible::AUDIOSOURCE_ADC;
loop.OnBlockWrite(adcRequest, 0);

std::vector<float> bounceData(totalRecordSamps, bounceValue);
AudioWriteRequest bounceRequest;
bounceRequest.samples = bounceData.data();
bounceRequest.numSamps = static_cast<unsigned int>(totalRecordSamps);
bounceRequest.stride = 1;
bounceRequest.fadeCurrent = 1.0f;
bounceRequest.fadeNew = 1.0f;
bounceRequest.source = base::Audible::AUDIOSOURCE_BOUNCE;
loop.OnBlockWrite(bounceRequest, 0);

loop.EndWrite(static_cast<unsigned int>(totalRecordSamps), true);

loop.Play(constants::MaxLoopFadeSamps, loopLength, true);
ASSERT_EQ(Loop::STATE_OVERDUBBINGRECORDING, loop.PlayState());

PlayOneBlock(loop, sink, blockSize);

EXPECT_NEAR(adcValue + bounceValue, sink->Samples().at(0), 1e-6f);
ASSERT_NE(adcValue, sink->Samples().at(0));
ASSERT_NE(bounceValue, sink->Samples().at(0));
}

TEST(Loop, PunchedIn_BounceAfterPunchOutRestoresBounce)
{
// After punch-out (back to OVERDUBBING), bounce writes must resume normally.
const auto loopLength = 50ul;
const auto blockSize = 11u;
const auto bounceValue = 0.5f;

auto sink = std::make_shared<MultiChannelCaptureSink>(blockSize);

auto loop = MakeLoop();
loop.Overdub();
loop.PunchIn();
loop.PunchOut();  // back to OVERDUBBING
// Writing bounce in OVERDUBBING state must succeed
WriteData(loop, loopLength, base::Audible::AUDIOSOURCE_BOUNCE, bounceValue);
loop.Play(constants::MaxLoopFadeSamps, loopLength, true);
ASSERT_EQ(Loop::STATE_OVERDUBBINGRECORDING, loop.PlayState());

PlayOneBlock(loop, sink, blockSize);

ASSERT_FLOAT_EQ(bounceValue, sink->Samples().at(0));
}

// -- Playback-behaviour tests -----------------------------------------------

TEST(Loop, Playback_NoOutputInRecordingState)
{
    const auto blockSize = 11u;
    test::AudioCaptureSink sink(blockSize);

    auto loop = MakeLoop();
    loop.Record();
    // Still recording - _loopLength is 0 so WriteBlock should return early without writing
    // We test this by calling ReadBlock directly (WriteBlock calls ReadBlock internally)
    float tempBuf[constants::MaxBlockSize];
    auto sampsRead = loop.ReadBlock(tempBuf, 0, blockSize);

    // Should return 0 since we're in RECORDING state (not a playing state)
    ASSERT_EQ(0u, sampsRead);
    // Sink should remain empty since no audio was written
    ASSERT_FALSE(HasNonZeroSample(sink.Samples()));
}

TEST(Loop, Playback_ProducesOutputInPlayingState)
{
    const auto loopLength = 50ul;
    const auto blockSize = 11u;

    auto sink = std::make_shared<MultiChannelCaptureSink>(blockSize);

    auto loop = MakeLoop();
    RecordAndPlay(loop, loopLength, false, 1.0f);
    ASSERT_EQ(Loop::STATE_PLAYING, loop.PlayState());

    PlayOneBlock(loop, sink, blockSize);

    ASSERT_TRUE(HasNonZeroSample(sink->Samples()));
}

TEST(Loop, Playback_ProducesOutputInPlayingRecordingState)
{
    const auto loopLength = 50ul;
    const auto blockSize = 11u;

    auto sink = std::make_shared<MultiChannelCaptureSink>(blockSize);

    auto loop = MakeLoop();
    RecordAndPlay(loop, loopLength, true, 1.0f);  // PLAYINGRECORDING
    ASSERT_EQ(Loop::STATE_PLAYINGRECORDING, loop.PlayState());

    PlayOneBlock(loop, sink, blockSize);

    ASSERT_TRUE(HasNonZeroSample(sink->Samples()));
}

TEST(Loop, Playback_ProducesOutputInOverdubbingRecordingState)
{
    const auto loopLength = 50ul;
    const auto blockSize = 11u;

    auto sink = std::make_shared<MultiChannelCaptureSink>(blockSize);

    auto loop = MakeLoop();
    loop.Overdub();
    WriteData(loop, loopLength, base::Audible::AUDIOSOURCE_BOUNCE, 1.0f);
    loop.Play(constants::MaxLoopFadeSamps, loopLength, true);  // OVERDUBBINGRECORDING
    ASSERT_EQ(Loop::STATE_OVERDUBBINGRECORDING, loop.PlayState());

    PlayOneBlock(loop, sink, blockSize);

	ASSERT_TRUE(HasNonZeroSample(sink->Samples()));
}

TEST(Loop, Playback_ProducesOutputInPunchedInState)
{
	const auto loopLength = 50ul;
	const auto blockSize = 11u;

	auto sink = std::make_shared<MultiChannelCaptureSink>(blockSize);

	auto loop = MakeLoop();
	loop.Overdub();
	WriteData(loop, loopLength, base::Audible::AUDIOSOURCE_BOUNCE, 1.0f);
	loop.PunchIn();
	loop.Play(constants::MaxLoopFadeSamps, loopLength, false);
	ASSERT_EQ(Loop::STATE_OVERDUBBINGRECORDING, loop.PlayState());
	ASSERT_TRUE(loop.IsPunchInActive());

	PlayOneBlock(loop, sink, blockSize);

	ASSERT_TRUE(HasNonZeroSample(sink->Samples()));
}

TEST(Loop, PunchOutAfterPlayKeepsPlaybackWhileStoppingAdcCapture)
{
	const auto loopLength = 50ul;
	const auto blockSize = 11u;

	auto sink = std::make_shared<MultiChannelCaptureSink>(blockSize);

	auto loop = MakeLoop();
	loop.Overdub();
	loop.PunchIn();
	WriteData(loop, loopLength, base::Audible::AUDIOSOURCE_BOUNCE, 1.0f);
	loop.Play(constants::MaxLoopFadeSamps, loopLength, true);
	ASSERT_EQ(Loop::STATE_OVERDUBBINGRECORDING, loop.PlayState());
	ASSERT_TRUE(loop.IsPunchInActive());

	loop.PunchOut();
	ASSERT_FALSE(loop.IsPunchInActive());
	ASSERT_EQ(Loop::STATE_OVERDUBBINGRECORDING, loop.PlayState());

	PlayOneBlock(loop, sink, blockSize);
	ASSERT_TRUE(HasNonZeroSample(sink->Samples()));

	auto before = loop.ExportSamples();
	float adcBuf[8] = { 0.25f, 0.25f, 0.25f, 0.25f, 0.25f, 0.25f, 0.25f, 0.25f };
	AudioWriteRequest adcRequest;
	adcRequest.samples = adcBuf;
	adcRequest.numSamps = 8u;
	adcRequest.stride = 1;
	adcRequest.fadeCurrent = 0.0f;
	adcRequest.fadeNew = 1.0f;
	adcRequest.source = base::Audible::AUDIOSOURCE_ADC;
	loop.OnBlockWrite(adcRequest, 0);
	auto after = loop.ExportSamples();
	ASSERT_EQ(before, after);
}

// Regression: when loopLength is quantised upward so that logicalBufSize >
// physBufSize, Play() must clamp _playIndex to physBufSize-1 rather than
// logicalBufSize-1 so that subsequent ReadBlock calls never seek into
// unallocated buffer positions.
TEST(Loop, Play_IndexClampedToPhysicalBufferWhenQuantisedUp)
{
    // physLoopLength samples are actually recorded; quantizedLoopLength is
    // larger (simulating clock quantisation that added extra samples).
    const auto physLoopLength = 50ul;
    const auto quantizedLoopLength = 100ul;  // 50 extra unrecorded samples
    const auto physBufSize = physLoopLength + static_cast<unsigned long>(constants::MaxLoopFadeSamps);
    const auto blockSize = 8u;

    auto loop = MakeLoopProbe();
    loop.Record();
    WriteData(loop, physLoopLength, 1.0f);   // physBufSize samples in bank

    // Pass an index that is beyond the physical buffer (in the unrecorded tail).
    const auto indexPastEnd = physBufSize + 5ul;
    loop.Play(indexPastEnd, quantizedLoopLength, /*continueRecording=*/true);

    // _playIndex must be clamped to the last valid physical index.
    EXPECT_EQ(physBufSize - 1ul, loop.PlayIndex());

    // ReadBlock must not crash and must produce some output (zero-filled for
    // unrecorded tail positions is acceptable; non-crash is the key assertion).
    float tempBuf[constants::MaxBlockSize]{};
    auto sampsRead = loop.ReadBlock(tempBuf, 0, blockSize);
    EXPECT_GT(sampsRead, 0u);
}

// Regression: when the passed index is within the physical buffer but still
// within the larger quantised logical range, Play() must NOT clamp it.
TEST(Loop, Play_IndexUnchangedWhenWithinPhysicalBuffer)
{
    const auto physLoopLength = 50ul;
    const auto quantizedLoopLength = 100ul;
    const auto physBufSize = physLoopLength + static_cast<unsigned long>(constants::MaxLoopFadeSamps);

    auto loop = MakeLoopProbe();
    loop.Record();
    WriteData(loop, physLoopLength, 1.0f);

    // Pass an index well within the physical buffer.
    const auto normalIndex = static_cast<unsigned long>(constants::MaxLoopFadeSamps);
    loop.Play(normalIndex, quantizedLoopLength, /*continueRecording=*/true);

    // _playIndex must be unchanged.
    EXPECT_EQ(normalIndex, loop.PlayIndex());
}

// Regression: logical loop indexing must keep the MaxLoopFadeSamps offset.
// If Play() clamps against loopLength alone (without the fade offset), a valid
// tail index in the logical buffer would be incorrectly clamped.
TEST(Loop, Play_IndexAtLogicalTailPreservesFadeOffset)
{
    const auto loopLength = 50ul;
    const auto logicalBufSize = loopLength + static_cast<unsigned long>(constants::MaxLoopFadeSamps);

    auto loop = MakeLoopProbe();
    loop.Record();
    WriteData(loop, loopLength, 1.0f);

    const auto logicalTailIndex = logicalBufSize - 1ul;
    loop.Play(logicalTailIndex, loopLength, /*continueRecording=*/true);

    EXPECT_EQ(logicalTailIndex, loop.PlayIndex());
}

TEST(Loop, WrapXfade_ConstantInputNoGainBump) {
    const auto fadeSamps = constants::DefaultFadeSamps;
    const auto loopLength = 50ul;
    const auto totalRecordSamps = constants::MaxLoopFadeSamps + loopLength;
    const float inputVal = 0.5f;

    // blockSize spans twice the fade window to guarantee the full xfade
    // region is captured (fadeSamps samples before wrap + fadeSamps after).
    const unsigned int blockSize = fadeSamps * 2u;

    WireMixBehaviourParams mixBehaviour;
    mixBehaviour.Channels = { 0 };
    auto mixerParams = Loop::GetMixerParams({ 80, 80 }, mixBehaviour);

    LoopParams loopParams;
    loopParams.Wav = "test";
    loopParams.FadeSamps = fadeSamps;

    Loop loop(loopParams, mixerParams);
    loop.Record();

    // Write data using block API
    std::vector<float> recordData(totalRecordSamps, inputVal);
    AudioWriteRequest writeReq;
    writeReq.samples = recordData.data();
    writeReq.numSamps = static_cast<unsigned int>(totalRecordSamps);
    writeReq.stride = 1;
    writeReq.fadeCurrent = 0.0f;
    writeReq.fadeNew = 1.0f;
    writeReq.source = base::Audible::AUDIOSOURCE_ADC;
    loop.OnBlockWrite(writeReq, 0);
    loop.EndWrite(static_cast<unsigned int>(totalRecordSamps), true);

    // Start playback just before the crossfade region so the captured block
    // straddles the entire fade window.
    auto startIndex = constants::MaxLoopFadeSamps + loopLength - fadeSamps;
    loop.Play(startIndex, loopLength, false);

    auto sink = std::make_shared<MultiChannelCaptureSink>(blockSize);
    loop.WriteBlock(sink, std::shared_ptr<base::BounceWriter>(), 0, blockSize);
    loop.EndMultiPlay(blockSize);
    sink->EndMultiWrite(blockSize, true, base::Audible::AUDIOSOURCE_ADC);

    const auto& samples = sink->Samples();
    for (unsigned int s = 0; s < blockSize; s++)
    {
        EXPECT_NEAR(samples[s], inputVal, 1e-5f)
            << "Gain bump at crossfade sample " << s;
    }
}

// -- Two-loop sync test ------------------------------------------------------
// Two loops loaded with identical content and started at the same play position
// (simulating a second loop recording the same source) must produce sample-
// identical output — the L-channel loop and R-channel loop stay in phase.
TEST(Loop, TwoLoopsWithSameContentProduceSameSamples)
{
    const auto loopLength = 50ul;
    const auto blockSize = 11u;
    const auto totalRecordSamps = constants::MaxLoopFadeSamps + loopLength;

    // Non-uniform ramp in the loop body so any phase offset would be detected.
    std::vector<float> seedData(totalRecordSamps, 0.0f);
    for (auto i = 0u; i < loopLength; i++)
        seedData[constants::MaxLoopFadeSamps + i] = static_cast<float>(i + 1) * 0.01f;

    const auto seedLoop = [&](Loop& loop)
    {
        loop.Record();
        AudioWriteRequest writeReq;
        writeReq.samples    = seedData.data();
        writeReq.numSamps   = static_cast<unsigned int>(totalRecordSamps);
        writeReq.stride     = 1;
        writeReq.fadeCurrent = 0.0f;
        writeReq.fadeNew    = 1.0f;
        writeReq.source     = base::Audible::AUDIOSOURCE_ADC;
        loop.OnBlockWrite(writeReq, 0);
        loop.EndWrite(static_cast<unsigned int>(totalRecordSamps), true);
        loop.Play(constants::MaxLoopFadeSamps, loopLength, false);
    };

    auto loopL = MakeLoop();
    auto loopR = MakeLoop();
    seedLoop(loopL);
    seedLoop(loopR);

    auto sinkL = std::make_shared<MultiChannelCaptureSink>(blockSize);
    auto sinkR = std::make_shared<MultiChannelCaptureSink>(blockSize);
    PlayOneBlock(loopL, sinkL, blockSize);
    PlayOneBlock(loopR, sinkR, blockSize);

    const auto& samplesL = sinkL->Samples();
    const auto& samplesR = sinkR->Samples();
    for (auto s = 0u; s < blockSize; s++)
        EXPECT_FLOAT_EQ(samplesL[s], samplesR[s]) << "sample " << s;
}

TEST(Loop, ShortBodySignedReadOffsetsNeverAddressPoisonedFadePrefixOrAdvancePhase)
{
	constexpr unsigned long length = 17ul, phase = 7ul;
	static_assert(constants::MaxLoopFadeSamps > length * 100ul);
	std::vector<float> data(constants::MaxLoopFadeSamps + length, 50.0f);
	for (auto i = 0ul; i < length; ++i) data[constants::MaxLoopFadeSamps + i] = static_cast<float>(i + 1ul) / 20.0f;
	for (const auto phaseOffset : {0, 5, -7})
	{
		SCOPED_TRACE(phaseOffset);
		LoopParams params; params.FadeSamps = 0u;
		AudioMixerParams mixer;
		WireMixBehaviourParams wire; wire.Channels = {0u}; mixer.Behaviour = wire;
		Loop loop(params, mixer);
		loop.Record();
		AudioWriteRequest request;
		request.samples = data.data(); request.numSamps = static_cast<unsigned int>(data.size());
		request.fadeNew = 1.0f; request.source = base::Audible::AUDIOSOURCE_ADC;
		loop.OnBlockWrite(request, 0); loop.EndWrite(request.numSamps, true);
		loop.Play(constants::MaxLoopFadeSamps + phase, length, false);
		loop.SetPlaybackOffsetSamps(phaseOffset);
		const auto expected = [&](int offset, unsigned int frame)
		{
			auto body = (static_cast<std::int64_t>(phase) + static_cast<std::int64_t>(offset)
				- phaseOffset + frame) % static_cast<std::int64_t>(length);
			if (body < 0) body += length;
			return data[constants::MaxLoopFadeSamps + static_cast<std::size_t>(body)];
		};
		for (const auto offset : {0, 1, -1, 170, -170, -79623,
			(std::numeric_limits<int>::min)(), (std::numeric_limits<int>::max)()})
		{
			SCOPED_TRACE(offset);
			float first = 0.0f, repeated = 0.0f;
			ASSERT_EQ(1u, loop.ReadBlock(&first, offset, 1u));
			ASSERT_EQ(1u, loop.ReadBlock(&repeated, offset, 1u));
			EXPECT_FLOAT_EQ(expected(offset, 0u), first);
			EXPECT_FLOAT_EQ(first, repeated);
			EXPECT_EQ(phase, loop.BodyPlayIndex());
		}
		std::array<float, 5u> seam{};
		const auto seamOffset = static_cast<int>(length - 1ul - phase) + phaseOffset;
		ASSERT_EQ(seam.size(), loop.ReadBlock(seam.data(), seamOffset, static_cast<unsigned int>(seam.size())));
		for (auto i = 0u; i < seam.size(); ++i) EXPECT_FLOAT_EQ(expected(seamOffset, i), seam[i]);
		EXPECT_EQ(phase, loop.BodyPlayIndex());
	}
}

class FreezeDelay final : public test::InertVstPlugin
{
public:
    void ProcessBlock(float* data, int frames) noexcept override
    {
        ++Calls;
        for (auto i = 0; i < frames; ++i)
        {
            const auto input = data[i];
            data[i] = Previous;
            Previous = input;
        }
    }
    bool MidiBlockWasProcessed() const noexcept override { return !Skip; }
    float Previous = 0.0f;
    unsigned int Calls = 0u;
    bool Skip = false;
};

TEST(Loop, FreezeCapturesOnePostEffectLapWithoutChangingRenderOrAllocating)
{
    for (auto length : {1u, 3u, 31u, 127u})
    {
        SCOPED_TRACE(length);
        auto loop = MakeLoop();
        RecordAndPlay(loop, length, false, 0.5f);
        loop.SetBodyPlayIndex(length / 2u);
        auto sink = std::make_shared<MultiChannelCaptureSink>(1024u);
        auto fx = std::make_shared<FreezeDelay>();
        vst::VstChain chain;
        chain.AddPlugin(fx);
        auto& freeze = chain.Freeze();
        const vst::RackFreeze::Format layout{length, 1u, loop.AudioSourceGeneration()};
        ASSERT_FALSE(freeze.Prepare(layout, 1u, length * sizeof(float)));
        const auto pass = freeze.Prepare(layout, 2u, 4096u);
        ASSERT_TRUE(pass);
        ASSERT_FALSE(freeze.Prepare(layout, 3u, 4096u));
        auto total = 0u;
        {
#ifdef _DEBUG
            CallbackAllocationProbe probe;
#endif
            for (auto block : {5u, 13u, 67u, 179u, 193u})
            {
                loop.WriteBlock(sink, nullptr, 0, block, nullptr, 0u, 0, 0u, &chain, true);
                loop.EndMultiPlay(block);
                sink->EndMultiWrite(block, true, base::Audible::AUDIOSOURCE_ADC);
                total += block;
            }
        }
#ifdef _DEBUG
        EXPECT_EQ(0u, CallbackAllocationProbe::Allocations);
        EXPECT_EQ(0u, CallbackAllocationProbe::Frees);
#endif
        EXPECT_EQ(5u, fx->Calls);
        EXPECT_EQ((total + length / 2u) % length, loop.BodyPlayIndex());
        ASSERT_EQ(vst::RackFreeze::State::Checking, pass->Status.load());
        EXPECT_EQ(length, pass->Copied.load());
        EXPECT_EQ(0.0, pass->Audio.Origin);
        EXPECT_EQ(std::vector<float>(length, 0.5f), pass->Audio.Samples);
        EXPECT_EQ(0.0f, sink->Samples().front());
        EXPECT_FLOAT_EQ(0.5f, sink->Samples()[total - 1u]);
        freeze.Cancel();
        EXPECT_FALSE(freeze.Active());
        EXPECT_EQ(vst::RackFreeze::State::Cancelled, pass->Status.load());
        auto retry = freeze.Prepare(layout, 3u, 4096u);
        ASSERT_TRUE(retry);
        fx->Skip = true;
        loop.WriteBlock(sink, nullptr, 0, 5u, nullptr, 0u, 0, 0u, &chain, true);
        EXPECT_EQ(vst::RackFreeze::State::Skipped, retry->Status.load());
        freeze.Cancel();
        retry = freeze.Prepare(layout, 4u, 4096u);
        ASSERT_TRUE(retry);
        loop.Reset();
        fx->Skip = false;
        loop.WriteBlock(sink, nullptr, 0, 5u, nullptr, 0u, 0, 0u, &chain, true);
        EXPECT_EQ(vst::RackFreeze::State::Changed, retry->Status.load());
    }
}

TEST(Loop, FreezeSplitsUnevenBlocksAtWrapAndKeepsReferenceWindows)
{
    vst::RackFreeze freeze;
    const vst::RackFreeze::Format layout{7u, 1u, 123u};
    const auto pass = freeze.Prepare(layout, 1u, 4096u);
    ASSERT_TRUE(pass);
    std::array<float, 32> samples{};
    samples[13] = 0.75f;
    auto offset = 0u;
    for (auto block : {3u, 8u, 4u, 17u})
    {
        float* channel[]{samples.data() + offset};
        freeze.Observe(layout, std::fmod(2.25 + offset, 7.0), true, true, channel, block);
        offset += block;
    }
    ASSERT_EQ(vst::RackFreeze::State::Checking, pass->Status.load());
    EXPECT_EQ(0.25, pass->Audio.Origin);
    EXPECT_EQ((std::vector<float>{0, 0.75f, 0, 0, 0, 0, 0}), pass->Audio.Samples);
    EXPECT_EQ(7u, pass->Following);
}

TEST(Loop, FreezeAdoptsAtCurrentPhaseAndRetainsOnlyAcknowledgedPrints)
{
    auto loop = MakeLoop();
    RecordAndPlay(loop, 37u, false, 0.25f);
    loop.SetBodyPlayIndex(11u);
    auto sink = std::make_shared<MultiChannelCaptureSink>(4608u);
    auto fx = std::make_shared<FreezeDelay>();
    vst::VstChain chain;
    chain.AddPlugin(fx);
    auto& freeze = chain.Freeze();
    auto pass = freeze.Prepare({37u, 1u, loop.AudioSourceGeneration()}, 42u, 4096u);
    ASSERT_TRUE(pass);
    auto play = [&](unsigned int frames) {
        loop.WriteBlock(sink, nullptr, 0, frames, nullptr, 0u, 0, 0u, &chain, true);
        loop.EndMultiPlay(frames);
        sink->EndMultiWrite(frames, true, base::Audible::AUDIOSOURCE_ADC);
    };
    play(133u);
    play(165u);
    EXPECT_FALSE(freeze.Validate(41u));
    ASSERT_TRUE(freeze.Validate(42u));
    EXPECT_FALSE(freeze.Frozen());
    play(17u);
    ASSERT_TRUE(freeze.Frozen());
    freeze.Cancel();
    play(83u);
    EXPECT_EQ(3u, fx->Calls);
    EXPECT_EQ((11u + 133u + 165u + 17u + 83u) % 37u, loop.BodyPlayIndex());
    EXPECT_FLOAT_EQ(0.25f, sink->Samples()[397u]);
    loop.Mute();
    play(4096u);
    // Preserve the mixer's ordinary exponential mute ramp.
    EXPECT_GT(sink->Samples()[398u], 0.0f);
    EXPECT_NEAR(0.0f, sink->Samples()[4493u], 1e-7f);
    EXPECT_EQ(3u, fx->Calls);
}

TEST(Loop, FreezePreservesAttacksAndRejectsAddedStepsAndNonfiniteSamples)
{
    using Freeze = vst::RackFreeze;
    for (auto variant : {0, 1, 2})
    {
        Freeze freeze;
        const Freeze::Format layout{8u, 1u, 1u};
        auto pass = freeze.Prepare(layout, 9u, 4096u);
        ASSERT_TRUE(pass);
        std::array<float, 24> samples{};
        if (variant == 0) samples[0] = samples[8] = samples[16] = 1.0f;
        if (variant == 1) std::fill(samples.begin() + 12, samples.end(), 0.5f);
        if (variant == 2) samples[11] = std::numeric_limits<float>::quiet_NaN();
        float* channel[]{samples.data()};
        freeze.Observe(layout, 0.0, true, true, channel, 24u);
        EXPECT_EQ(variant == 0, freeze.Validate(9u));
        if (variant) continue;
        freeze.Observe(layout, 0.0, true, true, channel, 8u);
        ASSERT_TRUE(freeze.Read(channel, 8u, 5.0, {}));
        for (auto i = 0u; i < 8u; ++i) EXPECT_FLOAT_EQ(i == 3u ? 1.0f : 0.0f, samples[i]);
    }
}
