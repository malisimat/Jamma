#include "gtest/gtest.h"
#include "../../TestPaths.h"
#include "engine/Scene.h"
#include "io/IoSessionExporter.h"
#include <array>
#include <cmath>
#include <chrono>
#include <thread>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>

#include <memory>
#include <string>
#include <vector>

#include "base/AudioSink.h"
#include "engine/Loop.h"
#include "engine/Station.h"
#include "engine/Trigger.h"
#include "engine/Quantiser.h"
#include "gui/QuantiserController.h"
#include "io/UserConfig.h"
#include "engine/LoopTake.h"
#include "io/JamFile.h"
#include "ninjam/NinjamLoopAlignment.h"
#include "utils/Timer.h"
#include "../midi/MidiTestSinks.h"

namespace engine
{
class SceneTimingRestoreTestAccess
{
public:
    static std::shared_ptr<utils::Timer> Clock(const Scene& scene) { return scene._quantisation.Clock(); }
};
}

using audio::MergeMixBehaviourParams;
using base::AudioWriteRequest;
using base::Audible;
using engine::LoopTake;
using engine::LoopTakeParams;
using utils::Timer;

class TimingTestLoopTake : public LoopTake
{
public:
	TimingTestLoopTake(LoopTakeParams params, audio::AudioMixerParams mixerParams) :
		LoopTake(params, mixerParams)
	{
	}

	void SetMidiVisualPosition(unsigned long position, unsigned long length)
	{
		_midiVisualPlayIndex.store(position, std::memory_order_relaxed);
		_midiVisualLoopLength.store(length, std::memory_order_relaxed);
	}

	unsigned long MidiVisualPosition() const
	{
		return _midiVisualPlayIndex.load(std::memory_order_relaxed);
	}

	void InvalidateMidiSceneAnchor()
	{
		_hasMidiSceneAnchor.store(false, std::memory_order_release);
	}

    void PublishCompletionStateBeforeLoopNormalization()
    {
        // Exact first operation of EndRecording, paused before its loop traversal.
        _state.store(STATE_PLAYING, std::memory_order_release);
    }

    void OnBlockWriteChannel(unsigned int channel, const AudioWriteRequest& request, int offset) override
    {
        if (request.source == Audible::AUDIOSOURCE_MIXER)
            RenderedSamples += request.numSamps;
        LoopTake::OnBlockWriteChannel(channel, request, offset);
    }

    unsigned int RenderedSamples = 0u;
};

TEST(TemporaryPlayback, CompletionPublicationBetweenChannelNormalizationsKeepsRendering)
{
    LoopTakeParams params;
    params.Size = {100, 100};
    params.FadeSamps = 0u;
    audio::MergeMixBehaviourParams merge;
    auto take = std::make_shared<TimingTestLoopTake>(params, LoopTake::GetMixerParams(params.Size, merge));
    constexpr auto trigger = 1000u;
    constexpr auto length = 64u;
    constexpr auto count = 4u;
    take->ConfigureTriggerCapture({trigger, -8, 10000u, 0u, 0u});
    take->Record({0u, 1u}, "completion-interleave");
    take->CommitChanges();
    take->BeginCaptureAudioBoundary(trigger, 0u, 0u);
    take->Play(constants::MaxLoopFadeSamps, length, 0u);
    const auto loops = take->GetLoops();
    ASSERT_EQ(2u, loops.size());
    std::vector<float> selected(length, 0.25f);
    AudioWriteRequest request;
    request.samples = selected.data();
    request.numSamps = length;
    request.fadeNew = 1.0f;
    request.fadeCurrent = 0.0f;
    request.stride = 1u;
    request.source = Audible::AUDIOSOURCE_ADC;
    for (const auto& loop : loops)
    {
        loop->OnBlockWrite(request, 0);
        loop->SetBodyPlayIndex(length - 8u);
        ASSERT_TRUE(loop->TriggerCaptureComplete());
    }
    ASSERT_FALSE(take->AudioCaptureReady(count));
    audio::InputHistoryChannel channels[2]{};
    const audio::DacRenderContext dac{{channels, 2u, 0u, 0u, trigger, trigger}};
    auto destination = std::make_shared<base::MultiAudioSink>();
    const auto render = [&]() {
        take->RenderedSamples = 0u;
        take->WriteBlock(destination, nullptr, 0, count, &dac);
        EXPECT_EQ(2u * count, take->RenderedSamples);
    };
    render();
    take->PublishCompletionStateBeforeLoopNormalization();
    render();
    loops[0]->EndRecording();
    ASSERT_FALSE(take->AudioCaptureReady(count));
    render();
    loops[1]->EndRecording();
    ASSERT_TRUE(take->AudioCaptureReady(count));
    render();
}

TEST(TemporaryPlayback, MixedMidiOnlyCancelledAndDitchedTakesKeepRecordedOnlyRouting)
{
    for (auto route = 0u; route < 4u; ++route)
    {
        SCOPED_TRACE(route);
        LoopTakeParams params;
        params.Size = {100, 100};
        params.FadeSamps = 0u;
        audio::MergeMixBehaviourParams merge;
        auto take = std::make_shared<TimingTestLoopTake>(params, LoopTake::GetMixerParams(params.Size, merge));
        take->ConfigureTriggerCapture({1000u, 0, 10000u, 0u, 0u});
        const bool midi = route < 2u;
        take->Record(route == 1u ? std::vector<unsigned int>{} : std::vector<unsigned int>{0u},
            "unsupported-temporary-route", midi ? std::vector<unsigned int>{0u} : std::vector<unsigned int>{},
            midi ? std::vector<std::string>{"keys"} : std::vector<std::string>{});
        take->CommitChanges();
        take->BeginCaptureAudioBoundary(1000u, 0u, 0u);
        take->Play(constants::MaxLoopFadeSamps, 64u, 0u);
        if (route == 2u) take->CancelCapture();
        if (route == 3u) take->Ditch();
        unsigned int reads = 0u;
        audio::InputHistoryChannel channel{};
        const audio::DacRenderContext dac{{&channel, 1u, 0u, 0u, 1000u, 1000u, &reads}};
        auto destination = std::make_shared<base::MultiAudioSink>();
        const auto ready = take->AudioCaptureReady(4u);
        take->WriteBlock(destination, nullptr, 0, 4u);
        const auto baseline = take->RenderedSamples;
        take->RenderedSamples = 0u;
        take->WriteBlock(destination, nullptr, 0, 4u, &dac);
        EXPECT_EQ(baseline, take->RenderedSamples);
        EXPECT_EQ(ready, take->AudioCaptureReady(4u));
        EXPECT_EQ(0u, reads);
    }
}

class TemporaryTimingLoop final : public engine::Loop
{
public:
    TemporaryTimingLoop(engine::LoopParams params, audio::AudioMixerParams mixer) : Loop(params, mixer) {}

    bool InstallSpectralSourceForEligibilityTest()
    {
        auto source = std::make_shared<spectral::SpectralSource>();
        source->Identity = _audioSourceIdentity;
        source->Generation = AudioSourceGeneration();
        source->Layout = {64u, 64u, 0u, 48000.0f};
        source->Samples.resize(source->Layout.StoredSampleCount(), 0.5f);
        auto pcm = std::make_shared<spectral::SpectralPcm>();
        pcm->Source = source;
        std::string reason;
        auto playback = spectral::SpectralPlaybackSnapshot::Create(pcm, nullptr, 1u, 1u, 1u, reason);
        if (!playback) return false;
        _spectralPlayback.store(std::move(playback));
        _activeSpectral = _spectralPlayback.borrow();
        return static_cast<bool>(_activeSpectral);
    }
};

TEST(TemporaryPlayback, SpectralAndPrepassPaddingKeepOriginalLoopReadinessAndNeverReadHistory)
{
    for (const auto spectralSource : {false, true})
    {
        SCOPED_TRACE(spectralSource);
        engine::LoopParams params;
        params.FadeSamps = spectralSource ? 0u : 16u;
        audio::WireMixBehaviourParams wire;
        wire.Channels = {0u};
        auto loop = std::make_shared<TemporaryTimingLoop>(params, engine::Loop::GetMixerParams({80, 80}, wire));
        loop->Record();
        loop->ConfigureTriggerCapture(constants::MaxLoopFadeSamps - 8, true, false);
        ASSERT_TRUE(loop->SetTriggerCaptureLength(64u));
        loop->Play(constants::MaxLoopFadeSamps, 64u, true);
        if (spectralSource) ASSERT_TRUE(loop->InstallSpectralSourceForEligibilityTest());
        else loop->SetBodyPlayIndex(48u); // this request touches unproved prepass padding
        ASSERT_FALSE(loop->CanUseTemporaryPlayback(loop->BodyPlayIndex(), 4u));
        ASSERT_FALSE(loop->TriggerCaptureReady(loop->BodyPlayIndex(), 4u));
        unsigned int reads = 0u;
        audio::InputHistoryChannel channel{};
        const audio::DacRenderContext dac{{&channel, 1u, 0u, 0u, 1000u, 1000u, &reads}};
        float baseline[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
        float enabled[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
        EXPECT_EQ(loop->ReadBlock(baseline, 0, 4u), loop->ReadBlock(enabled, 0, 4u, &dac, 1000u, -8));
        for (auto i = 0u; i < 4u; ++i) EXPECT_FLOAT_EQ(baseline[i], enabled[i]);
        EXPECT_FALSE(loop->TriggerCaptureReady(loop->BodyPlayIndex(), 4u));
        EXPECT_EQ(0u, reads);
    }
}

static std::shared_ptr<TimingTestLoopTake> MakeTimingTestLoopTake(const std::string& id = "take-0")
{
	LoopTakeParams params;
	params.Id = id;
	params.Size = { 100, 100 };
	MergeMixBehaviourParams merge;
	auto mixerParams = LoopTake::GetMixerParams(params.Size, merge);
	return std::make_shared<TimingTestLoopTake>(params, mixerParams);
}

TEST(LoopTakeArp, MasterReplacementRebasesRecordedTicksBeforeRateRamp)
{
	auto take = MakeTimingTestLoopTake();
	LoopTake::MidiExportState state;
	state.LoopLengthSamps = 4800;
	state.Quantisation.GrainSamps = 1600;
	state.Quantisation.Fraction = midi::MidiQuantisationFraction::Quarter;
	auto& stream = state.Streams.emplace_back();
	stream.Arp = midi::ArpPattern::Rising(1);
	stream.Loop.LoopLengthSamps = state.LoopLengthSamps;
	stream.Loop.Events[0] = midi::MidiEvent::MakeNoteOn(0, 0, 60, 90);
	stream.Loop.Events[1] = midi::MidiEvent::MakeNoteOff(4799, 0, 60);
	stream.Loop.EventCount = 2;
	ASSERT_TRUE(take->RestoreMidiFromExport(state));
	const auto loop = take->GetMidiLoops().front();
	ASSERT_TRUE(take->PrepareLocalMasterQuantisation(1200, 60));
	const auto oldGrid = loop->ProjectPlaybackEvents();
	ASSERT_FALSE(oldGrid.empty());
	EXPECT_EQ(0u, oldGrid.front().sampleOffset);
	ASSERT_TRUE(take->TryClaimPreparedMidiQuantisationAtAudioBoundary());
	take->ActivatePreparedMidiQuantisationAtAudioBoundary();
	take->ReleasePreparedMidiQuantisationClaimAtAudioBoundary();
	take->CompleteLocalMasterQuantisationOnOwner();

	// Quarter boundaries 300, 600, ... minus the new transport origin.
	const audio::PlaybackRateBlock rate{1.0, 1.75, 32.0, 512u, 1u};
	take->BeginPlaybackRateBlock(rate, 0, nullptr, false);
	test::MidiLoopCapturingOutputSink sink;
	ASSERT_EQ(1u, take->ReadMidiBlock(0, rate.Frames, sink));
	unsigned tick = 240;
	for (const auto& hit : sink.events)
	{
		if (!hit.event.IsNoteOn()) continue;
		const auto frame = hit.event.sampleOffset;
		EXPECT_LE(rate.Advance(frame), tick);
		EXPECT_GT(rate.Advance(frame + 1), tick);
		tick += 300;
	}
	EXPECT_GE(tick, rate.Advance(rate.Frames));
	EXPECT_GT(tick, 240u);
}

TEST(LoopTakeArp, ReopenedDensePhraseRetainsSavedSnappingAndRawTiming)
{
	LoopTake::MidiExportState state;
	state.LoopLengthSamps = 5000000;
	state.Quantisation.Enabled = true;
	state.Quantisation.GrainSamps = 4000;
	auto& stream = state.Streams.emplace_back();
	stream.Arp = midi::ArpPattern::Rising(1);
	stream.Loop.LoopLengthSamps = state.LoopLengthSamps;
	stream.Loop.Events[0] = midi::MidiEvent::MakeNoteOn(200, 0, 60, 80);
	stream.Loop.Events[1] = midi::MidiEvent::MakeNoteOff(4999200, 0, 60);
	stream.Loop.EventCount = 2;
	for (int reopen = 0; reopen < 2; ++reopen)
	{
		auto take = MakeTimingTestLoopTake();
		ASSERT_TRUE(take->RestoreMidiFromExport(state));
		// The session applies its global mode after constructing all takes.
		take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
		ASSERT_TRUE(take->FinishMidiRestore());
		const auto loop = take->GetMidiLoops().front();
		ASSERT_TRUE(loop->ArpTooDense());
		const auto playback = loop->ProjectPlaybackEvents();
		ASSERT_FALSE(playback.empty());
		EXPECT_EQ(0u, playback.front().sampleOffset);
		ASSERT_TRUE(take->SnapshotMidiForExport(state));
		EXPECT_EQ(200u, state.Streams.front().Loop.Events[0].sampleOffset);
		EXPECT_EQ(midi::ArpPattern::Rising(1), state.Streams.front().Arp);
	}
}

TEST(LoopTakeArp, RejectsDenseSiblingBeforeSavingAndAllowsRetryAfterBypass)
{
	auto take = MakeTimingTestLoopTake();
	LoopTake::MidiExportState state;
	state.LoopLengthSamps = 384000;
	state.Quantisation.GrainSamps = 24000;
	state.Quantisation.Fraction = midi::MidiQuantisationFraction::Quarter;
	for (unsigned count : {1u, 11u})
	{
		auto& stream = state.Streams.emplace_back();
		stream.Arp = midi::ArpPattern::Rising(1);
		auto& step = stream.Arp->Steps[0];
		step.Mask = static_cast<std::uint16_t>((1u << count) - 1);
		std::fill_n(step.Velocity.begin(), count, 90);
		stream.Loop.LoopLengthSamps = state.LoopLengthSamps;
		for (unsigned i = 0; i < count; ++i)
			stream.Loop.Events[stream.Loop.EventCount++] = midi::MidiEvent::MakeNoteOn(0, 0, 36 + i, 80);
		for (unsigned i = 0; i < count; ++i)
			stream.Loop.Events[stream.Loop.EventCount++] = midi::MidiEvent::MakeNoteOff(383999, 0, 36 + i);
	}
	ASSERT_TRUE(take->RestoreMidiFromExport(state));
	const auto loops = take->GetMidiLoops();
	ASSERT_EQ(2u, loops.size());
	const auto before = loops[0]->ProjectPlaybackEvents().size();
	ASSERT_GT(before, 2u);
	auto fine = state.Quantisation;
	fine.Fraction = midi::MidiQuantisationFraction::ThirtySecond;
	std::string reason;
	EXPECT_FALSE(take->TryEditMidiGrid(fine, nullptr, &reason));
	EXPECT_NE(std::string::npos, reason.find("stream 2"));
	EXPECT_EQ(before, loops[0]->ProjectPlaybackEvents().size());
	std::string failure;
	EXPECT_FALSE(take->PrepareLocalMasterQuantisation(3000, 0, 0, 0, &failure));
	EXPECT_NE(std::string::npos, failure.find("ARP too dense"));
	take->CancelLocalMasterQuantisationOnOwner();
	EXPECT_EQ(before, loops[0]->ProjectPlaybackEvents().size());
	LoopTake::MidiExportState saved;
	ASSERT_TRUE(take->SnapshotMidiForExport(saved));
	EXPECT_EQ(state.Quantisation.Fraction, saved.Quantisation.Fraction);
	auto restored = MakeTimingTestLoopTake("reopened");
	ASSERT_TRUE(restored->RestoreMidiFromExport(saved));
	const auto reopened = restored->GetMidiLoops();
	ASSERT_EQ(2u, reopened.size());
	for (unsigned i = 0; i < 2; ++i)
	{
		EXPECT_EQ(state.Streams[i].Loop.EventCount, saved.Streams[i].Loop.EventCount);
		EXPECT_EQ(loops[i]->ProjectPlaybackEvents().size(), reopened[i]->ProjectPlaybackEvents().size());
		EXPECT_EQ(state.Streams[i].Arp, reopened[i]->Arp());
	}
	auto bypass = *reopened[1]->Arp();
	bypass.Enabled = false;
	ASSERT_TRUE(reopened[1]->SetArp(bypass));
	const auto oldFirst = reopened[0]->Revision(), oldSecond = reopened[1]->Revision();
	restored->PinMidiDelivery(reopened);
	const bool published = restored->TryEditMidiGrid(fine);
	EXPECT_EQ(oldFirst, reopened[0]->DeliveryState()->Revision);
	EXPECT_EQ(oldSecond, reopened[1]->DeliveryState()->Revision);
	for (const auto& loop : reopened) loop->EndDeliveryBlock();
	ASSERT_TRUE(published);
	EXPECT_GT(reopened[0]->DeliveryState()->Revision, oldFirst);
	EXPECT_GT(reopened[1]->DeliveryState()->Revision, oldSecond);
	EXPECT_GT(reopened[0]->ProjectPlaybackEvents().size(), before);
	EXPECT_EQ(22u, reopened[1]->ProjectPlaybackEvents().size());
}

TEST(LoopTakePlaybackRate, SharedIntegralKeepsFractionAcrossPartitionsAndRecordingBaselines)
{
	auto first = MakeTimingTestLoopTake("rate-one");
	auto second = MakeTimingTestLoopTake("rate-half");
	first->SetMidiVisualPosition(0u, 97u);
	second->SetMidiVisualPosition(0u, 194u);
	second->RestoreRecordingPlaybackRate(0.5);
	std::uint64_t device = 0u;
	for (const auto count : {1u, 3u, 7u, 16u, 31u})
	{
		const audio::PlaybackRateBlock block{0.5, 0.5, 1.0, count, 1u};
		first->BeginPlaybackRateBlock(block, device, nullptr, false);
		second->BeginPlaybackRateBlock(block, device, nullptr, false);
		first->EndMultiPlay(count);
		second->EndMultiPlay(count);
		device += count;
	}
	EXPECT_DOUBLE_EQ(29.0, first->MidiSourcePositionAtFrame(0u));
	EXPECT_DOUBLE_EQ(58.0, second->MidiSourcePositionAtFrame(0u));
}

TEST(LoopTakePlaybackRate, UnequalMidiChildrenWrapOnlyOnTheirOwnLengths)
{
	auto take = MakeTimingTestLoopTake("unequal-streams");
	take->SetMidiVisualPosition(0u, 10u);
	const audio::PlaybackRateBlock block{1.0, 1.0, 1.0, 13u, 1u};
	take->BeginPlaybackRateBlock(block, 0u, nullptr, false);
	take->EndMultiPlay(13u);
	EXPECT_EQ(3u, take->MidiVisualPosition());
	EXPECT_DOUBLE_EQ(3.0, take->MidiSourcePhaseAtFrame(0u, 5u));
	EXPECT_DOUBLE_EQ(6.0, take->MidiSourcePhaseAtFrame(0u, 7u));
}

TEST(LoopTakePlaybackRate, EqualNonBinaryRecordingRateAdvancesExactlyAtUnity)
{
	for (const auto reference : {0.7, 1.3, 1.9})
	{
		SCOPED_TRACE(reference);
		auto take = MakeTimingTestLoopTake();
		take->RestoreRecordingPlaybackRate(reference);
		take->SetMidiVisualPosition(0u, 97u);
		std::uint64_t device = 0u;
		for (auto iteration = 0u; iteration < 64u; ++iteration)
		{
			const auto count = iteration % 17u + 1u;
			const audio::PlaybackRateBlock block{reference, reference, 480.0, count, 1u};
			take->BeginPlaybackRateBlock(block, device, nullptr, false);
			EXPECT_EQ(static_cast<double>(device + count), take->MidiSourcePositionAtFrame(count));
			take->EndMultiPlay(count);
			device += count;
			EXPECT_EQ(static_cast<double>(device), take->MidiSourcePositionAtFrame(0u));
			EXPECT_EQ(device % 97u, take->MidiVisualPosition());
		}
	}
}

TEST(LoopTakePlaybackRate, IndependentCaptureKeepsRawAudioMidiAndLengthAcrossRateEdits)
{
	LoopTakeParams params;
	params.Size = {100, 100};
	params.FadeSamps = 0u;
	auto take = std::make_shared<TimingTestLoopTake>(params,
		LoopTake::GetMixerParams(params.Size, MergeMixBehaviourParams{}));
	take->ConfigureTriggerCapture({0u, 0, 10000u, 0u, 0u});
	take->Record({0u}, "raw-rate-capture", {0u}, {}, {}, 0u, 0u);
	take->CommitChanges();
	ASSERT_EQ(1u, take->GetLoops().size());
	const auto loop = take->GetLoops().front();
	audio::PlaybackRateHistory history(8u);
	constexpr auto count = 32u;
	std::array<float, count * 3u> input;
	for (auto i = 0u; i < input.size(); ++i) input[i] = static_cast<float>(static_cast<int>(i % 19u) - 9) / 16.0f;
	unsigned int device = 0u;
	for (const auto rate : {1.9, 0.5, 2.0})
	{
		const audio::PlaybackRateBlock block{rate, rate, 480.0, count, device + 1u};
		ASSERT_TRUE(history.Append(device, block));
		take->BeginPlaybackRateBlock(block, device, &history, false);
		take->BeginCaptureAudioBoundary(device, device, device);
		ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(device + 3u, 0u, 60u, 100u), device + 3u));
		ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(device + 6u, 0u, 60u), device + 6u));
		AudioWriteRequest request;
		request.samples = input.data() + device;
		request.numSamps = count;
		request.fadeNew = 1.0f;
		request.fadeCurrent = 0.0f;
		request.stride = 1u;
		request.source = Audible::AUDIOSOURCE_ADC;
		loop->OnBlockWrite(request, 0);
		take->EndMultiWrite(count, true, Audible::AUDIOSOURCE_ADC);
		take->EndMultiPlay(count);
		device += count;
		EXPECT_EQ(device, take->NumRecordedSamps());
		EXPECT_EQ(static_cast<double>(device), take->CaptureSourcePositionAtDeviceSample(device));
		EXPECT_EQ(device, take->CaptureSourceLengthAtDeviceSample(device));
		EXPECT_EQ(1.9, take->RecordingPlaybackRate());
	}
	take->Play(constants::MaxLoopFadeSamps, device, 0u);
	take->CompleteMidiIngressPump(10000u);
	take->EndRecording();
	ASSERT_EQ(1u, take->GetMidiLoops().size());
	const auto midi = take->GetMidiLoops().front();
	ASSERT_EQ(6u, midi->EventCount());
	for (auto i = 0u; i < 6u; ++i)
	{
		midi::MidiEvent event;
		ASSERT_TRUE(midi->TryGetEvent(i, event));
		EXPECT_EQ((i / 2u) * count + (i % 2u ? 6u : 3u), event.sampleOffset);
	}
	loop->SetPlaybackRateBlockAtAudioBoundary({1.0, 1.0, 1.0, device, 1u});
	loop->SetBodyPlayIndex(0u);
	std::array<float, count * 3u> output{};
	ASSERT_EQ(device, loop->ReadBlock(output.data(), 0, device));
	EXPECT_EQ(input, output);
}

TEST(LoopTakePlaybackRate, SaveDuringSharedShiftRestoresAudiblePhaseForUnequalChildren)
{
	auto take = MakeTimingTestLoopTake("save-source-position");
	LoopTake::MidiExportState initial;
	initial.PlayIndex = 3u;
	initial.SourcePosition = 13;
	initial.LoopLengthSamps = 10u;
	initial.Quantisation.PhaseOffsetSamps = 2;
	for (const auto length : {5u, 7u})
	{
		LoopTake::MidiStreamExport stream;
		stream.Loop.LoopLengthSamps = length;
		initial.Streams.push_back(stream);
	}
	ASSERT_TRUE(take->RestoreMidiFromExport(initial));
	const audio::PlaybackRateBlock block{1.0, 1.0, 480.0, 4u, 1u};
	take->BeginPlaybackRateBlock(block, 0u, nullptr, false);
	take->EndMultiPlay(4u);
	auto settings = initial.Quantisation;
	settings.PhaseOffsetSamps = 4;
	take->SetMidiQuantisation(settings);
	take->BeginPlaybackRateBlock(block, 4u, nullptr, false);
	take->EndMultiPlay(4u);
	LoopTake::MidiExportState saved;
	ASSERT_TRUE(take->SnapshotMidiForExport(saved));
	ASSERT_TRUE(saved.SourcePosition);
	auto restored = MakeTimingTestLoopTake("restored-source-position");
	ASSERT_TRUE(restored->RestoreMidiFromExport(saved));
	restored->BeginPlaybackRateBlock(block, 0u, nullptr, false);
	for (const auto length : {5u, 7u})
		EXPECT_NEAR(take->MidiSourcePhaseAtFrame(0u, length), restored->MidiSourcePhaseAtFrame(0u, length), 1.0);
	const auto before = restored->MidiSourcePositionAtFrame(0u);
	restored->ResetPlaybackRateHistoryForDevice(44100u);
	restored->BeginPlaybackRateBlock(block, 0u, nullptr, false);
	EXPECT_FALSE(restored->IsCaptureCancelled());
	EXPECT_DOUBLE_EQ(before, restored->MidiSourcePositionAtFrame(0u));
}

static std::shared_ptr<engine::Loop> MakeTimingLoop(unsigned long loopLength, bool ramp = false)
{
	audio::WireMixBehaviourParams mixBehaviour;
	mixBehaviour.Channels = { 0u };
	audio::AudioMixerParams mixerParams;
	mixerParams.Size = { 160, 320 };
	mixerParams.Position = { 6, 6 };
	mixerParams.Behaviour = mixBehaviour;

	engine::LoopParams loopParams;
	loopParams.Wav = "phase-test";
	loopParams.Size = { 80, 80 };
	loopParams.Position = { 10, 22 };
	auto loop = std::make_shared<engine::Loop>(loopParams, mixerParams);

	loop->Record();
	const auto recordedLength = constants::MaxLoopFadeSamps + loopLength;
	std::vector<float> samples(recordedLength, 1.0f);
	if (ramp) for (unsigned long i = 0; i < recordedLength; ++i) samples[i] = static_cast<float>(i) / recordedLength;
	AudioWriteRequest request;
	request.samples = samples.data();
	request.numSamps = static_cast<unsigned int>(recordedLength);
	request.stride = 1u;
	request.fadeCurrent = 0.0f;
	request.fadeNew = 1.0f;
	request.source = Audible::AUDIOSOURCE_ADC;
	loop->OnBlockWrite(request, 0);
	loop->EndWrite(static_cast<unsigned int>(recordedLength), true);
	loop->Play(constants::MaxLoopFadeSamps, loopLength, false);
	return loop;
}

static void SettleTimingOffset(const std::shared_ptr<engine::Loop>& loop)
{
    for (auto block = 0u; block < 4096u; ++block)
    {
        loop->EndMultiPlay(128u);
        if (loop->AppliedPlaybackOffsetSamps() == loop->TotalPlaybackOffsetSamps()) return;
    }
    ADD_FAILURE() << "Audio shift did not converge";
}

static std::shared_ptr<TimingTestLoopTake> MakePlayingTimingTake(const std::string& id,
	unsigned long loopLength, unsigned long position)
{
	auto take = MakeTimingTestLoopTake(id);
	auto loop = MakeTimingLoop(loopLength);
	loop->ShiftPlayIndex(static_cast<long long>(position));
	take->AddLoop(loop);
	take->CommitChanges();
	take->SetMidiVisualPosition(position % loopLength, loopLength);
	return take;
}

static unsigned long TimingLoopBodyPosition(const engine::Loop& loop)
{
	return loop.PlayIndex() - constants::MaxLoopFadeSamps;
}

static void ExpectMasterPhaseAdjustmentPreservesIndependentLoopPhases()
{
	constexpr unsigned long shortLength = 1000ul;
	constexpr unsigned long longLength = shortLength * 3ul;
	constexpr unsigned long shortStart = shortLength / 4ul;
	constexpr unsigned long longStart = (longLength * 3ul) / 8ul;
	constexpr long long masterDelta = 7600;
	constexpr unsigned long recurrenceSamps = 1400ul;

	Timer master;
	master.SetSeedSourceLength(shortLength);
	master.Tick(static_cast<unsigned int>(shortStart), 0u);
	const Timer::Command masterAdjustment{
		Timer::CommandType::PhaseCorrection, 1u, 0ul, 0u,
		Timer::QUANTISE_OFF, masterDelta };

	auto shortTake = MakePlayingTimingTake("independent-short", shortLength, shortStart);
	auto longTake = MakePlayingTimingTake("independent-long", longLength, longStart);
	master.ApplyCommand(masterAdjustment);
	shortTake->ApplyAcceptedTimingCorrection(masterDelta, 1u);
	longTake->ApplyAcceptedTimingCorrection(masterDelta, 1u);

	for (auto sample = 0ul; sample < recurrenceSamps; ++sample)
	{
		master.Tick(1u, 0u);
		shortTake->EndMultiPlay(1u);
		longTake->EndMultiPlay(1u);
	}

	EXPECT_EQ(shortStart, master.SampOffset());
	EXPECT_EQ(shortStart, TimingLoopBodyPosition(*shortTake->GetLoops().front()));
	EXPECT_EQ(shortStart, shortTake->MidiVisualPosition());
	EXPECT_EQ(longStart, TimingLoopBodyPosition(*longTake->GetLoops().front()));
	EXPECT_EQ(longStart, longTake->MidiVisualPosition());
}

TEST(ExternalPhaseCorrection, SharedDeltaPreservesDifferentTakeLengths)
{
	constexpr unsigned long length = 1000ul;
	auto shortTake = MakePlayingTimingTake("short", length, 0ul);
	auto longTake = MakePlayingTimingTake("long", length * 2ul, length);
	auto oddTake = MakePlayingTimingTake("odd", 777ul, 700ul);

	shortTake->QueueTimingCorrection(2, 1u, LoopTake::TimingCorrectionReason::PhaseDiscipline);
	longTake->QueueTimingCorrection(2, 1u, LoopTake::TimingCorrectionReason::PhaseDiscipline);
	oddTake->QueueTimingCorrection(100, 1u, LoopTake::TimingCorrectionReason::PhaseDiscipline);
	shortTake->EndMultiPlay(0u);
	longTake->EndMultiPlay(0u);
	oddTake->EndMultiPlay(0u);

	EXPECT_EQ(2ul, TimingLoopBodyPosition(*shortTake->GetLoops().front()));
	EXPECT_EQ(length + 2ul, TimingLoopBodyPosition(*longTake->GetLoops().front()));
	EXPECT_EQ(23ul, TimingLoopBodyPosition(*oddTake->GetLoops().front()));
}

TEST(ExternalPhaseCorrection, EveryChannelConsumesInSameBlock)
{
	auto take = MakePlayingTimingTake("channels", 1000ul, 100ul);
	auto secondLoop = MakeTimingLoop(1000ul);
	secondLoop->ShiftPlayIndex(100);
	take->AddLoop(secondLoop);
	take->CommitChanges();

	take->QueueTimingCorrection(-150, 2u, LoopTake::TimingCorrectionReason::PhaseDiscipline);
	take->EndMultiPlay(0u);
	ASSERT_EQ(2u, take->GetLoops().size());
	EXPECT_EQ(950ul, TimingLoopBodyPosition(*take->GetLoops()[0]));
	EXPECT_EQ(950ul, TimingLoopBodyPosition(*take->GetLoops()[1]));
}

TEST(ExternalPhaseCorrection, NegativeDeltaMovesAudioAndMidiWithSameSign)
{
	auto take = MakePlayingTimingTake("negative", 30000ul, 5000ul);
	take->QueueTimingCorrection(-4900, 1u, LoopTake::TimingCorrectionReason::PhaseDiscipline);
	take->EndMultiPlay(0u);

	EXPECT_EQ(100ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(100ul, take->MidiVisualPosition());
	EXPECT_EQ(4900, take->MidiAnchorCorrection());
}

TEST(ExternalPhaseCorrection, QueuedEventsAccumulateAndConsumeExactlyOnce)
{
	auto take = MakePlayingTimingTake("accumulate", 1000ul, 100ul);
	take->QueueTimingCorrection(20, 7u, LoopTake::TimingCorrectionReason::PhaseDiscipline);
	take->QueueTimingCorrection(-5, 7u, LoopTake::TimingCorrectionReason::PhaseDiscipline);
	take->EndMultiPlay(10u);
	EXPECT_EQ(125ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(2u, take->QueuedExternalPhaseCorrectionCount());
	EXPECT_EQ(1u, take->ConsumedExternalPhaseCorrectionCount());

	take->EndMultiPlay(10u);
	EXPECT_EQ(135ul, TimingLoopBodyPosition(*take->GetLoops().front()));
}

TEST(ExternalPhaseCorrection, QueuedLocalCorrectionSurvivesNinjamEpochReset)
{
	auto take = MakePlayingTimingTake("queued-local-across-ninjam-epoch", 1000ul, 100ul);
	take->QueueTimingCorrection(200, 3u, LoopTake::TimingCorrectionReason::PhaseDiscipline);

	// This reset belongs only to the direct NINJAM desired-state consumer. The
	// separate queued local correction remains pending for normal block consume.
	take->ResetTimingEpoch();
	take->EndMultiPlay(0u);

	EXPECT_EQ(300ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(300ul, take->MidiVisualPosition());
	EXPECT_EQ(-200, take->MidiAnchorCorrection());
	EXPECT_EQ(1u, take->ConsumedExternalPhaseCorrectionCount());
}

TEST(TransportPhaseOffset, AppliesOnceAndZeroingAppliesExactInverse)
{
	auto take = MakePlayingTimingTake("transport-offset", 1000ul, 100ul);
	take->SetLocalTransportOffsetSamps(350);
	EXPECT_EQ(450ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(450ul, take->MidiVisualPosition());
	EXPECT_EQ(-350, take->MidiAnchorCorrection());

	take->SetLocalTransportOffsetSamps(350);
	EXPECT_EQ(450ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(450ul, take->MidiVisualPosition());

	take->SetLocalTransportOffsetSamps(0);
	EXPECT_EQ(100ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(100ul, take->MidiVisualPosition());
	EXPECT_EQ(0, take->MidiAnchorCorrection());
}

TEST(TransportPhaseOffset, PendingOffsetWaitsForPlayableLoop)
{
	auto take = MakeTimingTestLoopTake("transport-offset-pending");
	take->SetLocalTransportOffsetSamps(250);
	take->SetMidiVisualPosition(100ul, 1000ul);
	take->EndMultiPlay(0u);
	EXPECT_EQ(350ul, take->MidiVisualPosition());
	EXPECT_EQ(-250, take->MidiAnchorCorrection());

	take->SetLocalTransportOffsetSamps(0);
	EXPECT_EQ(100ul, take->MidiVisualPosition());
	EXPECT_EQ(0, take->MidiAnchorCorrection());
}

TEST(TransportPhaseOffset, FractionalTargetsRestoreOriginalCursorWithoutRoundingResidue)
{
	constexpr long long masterLength = 101;
	auto take = MakePlayingTimingTake("transport-offset-fractional", 1000ul, 100ul);
	const auto setFraction = [&](double fraction)
	{
		take->SetLocalTransportOffsetSamps(std::llround(fraction * masterLength));
	};

	setFraction(0.005);
	setFraction(0.010);
	setFraction(0.0);
	EXPECT_EQ(100ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(100ul, take->MidiVisualPosition());
	EXPECT_EQ(0, take->MidiAnchorCorrection());
}

TEST(JamFile, SignedTransportOffsetPreservesM2M3MEntityPhases)
{
	constexpr unsigned long masterLength = 1000ul;
	auto parsed = io::JamFile::FromStream(std::stringstream(
		"{\"name\":\"jam\",\"transportoffsetloopfrac\":-0.25,\"stations\":[]}"));
	ASSERT_TRUE(parsed.has_value());
	const auto targetSamps = std::llround(-parsed->TransportOffsetLoopFrac
		* static_cast<double>(masterLength));

	auto take = MakeTimingTestLoopTake("signed-persisted-local-offset");
	for (const auto length : { masterLength, 2ul * masterLength, 3ul * masterLength, 777ul })
	{
		auto loop = MakeTimingLoop(length);
		loop->ShiftPlayIndex(100);
		take->AddLoop(loop);
	}
	take->CommitChanges();
	take->SetMidiVisualPosition(100ul, 2500ul);
	take->SetLocalTransportOffsetSamps(targetSamps);

	ASSERT_EQ(4u, take->GetLoops().size());
	EXPECT_EQ(350ul, TimingLoopBodyPosition(*take->GetLoops()[0]));
	EXPECT_EQ(350ul, TimingLoopBodyPosition(*take->GetLoops()[1]));
	EXPECT_EQ(350ul, TimingLoopBodyPosition(*take->GetLoops()[2]));
	EXPECT_EQ(350ul, TimingLoopBodyPosition(*take->GetLoops()[3]));
	EXPECT_EQ(350ul, take->MidiVisualPosition());
	EXPECT_EQ(-250, take->MidiAnchorCorrection());

	constexpr auto globalSample = 5000;
	constexpr auto frozenAutomationGlobalSampleOrigin = 2400;
	const auto automationPosition = static_cast<unsigned long>(
		(globalSample - frozenAutomationGlobalSampleOrigin - take->MidiAnchorCorrection()) % 2500);
	EXPECT_EQ(take->MidiVisualPosition(), automationPosition);
}

TEST(TransportPhaseOffset, DirectTimingCommandRebasesMidiOnlyTake)
{
	auto take = MakeTimingTestLoopTake("midi-only");
	take->SetMidiVisualPosition(100ul, 1000ul);
	take->ApplyAcceptedTimingCorrection(-1250, 1u);
	EXPECT_EQ(850ul, take->MidiVisualPosition());
	EXPECT_EQ(1250, take->MidiAnchorCorrection());
	EXPECT_EQ(1u, take->ConsumedExternalPhaseCorrectionCount());
}

TEST(TransportPhaseOffset, DirectTimingCommandMovesAudioAndMidiOnce)
{
	auto take = MakePlayingTimingTake("direct-audio-midi", 1000ul, 100ul);
	take->ApplyAcceptedTimingCorrection(1250, 1u);
	EXPECT_EQ(350ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(350ul, take->MidiVisualPosition());
	EXPECT_EQ(-1250, take->MidiAnchorCorrection());
	EXPECT_EQ(1u, take->ConsumedExternalPhaseCorrectionCount());
}

TEST(TransportPhaseOffset, DirectTimingCommandPreservesGenerationAndZeroDeltaGates)
{
	auto take = MakePlayingTimingTake("direct-generation-gates", 1000ul, 100ul);
	take->ApplyAcceptedTimingCorrection(-250, 0u);
	take->ApplyAcceptedTimingCorrection(0, 1u);
	take->ApplyAcceptedTimingCorrection(-250, 1u);

	EXPECT_EQ(100ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(100ul, take->MidiVisualPosition());
	EXPECT_EQ(0, take->MidiAnchorCorrection());
	EXPECT_EQ(0u, take->ConsumedExternalPhaseCorrectionCount());

	take->ApplyAcceptedTimingCorrection(-250, 2u);
	EXPECT_EQ(850ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(850ul, take->MidiVisualPosition());
	EXPECT_EQ(250, take->MidiAnchorCorrection());
	EXPECT_EQ(1u, take->ConsumedExternalPhaseCorrectionCount());
}

TEST(TransportPhaseOffset, DirectTimingCommandUsesEachAudioAndMidiModulo)
{
	auto take = MakeTimingTestLoopTake("direct-independent-modulo");
	auto shortLoop = MakeTimingLoop(1000ul);
	auto longLoop = MakeTimingLoop(1500ul);
	shortLoop->ShiftPlayIndex(100);
	longLoop->ShiftPlayIndex(1400);
	take->AddLoop(shortLoop);
	take->AddLoop(longLoop);
	take->CommitChanges();
	take->SetMidiVisualPosition(700ul, 777ul);

	take->ApplyAcceptedTimingCorrection(-250, 1u);

	ASSERT_EQ(2u, take->GetLoops().size());
	EXPECT_EQ(850ul, TimingLoopBodyPosition(*take->GetLoops()[0]));
	EXPECT_EQ(1150ul, TimingLoopBodyPosition(*take->GetLoops()[1]));
	EXPECT_EQ(450ul, take->MidiVisualPosition());
	EXPECT_EQ(250, take->MidiAnchorCorrection());
	EXPECT_EQ(1u, take->ConsumedExternalPhaseCorrectionCount());
}

TEST(TransportPhaseOffset, DirectTimingCommandHandlesAudioOnlyAndEmptyTakes)
{
	auto audioOnly = MakeTimingTestLoopTake("direct-audio-only");
	auto loop = MakeTimingLoop(1000ul);
	loop->ShiftPlayIndex(100);
	audioOnly->AddLoop(loop);
	audioOnly->CommitChanges();
	audioOnly->ApplyAcceptedTimingCorrection(250, 1u);

	EXPECT_EQ(350ul, TimingLoopBodyPosition(*audioOnly->GetLoops().front()));
	EXPECT_EQ(0ul, audioOnly->MidiVisualPosition());
	EXPECT_EQ(0, audioOnly->MidiAnchorCorrection());
	EXPECT_EQ(1u, audioOnly->ConsumedExternalPhaseCorrectionCount());

	auto empty = MakeTimingTestLoopTake("direct-empty");
	empty->ApplyAcceptedTimingCorrection(-250, 1u);
	EXPECT_EQ(0ul, empty->MidiVisualPosition());
	EXPECT_EQ(0, empty->MidiAnchorCorrection());
	EXPECT_EQ(0u, empty->ConsumedExternalPhaseCorrectionCount());
}

TEST(TransportPhaseOffset, LocalOffsetHandlesAudioOnlyMidiOnlyAndEmptyTakes)
{
	auto audioOnly = MakeTimingTestLoopTake("local-offset-audio-only");
	auto loop = MakeTimingLoop(1000ul);
	loop->ShiftPlayIndex(100);
	audioOnly->AddLoop(loop);
	audioOnly->CommitChanges();
	audioOnly->SetLocalTransportOffsetSamps(-250);
	EXPECT_EQ(850ul, TimingLoopBodyPosition(*audioOnly->GetLoops().front()));
	EXPECT_EQ(0, audioOnly->MidiAnchorCorrection());
	audioOnly->SetLocalTransportOffsetSamps(-250);
	EXPECT_EQ(850ul, TimingLoopBodyPosition(*audioOnly->GetLoops().front()));
	audioOnly->SetLocalTransportOffsetSamps(0);
	EXPECT_EQ(100ul, TimingLoopBodyPosition(*audioOnly->GetLoops().front()));

	auto midiOnly = MakeTimingTestLoopTake("local-offset-midi-only");
	midiOnly->SetMidiVisualPosition(700ul, 777ul);
	midiOnly->SetLocalTransportOffsetSamps(-250);
	EXPECT_EQ(450ul, midiOnly->MidiVisualPosition());
	EXPECT_EQ(250, midiOnly->MidiAnchorCorrection());

	auto empty = MakeTimingTestLoopTake("local-offset-empty");
	empty->SetLocalTransportOffsetSamps(-250);
	EXPECT_EQ(0ul, empty->MidiVisualPosition());
	EXPECT_EQ(0, empty->MidiAnchorCorrection());
	auto lateLoop = MakeTimingLoop(1000ul);
	lateLoop->ShiftPlayIndex(100);
	empty->AddLoop(lateLoop);
	empty->CommitChanges();
	empty->EndMultiPlay(0u);
	EXPECT_EQ(850ul, TimingLoopBodyPosition(*empty->GetLoops().front()));
}

TEST(TransportPhaseOffset, DirectTimingCommandKeepsMidiAutomationWithNoteCursor)
{
	auto take = MakePlayingTimingTake("direct-midi-automation", 1000ul, 100ul);
	take->ApplyAcceptedTimingCorrection(250, 1u);

	constexpr auto globalSample = 1000;
	constexpr auto frozenAutomationGlobalSampleOrigin = 900;
	const auto automationPosition = static_cast<unsigned long>(
		(globalSample - frozenAutomationGlobalSampleOrigin - take->MidiAnchorCorrection()) % 1000);
	EXPECT_EQ(350ul, take->MidiVisualPosition());
	EXPECT_EQ(take->MidiVisualPosition(), automationPosition);
}

TEST(TransportPhaseOffset, MasterAdjustmentPreservesIndependentAudioAndMidiPhases)
{
	ExpectMasterPhaseAdjustmentPreservesIndependentLoopPhases();
}

TEST(TransportPhaseOffset, SyncPhaseMapRebasesAfterTimingCorrection)
{
	auto take = MakePlayingTimingTake("boundary-restore", 1000ul, 100ul);
	ninjam::SyncPhaseMap map;
	map.SourceLengthSamps = 1000ul;
	map.RemoteLengthSamps = 1100ul;
	map.Rebase(5000u, 0);
	take->CaptureMappedSourceAnchors(map.SourceCoordinateAtOrigin);
	take->RestoreMappedSourceCoordinate(map.SourceCoordinateAt(6100u));
	EXPECT_EQ(100ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	take->ApplyAcceptedTimingCorrection(125, 1u);
	// The source ruler moved by the same correction. Rebase it without
	// recapturing this take's anchor.
	map.Rebase(6100u, 1125);
	take->RestoreMappedSourceCoordinate(map.SourceCoordinateAt(7200u));
	EXPECT_EQ(225ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(225ul, take->MidiVisualPosition());
}

TEST(TransportPhaseOffset, SyncPhaseMapRestoresBeforeRebasingAfterDeviceRateAdvance)
{
	auto take = MakePlayingTimingTake("boundary-restore-device-advance", 1000ul, 100ul);
	ninjam::SyncPhaseMap map;
	map.SourceLengthSamps = 1000ul;
	map.RemoteLengthSamps = 1100ul;
	map.Rebase(5000u, 0);
	take->CaptureMappedSourceAnchors(map.SourceCoordinateAtOrigin);
	take->EndMultiPlay(550u);
	EXPECT_EQ(650ul, take->MidiVisualPosition());
	take->RestoreMappedSourceCoordinate(map.SourceCoordinateAt(5550u));
	EXPECT_EQ(600ul, take->MidiVisualPosition());

	take->ApplyAcceptedTimingCorrection(125, 1u);
	map.Rebase(5550u, 625);
	take->RestoreMappedSourceCoordinate(map.SourceCoordinateAt(6100u));

	EXPECT_EQ(225ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(225ul, take->MidiVisualPosition());
}

TEST(TransportPhaseOffset, SyncPhaseMapMapsAudioAndMidiFromTheSameRemoteMaster)
{
	auto take = MakePlayingTimingTake("boundary-map", 1000ul, 100ul);
	take->ApplyAcceptedTimingCorrection(125, 1u);
	ninjam::SyncPhaseMap map;
	map.SourceLengthSamps = 1000ul;
	map.RemoteLengthSamps = 1100ul;
	map.Rebase(5000u, 0);
	take->CaptureMappedSourceAnchors(map.SourceCoordinateAtOrigin);

	for (const auto scene : { 5000u, 5550u, 6100u, 7200u })
	{
		take->RestoreMappedSourceCoordinate(map.SourceCoordinateAt(scene));
		const auto elapsed = static_cast<std::uint64_t>(scene - 5000u);
		const auto scaled = (elapsed * 1000u + 550u) / 1100u;
		const auto expected = static_cast<unsigned long>((225u + scaled) % 1000u);
		EXPECT_EQ(expected, TimingLoopBodyPosition(*take->GetLoops().front()));
		EXPECT_EQ(expected, take->MidiVisualPosition());
	}
}

TEST(TransportPhaseOffset, SyncPhaseMapRebasePreservesIndependentTakeOrigins)
{
	auto earlyTake = MakePlayingTimingTake("early-sync-origin", 1000ul, 100ul);
	auto lateTake = MakePlayingTimingTake("late-sync-origin", 2000ul, 1700ul);

	ninjam::SyncPhaseMap map;
	map.SourceLengthSamps = 1000ul;
	map.RemoteLengthSamps = 1100ul;
	map.Rebase(5000u, 400);
	earlyTake->CaptureMappedSourceAnchors(map.SourceCoordinateAtOrigin);
	lateTake->CaptureMappedSourceAnchors(map.SourceCoordinateAtOrigin);
	for (const auto scene : { 5550u, 6100u, 7200u })
	{
		const auto elapsed = static_cast<std::uint64_t>(scene - 5000u);
		const auto sourceCoordinate = static_cast<std::int64_t>(400u
			+ ((elapsed * 1000u + 550u) / 1100u));
		earlyTake->RestoreMappedSourceCoordinate(map.SourceCoordinateAt(scene));
		lateTake->RestoreMappedSourceCoordinate(map.SourceCoordinateAt(scene));
		EXPECT_EQ(ninjam::PositiveModulo(sourceCoordinate - 300, 1000ul),
			TimingLoopBodyPosition(*earlyTake->GetLoops().front()));
		EXPECT_EQ(ninjam::PositiveModulo(sourceCoordinate - 700, 2000ul),
			TimingLoopBodyPosition(*lateTake->GetLoops().front()));
	}

	// A remote phase correction changes the common source phase, never either
	// loop's independently recorded origin.
	earlyTake->ApplyAcceptedTimingCorrection(125, 1u);
	lateTake->ApplyAcceptedTimingCorrection(125, 1u);
	map.Rebase(7200u, 2925);

	for (const auto scene : { 7200u, 7750u, 8300u, 9400u })
	{
		const auto elapsed = static_cast<std::uint64_t>(scene - 7200u);
		const auto sourceCoordinate = static_cast<std::int64_t>(2925u
			+ ((elapsed * 1000u + 550u) / 1100u));
		earlyTake->RestoreMappedSourceCoordinate(map.SourceCoordinateAt(scene));
		lateTake->RestoreMappedSourceCoordinate(map.SourceCoordinateAt(scene));
		EXPECT_EQ(ninjam::PositiveModulo(sourceCoordinate - 300, 1000ul),
			TimingLoopBodyPosition(*earlyTake->GetLoops().front()));
		EXPECT_EQ(ninjam::PositiveModulo(sourceCoordinate - 700, 2000ul),
			TimingLoopBodyPosition(*lateTake->GetLoops().front()));
	}
}

TEST(TransportPhaseOffset, SyncPhaseMapPreservesLateAudioAndMidiOrigins)
{
	auto take = MakePlayingTimingTake("late-sync-map", 1000ul, 100ul);
	ninjam::SyncPhaseMap map;
	map.SourceLengthSamps = 1000ul;
	map.RemoteLengthSamps = 1100ul;
	map.Rebase(5000u, 0);
	take->CaptureMappedSourceAnchors(map.SourceCoordinateAtOrigin);
	auto loop = take->GetLoops().front();
	loop->SetBodyPlayIndex(700ul);
	loop->InvalidateSceneAnchor();
	take->SetMidiVisualPosition(700ul, 1000ul);
	take->InvalidateMidiSceneAnchor();

	take->RestoreMappedSourceCoordinate(map.SourceCoordinateAt(5550u));
	EXPECT_EQ(700ul, TimingLoopBodyPosition(*loop));
	EXPECT_EQ(700ul, take->MidiVisualPosition());
}

TEST(TransportPhaseOffset, AbsoluteLocalOffsetIsIndependentOfNinjamGeneration)
{
	auto take = MakeTimingTestLoopTake("midi-only-local-offset");
	take->SetMidiVisualPosition(100ul, 1000ul);
	take->ApplyAcceptedTimingCorrection(0, 7u);
	take->SetLocalTransportOffsetSamps(-1250);
	EXPECT_EQ(850ul, take->MidiVisualPosition());
	EXPECT_EQ(1250, take->MidiAnchorCorrection());
	EXPECT_EQ(0u, take->ConsumedExternalPhaseCorrectionCount());
}

TEST(TransportPhaseOffset, DirectTimingCommandLeavesEmptyTakeUnmoved)
{
	auto take = MakeTimingTestLoopTake("empty");
	take->ApplyAcceptedTimingCorrection(250, 2u);
	take->ApplyAcceptedTimingCorrection(500, 1u);
	EXPECT_EQ(0ul, take->MidiVisualPosition());
	EXPECT_EQ(0, take->MidiAnchorCorrection());
	EXPECT_EQ(0u, take->ConsumedExternalPhaseCorrectionCount());
}

TEST(ExternalPhaseCorrection, InvalidationLeavesDisconnectedAdvanceUnchanged)
{
	auto take = MakePlayingTimingTake("disconnect", 1000ul, 100ul);
	take->QueueTimingCorrection(200, 3u, LoopTake::TimingCorrectionReason::PhaseDiscipline);
	take->InvalidateTimingCorrections();
	take->EndMultiPlay(10u);
	take->EndMultiPlay(10u);

	EXPECT_EQ(120ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(120ul, take->MidiVisualPosition());
	EXPECT_EQ(0, take->MidiAnchorCorrection());
}

TEST(ExternalPhaseCorrection, ReconnectCannotConsumeStaleGeneration)
{
	auto take = MakePlayingTimingTake("reconnect", 1000ul, 100ul);
	take->QueueTimingCorrection(300, 4u, LoopTake::TimingCorrectionReason::PhaseDiscipline);
	take->InvalidateTimingCorrections();
	take->QueueTimingCorrection(-20, 5u, LoopTake::TimingCorrectionReason::PhaseDiscipline);
	take->EndMultiPlay(10u);

	EXPECT_EQ(90ul, TimingLoopBodyPosition(*take->GetLoops().front()));
	EXPECT_EQ(90ul, take->MidiVisualPosition());
	EXPECT_EQ(20, take->MidiAnchorCorrection());
}

TEST(ExternalPhaseCorrection, LongSimulationRemainsExactAcrossLengths)
{
	const unsigned long lengths[] = { 1000ul, 2000ul, 500ul, 777ul };
	std::shared_ptr<TimingTestLoopTake> takes[std::size(lengths)];
	unsigned long expected[std::size(lengths)]{};
	for (auto index = 0u; index < std::size(lengths); ++index)
		takes[index] = MakePlayingTimingTake("simulation-" + std::to_string(index), lengths[index], 0ul);

	for (auto interval = 0u; interval < 2000u; ++interval)
	{
		const auto delta = static_cast<long long>(interval % 15u) - 7;
		for (auto index = 0u; index < std::size(lengths); ++index)
		{
			takes[index]->QueueTimingCorrection(delta, 9u, LoopTake::TimingCorrectionReason::PhaseDiscipline);
			takes[index]->EndMultiPlay(64u);
			const auto length = static_cast<long long>(lengths[index]);
			auto next = (static_cast<long long>(expected[index]) + 64 + delta) % length;
			if (next < 0)
				next += length;
			expected[index] = static_cast<unsigned long>(next);
			EXPECT_EQ(expected[index], TimingLoopBodyPosition(*takes[index]->GetLoops().front()))
				<< "interval=" << interval << " length=" << lengths[index];
		}
	}
}
#include "engine/Station.h"
#include "midi/MidiBlockTiming.h"

class TriggerPredelayMidiSink : public midi::IMidiOutputSink
{
public:
    std::vector<midi::MidiEvent> Events;
    void OnEvent(unsigned int, const midi::MidiEvent& event) noexcept override { Events.push_back(event); }
};

class TriggerPredelayStationTest
{
public:
    static std::shared_ptr<engine::Station> MakeStation()
    {
        engine::StationParams params;
        params.Name = "trigger-predelay";
        params.Size = {100, 100};
        audio::MergeMixBehaviourParams merge;
        auto station = std::make_shared<engine::Station>(params, engine::Station::GetMixerParams(params.Size, merge));
        station->SetVisible(true);
        station->SetEnabled(true);
        station->SetAllowedMidiChannels({1});
        auto clock = std::make_shared<Timer>();
        clock->SetQuantisation(1000u, Timer::QUANTISE_MULTIPLE);
        clock->SetSeedSourceLength(48000u);
        station->SetClock(clock);
        station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Off);
        return station;
    }

    static std::shared_ptr<midi::MidiLoop> FindStream(const std::shared_ptr<engine::LoopTake>& take,
        const std::string& device, unsigned int channel)
    {
        const auto& loops = take->GetMidiLoops();
        const auto& channels = take->MidiLoopChannels();
        const auto& devices = take->MidiLoopDevices();
        for (std::size_t index = 0u; index < loops.size(); ++index)
            if (channels[index] == channel && devices[index] == device) return loops[index];
        return nullptr;
    }

    static actions::TriggerAction Start(std::uint32_t trigger, double delay)
    {
        actions::TriggerAction action;
        action.ActionType = actions::TriggerAction::TRIGGER_REC_START;
        action.MidiSample = trigger;
        action.PreDelayMs = delay;
        action.MidiInputDevices = {"Keys A", "Keys B"};
        io::UserConfig config;
        config.Audio.SampleRate = 48000u;
        action.SetUserConfig(config);
        return action;
    }
};

TEST(TriggerPredelayStation, PhysicalHistoryPublicationGapAndSignedWorldAlignment)
{
    for (const auto delay : {0.0, 80.0, -80.0})
    for (const auto trigger : {100000u, 0xfffff800u})
    {
        SCOPED_TRACE(delay);
        SCOPED_TRACE(trigger);
        const auto station = TriggerPredelayStationTest::MakeStation();
        const auto before = midi::MidiEvent::MakeNoteOn(trigger, 0u, 36u, 101u);
        station->ObservePhysicalMidiForRecording(before, "Keys A");
        const auto started = station->OnAction(TriggerPredelayStationTest::Start(trigger, delay));
        ASSERT_TRUE(started.IsEaten);
        const auto take = station->GetLoopTakes().back();
        // START has not reached the UI/audio topology yet.
        station->ObservePhysicalMidiForRecording(midi::MidiEvent::MakeNoteOff(trigger + 200u, 0u, 36u), "Keys A");
        station->ObservePhysicalMidiForRecording(midi::MidiEvent::MakeNoteOn(trigger + 400u, 0u, 38u, 99u), "Keys B");
        station->ObservePhysicalMidiForRecording(midi::MidiEvent::MakeNoteOff(trigger + 600u, 0u, 38u), "Keys B");
        actions::TriggerAction stop = TriggerPredelayStationTest::Start(trigger + 48000u, -delay);
        stop.ActionType = actions::TriggerAction::TRIGGER_REC_END;
        stop.TargetId = started.TargetId;
        stop.SampleCount = 48000u;
        ASSERT_TRUE(station->OnAction(stop).IsEaten);
        ASSERT_TRUE(take->MidiTriggerCapturePending());
        // Queued ingress may drain after structural STOP, exactly once.
        station->ObservePhysicalMidiForRecording(midi::MidiEvent::MakeNoteOn(trigger + 47000u, 0u, 40u, 90u), "Keys A");
        station->ObservePhysicalMidiForRecording(midi::MidiEvent::MakeNoteOff(trigger + 47500u, 0u, 40u), "Keys A");
        station->CompleteMidiIngressPump(trigger + 54000u);
        ASSERT_FALSE(take->MidiTriggerCapturePending());
        ASSERT_EQ(32u, take->GetMidiLoops().size());
        const auto expected = static_cast<std::uint32_t>((static_cast<std::int64_t>(delay * 48.0) + 48000) % 48000);
        unsigned int coincident = 0;
        for (const auto& loop : take->GetMidiLoops())
        {
            for (std::size_t i = 0u; i < loop->EventCount(); ++i)
            {
                midi::MidiEvent event;
                ASSERT_TRUE(loop->TryGetEvent(i, event));
                if (event.IsNoteOn() && event.data1 == 36u)
                {
                    ++coincident;
                    EXPECT_EQ(expected, event.sampleOffset);
                }
            }
        }
        EXPECT_EQ(1u, coincident);
        EXPECT_EQ(trigger, before.sampleOffset);
        EXPECT_EQ(static_cast<std::int64_t>(delay * 48.0), take->CaptureTiming().DelaySamps);
        // Publication can be much later than both close and the ADC history age.
        // MIDI has no ADC admission requirement and joins at the current phase.
        take->BeginCaptureAudioBoundary(trigger + 192000u, 900000u, 192000u);
        TriggerPredelayMidiSink sink;
        take->ReadMidiBlock(trigger + 192000u, 1u, sink);
        ASSERT_EQ(1u, sink.Events.size());
        EXPECT_EQ(36u, sink.Events[0].data1);
        EXPECT_EQ(trigger + 192000u, sink.Events[0].sampleOffset);

    }
}

TEST(TriggerPredelayStation, OutOfOrderEndpointsRetainShortPretriggerPair)
{
    const auto station = TriggerPredelayStationTest::MakeStation();
    constexpr auto trigger = 100000u;
    // Newer A is drained before older B. Never break history search on A.
    station->ObservePhysicalMidiForRecording(midi::MidiEvent::MakeNoteOn(trigger + 10u, 0u, 42u, 70u), "Keys A");
    station->ObservePhysicalMidiForRecording(midi::MidiEvent::MakeNoteOn(trigger - 3744u, 0u, 36u, 110u), "Keys B");
    station->ObservePhysicalMidiForRecording(midi::MidiEvent::MakeNoteOff(trigger - 3600u, 0u, 36u), "Keys B");
    const auto started = station->OnAction(TriggerPredelayStationTest::Start(trigger, 80.0));
    ASSERT_TRUE(started.IsEaten);
    const auto take = station->GetLoopTakes().back();
    auto stop = TriggerPredelayStationTest::Start(trigger + 48000u, 0.0);
    stop.ActionType = actions::TriggerAction::TRIGGER_REC_END;
    stop.TargetId = started.TargetId;
    stop.SampleCount = 48000u;
    ASSERT_TRUE(station->OnAction(stop).IsEaten);
    station->CompleteMidiIngressPump(trigger + 54000u);
    ASSERT_EQ(32u, take->GetMidiLoops().size());
    const auto stream = TriggerPredelayStationTest::FindStream(take,"Keys B",0u);
    ASSERT_NE(nullptr,stream);
    midi::MidiEvent on, off;
    ASSERT_TRUE(stream->TryGetEvent(0u, on));
    ASSERT_TRUE(stream->TryGetEvent(1u, off));
    EXPECT_TRUE(on.IsNoteOn());
    EXPECT_EQ(96u, on.sampleOffset);
    EXPECT_TRUE(off.IsNoteOff());
    EXPECT_EQ(240u, off.sampleOffset);
}

TEST(TriggerPredelayStation, TooShortSignedCaptureRejectedBeforePlayback)
{
    const auto station = TriggerPredelayStationTest::MakeStation();
    auto started = station->OnAction(TriggerPredelayStationTest::Start(100000u, -200.0));
    ASSERT_TRUE(started.IsEaten);
    auto stop = TriggerPredelayStationTest::Start(101000u, 0.0);
    stop.ActionType = actions::TriggerAction::TRIGGER_REC_END;
    stop.TargetId = started.TargetId;
    stop.SampleCount = 1000u;
    const auto take = station->GetLoopTakes().back();
    station->OnAction(stop);
    EXPECT_TRUE(take->IsCaptureCancelled());
}

#include "midi/MidiRouter.h"
#include "engine/RigSnapshot.h"
#include "StationMidiInstrumentTestSupport.h"

namespace midi
{
    // Inject only transport ingress; PumpMidi, recipient routing, history and
    // completion remain the production path. No timing logic is duplicated.
    class MidiRouterCaptureTestAccess
    {
    public:
        static void Setup(MidiRouter& router, const std::shared_ptr<engine::Station>& station)
        {
            auto inputs = std::make_shared<std::vector<std::shared_ptr<MidiRouter::MidiInputEndpoint>>>();
            for (std::uint8_t slot = 0; slot < 2u; ++slot)
            {
                auto endpoint = std::make_shared<MidiRouter::MidiInputEndpoint>();
                endpoint->DeviceSlot = slot;
                endpoint->ConfiguredName = slot ? "Keys B" : "Keys A";
                endpoint->Device = std::make_unique<MidiDevice>();
                inputs->push_back(endpoint);
            }
            router._midiInputs.store(inputs);
            router._liveMidiDispatchNotification = std::make_shared<MidiRouter::LiveMidiDispatchNotification>();
            auto rig = std::make_shared<engine::RigSnapshot>();
            rig->Revision = 1u;
            rig->InputDispatch.LiveMidi = {{"Keys A", {station}}, {"Keys B", {station}}};
            router.PublishRigInputDispatch(rig);
        }
        static void Push(MidiRouter& router, unsigned int slot, const MidiEvent& event, std::int64_t arrival = 0)
        {
            MidiRouter::MidiInputEndpoint::RigMidiIngressEvent ingress;
            ingress.Event = event;
            ingress.RigRevision = 1u;
            ingress.CallbackArrivalMicros = arrival;
            ingress.RoutingGeneration = 1u;
            ASSERT_TRUE(router._midiInputs.load()->at(slot)->Ingress.Push(ingress));
        }
        static void PushLive(MidiRouter& router, const MidiEvent& event)
        {
            const auto routes = router._rigInputDispatch.load();
            const auto endpoint = router._midiInputs.load()->front();
            ASSERT_TRUE(endpoint->LiveIngress.Push({
                event, routes->Revision, routes->LiveMidi.Generation, endpoint->NextLiveSequence++ }));
        }
        static std::shared_ptr<const engine::RigSnapshot> Publish(MidiRouter& router,
            std::uint64_t revision, std::uint64_t reorderedFrom = 0u)
        {
            auto rig = std::make_shared<engine::RigSnapshot>(*router._rigInputDispatch.load()->Snapshot);
            rig->Revision = revision;
            rig->ReorderedFromRevision = reorderedFrom;
            router.PublishRigInputDispatch(rig);
            return rig;
        }
        static void DispatchLive(MidiRouter& router) { router._DispatchAvailableLiveMidi(); }
        static void DropLiveRelease(MidiRouter& router)
        {
            auto& queue = router._midiInputs.load()->front()->LiveIngress;
            while (queue.CanPush()) ASSERT_TRUE(queue.Push({MidiEvent::MakeNoteOn(0, 0, 60, 90), 1}));
            ASSERT_FALSE(queue.Push({MidiEvent::MakeNoteOff(1, 0, 60), 1}));
            router._DispatchAvailableLiveMidi();
        }
        static bool RouteCc(MidiRouter& router, unsigned slot, std::uint8_t cc)
        {
            auto endpoint = router._midiInputs.load()->at(slot);
            return endpoint->Controls.Route({0, 0xb2, cc, 80}, *router.Knobs.Sequence(), false);
        }
        static std::int64_t ArmBoundary(const MidiRouter& router) { return router._triggerLearnStartMicros; }
        static void Serial(MidiRouter& router, const std::string& device, bool down)
        { ASSERT_TRUE(router._serialIngress.Push({{&device, 7u, down},1u,++router._serialEnqueueSequence})); }
        static void OverrideTriggers(MidiRouter& router)
        { router._channelOverrideTriggers.store(true); router._channelOverrideLive.store(false); router.SetForcedChannelOverride(3u, {}); }
        static void PublishLiveOverride(MidiRouter& router, std::uint8_t channel, bool affectsLive)
        { router._PublishLiveMidiInputConfig(1u, channel, affectsLive); }
    };
}

TEST(MidiRouterRigReorder, DeliversQueuedLiveReleasesAcrossConsecutiveReorders)
{
    using namespace test::station_midi;
    using Access = midi::MidiRouterCaptureTestAccess;
    auto station = MakeStation("rig-reorder-live");
    auto plugin = AddPlugin(station, L"rig-reorder-live.dll");
    midi::MidiRouter router;
    Access::Setup(router, station);
    Access::PushLive(router, MidiEvent::MakeNoteOn(16u, 0u, 60u, 100u));
    Access::PushLive(router, {32u, 0xb0u, 64u, 127u});
    Access::DispatchLive(router);
    RenderStationBlock(station, 0u);
    ASSERT_EQ(2u, plugin->Events.size());
    plugin->Events.clear();

    Access::PushLive(router, MidiEvent::MakeNoteOff(144u, 0u, 60u));
    Access::Publish(router, 2u, 1u);
    Access::PushLive(router, {160u, 0xb0u, 64u, 0u});
    const auto reordered = Access::Publish(router, 3u, 2u);
    router.PublishRigInputDispatch(reordered);
    Access::DispatchLive(router);
    RenderStationBlock(station, 128u);
    ASSERT_EQ(2u, plugin->Events.size());
    EXPECT_TRUE(plugin->Events[0].IsNoteOff());
    EXPECT_EQ(64u, plugin->Events[1].data1);
    EXPECT_EQ(0u, plugin->Events[1].data2);
    plugin->Events.clear();

    Access::PushLive(router, MidiEvent::MakeNoteOn(272u, 0u, 62u, 100u));
    Access::Publish(router, 4u);
    Access::Publish(router, 5u, 4u);
    Access::DispatchLive(router);
    RenderStationBlock(station, 256u);
    EXPECT_TRUE(plugin->Events.empty());
}

TEST(TriggerPredelayStation, LiveIngressOverflowRetiresOnlyTheLostKeyboard)
{
    auto station = TriggerPredelayStationTest::MakeStation();
    midi::MidiRouter router;
    midi::MidiRouterCaptureTestAccess::Setup(router, station);
    auto& arp = station->LiveArpeggiator();
    auto settings = midi::LiveArpSettings::Rising("Keys A");
    settings.Devices.push_back("Keys B");
    arp.Set(settings);
    test::MidiLoopCapturingOutputSink sink;
    unsigned a, b;
    const auto first = arp.InputRevision("Keys A", 0, &a);
    const auto other = arp.InputRevision("Keys B", 0, &b);
    arp.Begin({0, 400}, 0, 1, sink);
    ASSERT_TRUE(arp.Accept(midi::MidiEvent::MakeNoteOn(0, 0, 60, 90), first, sink, a));
    ASSERT_TRUE(arp.Accept(midi::MidiEvent::MakeNoteOn(0, 0, 67, 90), other, sink, b));
    arp.End(40, sink);
    midi::MidiRouterCaptureTestAccess::DropLiveRelease(router);
    EXPECT_NE(first, arp.InputRevision("Keys A", 0));
    EXPECT_EQ(other, arp.InputRevision("Keys B", 0));
    sink.events.clear();
    arp.Begin({.1, 400}, 40, 1, sink);
    arp.End(50, sink);
    ASSERT_EQ(1u, sink.events.size());
    EXPECT_TRUE(sink.events[0].event.IsNoteOff());
    EXPECT_EQ(60, sink.events[0].event.data1);
    settings.Devices = {"Keys B"};
    arp.Set(settings);
    arp.Begin({.125, 400}, 50, 1, sink);
    arp.End(110, sink);
    ASSERT_EQ(3u, sink.events.size());
    EXPECT_TRUE(sink.events.back().event.IsNoteOn());
    EXPECT_EQ(67, sink.events.back().event.data1);
}

TEST(TriggerPredelayStation, PunchKeepsMidiArrivingBetweenAudioCallbacks)
{
    auto station = TriggerPredelayStationTest::MakeStation();
    midi::MidiRouter router;
    midi::MidiRouterCaptureTestAccess::Setup(router, station);
    io::UserConfig config;
    audio::AudioStreamParams params{};
    params.SampleRate = config.Audio.SampleRate = 48000u;
    constexpr auto start = 100000u;
    constexpr auto blockSize = 256u;
    engine::TriggerParams bindings;
    bindings.MidiInputDevices = {"Keys A"};
    bindings.Activate.emplace_back().SetDown({engine::TRIGGER_KEY, '3', 1u}, true);
    bindings.Ditch.emplace_back().SetDown({engine::TRIGGER_KEY, '4', 1u}, true);
    bindings.DebounceMs = constants::DefaultDebounceMs;
    auto trigger = std::make_unique<engine::Trigger>(bindings);
    trigger->SetReceiver(station);
    const auto baseTime = std::chrono::steady_clock::now();
    const auto key = [&](unsigned code, bool down, unsigned ms, unsigned boundary)
    {
        base::Action action;
        const auto time = baseTime + std::chrono::milliseconds(ms);
        action.SetActionTime(time);
        ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, 0u, engine::TRIGGER_KEY,
            code, down, action).IsEaten);
        trigger->OnTick(time, blockSize, config, params, 0u, boundary);
        trigger->ProcessStructuralActionsOnJob(config, params);
    };
    key('4', true, 0u, start - blockSize);
    key('3', true, 50u, start);
    key('3', false, 100u, start + blockSize);
    key('4', false, 150u, start + 2u * blockSize);
    trigger->OnTick(baseTime + std::chrono::seconds(1), blockSize, config, params, 0u, start + 3u * blockSize);
    ASSERT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
    station->CommitChanges();
    ASSERT_EQ(1u, station->GetLoopTakes().size());
    const auto take = station->GetLoopTakes().back();
    audio::PlaybackRateHistory history(8u);
    auto advance = [&](unsigned device, unsigned frames)
    {
        const audio::PlaybackRateBlock block{1.0, 1.0, 480.0, frames, 1u};
        ASSERT_TRUE(history.Append(device, block));
        take->BeginPlaybackRateBlock(block, device, &history, false);
        take->BeginCaptureAudioBoundary(device, device, device);
        ASSERT_FALSE(take->IsCaptureCancelled());
    };
    ASSERT_TRUE(history.Append(0u, {1.0, 1.0, 480.0, start, 1u}));
    constexpr auto punch = start + 4u * blockSize;
    advance(start, punch - start);
    advance(punch, blockSize);
    ASSERT_TRUE(take->HasCaptureRateMapping());
    key('3', true, 1100u, punch);
    ASSERT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
    const auto now = punch + blockSize;
    // The device clock extrapolates from the last completed callback. The
    // next callback has not yet published the source rate for these notes.
    midi::MidiRouterCaptureTestAccess::Push(router, 0u, midi::MidiEvent::MakeNoteOn(now + 32u, 0u, 64u, 90u),
        (std::numeric_limits<std::int64_t>::max)());
    midi::MidiRouterCaptureTestAccess::Push(router, 0u, midi::MidiEvent::MakeNoteOff(now + 96u, 0u, 64u));
    midi::MidiRouterCaptureTestAccess::Publish(router, 2u, 1u);
    midi::MidiRouterCaptureTestAccess::Publish(router, 3u, 2u);
    router.RequestTriggerLearn({10u, 1u, 3u});
    router.PumpMidi({station}, now, config, params);
    const auto learn = router.TriggerLearnObservation();
    ASSERT_TRUE(learn);
    EXPECT_TRUE(learn->Armed);
    EXPECT_FALSE(learn->Binding);
    ASSERT_FALSE(take->IsCaptureCancelled());
    advance(now, blockSize);
    router.PumpMidi({station}, now + blockSize, config, params);
    key('3', false, 1800u, now + blockSize);
    ASSERT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
    advance(now + blockSize, 8192u);
    take->Play(0u, 2048u, 0u);
    router.PumpMidi({station}, now + blockSize + 8192u, config, params);
    ASSERT_FALSE(take->IsCaptureCancelled());
    const auto loop = TriggerPredelayStationTest::FindStream(take, "Keys A", 0u);
    ASSERT_TRUE(loop);
    ASSERT_EQ(2u, loop->EventCount());
    midi::MidiEvent event{};
    ASSERT_TRUE(loop->TryGetEvent(0u, event));
    EXPECT_EQ(64u, event.data1);
    EXPECT_EQ(now - start + 32u, event.sampleOffset);
    ASSERT_TRUE(loop->TryGetEvent(1u, event));
    EXPECT_EQ(now - start + 96u, event.sampleOffset);
}

TEST(TriggerPredelayStation, RecordingHintUsesThePublishedLiveOverride)
{
    auto station = TriggerPredelayStationTest::MakeStation();
    midi::MidiRouter router;
    EXPECT_FALSE(router.ForcedLiveCaptureChannel());
    midi::MidiRouterCaptureTestAccess::Setup(router, station);
    midi::MidiRouterCaptureTestAccess::PublishLiveOverride(router, 4u, false);
    EXPECT_FALSE(router.ForcedLiveCaptureChannel());
    midi::MidiRouterCaptureTestAccess::PublishLiveOverride(router, 0u, true);
    EXPECT_FALSE(router.ForcedLiveCaptureChannel());
    midi::MidiRouterCaptureTestAccess::PublishLiveOverride(router, 4u, true);
    EXPECT_EQ(3u, router.ForcedLiveCaptureChannel());
}

TEST(TriggerPredelayStation, RouterDrainsEveryEndpointBeforeClosingAndCapturesUpwardQuantisation)
{
    for (const auto delay : {0.0, 80.0})
    {
        auto station = TriggerPredelayStationTest::MakeStation();
        midi::MidiRouter router;
        midi::MidiRouterCaptureTestAccess::Setup(router, station);
        constexpr auto trigger = 100000u;
        const auto onset = trigger - (delay > 0.0 ? 3744u : 0u);
        midi::MidiRouterCaptureTestAccess::Push(router, 0u, midi::MidiEvent::MakeNoteOn(trigger + 10u, 0u, 42u, 70u));
        midi::MidiRouterCaptureTestAccess::Push(router, 1u, midi::MidiEvent::MakeNoteOn(onset, 0u, 36u, 100u));
        midi::MidiRouterCaptureTestAccess::Push(router, 1u, midi::MidiEvent::MakeNoteOff(onset + 144u, 0u, 36u));
        io::UserConfig config;
        config.Audio.SampleRate = 48000u;
        audio::AudioStreamParams params;
        params.SampleRate = 48000u;
        router.PumpMidi({station}, trigger + 64u, config, params);
        auto started = station->OnAction(TriggerPredelayStationTest::Start(trigger, delay));
        ASSERT_TRUE(started.IsEaten);
        auto take = station->GetLoopTakes().back();
        // Queued before STOP, drained only after structural END.
        midi::MidiRouterCaptureTestAccess::Push(router, 1u, midi::MidiEvent::MakeNoteOn(trigger + 1000u, 0u, 38u, 90u));
        midi::MidiRouterCaptureTestAccess::Push(router, 1u, midi::MidiEvent::MakeNoteOff(trigger + 1200u, 0u, 38u));
        auto stop = TriggerPredelayStationTest::Start(trigger + 47550u, 0.0);
        stop.ActionType = actions::TriggerAction::TRIGGER_REC_END;
        stop.TargetId = started.TargetId;
        stop.SampleCount = 47550u;
        ASSERT_TRUE(station->OnAction(stop).IsEaten);
        EXPECT_TRUE(take->MidiTriggerCapturePending());
        // D0 has U>S. Its after-STOP note must survive, its event at U must not.
        midi::MidiRouterCaptureTestAccess::Push(router, 1u, midi::MidiEvent::MakeNoteOn(trigger + 47800u, 0u, 40u, 80u));
        midi::MidiRouterCaptureTestAccess::Push(router, 1u, midi::MidiEvent::MakeNoteOff(trigger + 47900u, 0u, 40u));
        midi::MidiRouterCaptureTestAccess::Push(router, 1u, midi::MidiEvent::MakeNoteOn(trigger + 48000u, 0u, 44u, 80u));
        router.PumpMidi({station}, trigger + 53000u, config, params);
        EXPECT_FALSE(take->MidiTriggerCapturePending());
        unsigned int kicks = 0, queued = 0, future = 0, excluded = 0;
        for (const auto& loop : take->GetMidiLoops())
        for (std::size_t i = 0; i < loop->EventCount(); ++i)
        {
            midi::MidiEvent event;
            ASSERT_TRUE(loop->TryGetEvent(i, event));
            if (!event.IsNoteOn()) continue;
            if (event.data1 == 36u) { ++kicks; EXPECT_EQ(delay > 0.0 ? 96u : 0u, event.sampleOffset); }
            if (event.data1 == 38u) ++queued;
            if (event.data1 == 40u) ++future;
            if (event.data1 == 44u) ++excluded;
        }
        EXPECT_EQ(1u, kicks);
        EXPECT_EQ(1u, queued);
        EXPECT_EQ(delay > 0.0 ? 0u : 1u, future);
        EXPECT_EQ(0u, excluded);
    }
}

TEST(TriggerPredelayStation, ZeroEffectiveHardwareLatencyUsesCaptureAlignment)
{
    auto station = TriggerPredelayStationTest::MakeStation();
    auto action = TriggerPredelayStationTest::Start(100000u, 0.0);
    action.InputChannels = {0u};
    action.MidiInputDevices.clear();
    io::UserConfig config;
    config.Audio.SampleRate = 48000u;
    config.Audio.ManualInputLatency = 100000;
    action.SetUserConfig(config);
    audio::AudioStreamParams params;
    params.SampleRate = 48000u;
    params.InputLatency = 0u;
    action.SetAudioParams(params);
    ASSERT_TRUE(station->OnAction(action).IsEaten);
    EXPECT_EQ(config.TriggerLoopAlignmentSamps(params.SampleRate),
        station->GetLoopTakes().back()->CaptureTiming().SourceAgeSamps);
}

TEST(TriggerPredelayStation, OnlyReturningCaptureNeedsTheHeardOutputHistory)
{
    for (unsigned mode = 0; mode < 4; ++mode)
    {
        SCOPED_TRACE(mode);
        const auto station = TriggerPredelayStationTest::MakeStation();
        auto action = TriggerPredelayStationTest::Start(100000u, 0.0);
        if (mode % 2u == 0u)
        {
            action.InputChannels = {0u};
            action.MidiInputDevices.clear();
        }
        if (mode >= 2u)
        {
            auto source = station->AddTake();
            source->Record(action.InputChannels, station->Name(), {0u}, {"Keys A"});
            source->CommitChanges();
            source->Play(0u, 128u, 0u);
            station->CommitChanges();
            source->BeginCaptureAudioBoundary(100000u, 100000u, 100000u);
            EXPECT_EQ(source->GetLoops().empty(), mode == 3u);
            action.ActionType = actions::TriggerAction::TRIGGER_OVERDUB_START;
            auto mixer = std::make_shared<audio::AudioMixer>(engine::Trigger::GetOverdubMixerParams(action.InputChannels));
            action.OverdubWriter = engine::Trigger::CreateBounceWriter(mixer);
        }
        audio::AudioStreamParams params{};
        params.SampleRate = 48000u;
        params.OutputLatency = 70000u;
        params.ProgramDelay = 24000u;
        action.SetAudioParams(params);
        EXPECT_EQ(station->OnAction(action).IsEaten, mode != 2u);
        EXPECT_EQ(station->GetLoopTakes().size(), mode == 3u ? 2u : 1u);
    }
}

TEST(TriggerPredelayStation, FirstAudioAndMixedMasterReserveCompensatedOrigin)
{
    for (const auto delay : {0.0, 80.0, -80.0})
    for (const auto withMidi : {false, true})
    {
        SCOPED_TRACE(delay);
        SCOPED_TRACE(withMidi);
        auto station = TriggerPredelayStationTest::MakeStation();
        station->SetSampleRate(48000.0f);
        auto clock = std::make_shared<Timer>();
        station->SetClock(clock);
        // Keep the first recorded master behind unrelated earlier material.
        if (delay == 0.0 && !withMidi)
        {
            station->AddTake(MakePlayingTimingTake("earlier-nonmaster",48000ul,0ul));
            station->CommitChanges();
        }
        constexpr auto trigger = 100000u;
        auto start = TriggerPredelayStationTest::Start(trigger, delay);
        start.InputChannels = {0u};
        if (!withMidi) start.MidiInputDevices.clear();
        const auto started = station->OnAction(start);
        ASSERT_TRUE(started.IsEaten);
        auto take = station->GetLoopTakes().back();
        take->CommitChanges();
        station->CommitChanges();
        // START publication can lag its admitted edge. The callback counter
        // then understates duration; first-master length must use edge stamps.
        constexpr auto handoffDelay = 4096u;
        auto current = trigger + handoffDelay;
        const auto advance = [&](std::uint32_t end) {
            std::vector<float> input(128u, 0.0f);
            while (current < end)
            {
                const auto count = (std::min)(128u, end - current);
                station->BeginCaptureAudioBoundary(current, current, 0u);
                base::AudioWriteRequest request;
                request.samples = input.data();
                request.numSamps = count;
                request.stride = 1u;
                request.fadeNew = 1.0f;
                request.source = base::Audible::AUDIOSOURCE_ADC;
                take->OnBlockWriteChannel(0u, request, 0);
                take->EndMultiWrite(count, true, base::Audible::AUDIOSOURCE_ADC);
                take->EndMultiPlay(count);
                current += count;
            }
        };
        advance(trigger + 48000u);
        station->BeginCaptureAudioBoundary(current, current, 0u);
        auto stop = start;
        stop.ActionType = actions::TriggerAction::TRIGGER_REC_END;
        stop.TargetId = started.TargetId;
        stop.MidiSample = trigger + 48000u;
        stop.SampleCount = 48000u - handoffDelay;
        ASSERT_TRUE(station->OnAction(stop).IsEaten);
        // Geometry and its compensated zero are committed together by the
        // callback after source coverage and topology publication are ready.
        EXPECT_EQ(0ul, clock->SeedSourceLength());
        const auto seed = clock->PendingRecordingSeedOnOwner();
        ASSERT_TRUE(seed);
        ASSERT_EQ(48000u, seed->LengthSamps);
        EXPECT_EQ(trigger - static_cast<std::uint32_t>(static_cast<std::int32_t>(delay * 48.0)),
            seed->RecordOrigin);
        EXPECT_GT(seed->LengthSamps, 0ul);
        EXPECT_TRUE(take->FirstMasterActivationPending());
        const auto deadline = trigger + seed->LengthSamps - take->CaptureTiming().SeamSamps
            + take->CaptureTiming().SourceAgeSamps;
        advance(deadline + 10000u);
        station->CompleteMidiIngressPump(current);
        for (const auto& job : take->CommitChanges()) take->OnAction(job);
        take->CommitChanges();
        station->CommitChanges();
        ASSERT_FALSE(take->IsCaptureCancelled());
        ASSERT_EQ(LoopTake::STATE_PLAYING, take->TakeState());
        station->BeginCaptureAudioBoundary(current, current, 0u);
        station->ApplyFirstMasterRecordingAtAudioBoundary(*clock, current);
        EXPECT_FALSE(take->FirstMasterActivationPending());
        ASSERT_EQ(seed->LengthSamps, clock->SeedSourceLength());
        const auto expected = static_cast<unsigned long>((static_cast<std::int64_t>(current - trigger)
            + take->CaptureTiming().DelaySamps + seed->LengthSamps) % seed->LengthSamps);
        EXPECT_EQ(expected, clock->SampOffset());
        EXPECT_EQ(expected, take->MidiPlayIndex());
        ASSERT_EQ(1u, take->GetLoops().size());
        EXPECT_EQ(expected, take->GetLoops().front()->BodyPlayIndex());
        if (delay == 0.0 && !withMidi)
        {
            station->CommitChanges(); // Consume the actual accepted master receipt.
            ASSERT_EQ(take,station->RecordedMasterTakeOnOwner());
            auto firstStation = TriggerPredelayStationTest::MakeStation();
            firstStation->AddTake(MakePlayingTimingTake("first-station-decoy",48000ul,0ul));
            firstStation->CommitChanges();
            const std::vector<std::shared_ptr<engine::Station>> stations{firstStation,station};
            engine::Quantiser quantiser; quantiser.SetClock(clock);
            quantiser.SetMidiGrain(clock->QuantiseSamps(),"accepted recording",stations);
            const auto master = take->GetLoops().front();
            ASSERT_FALSE(master->Id().empty());
            ASSERT_EQ(master->Id(),quantiser.MasterAudioLoopId());
            ASSERT_FALSE(quantiser.CurrentMasterDescription().empty());
            unsigned int publications=0u;
            quantiser.SetLocalMasterTimingPublisher([&](const auto&,auto,const auto*,const auto*){return ++publications;});
            const auto acceptedPhase=clock->AbsoluteSamplePos();
            EXPECT_EQ(engine::Quantiser::MasterOutcome::Unchanged,quantiser.SetMasterFromTarget(take,base::DEPTH_LOOPTAKE,stations,48000u,io::UserConfig{},true).Outcome);
            EXPECT_EQ(0u,publications); EXPECT_EQ(acceptedPhase,clock->AbsoluteSamplePos());
            engine::Quantiser restored; restored.SetClock(clock); restored.SetMidiGrain(clock->QuantiseSamps(),"restored master",stations);
            restored.RestoreMasterAudioLoopId(master->Id(),stations);
            restored.SetLocalMasterTimingPublisher([&](const auto&,auto,const auto*,const auto*){return ++publications;});
            EXPECT_EQ(engine::Quantiser::MasterOutcome::Unchanged,restored.SetMasterFromTarget(master,base::DEPTH_LOOP,stations,48000u,io::UserConfig{},true).Outcome);
            EXPECT_EQ(0u,publications); EXPECT_EQ(acceptedPhase,clock->AbsoluteSamplePos());

            master->SetPlaybackOffsetSamps(-1500);
			auto takeGrid = take->MidiQuantisation();
			takeGrid.PhaseOffsetSamps = 500;
			take->SetMidiQuantisation(takeGrid);
			station->SetStationPhaseOffsetSamps(300);
			quantiser.SetGlobalPhaseOffsetSamps(200, stations);
            SettleTimingOffset(master);
            quantiser.UpdateStationHints(nullptr,base::DEPTH_LOOP,false,stations);
            struct DirectoryCleanup
            {
                std::filesystem::path Path;
                ~DirectoryCleanup() { std::error_code error; std::filesystem::remove_all(Path,error); }
            } directory{TestPaths::FixtureDirectory() / ("recorded-master-" + std::to_string(GetCurrentProcessId()))};
            ASSERT_TRUE(std::filesystem::create_directory(directory.Path));
            std::mutex sceneMutex;
            audio::AudioStreamParams stream; stream.SampleRate = 48000u;
            ASSERT_TRUE(io::IoSessionExporter::ExportSessionToDirectory(stations,nullptr,quantiser,
                io::JamFile::GlobalMidiQuantState::Off,0.0,io::UserConfig{},stream,nullptr,
                sceneMutex,nullptr,directory.Path.wstring()));
            std::ifstream file(directory.Path / "session.jam"); std::stringstream text; text << file.rdbuf(); file.close();
            auto jam = io::JamFile::FromStream(std::move(text)); ASSERT_TRUE(jam);
            EXPECT_EQ(master->Id(),jam->MasterAudioLoopId);
            ASSERT_EQ(2u,jam->Stations.size()); ASSERT_EQ(2u,jam->Stations[1].LoopTakes.size());
            ASSERT_EQ(1u,jam->Stations[1].LoopTakes[1].Loops.size());
            EXPECT_EQ(master->Id(),jam->Stations[1].LoopTakes[1].Loops[0].Id);
            auto rig = io::RigFile::FromStream(std::stringstream(io::RigFile::DefaultJson)); ASSERT_TRUE(rig);
            rig->Triggers.clear(); rig->User.Midi.Devices.clear();
            auto loaded = engine::Scene::FromFile(engine::SceneParams({""},{},{640u,480u}),*jam,*rig,directory.Path.wstring());
            ASSERT_TRUE(loaded);
            const auto restoredStations = (*loaded)->SnapshotStations(); ASSERT_EQ(2u,restoredStations.size());
            const auto restoredClock = engine::SceneTimingRestoreTestAccess::Clock(**loaded);
            ASSERT_TRUE(restoredClock);
            EXPECT_EQ(jam->QuantiseSamps,restoredClock->QuantiseSamps());
            EXPECT_EQ(jam->MasterLengthSamps,restoredClock->SeedSourceLength());
            EXPECT_EQ(jam->AbsoluteSamplePos,restoredClock->AbsoluteSamplePos());
            EXPECT_EQ(-500,restoredStations[0]->MasterAudioReferenceOffsetSamps());
            EXPECT_EQ(-500,restoredStations[1]->MasterAudioReferenceOffsetSamps());
            // Scene commit may skip a contended frame while its job owner runs.
            const auto publishDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            do
            {
                (*loaded)->CommitChanges();
                if (!restoredStations[1]->GetLoopTakes()[1]->GetLoops().empty()) break;
                std::this_thread::yield();
            } while (std::chrono::steady_clock::now() < publishDeadline);
            ASSERT_EQ(2u,restoredStations[1]->GetLoopTakes().size());
            ASSERT_EQ(1u,restoredStations[1]->GetLoopTakes()[1]->GetLoops().size());
            const auto restoredMaster = restoredStations[1]->GetLoopTakes()[1]->GetLoops()[0];
            EXPECT_EQ(master->Id(),restoredMaster->Id());
            EXPECT_EQ(-1500,restoredMaster->PlaybackOffsetSamps());
			EXPECT_EQ(-500, restoredMaster->TotalPlaybackOffsetSamps());
			EXPECT_EQ(300, restoredStations[1]->StationPhaseOffsetSamps());
			EXPECT_EQ(500, restoredStations[1]->GetLoopTakes()[1]->MidiQuantisation().PhaseOffsetSamps);
            EXPECT_EQ(master->PlaybackBodyIndex(),restoredMaster->PlaybackBodyIndex());
            EXPECT_EQ(0,restoredStations[1]->GetLoopTakes()[0]->GetLoops()[0]->PlaybackOffsetSamps());
            (*loaded)->Shutdown();
            auto emptyJam = *jam;
            for (auto& savedStation : emptyJam.Stations) savedStation.LoopTakes.clear();
            auto empty = engine::Scene::FromFile(engine::SceneParams({""},{},{640u,480u}),emptyJam,*rig,directory.Path.wstring());
            ASSERT_TRUE(empty);
            const auto emptyClock = engine::SceneTimingRestoreTestAccess::Clock(**empty);
            ASSERT_TRUE(emptyClock);
            EXPECT_EQ(0u,emptyClock->QuantiseSamps());
            EXPECT_EQ(0ul,emptyClock->SeedSourceLength());
            EXPECT_EQ(0u,emptyClock->AbsoluteSamplePos());
            (*empty)->Shutdown();
        }
    }
}

TEST(TriggerPredelayStation, FirstAudioMasterPlaysReadyRangesBeforeTailCompletion)
{
    for (const auto delay : {80.0, -80.0})
    {
        SCOPED_TRACE(delay);
        auto station = TriggerPredelayStationTest::MakeStation();
        auto clock = std::make_shared<Timer>();
        station->SetClock(clock);
        constexpr auto trigger = 100000u;
        constexpr auto length = 192000u;
        constexpr auto block = 128u;
        auto start = TriggerPredelayStationTest::Start(trigger, delay);
        start.InputChannels = {0u};
        start.MidiInputDevices.clear();
        const auto started = station->OnAction(start);
        ASSERT_TRUE(started.IsEaten);
        auto take = station->GetLoopTakes().back();
        take->CommitChanges();
        station->CommitChanges();
        std::vector<float> input(block, 0.25f);
        for (auto current = trigger; current < trigger + length; current += block)
        {
            station->BeginCaptureAudioBoundary(current, current, 0u);
            base::AudioWriteRequest request;
            request.samples = input.data();
            request.numSamps = block;
            request.stride = 1u;
            request.fadeNew = 1.0f;
            request.source = base::Audible::AUDIOSOURCE_ADC;
            take->OnBlockWriteChannel(0u, request, 0);
            take->EndMultiWrite(block, true, base::Audible::AUDIOSOURCE_ADC);
            take->EndMultiPlay(block);
        }
        station->BeginCaptureAudioBoundary(trigger + length, trigger + length, 0u);
        auto stop = start;
        stop.ActionType = actions::TriggerAction::TRIGGER_REC_END;
        stop.TargetId = started.TargetId;
        stop.MidiSample = trigger + length;
        stop.SampleCount = length;
        ASSERT_TRUE(station->OnAction(stop).IsEaten);
        station->BeginCaptureAudioBoundary(trigger + length, trigger + length, 0u);
        station->ApplyFirstMasterRecordingAtAudioBoundary(*clock, trigger + length);
        ASSERT_EQ(LoopTake::STATE_PLAYINGRECORDING, take->TakeState());
        EXPECT_FALSE(take->FirstMasterActivationPending());
        EXPECT_EQ(length, clock->SeedSourceLength());
        ASSERT_EQ(1u, take->GetLoops().size());
        const auto loop = take->GetLoops().front();
        EXPECT_FALSE(loop->TriggerCaptureComplete());
        std::vector<float> output(block, 0.0f);
        if (delay > 0.0)
        {
            ASSERT_TRUE(take->AudioCaptureReady(block));
            ASSERT_EQ(block, loop->ReadBlock(output.data(), 0, block));
            EXPECT_FLOAT_EQ(0.25f, output.front());
        }
        else
        {
            EXPECT_FALSE(take->AudioCaptureReady(block));
            EXPECT_EQ(0u, loop->ReadBlock(output.data(), 0, block));
        }
    }
}

TEST(TriggerPredelayStation, NewFormatRejectsLookbackAcrossItsEpoch)
{
    auto station = TriggerPredelayStationTest::MakeStation();
    station->ObservePhysicalMidiForRecording(midi::MidiEvent::MakeNoteOn(10000u, 0u, 36u, 100u), "Keys A");
    station->SetSampleRate(48000.0f);
    station->BeginCaptureAudioBoundary(20000u, 90000u, 0u);
    auto action = TriggerPredelayStationTest::Start(20100u, 80.0);
    EXPECT_FALSE(station->OnAction(action).IsEaten);
    action.PreDelayMs = 0.0;
    ASSERT_TRUE(station->OnAction(action).IsEaten);
    const auto take = station->GetLoopTakes().back();
    midi::MidiEvent continuation;
    ASSERT_TRUE(take->GetMidiLoops()[0]->TryGetEvent(0u, continuation));
    EXPECT_EQ(0u, continuation.sampleOffset);
    EXPECT_EQ(36u, continuation.data1);
}


TEST(PerformanceKnobRouting, ShortcutReservesOnlyWinnerAndExcludesTriggerLearn)
{
    using Access = midi::MidiRouterCaptureTestAccess;
    auto station = TriggerPredelayStationTest::MakeStation();
    station->SetNumBusChannels(2);
    station->SetNumDacChannels(2);
    station->CommitChanges();
    audio::ProgramFx fx;
    midi::PerformanceKnobs::Stations owners{station};
    midi::MidiRouter router;
    Access::Setup(router, station);
    ASSERT_TRUE(router.OpenRigTriggerInput(1u));
    router.Knobs.Bind(fx, &owners);
    io::UserConfig config;
    audio::AudioStreamParams params; params.SampleRate = 48000u;
    router.PumpMidi(owners, 200u, config, params);
    EXPECT_FALSE(Access::RouteCc(router, 0, 22));
    router.Knobs.TouchSend(engine::SendSource::Whole(station), vst::IVstPlugin::NextGesture());
    router.WiringShortcut(false);
    ASSERT_TRUE(router.Knobs.Wiring()) << router.Knobs.Status;
    router.RequestTriggerLearn({11u,1u,1u});
    router.PumpMidi(owners, 220u, config, params);
    EXPECT_FALSE(router.TriggerLearnObservation()->Error.empty());
    EXPECT_FALSE(router.TriggerLearnObservation()->Armed);
    router.EndTriggerLearn();
    EXPECT_FALSE(Access::RouteCc(router, 0, 64));
    EXPECT_TRUE(Access::RouteCc(router, 1, 22));
    EXPECT_FALSE(Access::RouteCc(router, 0, 22));
    router.PumpMidi(owners, 240u, config, params);
    ASSERT_TRUE(router.Knobs.Registration());
    EXPECT_EQ(router.Knobs.Registration()->Device, "Keys B");
    EXPECT_EQ(router.Knobs.Registration()->Channel, 2u);
    router.Knobs.SubmitRegistration(2u);
    router.RestoreKnobs({*router.Knobs.Registration()}, 2u);
    ASSERT_FALSE(router.Knobs.Wiring());
    EXPECT_TRUE(Access::RouteCc(router, 1, 22));
    EXPECT_FALSE(Access::RouteCc(router, 0, 22));
    router.WiringShortcut(false);
    router.WiringShortcut(false);
    EXPECT_FALSE(Access::RouteCc(router, 1, 23));
}

TEST(TriggerBindingLearn, FreshValidatedPassiveIngressFreezesOneCandidateAndInfersInverseEdges)
{
    auto station = TriggerPredelayStationTest::MakeStation();
    midi::MidiRouter router; midi::MidiRouterCaptureTestAccess::Setup(router, station);
    ASSERT_TRUE(router.OpenRigTriggerInput(1u));
    station->SetAllowedMidiChannels({1u,2u,3u});
    const auto started = station->OnAction(TriggerPredelayStationTest::Start(100u,0.0)); ASSERT_TRUE(started.IsEaten);
    const auto take = station->GetLoopTakes().back();
    io::UserConfig config; config.Audio.SampleRate = 48000u;
    audio::AudioStreamParams params; params.SampleRate = 48000u;
    router.RequestTriggerLearn({10u,1u,1u});
    midi::MidiRouterCaptureTestAccess::Push(router,0u,midi::MidiEvent::MakeNoteOn(100u,0u,60u,100u));
    midi::MidiRouterCaptureTestAccess::Push(router,0u,midi::MidiEvent::MakeNoteOff(110u,0u,60u));
    midi::MidiRouterCaptureTestAccess::Push(router,0u,midi::MidiEvent::MakeNoteOn(150u,1u,61u,100u));
    router.PumpMidi({station},200u,config,params);
    ASSERT_TRUE(router.TriggerLearnObservation()); EXPECT_TRUE(router.TriggerLearnObservation()->Armed);
    EXPECT_FALSE(router.TriggerLearnObservation()->Binding); // Queued pre-arm input still drained normally.
    const auto boundary = midi::MidiRouterCaptureTestAccess::ArmBoundary(router);
    midi::MidiRouterCaptureTestAccess::OverrideTriggers(router);
    midi::MidiRouterCaptureTestAccess::Push(router,0u,midi::MidiEvent::MakeNoteOn(201u,1u,61u,0u),boundary+1);
    midi::MidiRouterCaptureTestAccess::Push(router,0u,midi::MidiEvent::MakeNoteOn(202u,1u,62u,100u),boundary+2);
    midi::MidiRouterCaptureTestAccess::Push(router,0u,midi::MidiEvent::MakeNoteOff(203u,1u,62u),boundary+3);
    router.PumpMidi({station},220u,config,params);
    auto learned = router.TriggerLearnObservation(); ASSERT_TRUE(learned->Binding);
    EXPECT_EQ(61u, learned->Binding->Press.Code); EXPECT_EQ(0u, learned->Binding->Press.State);
    EXPECT_EQ(1u, learned->Binding->Release.State); EXPECT_EQ(2u, learned->Binding->Press.Channel);
    EXPECT_EQ(1u, learned->PhysicalChannel); EXPECT_FALSE(learned->Armed);
    router.RequestTriggerLearn({10u,2u,1u}); router.PumpMidi({station},230u,config,params);
    const std::string serial = "serial-test";
    midi::MidiRouterCaptureTestAccess::Serial(router,serial,true);
    router.PumpSerial(config,params); ASSERT_TRUE(router.TriggerLearnObservation()->Binding);
    EXPECT_EQ(io::RigFile::BindingSource::Serial,router.TriggerLearnObservation()->Binding->Source);
    router.RequestTriggerLearn({10u,3u,1u}); router.PumpMidi({station},240u,config,params);
    midi::MidiRouterCaptureTestAccess::Serial(router,serial,true); router.PumpSerial(config,params);
    EXPECT_FALSE(router.TriggerLearnObservation()->Binding); // Repeated reports cannot teach a fresh edge.
    midi::MidiRouterCaptureTestAccess::Serial(router,serial,false); router.PumpSerial(config,params);
    ASSERT_TRUE(router.TriggerLearnObservation()->Binding); EXPECT_EQ(0u,router.TriggerLearnObservation()->Binding->Press.State);
    router.RequestTriggerLearn({10u,4u,1u}); router.PumpMidi({station},250u,config,params);
    router.ObserveTriggerLearnKey(69u); EXPECT_FALSE(router.TriggerLearnObservation()->Binding);
    router.ObserveTriggerLearnKey(65u); ASSERT_TRUE(router.TriggerLearnObservation()->Binding);
    EXPECT_EQ(io::RigFile::KeyboardDevice,router.TriggerLearnObservation()->Binding->Device);
    router.RequestTriggerLearn({10u,0u,1u}); router.PumpMidi({station},260u,config,params);
    router.ObserveTriggerLearnKey(66u); EXPECT_FALSE(router.TriggerLearnObservation()->Binding);
    EXPECT_FALSE(router.TriggerLearnObservation()->Armed);
    router.EndTriggerLearn(); EXPECT_FALSE(router.TriggerLearnObservation());
    auto stop = TriggerPredelayStationTest::Start(48100u,0.0); stop.ActionType = actions::TriggerAction::TRIGGER_REC_END;
    stop.TargetId = started.TargetId; stop.SampleCount = 48000u; ASSERT_TRUE(station->OnAction(stop).IsEaten);
    router.PumpMidi({station},54000u,config,params); EXPECT_FALSE(take->MidiTriggerCapturePending());
    unsigned int attacks[3]{}, releases[3]{};
    for (const auto& loop : take->GetMidiLoops()) for (std::size_t i = 0u; i < loop->EventCount(); ++i)
    {
        midi::MidiEvent event; ASSERT_TRUE(loop->TryGetEvent(i,event));
        if (event.data1 >= 60u && event.data1 <= 62u)
        { if (event.IsNoteOn()) ++attacks[event.data1-60u]; if (event.IsNoteOff()) ++releases[event.data1-60u]; }
    }
    for (auto i = 0u; i < 3u; ++i) { EXPECT_EQ(1u,attacks[i]) << i; EXPECT_EQ(1u,releases[i]) << i; }
    for (const auto value : {0u,1u,127u})
    {
        const auto binding = io::TriggerBindingLearn::Midi("keys",midi::MidiEvent{0u,0xb0u,64u,static_cast<std::uint8_t>(value)});
        ASSERT_TRUE(binding); EXPECT_EQ(value != 0u,binding->Press.State); EXPECT_EQ(value == 0u,binding->Release.State);
    }
}

TEST(AudioLoopShift, HierarchyOffsetsComposeAndResetIndependently)
{
	auto take = MakePlayingTimingTake("hierarchy", 1000ul, 300ul);
	auto sibling = MakePlayingTimingTake("sibling", 1500ul, 400ul);
	auto loop = take->GetLoops().front();
	auto siblingLoop = sibling->GetLoops().front();
	auto station = std::make_shared<engine::Station>(engine::StationParams{},
		engine::Station::GetMixerParams({100,100}, MergeMixBehaviourParams{}));
	station->AddTake(take); station->AddTake(sibling); station->CommitChanges();
	loop->SetPlaybackOffsetSamps(10);
	siblingLoop->SetPlaybackOffsetSamps(-10);
	auto settings = take->MidiQuantisation(); settings.PhaseOffsetSamps = 30;
	take->SetMidiQuantisation(settings);
	settings.PhaseOffsetSamps = -40; sibling->SetMidiQuantisation(settings);
	station->SetStationPhaseOffsetSamps(100);
	station->SetGlobalPhaseOffsetSamps(20);
	EXPECT_EQ(160, loop->TotalPlaybackOffsetSamps());
	EXPECT_EQ(70, siblingLoop->TotalPlaybackOffsetSamps());
	SettleTimingOffset(loop); loop->SetBodyPlayIndex(300ul);
	EXPECT_EQ(140ul, loop->PlaybackBodyIndex());
	EXPECT_EQ(300ul, loop->BodyPlayIndex());
	// Resetting the station preserves both take-local and stream-local values.
	station->SetStationPhaseOffsetSamps(0);
	EXPECT_EQ(60, loop->TotalPlaybackOffsetSamps());
	EXPECT_EQ(-30, siblingLoop->TotalPlaybackOffsetSamps());
	EXPECT_EQ(30, take->MidiQuantisation().PhaseOffsetSamps);
	EXPECT_EQ(-40, sibling->MidiQuantisation().PhaseOffsetSamps);
	EXPECT_EQ(10, loop->PlaybackOffsetSamps());
	settings = take->MidiQuantisation(); settings.PhaseOffsetSamps = 0;
	take->SetMidiQuantisation(settings);
	EXPECT_EQ(30, loop->TotalPlaybackOffsetSamps());
	EXPECT_EQ(-30, siblingLoop->TotalPlaybackOffsetSamps());
	// Newly added loops inherit the owners without baking that into local state.
	auto added = MakeTimingLoop(1000ul);
	take->AddLoop(added); take->CommitChanges();
	EXPECT_EQ(0, added->PlaybackOffsetSamps());
	EXPECT_EQ(20, added->TotalPlaybackOffsetSamps());
}

TEST(AudioLoopShift, HandleChangesAudioOnlyAndDoubleClickResetsAcceptedOffset)
{
	auto take = MakeTimingTestLoopTake("audio-shft");
    take->Record({},"audio-shift");
	auto loop = MakeTimingLoop(1000ul, true);
	loop->SetBodyPlayIndex(300ul);
	take->AddLoop(loop); take->CommitChanges();
    take->Play(constants::MaxLoopFadeSamps,1000u,0u);
    ASSERT_EQ(engine::LoopTake::STATE_PLAYING,take->TakeState()); ASSERT_TRUE(take->HasCompletedTimingMaterial());
    loop->SetBodyPlayIndex(300ul);
	take->SetMidiVisualPosition(300ul, 1000ul);
	auto station = std::make_shared<engine::Station>(engine::StationParams{}, engine::Station::GetMixerParams({100,100}, MergeMixBehaviourParams{}));
	station->AddTake(take); station->CommitChanges();
	std::vector<std::shared_ptr<engine::Station>> stations{station};
	graphics::CtrlHandleOverlay overlay;
	engine::Quantiser quantiser;
	quantiser.SetClock(std::make_shared<Timer>());
	ASSERT_TRUE(quantiser.TrySetMasterFromHover(loop,base::DEPTH_LOOP,stations,1000u,io::UserConfig{},false));
	gui::QuantiserController controller(overlay, quantiser, stations);
	gui::QuantisationInteractionContext context;
	context.SelectDepth = base::DEPTH_LOOP;
	context.CursorPos = {200,200}; context.ViewportSize = {800,600}; context.SampleRate = 1000u;
	context.SelectedAudioLoops = {loop}; context.LoopDepthHasAudioTarget = true;
	const gui::QuantiserController::ChildResolver resolve = [loop](const auto&) { return loop; };
	const auto now = Timer::GetTime();
	controller.OnCtrlModifierChanged(true, now, context, resolve);
	ASSERT_TRUE(overlay.ButtonCenter(0)); EXPECT_FALSE(overlay.ButtonCenter(1));
	float expected = 0; loop->SetBodyPlayIndex(250ul); ASSERT_EQ(1u, loop->ReadBlock(&expected,0,1u)); loop->SetBodyPlayIndex(300ul);
	actions::TouchAction press; press.SetActionTime(now); press.Position = *overlay.ButtonCenter(0);
	ASSERT_TRUE(controller.TryHandleTouchAction(press,1000u,true,context,resolve)->IsEaten);
	actions::TouchMoveAction move; move.Position = press.Position; move.Position.X += 50;
	ASSERT_TRUE(controller.TryHandleTouchMove(move,1000u)->IsEaten);
	EXPECT_DOUBLE_EQ(0.0,loop->AppliedPlaybackOffsetSamps());
	EXPECT_EQ(0,station->MasterAudioReferenceOffsetSamps());
	SettleTimingOffset(loop); loop->SetBodyPlayIndex(300ul);
	quantiser.RefreshMasterAudioReference(station);
	EXPECT_EQ(50,station->MasterAudioReferenceOffsetSamps());
	auto laterStation = std::make_shared<engine::Station>(engine::StationParams{}, engine::Station::GetMixerParams({100,100}, MergeMixBehaviourParams{}));
	quantiser.InitialiseStationMidiGrid(laterStation);
	EXPECT_EQ(50,laterStation->MasterAudioReferenceOffsetSamps());
	EXPECT_EQ(50, loop->PlaybackOffsetSamps()); EXPECT_EQ(250ul, loop->PlaybackBodyIndex());
	EXPECT_EQ(300ul, loop->BodyPlayIndex()); EXPECT_EQ(300ul, take->MidiVisualPosition());
	EXPECT_EQ(0, take->MidiQuantisation().PhaseOffsetSamps);
	float actual = 0; ASSERT_EQ(1u, loop->ReadBlock(&actual,0,1u)); EXPECT_FLOAT_EQ(expected,actual);
	EXPECT_EQ(250u, take->MasterPhaseAtAudioBoundary(loop.get(),1000u));
	press.State = actions::TouchAction::TOUCH_UP; press.Position = move.Position;
	controller.TryHandleTouchAction(press,1000u,true,context,resolve);
	// A fresh click pair on SHFT uses the same OS time/distance criteria as sliders.
	press.State = actions::TouchAction::TOUCH_DOWN; press.Position = *overlay.ButtonCenter(0); press.SetActionTime(now + std::chrono::seconds(1));
	controller.TryHandleTouchAction(press,1000u,true,context,resolve);
	press.State = actions::TouchAction::TOUCH_UP; controller.TryHandleTouchAction(press,1000u,true,context,resolve);
	press.State = actions::TouchAction::TOUCH_DOWN; press.SetActionTime(now + std::chrono::milliseconds(1100));
	controller.TryHandleTouchAction(press,1000u,true,context,resolve);
	SettleTimingOffset(loop); loop->SetBodyPlayIndex(300ul);
	quantiser.RefreshMasterAudioReference(station);
	EXPECT_EQ(0,station->MasterAudioReferenceOffsetSamps());
	EXPECT_EQ(0,loop->PlaybackOffsetSamps()); EXPECT_EQ(300ul,loop->PlaybackBodyIndex());
}

TEST(AudioLoopShift, SignedOffsetsWrapByEachLengthAndSurviveTransportCorrections)
{
	for (const auto length : {777ul,1000ul,2000ul})
	{
		auto take = MakePlayingTimingTake("shift-wrap",length,100ul);
		auto loop = take->GetLoops().front();
		for (const auto offset : {0,17,-17,2000000017,-2000000017})
		{
			loop->SetPlaybackOffsetSamps(offset);
			SettleTimingOffset(loop); loop->SetBodyPlayIndex(100ul);
			EXPECT_EQ(ninjam::PositiveModulo(100ll-offset,length),loop->PlaybackBodyIndex());
			take->CaptureMappedSourceAnchors(5000);
			take->RestoreMappedSourceCoordinate(5100);
			EXPECT_EQ(ninjam::PositiveModulo(200ll-offset,length),loop->PlaybackBodyIndex());
			EXPECT_EQ(offset,loop->PlaybackOffsetSamps());
			loop->SetBodyPlayIndex(100ul); loop->InvalidateSceneAnchor();
		}
	}
}

TEST(AudioLoopShift, FirstBlockLatchesInitialTargetAndRepeatedReadsDoNotAdvance)
{
    auto loop = MakeTimingLoop(1000ul, true);
    loop->SetSampleRate(48000.0f);
    loop->SetBodyPlayIndex(200ul);
    loop->SetPlaybackOffsetSamps(7);
    EXPECT_DOUBLE_EQ(7.0,loop->AppliedPlaybackOffsetSamps());
    std::array<float,64> first{}, repeated{}, seek{}, seekAgain{};
    ASSERT_EQ(64u,loop->ReadBlock(first.data(),0,64u));
    loop->SetPlaybackOffsetSamps(31); // Arrives after first consumer, before first EndMultiPlay.
    ASSERT_EQ(64u,loop->ReadBlock(repeated.data(),0,64u));
    EXPECT_EQ(first,repeated);
    EXPECT_DOUBLE_EQ(7.0,loop->AppliedPlaybackOffsetSamps());
    loop->EndMultiPlay(64u);
    EXPECT_DOUBLE_EQ(7.0,loop->AppliedPlaybackOffsetSamps());
    ASSERT_EQ(64u,loop->ReadBlock(seek.data(),0,64u));
    ASSERT_EQ(64u,loop->ReadBlock(seekAgain.data(),0,64u));
    EXPECT_EQ(seek,seekAgain);
    EXPECT_DOUBLE_EQ(7.0,loop->AppliedPlaybackOffsetSamps());
    // A ramp fixture exposes fractional reads rather than repeated integer samples.
    const auto rate = 24.0 * (1.0 - std::exp(-1.0 / (48000.0 * 0.010)));
    const auto expected = (constants::MaxLoopFadeSamps + 264.0 + 1.0 - 7.0 - rate)
        / (constants::MaxLoopFadeSamps + 1000.0);
    EXPECT_NEAR(expected,seek[1],1e-6);
    loop->EndMultiPlay(17u); // Actual frame count differs from ramp preparation.
    EXPECT_NEAR(7.0 + 24.0 * (1.0 - std::exp(-17.0 / (48000.0 * 0.010))),
        loop->AppliedPlaybackOffsetSamps(),1e-9);
    EXPECT_EQ(31,loop->PlaybackOffsetSamps());
    SettleTimingOffset(loop);
    EXPECT_DOUBLE_EQ(31.0,loop->AppliedPlaybackOffsetSamps());
}

TEST(AudioLoopShift, ShortestWrappedSeekBoundsRetargetAndReset)
{
    auto loop = MakeTimingLoop(1000ul, true);
    loop->SetPlaybackOffsetSamps(990);
    float first{}; ASSERT_EQ(1u,loop->ReadBlock(&first,0,1u));
    loop->SetPlaybackOffsetSamps(10);
    loop->EndMultiPlay(128u);
    loop->EndMultiPlay(128u);
    EXPECT_GT(loop->AppliedPlaybackOffsetSamps(),990.0); // Across seam, positive shortest motion.
    EXPECT_LE(loop->AppliedPlaybackOffsetSamps(),1010.0);
    for (const auto target : {-500,500,1000,2000000017,-2000000017,0})
    {
        loop->SetPlaybackOffsetSamps(target);
        for (auto block = 0u; block < 512u; ++block)
        {
            const auto before = loop->AppliedPlaybackOffsetSamps();
            loop->EndMultiPlay(128u);
            const auto after = loop->AppliedPlaybackOffsetSamps();
            EXPECT_LE(std::abs(std::remainder(after-before,1000.0)),32.0 + 1e-6);
            if (block == 1u && target == -500) break; // Retarget before the previous seek settles.
            if (after == target) break;
        }
        EXPECT_EQ(target,loop->PlaybackOffsetSamps());
    }
    SettleTimingOffset(loop);
    EXPECT_DOUBLE_EQ(0.0,loop->AppliedPlaybackOffsetSamps());
    loop->SetPlaybackOffsetSamps(-500);
    loop->EndMultiPlay(128u); loop->EndMultiPlay(128u);
    EXPECT_GT(loop->AppliedPlaybackOffsetSamps(),0.0); // Half-period tie is deterministic positive.
}

TEST(AudioLoopShift, FractionalSeamReadsRemainContinuousForShortAndLongFades)
{
    constexpr double pi = 3.14159265358979323846;
    for (const auto length : {17ul,97ul}) for (const auto direction : {-1,1})
    {
        SCOPED_TRACE(length);
        SCOPED_TRACE(direction);
        audio::WireMixBehaviourParams wire; wire.Channels={0u};
        audio::AudioMixerParams mixer; mixer.Size={100,100}; mixer.Behaviour=wire;
        engine::LoopParams params; params.FadeSamps=length==17ul ? 64u : 16u;
        auto loop=std::make_shared<engine::Loop>(params,mixer);
        loop->Record();
        std::vector<float> samples(constants::MaxLoopFadeSamps+length);
        for (auto i=0u; i<samples.size(); ++i)
            samples[i]=static_cast<float>(std::sin((static_cast<double>(i)-constants::MaxLoopFadeSamps)*2.0*pi/length));
        AudioWriteRequest request; request.samples=samples.data(); request.numSamps=static_cast<unsigned int>(samples.size());
        request.stride=1u; request.fadeCurrent=0.0f; request.fadeNew=1.0f; request.source=Audible::AUDIOSOURCE_ADC;
        loop->OnBlockWrite(request,0); loop->EndWrite(request.numSamps,true);
        loop->Play(constants::MaxLoopFadeSamps,length,false);
        float initial{}; ASSERT_EQ(1u,loop->ReadBlock(&initial,0,1u));
        const auto target=direction*static_cast<int>(length/3ul);
        loop->SetPlaybackOffsetSamps(target); loop->EndMultiPlay(8u);
        loop->SetBodyPlayIndex(length-3ul);
        std::array<float,32> rendered{};
        ASSERT_EQ(32u,loop->ReadBlock(rendered.data(),0,32u));
        // The same physical trajectory must survive callback partitioning,
        // including the seam and the speed-up antialias filter transition.
        std::array<float,8> firstPartition{};
        std::array<float,24> secondPartition{};
        ASSERT_EQ(8u,loop->ReadBlock(firstPartition.data(),0,8u));
        loop->EndMultiPlay(8u);
        ASSERT_EQ(24u,loop->ReadBlock(secondPartition.data(),0,24u));
        for (auto frame=0u; frame<rendered.size(); ++frame)
        {
            const auto partitioned = frame < 8u ? firstPartition[frame] : secondPartition[frame-8u];
            EXPECT_NEAR(rendered[frame],partitioned,1e-6) << frame;
            EXPECT_TRUE(std::isfinite(rendered[frame])); EXPECT_LE(std::abs(rendered[frame]),1.00001f);
            if (frame) EXPECT_LE(std::abs(rendered[frame]-rendered[frame-1u]),2.0*std::sin(pi/length)*1.25+1e-5);
        }
    }
}

TEST(AudioLoopShift, PunchWritesAndLengthChangesPreserveActiveAppliedOffset)
{
    auto loop=MakeTimingLoop(1000ul,true);
    float sample{}; ASSERT_EQ(1u,loop->ReadBlock(&sample,0,1u));
    loop->SetPlaybackOffsetSamps(100); loop->EndMultiPlay(128u); loop->EndMultiPlay(64u);
    const auto before=loop->AppliedPlaybackOffsetSamps(); ASSERT_GT(before,0.0); ASSERT_LT(before,100.0);
    loop->PunchIn();
    ASSERT_EQ(1u,loop->ReadBlock(&sample,0,1u)); EXPECT_DOUBLE_EQ(before,loop->AppliedPlaybackOffsetSamps());
    const auto generation=loop->AudioSourceGeneration();
    float input=0.25f; AudioWriteRequest request; request.samples=&input; request.numSamps=1u;
    request.stride=1u; request.fadeCurrent=0.0f; request.fadeNew=1.0f; request.source=Audible::AUDIOSOURCE_ADC;
    loop->OnBlockWrite(request,0); ASSERT_NE(generation,loop->AudioSourceGeneration());
    ASSERT_EQ(1u,loop->ReadBlock(&sample,0,1u)); EXPECT_DOUBLE_EQ(before,loop->AppliedPlaybackOffsetSamps());
    loop->EndMultiPlay(17u); const auto advanced=loop->AppliedPlaybackOffsetSamps();
    EXPECT_LE(std::abs(advanced-before),0.25*17.0+1e-6);
    loop->PunchOut(); loop->Play(constants::MaxLoopFadeSamps,777ul,false);
    ASSERT_EQ(1u,loop->ReadBlock(&sample,0,1u)); EXPECT_DOUBLE_EQ(advanced,loop->AppliedPlaybackOffsetSamps());
    EXPECT_EQ(100,loop->PlaybackOffsetSamps());
    SettleTimingOffset(loop); EXPECT_DOUBLE_EQ(100.0,loop->AppliedPlaybackOffsetSamps());
}

TEST(LoopTakeTiming, ConfiguredCaptureAnchorsWaitForPlaybackActivation)
{
    for (const auto delay : {-17, 17})
    for (const auto explicitCapture : {false, true})
    for (const auto audio : {false, true})
    {
        SCOPED_TRACE(delay);
        SCOPED_TRACE(explicitCapture);
        SCOPED_TRACE(audio);
        LoopTakeParams params;
        params.Size = {100, 100};
        params.FadeSamps = 0u;
        auto take = std::make_shared<TimingTestLoopTake>(params,
            LoopTake::GetMixerParams(params.Size, MergeMixBehaviourParams{}));
        midi::MidiQuantisationSettings quantisation;
        quantisation.Enabled = true;
        quantisation.Fraction = midi::MidiQuantisationFraction::Whole;
        take->SetMidiQuantisation(quantisation);
        take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::All);
        take->SetRemoteMidiQuantisationGrid({1000ul, 3u}, 0);
        take->ConfigureTriggerCapture({1000u, delay, 10000u, 0u, 32u, -delay});
        take->Record(audio ? std::vector<unsigned int>{0u} : std::vector<unsigned int>{},
            "capture-anchor", {0u}, {}, {}, static_cast<std::uint64_t>((1000 - delay) % 1000), 1000u);
        ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(1340u, 0u, 60u, 100u), 1340u));
        ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(1450u, 0u, 60u), 1450u));
        take->CommitChanges();
        take->RestoreMappedSourceCoordinate(4000);
        take->Play(constants::MaxLoopFadeSamps, 1000u, 0u);
        take->CompleteMidiIngressPump(8000u);
        const auto loop = audio ? take->GetLoops().front() : nullptr;
        if (explicitCapture) take->CaptureMappedSourceAnchors(4000);
        else take->RestoreMappedSourceCoordinate(4000);
        if (loop) EXPECT_FALSE(loop->HasSceneAnchor());
        // Delayed first topology observation must still establish trigger phase.
        take->BeginCaptureAudioBoundary(2250u, 5250u, 1250u);
        const auto phase = static_cast<unsigned long>(250 + delay);
        if (loop) ASSERT_EQ(phase, loop->BodyPlayIndex());
        ASSERT_EQ(phase, take->MidiVisualPosition());
        take->RestoreMappedSourceCoordinate(5250);
        if (loop) EXPECT_EQ(phase, loop->BodyPlayIndex());
        EXPECT_EQ(phase, take->MidiVisualPosition());
        if (!audio)
        {
            TriggerPredelayMidiSink sink;
            take->ReadMidiBlock(2250u, 120u, sink);
            ASSERT_EQ(1u, sink.Events.size());
            EXPECT_TRUE(sink.Events[0].IsNoteOn());
            // NINJAM's next beat is round(1000/3), independent of signed predelay.
            EXPECT_EQ(2000u + (1000u + 1u) / 3u, sink.Events[0].sampleOffset);
        }
        take->RestoreMappedSourceCoordinate(5387);
        if (loop) EXPECT_EQ(phase + 137u, loop->BodyPlayIndex());
        EXPECT_EQ(phase + 137u, take->MidiVisualPosition());
    }
}

TEST(TransportPhaseOffset, NewConfiguredAudioAndMidiTakeInheritsSignedAlignment)
{
    for (const auto fraction : {-0.25, 0.25})
    {
        SCOPED_TRACE(fraction);
        const auto station = TriggerPredelayStationTest::MakeStation();
        auto clock = std::make_shared<Timer>();
        clock->SetSeedSourceLength(1000u);
        station->SetClock(clock);
        station->SetTransportOffsetLoopFrac(fraction);
        auto take = MakeTimingTestLoopTake("new-offset-capture");
        station->AddTake(take);
        take->ConfigureTriggerCapture({1000u, 0, 10000u, 0u, 0u, 100u});
        take->Record({0u}, "new-offset-capture", {0u}, {}, {}, 100u, 1000u);
        take->CommitChanges();
        take->Play(constants::MaxLoopFadeSamps, 1000u, 0u);
        take->CompleteMidiIngressPump(8000u);
        take->BeginCaptureAudioBoundary(2250u, 1350u, 1250u);
        ASSERT_EQ(1u, take->GetLoops().size());
        const auto origin = take->MidiQuantisationTransportStartSamps();
        const auto before = take->GetLoops().front()->BodyPlayIndex();
        const auto midiBefore = take->MidiVisualPosition();
        take->EndMultiPlay(0u); // First playable boundary consumes the inherited target.
        const auto shift = static_cast<long long>(std::llround(-fraction * 1000.0));
        EXPECT_EQ(ninjam::PositiveModulo(before + shift, 1000u), take->GetLoops().front()->BodyPlayIndex());
        EXPECT_EQ(ninjam::PositiveModulo(midiBefore + shift, 1000u), take->MidiVisualPosition());
        EXPECT_EQ(origin, take->MidiQuantisationTransportStartSamps());
        take->SetLocalTransportOffsetSamps(0);
        EXPECT_EQ(before, take->GetLoops().front()->BodyPlayIndex());
        EXPECT_EQ(midiBefore, take->MidiVisualPosition());
    }
}

TEST(LoopTakePlaybackRate, TransportGridConvertsToEachRecordingRulerAndExplicitGridStaysLocal)
{
    for (const auto baseline : {0.5, 1.0, 2.0})
    {
        SCOPED_TRACE(baseline);
        auto take = MakeTimingTestLoopTake("source-grid");
        take->RestoreRecordingPlaybackRate(baseline);
        take->SetTransportMidiBaseGrid(48000u, 4u, 0.5);
        EXPECT_EQ(static_cast<unsigned int>(24000.0 / baseline), take->ResolvedMidiQuantisation().BaseIntervalSamps);
        take->SetMidiBaseGrid(12000u, 4u);
        EXPECT_EQ(12000u, take->ResolvedMidiQuantisation().BaseIntervalSamps);
        take->SetRemoteMidiQuantisationGrid({96000u, 8u}, 24000, 48000u);
        EXPECT_EQ(48000u, take->ResolvedMidiQuantisation().RemoteIntervalSamps);
        EXPECT_EQ(12000, take->ResolvedMidiQuantisation().RemoteOriginSamps);
    }
}

TEST(LoopTakePlaybackRate, RemoteGridKeepsFrozenRecordedIntervalAcrossServerChanges)
{
    auto take = MakeTimingTestLoopTake("recorded-remote-grid");
    take->Record({}, "grid", {0u}, {"Keys"}, {}, 0u, 0u);
    audio::PlaybackRateBlock block{0.5, 0.5, 1.0, 64u, 1u};
    block.RemoteIntervalLengthSamps = 48000u;
    block.RemoteBpi = 4u;
    take->BeginPlaybackRateBlock(block, 0u, nullptr, true, 1.0);
    take->SetRemoteMidiQuantisationGrid({96000u, 8u}, 24000, 192000u);
    EXPECT_EQ(48000u, take->ResolvedMidiQuantisation().RemoteIntervalSamps);
    EXPECT_EQ(12000, take->ResolvedMidiQuantisation().RemoteOriginSamps);
    EXPECT_EQ(8u, take->ResolvedMidiQuantisation().RemoteBpi);
}

TEST(LoopTakePlaybackRate, RepeatedAutomationQueriesPreserveChildWrapsAndInvalidateOnNewBlock)
{
    auto take = MakeTimingTestLoopTake("automation-ramp");
    take->SetMidiVisualPosition(23u, 97u);
    audio::PlaybackRateBlock block{0.7, 1.9, 480.0, 256u, 1u};
    for (unsigned int pass = 0u; pass < 3u; ++pass)
    {
        take->BeginPlaybackRateBlock(block, pass * block.Frames, nullptr, false);
        const auto origin = take->MidiSourcePositionAtFrame(0u);
        for (unsigned frame = 0; frame <= block.Frames; ++frame)
            EXPECT_NEAR(origin + block.Advance(frame), take->MidiSourcePositionAtFrame(frame), 1e-12);
        for (const auto frame : {255u, 255u, 127u, 255u, 0u, 256u, 300u})
            for (const auto length : {97ul, 113ul, 7ul})
                EXPECT_NEAR(std::fmod(origin + block.Advance(frame), static_cast<double>(length)),
                    take->MidiSourcePhaseAtFrame(frame, length), 1e-12);
        take->EndMultiPlay(block.Frames);
        auto cursor = block.Cursor();
        for (unsigned int i = 0u; i < block.Frames; ++i) cursor.Next();
        block.InitialRate = cursor.Current();
    }
}
