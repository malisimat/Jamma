#include "gtest/gtest.h"
#include "engine/FreezeOperation.h"
#include "../vst/InertVstPlugin.h"

#include <algorithm>
#include <array>
#include <memory>
#include <limits>
#include <vector>

#include "actions/JobAction.h"
#include "audio/ChannelMixer.h"
#include "audio/Hanning.h"
#include "base/AudioSink.h"
#include "engine/Station.h"
#include "io/UserConfig.h"
#include "midi/MidiEvent.h"
#include "vst/IVstPlugin.h"
#include "vst/RackFreeze.h"
#include "engine/Loop.h"
#include "engine/LoopTake.h"

class RecordedLatencyCaptureSink final : public base::AudioSink
{
public:
	explicit RecordedLatencyCaptureSink(unsigned int count) : Samples(count, 0.0f) {}

	void OnBlockWrite(const base::AudioWriteRequest& request, int offset) override
	{
		for (auto sample = 0u; sample < request.numSamps; ++sample)
		{
			const auto index = _writeIndex + offset + sample;
			if (index < Samples.size())
				Samples[index] = request.fadeCurrent * Samples[index]
					+ request.fadeNew * request.samples[sample * request.stride];
		}
	}

	void EndWrite(unsigned int count, bool advance) override
	{
		if (advance) _writeIndex += count;
	}

	std::vector<float> Samples;
};

class RecordedLatencyCaptureBus final : public base::MultiAudioSink
{
public:
	explicit RecordedLatencyCaptureBus(unsigned int count, unsigned int channel = 0u)
		: Sink(std::make_shared<RecordedLatencyCaptureSink>(count)), Channel(channel) {}

	unsigned int NumInputChannels(base::Audible::AudioSourceType) const override { return Channel + 1u; }
	std::shared_ptr<RecordedLatencyCaptureSink> Sink;
    unsigned int Channel;

protected:
	const std::shared_ptr<base::AudioSink> _InputChannel(unsigned int channel,
		base::Audible::AudioSourceType) override
	{
		return channel == Channel ? Sink : nullptr;
	}
};

static std::shared_ptr<engine::Loop> MakeRecordedLatencyImpulseLoop(unsigned int impulseOffset = 0u)
{
	constexpr auto length = 256u;
	audio::WireMixBehaviourParams wire;
	wire.Channels = { 0u };
	auto mixer = engine::Loop::GetMixerParams({ 80, 80 }, wire);
	engine::LoopParams params;
	params.Wav = "recorded-latency-impulse";
	params.FadeSamps = constants::DefaultFadeSamps;
	auto loop = std::make_shared<engine::Loop>(params, mixer);
	loop->Record();
	std::vector<float> source(constants::MaxLoopFadeSamps + length, 0.0f);
	source[constants::MaxLoopFadeSamps + impulseOffset] = 1.0f;
	base::AudioWriteRequest request;
	request.samples = source.data();
	request.numSamps = static_cast<unsigned int>(source.size());
	request.stride = 1;
	request.fadeCurrent = 0.0f;
	request.fadeNew = 1.0f;
	request.source = base::Audible::AUDIOSOURCE_ADC;
	loop->OnBlockWrite(request, 0);
	loop->EndWrite(static_cast<unsigned int>(source.size()), true);
	loop->Play(constants::MaxLoopFadeSamps, length, false);
	return loop;
}

static std::vector<float> ReadRecordedLatencyLoop(const std::shared_ptr<engine::Loop>& loop,
	unsigned int count)
{
	auto sink = std::make_shared<RecordedLatencyCaptureBus>(count);
	loop->WriteBlock(sink, nullptr, 0, count);
	loop->EndMultiPlay(count);
	return sink->Sink->Samples;
}

TEST(RecordedPlaybackLatency, MutedSourceDoesNotLeaveAQueuedImpulseAfterUnmute)
{
	auto loop = MakeRecordedLatencyImpulseLoop();
	ASSERT_TRUE(loop->ConfigureRecordedPlaybackDelay(24u));
	ASSERT_TRUE(loop->Mute());
	ReadRecordedLatencyLoop(loop, 8u);
	ASSERT_TRUE(loop->UnMute());
	std::vector<float> heard;
	for (auto block = 0u; block < 4u; ++block)
	{
		const auto samples = ReadRecordedLatencyLoop(loop, 8u);
		heard.insert(heard.end(), samples.begin(), samples.end());
	}
	// The rack mute may fade the current block. It must not leave
	// a delayed copy that sounds after unmuting.
	EXPECT_TRUE(std::all_of(heard.begin(), heard.end(), [](float sample) { return sample == 0.0f; }));
}

TEST(RecordedPlaybackLatency, DeliberateRelocationClearsQueuedImpulse)
{
	engine::LoopTakeParams params;
	params.Size = { 100, 100 };
	audio::MergeMixBehaviourParams merge;
	auto mixer = engine::LoopTake::GetMixerParams(params.Size, merge);
	auto take = std::make_shared<engine::LoopTake>(params, mixer);
	auto loop = MakeRecordedLatencyImpulseLoop();
	take->AddLoop(loop);
	take->CommitChanges();
	ASSERT_TRUE(loop->ConfigureRecordedPlaybackDelay(24u));
	const auto queued = ReadRecordedLatencyLoop(loop, 8u);
	EXPECT_TRUE(std::all_of(queued.begin(), queued.end(), [](float sample) { return sample == 0.0f; }));
	take->ApplyAcceptedTimingCorrection(1, 1u, true);
	std::vector<float> heard;
	for (auto block = 0u; block < 4u; ++block)
	{
		const auto samples = ReadRecordedLatencyLoop(loop, 8u);
		heard.insert(heard.end(), samples.begin(), samples.end());
	}
	EXPECT_TRUE(std::all_of(heard.begin(), heard.end(), [](float sample) { return sample == 0.0f; }));
}

TEST(RecordedPlaybackLatency, RoutineDisciplineCorrectionPreservesQueuedImpulse)
{
	engine::LoopTakeParams params;
	params.Size = { 100, 100 };
	audio::MergeMixBehaviourParams merge;
	auto mixer = engine::LoopTake::GetMixerParams(params.Size, merge);
	auto take = std::make_shared<engine::LoopTake>(params, mixer);
	auto loop = MakeRecordedLatencyImpulseLoop();
	take->AddLoop(loop);
	take->CommitChanges();
	ASSERT_TRUE(loop->ConfigureRecordedPlaybackDelay(24u));
	ReadRecordedLatencyLoop(loop, 8u);
	take->ApplyAcceptedTimingCorrection(1, 1u, false);
	std::vector<float> heard;
	for (auto block = 0u; block < 4u; ++block)
	{
		const auto samples = ReadRecordedLatencyLoop(loop, 8u);
		heard.insert(heard.end(), samples.begin(), samples.end());
	}
	EXPECT_TRUE(std::any_of(heard.begin(), heard.end(), [](float sample) { return sample > 0.0f; }));
}

class RecordedLatencyImpulsePlugin final : public test::InertVstPlugin
{
public:
	unsigned int ProcessCalls = 0;
	RecordedLatencyImpulsePlugin(vst::RenderRole role = vst::RenderRole::Effect,
		unsigned int delay = LatencySamps, bool acceptsMidi = true)
		: ReportedLatencySamps(static_cast<int>(delay)), _role(role), _delay(delay), _acceptsMidi(acceptsMidi) {}

	bool Load(const std::wstring&, float, unsigned int, unsigned int,
		vst::HostedLayoutMode = vst::HostedLayoutMode::Exact) override
	{
		_loaded = true;
		return true;
	}
	void Unload() override { _loaded = false; }
	void ProcessBlock(float* mono, int32_t count) noexcept override
	{
		float* channels[] = { mono };
		ProcessBlockMulti(channels, 1, count);
	}
	void ProcessBlockStereo(float* left, float* right, int32_t count) noexcept override
	{
		float* channels[] = { left, right };
		ProcessBlockMulti(channels, 2, count);
	}
	void ProcessBlockMulti(float* const* channels, int32_t numChannels,
		int32_t numSamples) noexcept override
	{
		++ProcessCalls;
		_processed = false;
		if (!_loaded || _bypassed || !channels || numChannels < 1 || !channels[0]) return;
		for (auto index = 0; index < numSamples; ++index)
		{
			for (auto channel = 0; channel < numChannels && channel < 2; ++channel)
			{
				if (!channels[channel]) continue;
				float sample = channels[channel][index];
				if (channel == 0)
					for (auto eventIndex = 0u; eventIndex < _eventCount; ++eventIndex)
						if (_events[eventIndex].IsNoteOn()
							&& _events[eventIndex].sampleOffset == _blockStart + static_cast<std::uint32_t>(index))
						{
							sample += 1.0f;
							LastAttackSample = _events[eventIndex].sampleOffset;
							if (AttackCount == 0u) FirstAttackSample = LastAttackSample;
							++AttackCount;
						}
				_ring[channel][_writeIndex] = sample;
				channels[channel][index] = _ring[channel][
					(_writeIndex + _ring[channel].size() - _delay) % _ring[channel].size()];
			}
			_writeIndex = (_writeIndex + 1u) % _ring[0].size();
		}
		_processed = true;
	}
	void BeginMidiBlock(std::uint32_t blockStart, std::uint32_t) noexcept override
	{
		_blockStart = blockStart;
		_eventCount = 0u;
		_processed = false;
	}
	void SendMidiEvent(const midi::MidiEvent& event, bool realtime) noexcept override
	{
		(void)TrySendMidiEvent(event, realtime);
	}
	bool TrySendMidiEvent(const midi::MidiEvent& event, bool) noexcept override
	{
		if (_eventCount >= _events.size()) return false;
		_events[_eventCount++] = event;
		return true;
	}
	bool MidiBlockWasProcessed() const noexcept override { return _processed; }
	bool IsLoaded() const noexcept override { return _loaded; }
	const std::string& Name() const noexcept override { return _name; }
	vst::RenderRole Role() const noexcept override { return _role; }
	vst::MidiInputCapabilities MidiInput() const noexcept override { return {_acceptsMidi, _acceptsMidi, _acceptsMidi}; }
	void SetBypassed(bool value) noexcept override { _bypassed = value; }
	bool IsBypassed() const noexcept override { return _bypassed; }
	int GetLatencySamples() const noexcept override { return ReportedLatencySamps; }
	void QueueLatencyChange(unsigned int latency) noexcept { _pendingLatency = static_cast<int>(latency); }
	void PollPendingChanges() const noexcept override
	{
		if (_pendingLatency < 0) return;
		ReportedLatencySamps = _pendingLatency;
		_delay = static_cast<unsigned int>(_pendingLatency);
		_pendingLatency = -1;
	}

	static constexpr unsigned int LatencySamps = 29u;
	mutable int ReportedLatencySamps = static_cast<int>(LatencySamps);
	std::uint32_t LastAttackSample = 0u;
	std::uint32_t FirstAttackSample = 0u;
	unsigned int AttackCount = 0u;
private:
	vst::RenderRole _role;
	mutable unsigned int _delay;
	mutable int _pendingLatency = -1;
	bool _acceptsMidi;
	bool _loaded = false;
	bool _bypassed = false;
	bool _processed = false;
	std::string _name = "recorded-latency-impulse";
	std::uint32_t _blockStart = 0u;
	std::array<midi::MidiEvent, 16u> _events{};
	unsigned int _eventCount = 0u;
	std::array<std::array<float, 128u>, 2u> _ring{};
	unsigned int _writeIndex = 0u;
};

TEST(RecordedPlaybackLatency, CapturedAudioAndMidiImpulsesMeetAtTheDac)
{
	constexpr auto blockSize = 128u;
	constexpr auto loopLength = 256u;
	constexpr auto musicalSample = 37u;
	constexpr auto referenceLatency = 47u;
	engine::StationParams stationParams;
	stationParams.Name = "capture-alignment";
	stationParams.Size = { 200, 200 };
	audio::MergeMixBehaviourParams merge;
	auto station = std::make_shared<engine::Station>(stationParams,
		engine::Station::GetMixerParams(stationParams.Size, merge));
	station->SetupBuffers(blockSize);
	station->SetNumBusChannels(1u);
	station->SetNumDacChannels(1u);
	auto plugin = std::make_shared<RecordedLatencyImpulsePlugin>();
	actions::JobAction load;
	load.JobActionType = actions::JobAction::JOB_LOADVST;
	load.VstPath = L"fake-recorded-latency.dll";
	load.PreInitPlugin = plugin;
	if(!load.VstManaged) EXPECT_TRUE(station->StageVstJob(load)); station->OnAction(load);
	engine::LoopTakeParams takeParams;
	takeParams.Size = { 100, 100 };
	takeParams.FadeSamps = constants::DefaultFadeSamps;
	auto take = std::make_shared<engine::LoopTake>(takeParams,
		engine::LoopTake::GetMixerParams(takeParams.Size, merge));
	station->AddTake(take);
	take->Record({ 0u }, station->Name(), { 0u }, { "source" }, {}, 0u, 0u);
	station->CommitChanges();
	ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(musicalSample,
		0u, 60u, 100u), "source", musicalSample));
	ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(musicalSample + 1u,
		0u, 60u), "source", musicalSample + 1u));
	audio::ChannelMixerParams mixerParams;
	mixerParams.InputBufferSize = blockSize;
	mixerParams.OutputBufferSize = blockSize;
	mixerParams.NumInputChannels = 1u;
	mixerParams.NumOutputChannels = 1u;
	audio::ChannelMixer adc(mixerParams);
	const auto totalRecord = constants::MaxLoopFadeSamps + loopLength;
	std::array<float, blockSize> input{};
	for (auto blockStart = 0u; blockStart < totalRecord; blockStart += blockSize)
	{
		input.fill(0.0f);
		const auto impulse = constants::MaxLoopFadeSamps + musicalSample;
		if (impulse >= blockStart && impulse < blockStart + blockSize)
			input[impulse - blockStart] = 0.5f;
		adc.FromAdc(input.data(), 1u, blockSize);
		adc.InitPlay(0u, blockSize);
		adc.WriteToSink(station, blockSize);
		adc.Source()->EndMultiPlay(blockSize);
		station->EndMultiWrite(blockSize, true, base::Audible::AUDIOSOURCE_ADC);
	}
	take->Play(constants::MaxLoopFadeSamps, loopLength, 0u);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(referenceLatency));
	ASSERT_TRUE(station->ConfigureRecordedMidiCompensation(referenceLatency));
	std::vector<float> rendered;
	for (auto block = 0u; block < 4u; ++block)
	{
		auto sink = std::make_shared<RecordedLatencyCaptureBus>(blockSize);
		station->Zero(blockSize, base::Audible::AUDIOSOURCE_LOOPS);
		station->WriteBlock(sink, nullptr, 0, blockSize, block * blockSize);
		station->EndMultiPlay(blockSize);
		rendered.insert(rendered.end(), sink->Sink->Samples.begin(), sink->Sink->Samples.end());
	}
	const auto target = musicalSample + referenceLatency;
	const auto repeated = target + loopLength;
	ASSERT_LT(repeated, rendered.size());
	EXPECT_GT(rendered[target], 1.0f);
	EXPECT_GT(rendered[repeated], 1.0f);
	for (auto sample = 0u; sample < rendered.size(); ++sample)
		if (sample != target && sample != repeated)
			EXPECT_NEAR(0.0f, rendered[sample], 1.0e-4f) << "unexpected transient at " << sample;
}

TEST(RecordedPlaybackLatency, RapidReferenceChangeWaitsForAudioTransitionBeforeMovingMidi)
{
	engine::StationParams stationParams;
	stationParams.Name = "latency-transition";
	stationParams.Size = { 200, 200 };
	audio::MergeMixBehaviourParams merge;
	auto station = std::make_shared<engine::Station>(stationParams,
		engine::Station::GetMixerParams(stationParams.Size, merge));
	station->SetupBuffers(128u);
	station->SetNumBusChannels(1u);
	station->SetNumDacChannels(1u);
	auto plugin = std::make_shared<RecordedLatencyImpulsePlugin>();
	actions::JobAction load;
	load.JobActionType = actions::JobAction::JOB_LOADVST;
	load.VstPath = L"fake-transition.dll";
	load.PreInitPlugin = plugin;
	if(!load.VstManaged) EXPECT_TRUE(station->StageVstJob(load)); station->OnAction(load);
	engine::LoopTakeParams takeParams;
	takeParams.Size = { 100, 100 };
	auto take = std::make_shared<engine::LoopTake>(takeParams,
		engine::LoopTake::GetMixerParams(takeParams.Size, merge));
	take->Record({}, station->Name(), { 0u }, { "source" }, {}, 0u, 0u);
	ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(37u, 0u, 60u, 100u),
		"source", 37u));
	take->Play(0u, 1000u, 0u);
	take->AddLoop(MakeRecordedLatencyImpulseLoop());
	take->CommitChanges();
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(47u));
	ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(63u));
	EXPECT_FALSE(station->CanConfigureRecordedPlaybackCompensation(79u));
	EXPECT_FALSE(station->ConfigureRecordedPlaybackCompensation(79u));
	// A rejected audio plan must leave MIDI on the last accepted reference.
	auto sink = std::make_shared<RecordedLatencyCaptureBus>(128u);
	station->Zero(128u, base::Audible::AUDIOSOURCE_LOOPS);
	station->WriteBlock(sink, nullptr, 0, 128u, 0u);
	station->EndMultiPlay(128u);
	ASSERT_EQ(1u, plugin->AttackCount);
	EXPECT_EQ(37u + 63u - RecordedLatencyImpulsePlugin::LatencySamps,
		plugin->LastAttackSample);
	EXPECT_TRUE(station->CanConfigureRecordedPlaybackCompensation(79u));
	EXPECT_TRUE(station->ConfigureRecordedPlaybackCompensation(79u));
}

static void VerifyRecordedCaptureOriginWithHardwareRuler(bool returningOutput,
	int quantisationError = 0, int acceptedCorrection = 0, unsigned int inputLatency = 11u, unsigned int programDelay = 0)
{
	constexpr auto blockSize = 128u;
	constexpr auto loopLength = 256u;
	constexpr auto musicalSample = 37u;
	audio::AudioStreamParams stream{};
	stream.OutputLatency = 13u;
	stream.ProgramDelay = programDelay;
	const auto outputLatency = stream.HeardOutputLatency();
	constexpr auto preDelay = 0u;
	constexpr auto referenceLatency = 47u;
	io::UserConfig cfg;
	const auto reserve = io::UserConfig::TriggerHistorySamples(constants::DefaultSampleRate).value();
	engine::StationParams stationParams;
	stationParams.Name = returningOutput ? "overdub-capture-ruler" : "record-capture-ruler";
	stationParams.Size = { 200, 200 };
	audio::MergeMixBehaviourParams merge;
	auto station = std::make_shared<engine::Station>(stationParams,
		engine::Station::GetMixerParams(stationParams.Size, merge));
	station->SetupBuffers(blockSize);
	station->SetNumBusChannels(1u);
	station->SetNumDacChannels(1u);
	auto plugin = std::make_shared<RecordedLatencyImpulsePlugin>();
	actions::JobAction load;
	load.JobActionType = actions::JobAction::JOB_LOADVST;
	load.VstPath = L"fake-capture-ruler.dll";
	load.PreInitPlugin = plugin;
	if(!load.VstManaged) EXPECT_TRUE(station->StageVstJob(load)); station->OnAction(load);
	engine::LoopTakeParams takeParams;
	takeParams.Size = { 100, 100 };
	takeParams.FadeSamps = constants::DefaultFadeSamps;
	auto take = std::make_shared<engine::LoopTake>(takeParams,
		engine::LoopTake::GetMixerParams(takeParams.Size, merge));
	station->AddTake(take);
	take->ConfigureTriggerCapture({0u, 0, reserve, (std::max)(inputLatency, constants::MaxLoopFadeSamps + reserve), 0u});
	take->Record({ 0u }, station->Name(), { 0u }, { "source" }, {}, 0u, 0u);
	station->CommitChanges();
	ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(musicalSample,
		0u, 60u, 100u), "source", musicalSample));
	ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(musicalSample + 1u,
		0u, 60u), "source", musicalSample + 1u));
	// A returning DAC source reaches ADC after both device latencies. Ordinary
	// first-record capture has no output trip. MIDI keeps its trigger ruler.
	const auto physicalAdcImpulse = musicalSample + inputLatency
		+ (returningOutput ? 13u + programDelay : 0u);
	audio::ChannelMixerParams mixerParams;
	mixerParams.InputBufferSize = constants::MaxLoopFadeSamps + reserve + 2u * blockSize;
	mixerParams.OutputBufferSize = blockSize;
	mixerParams.NumInputChannels = 1u;
	mixerParams.NumOutputChannels = 1u;
	audio::ChannelMixer adc(mixerParams);
	const auto totalRecord = take->CaptureTiming().SourceAgeSamps + loopLength
        + outputLatency + blockSize;
	const auto playbackBoundary = ((totalRecord + blockSize - 1u) / blockSize) * blockSize;
	std::array<float, blockSize> input{};
	for (auto blockStart = 0u; blockStart < totalRecord; blockStart += blockSize)
	{
		input.fill(0.0f);
		if (physicalAdcImpulse >= blockStart
			&& physicalAdcImpulse < blockStart + blockSize)
			input[physicalAdcImpulse - blockStart] = 0.5f;
		take->BeginCaptureAudioBoundary(blockStart, blockStart, blockStart);
		adc.FromAdc(input.data(), 1u, blockSize);
		adc.InitPlay(cfg.AdcBufferDelay(inputLatency), blockSize);
		adc.WriteToSink(station, blockSize);
		adc.Source()->EndMultiPlay(blockSize);
		station->EndMultiWrite(blockSize, true, base::Audible::AUDIOSOURCE_ADC);
	}
	const auto audioPlayIndex = returningOutput
		? cfg.LoopPlayPos(quantisationError, loopLength, outputLatency)
		: cfg.OverdubPlayPos(quantisationError, loopLength);
	// The audio index includes the fade prefix and pre-delay. The recorded
	// MIDI offset remains the musical sample inside the loop.
	EXPECT_EQ(static_cast<unsigned int>(static_cast<int>(constants::MaxLoopFadeSamps
		+ preDelay + (returningOutput ? outputLatency : 0u)) + quantisationError),
		audioPlayIndex + loopLength);
	take->Play(audioPlayIndex, loopLength, 0u, quantisationError, false, returningOutput ? outputLatency : 0u);
	take->CompleteMidiIngressPump(playbackBoundary);
	take->EndRecording();
	take->BeginCaptureAudioBoundary(playbackBoundary, playbackBoundary, playbackBoundary);
	if (acceptedCorrection != 0)
		take->ApplyAcceptedTimingCorrection(acceptedCorrection, 1u, false);
	station->CommitChanges();
	ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(referenceLatency));
	std::vector<float> rendered;
	for (auto block = 0u; block < 6u; ++block)
	{
		auto sink = std::make_shared<RecordedLatencyCaptureBus>(blockSize);
		station->Zero(blockSize, base::Audible::AUDIOSOURCE_LOOPS);
		station->WriteBlock(sink, nullptr, 0, blockSize, block * blockSize);
		station->EndMultiPlay(blockSize);
		rendered.insert(rendered.end(), sink->Sink->Samples.begin(), sink->Sink->Samples.end());
	}
	const auto expected = static_cast<unsigned int>((static_cast<int>(musicalSample)
		- static_cast<int>(playbackBoundary % loopLength) - acceptedCorrection
		+ static_cast<int>(loopLength)) % static_cast<int>(loopLength)) + referenceLatency;
	ASSERT_LT(expected + loopLength, rendered.size());
	// LoopPlayPos returns a cursor one body early; Loop::ReadBlock maps
	// that cursor into the playable body before rendering. Both captured
	// transients must therefore meet on the first iteration too.
	EXPECT_GT(rendered[expected], 1.0f);
	EXPECT_GT(rendered[expected + loopLength], 1.0f);
	for (auto sample = 0u; sample < rendered.size(); ++sample)
		if (sample < expected || (sample - expected) % loopLength != 0u)
			EXPECT_NEAR(0.0f, rendered[sample], 1.0e-4f)
				<< "unexpected rendered sample " << sample << " returning=" << returningOutput
				<< " error=" << quantisationError << " correction=" << acceptedCorrection;
}

TEST(RecordedPlaybackLatency, FirstRecordCaptureUsesInputLatencyAndPreDelayRuler)
{
	VerifyRecordedCaptureOriginWithHardwareRuler(false);
}

TEST(RecordedPlaybackLatency, ReturningOutputCaptureAlsoUsesOutputLatencyRuler)
{
	VerifyRecordedCaptureOriginWithHardwareRuler(true);
	VerifyRecordedCaptureOriginWithHardwareRuler(true, 0, 0, 11u, 65u);
	VerifyRecordedCaptureOriginWithHardwareRuler(false, 0, 0, 11u, 65u);
}

TEST(RecordedPlaybackLatency, CaptureRulerIncludesPositiveErrorAndRoutineCorrection)
{
	VerifyRecordedCaptureOriginWithHardwareRuler(false, 9, 13);
}

TEST(RecordedPlaybackLatency, ReturningCaptureRulerIncludesNegativeErrorAndCorrection)
{
	VerifyRecordedCaptureOriginWithHardwareRuler(true, -9, -7);
}

static void VerifySerialRenderedPath(bool indexedStationDestination)
{
	constexpr auto blockSize = 128u;
	constexpr auto loopLength = 256u;
	constexpr auto musicalSample = 37u;
	constexpr auto referenceLatency = 127u;
	audio::MergeMixBehaviourParams merge;
	engine::StationParams stationParams;
	stationParams.Name = indexedStationDestination ? "serial-indexed" : "serial-default";
	stationParams.Size = { 200, 200 };
	auto station = std::make_shared<engine::Station>(stationParams,
		engine::Station::GetMixerParams(stationParams.Size, merge));
	station->SetupBuffers(blockSize);
	station->SetNumBusChannels(1u);
	station->SetNumDacChannels(1u);
	engine::LoopTakeParams takeParams;
	takeParams.Size = { 100, 100 };
	auto take = std::make_shared<engine::LoopTake>(takeParams,
		engine::LoopTake::GetMixerParams(takeParams.Size, merge));
	take->Record({}, station->Name(), { 0u }, { "source" }, {}, 0u, 0u);
	ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(musicalSample,
		0u, 60u, 100u), "source", musicalSample));
	ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(musicalSample + 1u,
		0u, 60u), "source", musicalSample + 1u));
	take->Play(0u, loopLength, 0u);
	auto loop = MakeRecordedLatencyImpulseLoop(musicalSample);
	take->AddLoop(loop);
	const auto loadDelay = [](const auto& target, const wchar_t* path, bool acceptsMidi)
	{
		auto plugin = std::make_shared<RecordedLatencyImpulsePlugin>(vst::RenderRole::Effect,
			RecordedLatencyImpulsePlugin::LatencySamps, acceptsMidi);
		actions::JobAction job;
		job.JobActionType = actions::JobAction::JOB_LOADVST;
		job.VstPath = path;
		job.PreInitPlugin = plugin;
		if constexpr (requires { target->StageVstJob(job); }) { if(!job.VstManaged) EXPECT_TRUE(target->StageVstJob(job)); } target->OnAction(job);
		target->CommitChanges();
		return plugin;
	};
	// These two processors delay the audio path. The MIDI destination is in the Station rack.
	auto loopEffect = loadDelay(loop, L"fake-loop-delay.dll", false);
	auto takeEffect = loadDelay(take, L"fake-take-delay.dll", false);
	auto firstStationEffect = loadDelay(station, L"fake-station-delay.dll", true);
	std::shared_ptr<RecordedLatencyImpulsePlugin> secondStationEffect;
	if (indexedStationDestination)
	{
		secondStationEffect = loadDelay(station, L"fake-station-synth.dll", true);
		ASSERT_TRUE(station->SetMidiChannelRoute(0u, {{secondStationEffect->StateId()}}, station->RackRevision()));
	}
	station->AddTake(take);
	station->CommitChanges();
	ASSERT_EQ(RecordedLatencyImpulsePlugin::LatencySamps,
		static_cast<unsigned int>(loop->CurrentVstLatencySamps()));
	ASSERT_EQ(RecordedLatencyImpulsePlugin::LatencySamps,
		static_cast<unsigned int>(take->CurrentVstLatencySamps()));
	ASSERT_EQ(RecordedLatencyImpulsePlugin::LatencySamps *
		(indexedStationDestination ? 2u : 1u),
		static_cast<unsigned int>(station->CurrentVstLatencySamps()));
	ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(referenceLatency));
	std::vector<float> rendered;
	for (auto block = 0u; block < 4u; ++block)
	{
		auto sink = std::make_shared<RecordedLatencyCaptureBus>(blockSize);
		station->Zero(blockSize, base::Audible::AUDIOSOURCE_LOOPS);
		station->WriteBlock(sink, nullptr, 0, blockSize, block * blockSize);
		station->EndMultiPlay(blockSize);
		rendered.insert(rendered.end(), sink->Sink->Samples.begin(), sink->Sink->Samples.end());
	}
	const auto& synth = indexedStationDestination ? secondStationEffect : firstStationEffect;
	ASSERT_NE(nullptr, synth);
	EXPECT_EQ(2u, synth->AttackCount);
	if (indexedStationDestination)
		EXPECT_EQ(0u, firstStationEffect->AttackCount);
	const auto expected = musicalSample + referenceLatency;
	ASSERT_LT(expected + loopLength, rendered.size());
	EXPECT_GT(rendered[expected], 1.0f);
	EXPECT_GT(rendered[expected + loopLength], 1.0f);
	for (auto sample = 0u; sample < rendered.size(); ++sample)
		if (sample != expected && sample != expected + loopLength)
			EXPECT_NEAR(0.0f, rendered[sample], 1.0e-4f)
				<< "unexpected serial path sample " << sample
				<< " indexed=" << indexedStationDestination;
}

TEST(RecordedPlaybackLatency, SerialLoopTakeStationEffectsMeetRecordedMidiAtDac)
{
	VerifySerialRenderedPath(false);
}

TEST(RecordedPlaybackLatency, IndexedStationMidiSkipsUpstreamPluginDelay)
{
	VerifySerialRenderedPath(true);
}

TEST(RecordedPlaybackLatency, ExcessiveStationLatencyIsRejectedWithoutWrappingChildSum)
{
	audio::MergeMixBehaviourParams merge;
	engine::StationParams stationParams;
	stationParams.Name = "saturated-latency";
	stationParams.Size = { 200, 200 };
	auto station = std::make_shared<engine::Station>(stationParams,
		engine::Station::GetMixerParams(stationParams.Size, merge));
	station->SetupBuffers(128u);
	station->SetNumBusChannels(1u);
	station->SetNumDacChannels(1u);
	engine::LoopTakeParams takeParams;
	takeParams.Size = { 100, 100 };
	auto take = std::make_shared<engine::LoopTake>(takeParams,
		engine::LoopTake::GetMixerParams(takeParams.Size, merge));
	take->Record({}, station->Name(), { 0u }, { "source" }, {}, 0u, 0u);
	take->Play(0u, 256u, 0u);
	auto loop = MakeRecordedLatencyImpulseLoop();
	take->AddLoop(loop);
	const auto loadMaxLatency = [](const auto& target, const wchar_t* pluginPath)
	{
		auto plugin = std::make_shared<RecordedLatencyImpulsePlugin>();
		plugin->ReportedLatencySamps = (std::numeric_limits<int>::max)();
		actions::JobAction job;
		job.JobActionType = actions::JobAction::JOB_LOADVST;
		job.VstPath = pluginPath;
		job.PreInitPlugin = plugin;
		if constexpr (requires { target->StageVstJob(job); }) { if(!job.VstManaged) EXPECT_TRUE(target->StageVstJob(job)); } target->OnAction(job);
		target->CommitChanges();
	};
	loadMaxLatency(loop, L"fake-max-loop.dll");
	loadMaxLatency(take, L"fake-max-take.dll");
	loadMaxLatency(station, L"fake-max-station.dll");
	station->AddTake(take);
	station->CommitChanges();
	EXPECT_EQ((std::numeric_limits<unsigned int>::max)() - 1u,
		take->RecordedPlaybackLatencySamps());
	// Unsupported Station rack latency is rejected before publication. The
	// unchanged legacy child paths retain their exact non-wrapping sum.
	EXPECT_EQ((std::numeric_limits<unsigned int>::max)() - 1u,
		station->RecordedPlaybackLatencySamps());
	EXPECT_EQ(0, station->CurrentVstLatencySamps());
	EXPECT_TRUE(station->GetVstRackSlot().Failed);
	EXPECT_FALSE(station->RackDiagnostic().empty());
	EXPECT_FALSE(station->CanConfigureRecordedPlaybackCompensation(
		(std::numeric_limits<unsigned int>::max)()));
	EXPECT_FALSE(station->ConfigureRecordedPlaybackCompensation(
		(std::numeric_limits<unsigned int>::max)()));
}

TEST(RecordedPlaybackLatency, SignedCaptureNormalizesOnlyTheSelectedPhysicalPass)
{
	for (const int delay : { -97, 0, 97 })
	{
		constexpr unsigned long length = 2048u;
		const auto seam = delay > 0 ? delay + 10 : 0;
		const auto begin = static_cast<std::int64_t>(constants::MaxLoopFadeSamps) + delay - seam;
		audio::WireMixBehaviourParams wire;
		wire.Channels = { 0u };
		engine::LoopParams params;
		params.FadeSamps = 0u;
		auto loop = std::make_shared<engine::Loop>(params, engine::Loop::GetMixerParams({80,80}, wire));
		loop->Record();
		loop->ConfigureTriggerCapture(begin, true, false);
		loop->SetTriggerCaptureCursor(begin);
		ASSERT_TRUE(loop->SetTriggerCaptureLength(length));
		std::vector<float> input(length + 31u, 0.0f);
		input[seam] = 1.0f; // E=T, independent of signed content origin
		input[0] = 0.25f; // eligible first sample
		input[length] = 9.0f; // next pass must be excluded
		base::AudioWriteRequest request;
		request.samples = input.data(); request.numSamps = static_cast<unsigned int>(input.size());
		request.stride = 1; request.fadeNew = 1.0f; request.fadeCurrent = 0.0f;
		request.source = base::Audible::AUDIOSOURCE_ADC;
		loop->OnBlockWrite(request, 0);
		loop->EndWrite(request.numSamps, true);
		ASSERT_TRUE(loop->TriggerCaptureComplete());
		loop->Play(constants::MaxLoopFadeSamps, length, true);
		loop->EndRecording();
		const auto exported = loop->ExportSamples();
		ASSERT_EQ(length, exported.size());
		const auto onset = static_cast<unsigned long>((delay + static_cast<int>(length)) % length);
		EXPECT_FLOAT_EQ(seam == 0 ? 0.25f : 1.0f, exported[onset]);
		EXPECT_EQ(exported.end(), std::find(exported.begin(), exported.end(), 9.0f));
		std::vector<float> rendered(length);
		ASSERT_EQ(length, loop->ReadBlock(rendered.data(), 0, length));
		EXPECT_EQ(exported, rendered);
	}
}

TEST(RecordedPlaybackLatency, MonitorCannotCompleteCaptureOrClampUnavailablePlayback)
{
	audio::WireMixBehaviourParams wire; wire.Channels = {0u};
	engine::LoopParams params; params.FadeSamps = 0u;
	auto loop = std::make_shared<engine::Loop>(params, engine::Loop::GetMixerParams({80,80}, wire));
	loop->Record();
	loop->ConfigureTriggerCapture(constants::MaxLoopFadeSamps, true, false);
	loop->SetTriggerCaptureCursor(constants::MaxLoopFadeSamps);
	ASSERT_TRUE(loop->SetTriggerCaptureLength(128u));
	std::array<float, 128> input{};
	base::AudioWriteRequest request;
	request.samples=input.data(); request.numSamps=128u; request.stride=1;
	request.fadeCurrent=0.0f; request.fadeNew=1.0f;
	request.source=base::Audible::AUDIOSOURCE_MONITOR;
	loop->OnBlockWrite(request,0); loop->EndWrite(128u,true);
	EXPECT_FALSE(loop->TriggerCaptureComplete());
	loop->Play(constants::MaxLoopFadeSamps+97u,128u,true);
	EXPECT_EQ(97u,loop->BodyPlayIndex());
	std::array<float, 16> output{};
	EXPECT_EQ(0u,loop->ReadBlock(output.data(),0,16u));
	loop->EndMultiPlay(16u);
	EXPECT_EQ(113u,loop->BodyPlayIndex());
}

TEST(RecordedPlaybackLatency, ProductionCaptureCompletesAtExclusivePhysicalDeadline)
{
	for (const unsigned int sampleRate : {44100u, 48000u, 192000u})
	for (const int sign : {-1, 0, 1})
	for (const int error : {-13, 13})
	{
		SCOPED_TRACE(::testing::Message() << sampleRate << " delay sign=" << sign << " error=" << error);
		const auto reserve = io::UserConfig::TriggerHistorySamples(sampleRate).value();
		const auto delay = io::UserConfig::TriggerPreDelaySamples(sign * 86.0, sampleRate).value();
		const auto guard = (10u * sampleRate + 999u) / 1000u;
		const auto seam = delay > 0 ? (std::min)(reserve, static_cast<unsigned int>(delay) + guard) : 0u;
		const auto age = constants::MaxLoopFadeSamps + reserve;
		const auto length = sampleRate / 2u;
		constexpr std::uint32_t trigger = 1000000u;
		const auto stop = trigger + length + error;
		const auto sourceEnd = trigger + length - seam;
		const auto deadline = sourceEnd + age;
		engine::LoopTakeParams params; params.Size = {100,100}; params.FadeSamps = 0u;
		audio::MergeMixBehaviourParams merge;
		auto take = std::make_shared<engine::LoopTake>(params, engine::LoopTake::GetMixerParams(params.Size, merge));
		take->ConfigureTriggerCapture({trigger, delay, reserve, age, seam});
		take->Record({0u}, "deadline");
		take->CommitChanges();
		ASSERT_EQ(1u, take->GetLoops().size());
		auto loop = take->GetLoops().front();
		auto current = trigger;
		auto advance = [&](std::uint32_t end)
		{
			while (current < end)
			{
				const auto count = (std::min)(128u, end-current);
				take->BeginCaptureAudioBoundary(current, current, current);
				std::array<float,128> input{};
				for (auto i=0u;i<count;++i)
				{
					const auto physical = static_cast<std::int64_t>(current) + i - age;
					if (physical == trigger) input[i]=1.0f;
					if (physical == sourceEnd-1u) input[i]=0.5f;
					if (physical == sourceEnd) input[i]=9.0f;
				}
				base::AudioWriteRequest request;
				request.samples=input.data(); request.numSamps=count; request.stride=1;
				request.fadeCurrent=0.0f; request.fadeNew=1.0f;
				request.source=base::Audible::AUDIOSOURCE_ADC;
				take->OnBlockWriteChannel(0u,request,0);
				take->EndMultiWrite(count,true,base::Audible::AUDIOSOURCE_ADC);
				current+=count;
			}
		};
		advance(stop);
		take->BeginCaptureAudioBoundary(stop,stop,stop);
		take->Play(constants::MaxLoopFadeSamps,length,0u,error);
		advance(deadline-1u);
		EXPECT_FALSE(loop->TriggerCaptureComplete());
		const auto early = take->CommitChanges();
		EXPECT_EQ(early.end(),std::find_if(early.begin(),early.end(),[](const auto& job){return job.JobActionType==actions::JobAction::JOB_ENDRECORDING;}));
		advance(deadline);
		EXPECT_TRUE(loop->TriggerCaptureComplete());
		advance(deadline+9u); // late whole-block notification must exclude U and later
		const auto completed = take->CommitChanges();
		const auto completion = std::find_if(completed.begin(),completed.end(),[](const auto& job){return job.JobActionType==actions::JobAction::JOB_ENDRECORDING;});
		ASSERT_NE(completed.end(),completion);
		take->OnAction(*completion);
		const auto exported=loop->ExportSamples();
		ASSERT_EQ(length,exported.size());
		const auto onset=static_cast<unsigned long>((static_cast<std::int64_t>(delay)+length)%length);
		EXPECT_FLOAT_EQ(1.0f,exported[onset]);
		const auto finalPhysical=static_cast<unsigned long>((static_cast<std::int64_t>(length)-seam-1+delay+length)%length);
		EXPECT_FLOAT_EQ(0.5f,exported[finalPhysical]);
		EXPECT_EQ(exported.end(),std::find(exported.begin(),exported.end(),9.0f));
	}
}

TEST(RecordedPlaybackLatency, SignedOverdubAndPunchShareOneDestinationMapping)
{
	for (const int delay : {-97,0,97})
	{
		constexpr unsigned long length=2048u;
		const auto seam=delay>0?delay+10:0;
		const auto begin=static_cast<std::int64_t>(constants::MaxLoopFadeSamps)+delay-seam;
		audio::WireMixBehaviourParams wire; wire.Channels={0u};
		engine::LoopParams params; params.FadeSamps=0u;
		auto loop=std::make_shared<engine::Loop>(params,engine::Loop::GetMixerParams({80,80},wire));
		loop->Overdub(); loop->ConfigureTriggerCapture(begin,false,true);
		loop->SetTriggerCaptureCursor(begin);
		ASSERT_TRUE(loop->SetTriggerCaptureLength(length));
		loop->PunchIn();
		std::vector<float> input(length,0.0f); input[seam]=0.5f;
		base::AudioWriteRequest request;
		request.samples=input.data(); request.numSamps=length; request.stride=1;
		request.fadeCurrent=1.0f; request.fadeNew=1.0f;
		request.source=base::Audible::AUDIOSOURCE_ADC;
		loop->OnBlockWrite(request,0);
		EXPECT_FALSE(loop->TriggerCaptureComplete());
		request.source=base::Audible::AUDIOSOURCE_BOUNCE;
		loop->OnBlockWrite(request,0);
		loop->EndWrite(length,true);
		EXPECT_TRUE(loop->TriggerCaptureComplete());
		loop->PunchOut(); loop->Play(constants::MaxLoopFadeSamps,length,true); loop->EndRecording();
		const auto exported=loop->ExportSamples();
		const auto onset=static_cast<unsigned long>((delay+static_cast<int>(length))%length);
		ASSERT_EQ(length,exported.size());
		EXPECT_FLOAT_EQ(1.0f,exported[onset]);
		EXPECT_EQ(1u,std::count(exported.begin(),exported.end(),1.0f));
	}
}

struct RecordedPredelayCapacityResult
{
	std::vector<float> Exported;
	std::vector<float> Rendered;
};

static RecordedPredelayCapacityResult CaptureWithInjectedHistoryCapacity(unsigned int capacity, double delayMs)
{
	constexpr auto rate=44100u;
	constexpr auto block=128u;
	constexpr auto length=2048u;
	constexpr auto trigger=1024u;
	constexpr auto inputLatency=11u;
	constexpr auto largestTestCapacity=8192u;
	const auto delay=io::UserConfig::TriggerPreDelaySamples(delayMs,rate).value();
	const auto guard=(10u*rate+999u)/1000u;
	const auto seam=delay>0?(std::min)(capacity,static_cast<unsigned int>(delay)+guard):0u;
	const auto age=constants::MaxLoopFadeSamps+capacity;
	const auto playbackBoundary=((trigger+length+constants::MaxLoopFadeSamps+largestTestCapacity+3u*block+block-1u)/block)*block;
	engine::LoopTakeParams params; params.Size={100,100}; params.FadeSamps=0u;
	audio::MergeMixBehaviourParams merge;
	auto take=std::make_shared<engine::LoopTake>(params,engine::LoopTake::GetMixerParams(params.Size,merge));
	audio::ChannelMixerParams mixerParams;
	mixerParams.InputBufferSize=age+2u*block; mixerParams.OutputBufferSize=block;
	mixerParams.NumInputChannels=1u; mixerParams.NumOutputChannels=1u;
	audio::ChannelMixer adc(mixerParams);
	for (auto q=0u;q<playbackBoundary;q+=block)
	{
		if (q==trigger)
		{
			take->ConfigureTriggerCapture({trigger,delay,capacity,age,seam});
			take->Record({0u},"capacity-proof"); take->CommitChanges();
		}
		if (q>=trigger) take->BeginCaptureAudioBoundary(q,q,q);
		if (q==trigger+length)
		{
			take->Play(constants::MaxLoopFadeSamps,length,0u);
		}
		std::array<float,block> input{};
		const auto ingress=trigger+inputLatency;
		if (ingress>=q && ingress<q+block) input[ingress-q]=1.0f;
		adc.FromAdc(input.data(),1u,block);
		// Test-only capacity injection: Jadc=F+R-I, with no production rig setting.
		adc.InitPlay(age-inputLatency,block);
		adc.Source()->SetSourceType(base::Audible::AUDIOSOURCE_ADC);
		if (q>=trigger) adc.WriteToSink(take,block);
		adc.Source()->EndMultiPlay(block);
		if (q>=trigger)
		{
			take->EndMultiWrite(block,true,base::Audible::AUDIOSOURCE_ADC);
			take->EndMultiPlay(block);
			for (const auto& job:take->CommitChanges()) take->OnAction(job);
		}
	}
	take->BeginCaptureAudioBoundary(playbackBoundary,playbackBoundary,playbackBoundary);
	RecordedPredelayCapacityResult result;
	if (take->GetLoops().empty()) return result;
	const auto loop=take->GetLoops().front();
	result.Exported=loop->ExportSamples();
	for (auto q=0u;q<2u*length;q+=block)
	{
		std::array<float,block> output{};
		loop->ReadBlock(output.data(),0,block);
		result.Rendered.insert(result.Rendered.end(),output.begin(),output.end());
		loop->EndMultiPlay(block);
	}
	return result;
}

TEST(RecordedPlaybackLatency, SharedHistoryCapacityCancelsForZeroAndSignedFractionalPredelay)
{
	constexpr auto length=2048u;
	constexpr auto trigger=1024u;
	constexpr auto block=128u;
	constexpr auto playbackBoundary=((trigger+length+constants::MaxLoopFadeSamps+8192u+3u*block+block-1u)/block)*block;
	for (const double delayMs:{-0.37,0.0,0.37})
	{
		SCOPED_TRACE(delayMs);
		const auto lowerCapacityCapture=CaptureWithInjectedHistoryCapacity(2048u,delayMs);
		const auto higherCapacityCapture=CaptureWithInjectedHistoryCapacity(8192u,delayMs);
		ASSERT_EQ(length,lowerCapacityCapture.Exported.size());
		EXPECT_EQ(lowerCapacityCapture.Exported,higherCapacityCapture.Exported);
		EXPECT_EQ(lowerCapacityCapture.Rendered,higherCapacityCapture.Rendered);
		const auto delay=io::UserConfig::TriggerPreDelaySamples(delayMs,44100u).value();
		const auto stored=static_cast<unsigned int>((delay+static_cast<int>(length))%length);
		EXPECT_FLOAT_EQ(1.0f,lowerCapacityCapture.Exported[stored]);
		const auto onset=(trigger+length-playbackBoundary%length)%length;
		ASSERT_EQ(2u*length,lowerCapacityCapture.Rendered.size());
		EXPECT_FLOAT_EQ(1.0f,lowerCapacityCapture.Rendered[onset]);
		EXPECT_FLOAT_EQ(1.0f,lowerCapacityCapture.Rendered[onset+length]);
		EXPECT_EQ(2u,std::count(lowerCapacityCapture.Rendered.begin(),lowerCapacityCapture.Rendered.end(),1.0f));
	}
}

TEST(RecordedPlaybackLatency, Delly4EarlyOnsetSurvivesGuardOnceInExportAndPlayback)
{
	// 44.1kHz: an onset 4052 samples before T with D=3793 belongs at L-259.
	constexpr unsigned long length=8192u;
	constexpr std::int64_t delay=3793;
	constexpr std::int64_t seam=4234;
	constexpr std::int64_t begin=constants::MaxLoopFadeSamps+delay-seam;
	constexpr unsigned int earlyOnsetFromPassStart=4234u-4052u;
	audio::WireMixBehaviourParams wire; wire.Channels={0u};
	engine::LoopParams params; params.FadeSamps=0u;
	auto loop=std::make_shared<engine::Loop>(params,engine::Loop::GetMixerParams({80,80},wire));
	loop->Record(); loop->ConfigureTriggerCapture(begin,true,false);
	loop->SetTriggerCaptureCursor(begin);
	ASSERT_TRUE(loop->SetTriggerCaptureLength(length));
	std::vector<float> input(length+64u,0.0f);
	input[earlyOnsetFromPassStart]=1.0f;
	input[length]=9.0f; // same next physical pass is outside [T-s,T+L-s)
	base::AudioWriteRequest request;
	request.samples=input.data(); request.numSamps=static_cast<unsigned int>(input.size());
	request.stride=1; request.fadeCurrent=0.0f; request.fadeNew=1.0f;
	request.source=base::Audible::AUDIOSOURCE_ADC;
	loop->OnBlockWrite(request,0); loop->EndWrite(request.numSamps,true);
	ASSERT_TRUE(loop->TriggerCaptureComplete());
	loop->Play(constants::MaxLoopFadeSamps,length,true); loop->EndRecording();
	const auto exported=loop->ExportSamples();
	ASSERT_EQ(length,exported.size());
	EXPECT_FLOAT_EQ(1.0f,exported[length-259u]);
	EXPECT_EQ(1u,std::count(exported.begin(),exported.end(),1.0f));
	EXPECT_EQ(exported.end(),std::find(exported.begin(),exported.end(),9.0f));
	std::vector<float> rendered;
	for (auto offset=0u;offset<length;offset+=128u)
	{
		std::array<float,128> output{};
		ASSERT_EQ(128u,loop->ReadBlock(output.data(),0,128u));
		rendered.insert(rendered.end(),output.begin(),output.end());
		loop->EndMultiPlay(128u);
	}
	EXPECT_EQ(exported,rendered);
}

TEST(RecordedPlaybackLatency, HardwareLatencyAboveHistoryAgeRetainsExactCaptureRuler)
{
    const auto inputLatency = constants::MaxLoopFadeSamps
        + io::UserConfig::TriggerHistorySamples(constants::DefaultSampleRate).value() + 31u;
    VerifyRecordedCaptureOriginWithHardwareRuler(false, 0, 0, inputLatency);
    VerifyRecordedCaptureOriginWithHardwareRuler(true, 0, 0, inputLatency);
}

// Exercise the production additive ADC route, then compare its selected pass to
// temporary rendering, the eventual normalized source, and an independent DSP oracle.
TEST(RecordedPlaybackLatency, TemporaryOriginalPassMatchesRecordedAcrossHandover)
{
    for (const int delay : {-23, 0, 23})
    for (const unsigned int length : {127u, 1031u})
    for (const unsigned int inputLatency : {17u, 512u})
    for (const bool enabled : {false, true})
    {
        SCOPED_TRACE(::testing::Message() << delay << " L=" << length << " I=" << inputLatency << " enabled=" << enabled);
        constexpr unsigned int block = 32, age = 512;
        constexpr std::uint32_t trigger = 0xffffff00u;
        const auto seam = delay > 0 ? 39u : 0u;
        const auto fade = delay == 0 ? 0u : 13u;
        auto hanning = std::make_unique<audio::Hanning>(fade);
        const auto begin = static_cast<std::int64_t>(constants::MaxLoopFadeSamps) + delay - seam;
        const auto signal = [](std::int64_t physical, unsigned int channel) {
            return static_cast<float>((physical * 7 + channel * 113 + 100000) % 251) / 512.0f;
        };
        engine::LoopTakeParams params; params.Size = {100,100}; params.FadeSamps = fade;
        audio::MergeMixBehaviourParams merge;
        auto take = std::make_shared<engine::LoopTake>(params, engine::LoopTake::GetMixerParams(params.Size, merge));
        take->ConfigureTriggerCapture({trigger, delay, age, age, seam});
        take->Record({1u,0u}, "temporary-original"); take->CommitChanges();
        ASSERT_EQ(2u, take->GetLoops().size());
        auto loops = take->GetLoops();
        std::vector<std::shared_ptr<engine::Loop>> references;
        for (auto channel : {1u,0u})
        {
            audio::WireMixBehaviourParams wire; wire.Channels = {0u};
            engine::LoopParams lp; lp.FadeSamps = fade;
            auto reference = std::make_shared<engine::Loop>(lp, engine::Loop::GetMixerParams({80,80}, wire));
            reference->Record(); reference->ConfigureTriggerCapture(begin,true,false);
            reference->SetTriggerCaptureCursor(begin); ASSERT_TRUE(reference->SetTriggerCaptureLength(length));
            std::vector<float> pass(length);
            for (auto i=0u;i<length;++i) pass[i]=signal(static_cast<std::int64_t>(i)-seam,channel);
            base::AudioWriteRequest request; request.samples=pass.data();request.numSamps=length;
            request.stride=1;request.fadeCurrent=1;request.fadeNew=1;request.source=base::Audible::AUDIOSOURCE_ADC;
            reference->OnBlockWrite(request,0);reference->EndWrite(length,true);
            reference->Play(constants::MaxLoopFadeSamps,length,true);reference->EndRecording();
            references.push_back(reference);
        }
        // Compare the loop effect + software delay with an independent FIFO:
        // a handover must neither flush the delay nor process samples twice.
        for (auto i=0u;i<loops.size();++i)
            if (auto loop = loops[i])
            {
                actions::JobAction job; job.JobActionType=actions::JobAction::JOB_LOADVST;
                job.VstPath=L"fake-temporary-delay.dll";job.PreInitPlugin=std::make_shared<RecordedLatencyImpulsePlugin>();
                loop->OnAction(job);loop->CommitChanges();ASSERT_TRUE(loop->ConfigureRecordedPlaybackDelay(11));
            }
        audio::ChannelMixer mixer({age-inputLatency+block,block,2u,1u});
        unsigned int reads=0, audibleBlocks=0;
        std::array<std::array<float,40>,2> expectedDelay{};
        std::array<unsigned int,2> expectedDelayCursor{};
        const auto finish = length-seam+age;
        bool stopped=false, normalized=false;
        for (std::int64_t elapsed=-static_cast<int>(age); elapsed<static_cast<std::int64_t>(finish)+128;)
        {
            unsigned int count=block;
            if (elapsed<length) count=(std::min)(count,static_cast<unsigned int>(length-elapsed));
            if (elapsed<finish) count=(std::min)(count,static_cast<unsigned int>(finish-elapsed));
            const auto device = static_cast<std::uint64_t>(trigger)+elapsed;
            take->BeginCaptureAudioBoundary(device,device,device);
            if (elapsed==length && !stopped)
            {
                take->Play(constants::MaxLoopFadeSamps,length,0,0,false,7);
                stopped=true;
            }
            std::array<float,block*2> input{};
            for(auto i=0u;i<count;++i) for(auto channel=0u;channel<2;++channel)
                input[i*2+channel]=signal(elapsed+i-inputLatency,channel);
            mixer.FromAdc(input.data(),2,count);
            mixer.InitPlay(age-inputLatency,count);mixer.Source()->SetSourceType(base::Audible::AUDIOSOURCE_ADC);
            mixer.WriteToSink(take,count);take->EndMultiWrite(count,true,base::Audible::AUDIOSOURCE_ADC);
            auto history=mixer.ObserveInputHistory(device,count,inputLatency,true);history.ReadCount=&reads;
            audio::DacRenderContext dac{history};
            if (stopped)
            {
                for(auto i=0u;i<loops.size();++i)
                {
                    auto loop=loops[i]; auto reference=references[i];
                    reference->SetBodyPlayIndex(loop->BodyPlayIndex());
                    std::array<float,block> actual{},expected{},causalExpected{};
                    const auto ready=loop->TriggerCaptureReady(loop->BodyPlayIndex(),count);
                    const auto written=loop->ReadBlock(actual.data(),0,count,enabled?&dac:nullptr,trigger,delay,1u-i);
                    if(enabled || ready)
                    {
                        ASSERT_EQ(count,written);
                        ASSERT_EQ(count,reference->ReadBlock(expected.data(),0,count));
                        if(elapsed+count-inputLatency >= static_cast<std::int64_t>(length-seam)) EXPECT_EQ(actual,expected);
                        if(enabled)
                        {
                            const auto start=loop->BodyPlayIndex();
                            const auto original=[&](std::int64_t storage) {
                                if(storage >= constants::MaxLoopFadeSamps && storage >= begin+length) storage-=length;
                                const auto physical=storage-constants::MaxLoopFadeSamps-delay;
                                return physical < elapsed+count-inputLatency ? signal(physical,1u-i) : 0.0f;
                            };
                            for(auto frame=0u;frame<count;++frame)
                            {
                                const auto phase=(start+frame)%length;
                                auto wanted=original(constants::MaxLoopFadeSamps+phase);
                                if(fade && start+frame >= length-fade)
                                {
                                    const auto xfade=start+frame-(length-fade);
                                    wanted=hanning->Mix(original(constants::MaxLoopFadeSamps+xfade-fade),wanted,xfade);
                                }
                                causalExpected[frame]=wanted;
                                EXPECT_FLOAT_EQ(wanted,actual[frame]) << "causal frame=" << frame << " elapsed=" << elapsed;
                            }
                        }
                        if(enabled) ++audibleBlocks;
                    }
                    else EXPECT_EQ(0u,written);
                    if(enabled)
                    {
                        auto actualSink=std::make_shared<RecordedLatencyCaptureBus>(count,i);
                        loop->WriteBlock(actualSink,nullptr,0,count,&dac,trigger,delay,1u-i);
                        // Independent FIFO oracle for the serial 29-sample plugin
                        // and 11-sample playback delay, including partial silence.
                        std::vector<float> processed(count);
                        for(auto frame=0u;frame<count;++frame)
                        {
                            auto& cursor=expectedDelayCursor[i];
                            processed[frame]=expectedDelay[i][cursor];
                            expectedDelay[i][cursor]=causalExpected[frame];
                            cursor=(cursor+1u)%40u;
                        }
                        EXPECT_EQ(actualSink->Sink->Samples,processed);
                    }
                }
                take->EndMultiPlay(count);
            }
            const auto end=elapsed+count;
            for(const auto& loop:loops) EXPECT_EQ(end>=finish,loop->TriggerCaptureComplete());
            if(end==finish)
            {
                take->EndRecording();normalized=true;
                for(auto i=0u;i<loops.size();++i) EXPECT_EQ(loops[i]->ExportSamples(),references[i]->ExportSamples());
            }
            if(normalized)
            {
                const auto previous=reads;
                std::array<float,block> output{};
                for(const auto& loop:loops) EXPECT_EQ(count,loop->ReadBlock(output.data(),0,count,&dac,trigger,delay));
                EXPECT_EQ(previous,reads); // fully ready path never consults history
            }
            elapsed=end;
        }
        if(enabled) {EXPECT_GT(audibleBlocks,0u); if(inputLatency<age && length<age) EXPECT_GT(reads,0u);}
        else EXPECT_EQ(0u,reads);
    }
}

TEST(RecordedPlaybackLatency, TemporaryWideFadeChecksRequestedSeamAndOneWrapOnly)
{
    constexpr unsigned long length = 64;
    constexpr std::uint32_t trigger = 1000;
    audio::WireMixBehaviourParams wire; wire.Channels = {0u};
    engine::LoopParams params; params.FadeSamps = 16;
    const auto make = [&]() {
        auto loop = std::make_shared<engine::Loop>(params, engine::Loop::GetMixerParams({80,80},wire));
        loop->Record(); loop->ConfigureTriggerCapture(constants::MaxLoopFadeSamps-8,true,false);
        loop->SetTriggerCaptureCursor(constants::MaxLoopFadeSamps-8);
        EXPECT_TRUE(loop->SetTriggerCaptureLength(length));
        return loop;
    };
    auto pending=make(), recorded=make();
    std::array<float,length> pass{};
    for(auto i=0u;i<length;++i) pass[i]=static_cast<float>(i+1u)/128.0f;
    base::AudioWriteRequest request;request.samples=pass.data();request.numSamps=length;
    request.stride=1;request.fadeCurrent=1;request.fadeNew=1;request.source=base::Audible::AUDIOSOURCE_ADC;
    recorded->OnBlockWrite(request,0);recorded->EndWrite(length,true);
    recorded->Play(constants::MaxLoopFadeSamps,length,true);recorded->EndRecording();
    pending->Play(constants::MaxLoopFadeSamps,length,true);
    unsigned int reads=0;
    audio::InputHistoryChannel channel{pass.data(),length,0u};
    const audio::DacRenderContext dac{{&channel,1u,length,0u,trigger+length,trigger,&reads}};
    for(const auto phase : {0u,47u,48u,55u,56u,63u})
    for(const auto count : {1u,2u,8u,64u,72u,73u,128u})
    for(const auto offset : {-64,0,64})
    {
        SCOPED_TRACE(::testing::Message()<<phase<<" count="<<count<<" offset="<<offset);
        pending->SetBodyPlayIndex(phase);recorded->SetBodyPlayIndex(phase);
        bool supported=phase+count<=2u*length;
        // Inspect the exact existing unwrapped second-leg address independently
        // of the eligibility interval formula. Prefix [F-16,F-8) is unproved.
        for(auto frame=0u;frame<count;++frame)
            if(phase+frame>=length-16 && phase+frame<length-8) supported=false;
        EXPECT_EQ(supported,pending->CanUseTemporaryPlayback(phase,count));
        const auto before=reads;
        std::array<float,128> actual{},expected{};
        const auto written=pending->ReadBlock(actual.data(),offset,count,&dac,trigger,-8);
        if(supported)
        {
            ASSERT_EQ(count,written);
            ASSERT_EQ(count,recorded->ReadBlock(expected.data(),offset,count));
            EXPECT_EQ(actual,expected);
        }
        else { EXPECT_EQ(0u,written);EXPECT_EQ(before,reads); }
    }
    EXPECT_FALSE(pending->CanUseTemporaryPlayback(length,1));
    EXPECT_FALSE(pending->CanUseTemporaryPlayback((std::numeric_limits<unsigned long>::max)(),1));
    pending->SetBodyPlayIndex(0);
    const auto before=reads;
    std::array<float,4> output{},normalized{};
    // Signed offsets normalize on the logical body ruler (Step8), including DAC
    // temporary reads. -F maps to phase16 here, whose four samples are proven.
    constexpr auto offset=-static_cast<int>(constants::MaxLoopFadeSamps);
    const auto body=(length-constants::MaxLoopFadeSamps%length)%length;
    ASSERT_EQ(16u,body); ASSERT_TRUE(pending->CanUseTemporaryPlayback(body,4u));
    recorded->SetBodyPlayIndex(0u);
    ASSERT_EQ(4u,recorded->ReadBlock(normalized.data(),offset,4u));
    ASSERT_EQ(4u,pending->ReadBlock(output.data(),offset,4u,&dac,trigger,-8));
    EXPECT_EQ(normalized,output); EXPECT_EQ(before+4u,reads);
}


class RecordedChildLatencyFixture
{
public:
	static constexpr unsigned int BlockSize = 128u;
	static constexpr unsigned int MusicalSample = 37u;
	static constexpr unsigned int LoopLength = 256u;
	static constexpr unsigned int Reference = 100u;

	explicit RecordedChildLatencyFixture(bool withAudio)
	{
		audio::MergeMixBehaviourParams merge;
		engine::StationParams stationParams;
		stationParams.Name = "child-latency";
		stationParams.Size = {200u,200u};
		Station = std::make_shared<engine::Station>(stationParams,
			engine::Station::GetMixerParams(stationParams.Size,merge));
		Station->SetupBuffers(BlockSize);
		Station->SetNumBusChannels(1u);
		Station->SetNumDacChannels(1u);
		Station->SetAllowedMidiChannels({});
		engine::LoopTakeParams takeParams;
		takeParams.Id = "child-latency-take";
		takeParams.Size = {100u,100u};
		Take = std::make_shared<engine::LoopTake>(takeParams,
			engine::LoopTake::GetMixerParams(takeParams.Size,merge));
		Take->Record({},Station->Name(),{0u},{"source"},{},0u,0u);
		EXPECT_TRUE(Take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(MusicalSample,0u,60u,100u),"source",MusicalSample));
		EXPECT_TRUE(Take->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(MusicalSample+1u,0u,60u),"source",MusicalSample+1u));
		Take->Play(0u,LoopLength,0u);
		if (withAudio)
		{
			Loop = MakeRecordedLatencyImpulseLoop(MusicalSample);
			Take->AddLoop(Loop);
		}
		Take->CommitChanges();
		Station->AddTake(Take);
		Station->CommitChanges();
	}

	template<class Owner>
	std::shared_ptr<RecordedLatencyImpulsePlugin> Install(const std::shared_ptr<Owner>& owner,
		vst::RenderRole role, unsigned int latency, bool acceptsMidi = false)
	{
		auto plugin = std::make_shared<RecordedLatencyImpulsePlugin>(role,latency,acceptsMidi);
		actions::JobAction job;
		job.JobActionType = actions::JobAction::JOB_LOADVST;
		job.VstPath = L"fake-child-latency.dll";
		job.PreInitPlugin = plugin;
		if constexpr (requires { owner->StageVstJob(job); }) EXPECT_TRUE(owner->StageVstJob(job));
		owner->OnAction(job);
		owner->CommitChanges();
		EXPECT_TRUE(plugin->IsLoaded());
		return plugin;
	}

	template<class Owner>
	void Connect(const std::shared_ptr<Owner>& owner,
		std::initializer_list<std::shared_ptr<RecordedLatencyImpulsePlugin>> plugins)
	{
		std::array<midi::MidiChannelRoute,16> routes{};
		for (const auto& plugin : plugins) routes[0].PluginIds.push_back(plugin->StateId());
		owner->SetAllowedMidiChannels({1});
		EXPECT_TRUE(owner->SetMidiChannelRoutes(routes,owner->RackRevision()));
		owner->CommitChanges();
		Station->CommitChanges();
	}

	std::vector<float> Render(unsigned int blocks = 4u)
	{
		std::vector<float> samples;
		for (auto block = 0u; block < blocks; ++block)
		{
			auto sink = std::make_shared<RecordedLatencyCaptureBus>(BlockSize);
			Station->Zero(BlockSize,base::Audible::AUDIOSOURCE_LOOPS);
			Station->WriteBlock(sink,nullptr,0,BlockSize,NextFrame);
			NextFrame += BlockSize;
			Station->EndMultiPlay(BlockSize);
			samples.insert(samples.end(),sink->Sink->Samples.begin(),sink->Sink->Samples.end());
		}
		return samples;
	}

	unsigned int NextFrame = 0u;

	static void ExpectImpulses(const std::vector<float>& samples,
		std::initializer_list<unsigned int> positions, float amplitude)
	{
		for (auto sample = 0u; sample < samples.size(); ++sample)
		{
			const auto expected = std::find(positions.begin(),positions.end(),sample) != positions.end() ? amplitude : 0.0f;
			EXPECT_NEAR(expected,samples[sample],1.0e-4f) << "output sample " << sample;
		}
	}

	std::shared_ptr<engine::Station> Station;
	std::shared_ptr<engine::LoopTake> Take;
	std::shared_ptr<engine::Loop> Loop;
};

TEST(RecordedPlaybackLatency, FreezeNestedMixPreservesImpulseLatencyAndRestoresOnlyTheSelectedRack)
{
	RecordedChildLatencyFixture fixture(true);
	const auto fx = fixture.Install(fixture.Loop, vst::RenderRole::Effect, 11u);
	const auto reverb = fixture.Install(fixture.Take, vst::RenderRole::Effect, 17u);
	const auto delay = fixture.Install(fixture.Station, vst::RenderRole::Effect, 19u);
	fixture.Station->CommitChanges();
	ASSERT_TRUE(fixture.Station->ConfigureRecordedPlaybackCompensation(fixture.Reference));
	const auto chain = fixture.Loop->PreparedVstChain();
	ASSERT_TRUE(chain);
	const auto output = fixture.MusicalSample + fixture.Reference;
	auto& freeze = chain->Freeze();
	fixture.Render(3u); // A clean lap and a half before the request.
	const auto pass = freeze.Prepare({fixture.LoopLength, 1u, fixture.Loop->AudioSourceGeneration(), 0, 11}, 1, 65536);
	ASSERT_TRUE(pass);
	fixture.Render(4u); // Next wrap, one lap, then the seam window.
	ASSERT_EQ(vst::RackFreeze::State::Checking, pass->Status.load());
	fixture.Render(1u);
	ASSERT_TRUE(freeze.Validate(1u));
	fixture.ExpectImpulses(fixture.Render(), {output, output + fixture.LoopLength}, 1.0f);
	ASSERT_TRUE(freeze.Frozen());
	EXPECT_FALSE(fixture.Station->CanConfigureRecordedPlaybackCompensation(fixture.Reference + 1));
	const auto take = fixture.Take->PreparedVstChain();
	const auto bus = engine::FreezeOperation::StationChain(*fixture.Station);
	ASSERT_TRUE(bus);
	std::string reason;
	const auto arm = [&](const auto& rack) {
		return engine::FreezeOperation::PrepareEffects(*fixture.Station, *rack, 42, 65536, reason);
	};
	ASSERT_TRUE(arm(bus)) << reason; // The take can also feed the Station without a child print.
	bus->Freeze().Cancel();
	for (const auto& rack : {take, bus})
	{
		ASSERT_TRUE(arm(rack)) << reason;
		fixture.Render(6);
		ASSERT_TRUE(rack->Freeze().Validate(42));
		fixture.ExpectImpulses(fixture.Render(), {output, output + fixture.LoopLength}, 1.0f);
		ASSERT_TRUE(rack->Freeze().Frozen());
	}
	EXPECT_FALSE(fixture.Station->ChildSendReason(*fixture.Take, true).empty());
	const auto calls = delay->ProcessCalls;
	const auto childCalls = reverb->ProcessCalls;
	fixture.Station->SetRetainedMuted(true);
	fixture.ExpectImpulses(fixture.Render(), {}, 0.0f);
	fixture.Station->SetRetainedMuted(false);
	EXPECT_EQ(calls, delay->ProcessCalls);
	ASSERT_TRUE(fixture.Take->RestoreMixerLevels(0.5, {}));
	fixture.Render();
	EXPECT_FALSE(bus->Freeze().Frozen());
	EXPECT_TRUE(take->Freeze().Frozen());
	ASSERT_TRUE(fixture.Take->RestoreMixerLevels(1.0, {}));
	fixture.Render(8);
	fixture.ExpectImpulses(fixture.Render(), {output, output + fixture.LoopLength}, 1.0f);
	EXPECT_GT(delay->ProcessCalls, calls);
	EXPECT_EQ(childCalls, reverb->ProcessCalls);
	fixture.Loop->SetGroupMutedAudio(true);
	EXPECT_TRUE(fixture.Loop->IsMuted());
	fixture.Render();
	EXPECT_FALSE(take->Freeze().Frozen());
	fixture.Loop->SetGroupMutedAudio(false);
	fixture.Render(8);
	fixture.ExpectImpulses(fixture.Render(), {output, output + fixture.LoopLength}, 1.0f);
	EXPECT_GT(reverb->ProcessCalls, childCalls);
	bus->Freeze().Cancel();
	ASSERT_TRUE(arm(bus));
	fixture.Render(6);
	ASSERT_TRUE(bus->Freeze().Validate(42));
	fixture.Render();
	ASSERT_TRUE(bus->Freeze().Frozen());
	ASSERT_TRUE(fixture.Station->DitchTake(fixture.Take));
	fixture.Station->CommitChanges();
	fixture.Render();
	EXPECT_FALSE(bus->Freeze().Frozen());
	engine::FreezeOperation requests;
	const std::array<std::shared_ptr<engine::Station>, 1> session{fixture.Station};
	requests.Tick(session);
	EXPECT_FALSE(requests.Busy()); // No remaining material.
}

TEST(RecordedPlaybackLatency, FreezeAdditiveInstrumentLeavesParallelAudioOutsideThePrint)
{
	for (const bool station : {false, true})
	{
		SCOPED_TRACE(station);
		RecordedChildLatencyFixture fixture(true);
		if (station)
			fixture.Connect(fixture.Station, {fixture.Install(fixture.Station, vst::RenderRole::Instrument, 0u, true)});
		else
			fixture.Connect(fixture.Take, {fixture.Install(fixture.Take, vst::RenderRole::Instrument, 0u, true)});
		ASSERT_TRUE(fixture.Station->ConfigureRecordedPlaybackCompensation(0));
		const auto rack = station ? engine::FreezeOperation::StationChain(*fixture.Station) : fixture.Take->PreparedVstChain();
		ASSERT_TRUE(rack);
		const auto reference = fixture.Render();
		ASSERT_FLOAT_EQ(2.f, reference[fixture.MusicalSample]);
		std::string reason;
		const auto pass = engine::FreezeOperation::PrepareEffects(*fixture.Station, *rack, 1, 65536, reason);
		ASSERT_TRUE(pass) << reason;
		fixture.Render(6);
		ASSERT_TRUE(rack->Freeze().Validate(1));
		EXPECT_FLOAT_EQ(1.f, pass->Audio.Samples[fixture.MusicalSample]);
		EXPECT_EQ(reference, fixture.Render());
		ASSERT_TRUE(rack->Freeze().Frozen());
		fixture.Loop->SetGroupMutedAudio(true);
		fixture.Render(24); // Let the independent mixer mute ramp settle.
		EXPECT_TRUE(rack->Freeze().Frozen());
		EXPECT_FLOAT_EQ(1.f, fixture.Render()[fixture.MusicalSample]);
	}
}

TEST(RecordedPlaybackLatency, FreezeKeepsValidatedLatencyOnFailedWake)
{
	RecordedChildLatencyFixture fixture(true);
	const auto fx = fixture.Install(fixture.Loop, vst::RenderRole::Effect, 11u);
	fixture.Station->CommitChanges();
	ASSERT_TRUE(fixture.Station->ConfigureRecordedPlaybackCompensation(fixture.Reference));
	const auto chain = fixture.Loop->PreparedVstChain();
	auto& freeze = chain->Freeze();
	auto pass = freeze.Prepare({fixture.LoopLength, 1u, fixture.Loop->AudioSourceGeneration(), 0, 11}, 1, 65536);
	ASSERT_TRUE(pass);
	fixture.Render(8);
	ASSERT_TRUE(freeze.Validate(1));
	fixture.Render();
	const auto output = fixture.MusicalSample + fixture.Reference;
	fx->QueueLatencyChange(29u);
	fixture.Station->PollPlaybackPluginChanges();
	EXPECT_EQ(11, chain->GetLatencySamples());
	EXPECT_EQ(11, chain->GetLatencySamplesFrom(0u));
	ASSERT_TRUE(freeze.Restore());
	fixture.ExpectImpulses(fixture.Render(), {output, output + fixture.LoopLength}, 1.0f);
	EXPECT_TRUE(freeze.Frozen());
	EXPECT_EQ(vst::RackFreeze::Failure::Processing, pass->RestoreFailure.load());
}

TEST(RecordedPlaybackLatency, ChildLoopInstrumentMeetsSourceAudioBeforeAncestorEffectsWithoutDoubleDelay)
{
	RecordedChildLatencyFixture fixture(true);
	fixture.Install(fixture.Loop,vst::RenderRole::Effect,7u);
	const auto instrument = fixture.Install(fixture.Loop,vst::RenderRole::Instrument,11u,true);
	fixture.Install(fixture.Loop,vst::RenderRole::Effect,13u);
	fixture.Install(fixture.Take,vst::RenderRole::Effect,17u);
	fixture.Install(fixture.Station,vst::RenderRole::Effect,19u);
	fixture.Take->SetAllowedMidiChannels({});
	fixture.Connect(fixture.Loop,{instrument});
	ASSERT_TRUE(fixture.Station->ConfigureRecordedPlaybackCompensation(fixture.Reference));
	const auto samples = fixture.Render();
	const auto output = fixture.MusicalSample + fixture.Reference;
	// Material crosses 7+13+17+19 samples; the injected voice crosses 11+13+17+19.
	// Their separate compensation must merge them at exactly the same sample.
	fixture.ExpectImpulses(samples,{output,output+fixture.LoopLength},2.0f);
	EXPECT_EQ(2u,instrument->AttackCount);
	EXPECT_EQ(fixture.MusicalSample + fixture.Reference - 60u,instrument->FirstAttackSample);
}

TEST(RecordedPlaybackLatency, CapturedTakeOutputDelayAlignsDryAndInstrumentImpulses)
{
	constexpr auto instrumentLatency = 29u;
	for (const auto dryLatency : {0u, 53u})
	{
		SCOPED_TRACE(dryLatency);
		RecordedChildLatencyFixture fixture(true);
		if (dryLatency) fixture.Install(fixture.Take, vst::RenderRole::Effect, dryLatency);
		const auto instrument = fixture.Install(fixture.Take, vst::RenderRole::Instrument, instrumentLatency, true);
		fixture.Station->CommitChanges();
		const auto chain = fixture.Take->PrepareRenderState()->Chain;
		ASSERT_TRUE(chain);
		const auto alignment = std::max(dryLatency, instrumentLatency);
		const auto delay = std::make_shared<audio::PlaybackDelay>();
		ASSERT_TRUE(delay->Configure(fixture.Reference - alignment));
		const auto channels = std::make_shared<const audio::PlaybackDelay::Channels>(
			audio::PlaybackDelay::Channels{delay});
		const std::array outputDelays{engine::LoopTake::RackOutputDelay{
			chain, channels, alignment, dryLatency ? 1u : 0u}};
		const auto render = fixture.Take->PrepareRenderState(outputDelays);
		ASSERT_TRUE(fixture.Take->ConfigureRecordedPlaybackCompensation(fixture.Reference, 0u, render.get()));

		std::vector<float> samples;
		for (auto block = 0u; block < 2u; ++block)
		{
			const auto start = block * fixture.BlockSize;
			instrument->BeginMidiBlock(start, fixture.BlockSize);
			if (!block)
				ASSERT_TRUE(instrument->TrySendMidiEvent(midi::MidiEvent::MakeNoteOn(
					fixture.MusicalSample + alignment - instrumentLatency, 0u, 60u, 100u), false));
			auto sink = std::make_shared<RecordedLatencyCaptureBus>(fixture.BlockSize);
			fixture.Take->ZeroPrepared(fixture.BlockSize, base::Audible::AUDIOSOURCE_LOOPS, render.get());
			fixture.Take->WriteBlock(sink, nullptr, 0, fixture.BlockSize, nullptr, render.get());
			fixture.Take->EndMultiPlay(fixture.BlockSize);
			samples.insert(samples.end(), sink->Sink->Samples.begin(), sink->Sink->Samples.end());
		}
		fixture.ExpectImpulses(samples, {fixture.MusicalSample + fixture.Reference}, 2.0f);
	}
}

TEST(RecordedPlaybackLatency, PureMidiTakeInstrumentSkipsUpstreamAndAdditiveAncestorLatency)
{
	RecordedChildLatencyFixture fixture(false);
	fixture.Install(fixture.Take,vst::RenderRole::Effect,5u);
	const auto instrument = fixture.Install(fixture.Take,vst::RenderRole::Instrument,11u,true);
	fixture.Install(fixture.Take,vst::RenderRole::Effect,13u);
	fixture.Install(fixture.Station,vst::RenderRole::Effect,17u);
	fixture.Install(fixture.Station,vst::RenderRole::Instrument,31u);
	fixture.Install(fixture.Station,vst::RenderRole::Effect,19u);
	fixture.Connect(fixture.Take,{instrument});
	ASSERT_TRUE(fixture.Take->GetLoops().empty());
	EXPECT_EQ(60u,fixture.Station->RecordedPlaybackLatencySamps());
	ASSERT_TRUE(fixture.Station->ConfigureRecordedPlaybackCompensation(fixture.Reference));
	const auto samples = fixture.Render();
	const auto output = fixture.MusicalSample + fixture.Reference;
	fixture.ExpectImpulses(samples,{output,output+fixture.LoopLength},1.0f);
	EXPECT_EQ(2u,instrument->AttackCount);
	EXPECT_EQ(fixture.MusicalSample + fixture.Reference - 60u,instrument->FirstAttackSample);
}

TEST(RecordedPlaybackLatency, ParallelTakeInstrumentsUseTheirOwnSuffixAndMeetAtDac)
{
	RecordedChildLatencyFixture fixture(false);
	fixture.Install(fixture.Take,vst::RenderRole::Effect,7u);
	const auto first = fixture.Install(fixture.Take,vst::RenderRole::Instrument,11u,true);
	const auto second = fixture.Install(fixture.Take,vst::RenderRole::Instrument,31u,true);
	fixture.Install(fixture.Take,vst::RenderRole::Effect,13u);
	fixture.Install(fixture.Station,vst::RenderRole::Effect,17u);
	fixture.Connect(fixture.Take,{first,second});
	EXPECT_EQ(61u,fixture.Station->RecordedPlaybackLatencySamps());
	ASSERT_TRUE(fixture.Station->ConfigureRecordedPlaybackCompensation(fixture.Reference));
	const auto samples = fixture.Render();
	const auto output = fixture.MusicalSample + fixture.Reference;
	fixture.ExpectImpulses(samples,{output,output+fixture.LoopLength},2.0f);
	EXPECT_EQ(2u,first->AttackCount);
	EXPECT_EQ(2u,second->AttackCount);
	EXPECT_EQ(fixture.MusicalSample + fixture.Reference - 41u,first->FirstAttackSample);
	EXPECT_EQ(fixture.MusicalSample + fixture.Reference - 61u,second->FirstAttackSample);
}

TEST(RecordedPlaybackLatency, LiveChildNotesKeepNaturalLatencyWhileRecordedNotesUseReference)
{
	RecordedChildLatencyFixture fixture(false);
	const auto instrument = fixture.Install(fixture.Take,vst::RenderRole::Instrument,11u,true);
	fixture.Install(fixture.Take,vst::RenderRole::Effect,13u);
	fixture.Install(fixture.Station,vst::RenderRole::Effect,17u);
	fixture.Connect(fixture.Take,{instrument});
	ASSERT_TRUE(fixture.Station->ConfigureRecordedPlaybackCompensation(fixture.Reference));
	ASSERT_TRUE(fixture.Station->TryEnqueueImmediateLiveMidi(midi::MidiEvent::MakeNoteOn(5u,0u,64u,100u)));
	ASSERT_TRUE(fixture.Station->TryEnqueueImmediateLiveMidi(midi::MidiEvent::MakeNoteOff(6u,0u,64u)));
	const auto samples = fixture.Render(2u);
	fixture.ExpectImpulses(samples,{5u+41u,fixture.MusicalSample+fixture.Reference},1.0f);
	EXPECT_EQ(2u,instrument->AttackCount);
	EXPECT_EQ(5u,instrument->FirstAttackSample);
	EXPECT_EQ(fixture.MusicalSample + fixture.Reference - 41u,instrument->LastAttackSample);
}


TEST(RecordedPlaybackLatency, DynamicInstrumentLatencyRefreshesReferenceAndDestinationPathAtEveryDepth)
{
	for (auto depth = 0u; depth < 3u; ++depth)
	{
		SCOPED_TRACE(depth);
		RecordedChildLatencyFixture fixture(true);
		fixture.Install(fixture.Loop,vst::RenderRole::Effect,5u);
		fixture.Install(fixture.Take,vst::RenderRole::Effect,7u);
		fixture.Install(fixture.Station,vst::RenderRole::Effect,11u);
		std::shared_ptr<RecordedLatencyImpulsePlugin> instrument;
		if (depth == 0u)
		{
			instrument = fixture.Install(fixture.Station,vst::RenderRole::Instrument,0u,true);
			fixture.Connect(fixture.Station,{instrument});
		}
		else if (depth == 1u)
		{
			instrument = fixture.Install(fixture.Take,vst::RenderRole::Instrument,0u,true);
			fixture.Connect(fixture.Take,{instrument});
		}
		else
		{
			instrument = fixture.Install(fixture.Loop,vst::RenderRole::Instrument,0u,true);
			fixture.Connect(fixture.Loop,{instrument});
		}
		EXPECT_EQ(23u,fixture.Station->RecordedPlaybackLatencySamps());
		instrument->QueueLatencyChange(100u);
		// The job-side plugin poll and rack refresh are the same path Scene uses.
		// No rack edit or forced structural publication may mask a stale path cache.
		fixture.Station->PollPlaybackPluginChanges();
		fixture.Station->RefreshRackLatency();
		const auto reference = 100u + (depth == 0u ? 0u : depth == 1u ? 11u : 18u);
		ASSERT_EQ(reference,fixture.Station->RecordedPlaybackLatencySamps());
		ASSERT_TRUE(fixture.Station->ConfigureRecordedPlaybackCompensation(reference));
		const auto samples = fixture.Render();
		const auto output = fixture.MusicalSample + reference;
		fixture.ExpectImpulses(samples,{output,output+fixture.LoopLength},2.0f);
		EXPECT_EQ(2u,instrument->AttackCount);
		EXPECT_EQ(fixture.MusicalSample,instrument->FirstAttackSample);
	}
}

TEST(RecordedPlaybackLatency, IsolatedSendsKeepTheRecordedReferenceBeforeParentEffects)
{
	class UnityReturn final : public test::InertVstPlugin
	{
	public:
		vst::RenderRole Role() const noexcept override { return vst::RenderRole::Effect; }
		unsigned HostedChannelCount() const noexcept override { return 2; }
	};
	for (bool leaf : {false, true})
	{
		RecordedChildLatencyFixture fixture(true);
		fixture.Install(fixture.Loop, vst::RenderRole::Effect, 11);
		const auto takeFx = fixture.Install(fixture.Take, vst::RenderRole::Effect, 17);
		const auto stationFx = fixture.Install(fixture.Station, vst::RenderRole::Effect, 19);
		fixture.Station->CommitChanges();
		ASSERT_TRUE(fixture.Station->ConfigureRecordedPlaybackCompensation(fixture.Reference));
		auto chain = std::make_shared<vst::VstChain>();
		chain->AddSlot(std::make_shared<UnityReturn>());
		audio::ProgramFx fx;
		constexpr auto frames = RecordedChildLatencyFixture::BlockSize;
		ASSERT_TRUE(fx.Publish(chain, 48000, frames));
		fx.Current()->Enabled = true;
		fx.Trim.Set(1.f);
		(leaf ? fixture.Loop->FxSend : fixture.Take->FxSend).Set(1.f);
		audio::DacRenderContext context{};
		context.Fx = &fx;
		std::vector<float> heard;
		for (unsigned block = 0; block < 8; ++block)
		{
			auto sink = std::make_shared<RecordedLatencyCaptureBus>(frames);
			std::array<float, 2 * frames> output{};
			ASSERT_TRUE(fx.Begin(2, frames, 48000, frames, block * frames));
			fixture.Station->Zero(frames, base::Audible::AUDIOSOURCE_LOOPS);
			fixture.Station->WriteBlock(sink, nullptr, 0, frames, block * frames, &context);
			fx.Finish(output.data(), {});
			fixture.Station->EndMultiPlay(frames);
			if (block >= 4)
				for (unsigned i = 0; i < frames; ++i)
				{
					heard.push_back(output[2 * i]);
					EXPECT_NEAR(output[2 * i], sink->Sink->Samples[i], 1e-5);
				}
		}
		const auto hit = fixture.MusicalSample + fixture.Reference;
		fixture.ExpectImpulses(heard, {hit, hit + fixture.LoopLength}, 1.f);
		EXPECT_EQ(takeFx->ProcessCalls, 8u);
		EXPECT_EQ(stationFx->ProcessCalls, 8u);
	}
}
