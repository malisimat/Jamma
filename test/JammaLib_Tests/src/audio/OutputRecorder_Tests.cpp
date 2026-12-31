#include "gtest/gtest.h"
#include "audio/OutputRecorder.h"
#include "engine/SessionControl.h"
#include "engine/Station.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <fstream>

using namespace std::chrono_literals;

namespace audio
{
	class OutputRecorderTestAccess
	{
	public:
		static auto Borrow(OutputRecorder& recorder) { return recorder._tap.borrow(); }
		static bool Empty(OutputRecorder& recorder)
		{
			auto session = Borrow(recorder);
			return session->Produced.load() == session->Consumed.load();
		}
	};
}

namespace io
{
	class FloatWaveWriterTestAccess
	{
	public:
		static void SetFrames(FloatWaveWriter& writer, std::uint64_t frames) { writer._frames = frames; }
		static auto Destination(FloatWaveWriter& writer) { return writer._filename; }
		static void ShortWrite(FloatWaveWriter& writer)
		{
			writer._operations.Write = [](void* file, const void* data, std::uint32_t bytes, std::uint32_t& written) {
				return FloatWaveWriter::Win32FileOperations.Write(file, data, bytes - 1, written);
			};
		}
		static void FailFlush(FloatWaveWriter& writer) { writer._operations.Flush = [](void*) { return false; }; }
		static void FailClose(FloatWaveWriter& writer)
		{
			writer._operations.Close = [](void* file) {
				FloatWaveWriter::Win32FileOperations.Close(file);
				return false;
			};
		}
	};
}

namespace engine
{
	class OutputRecordingLifecycleTestAccess
	{
	public:
		static void ObserveInactiveOutput(audio::AudioHost& host)
		{
			SessionControl control;
			control._audio = &host;
			control._PumpOutputRecording({});
		}
	};
}

class RecordingSinkProbe final : public io::OutputRecordingSink
{
public:
	struct Data
	{
		std::atomic<bool> StallOpen{false}, OpenEntered{false}, StallWrite{false}, WriteEntered{false};
		std::atomic<std::size_t> Written{0};
		std::vector<float> Samples;
		io::FloatWaveFormat Format{};
		bool WasPublished = false;
		bool Incomplete = false;
		bool FailWrite = false;
	};
	explicit RecordingSinkProbe(Data& data) : _data(data) {}
	io::OutputRecordingResult Open(io::FloatWaveFormat format) override
	{
		_data.Format = format;
		_data.OpenEntered.store(true);
		WaitForRelease(_data.StallOpen);
		return {};
	}
	bool Write(std::span<const float> samples) override
	{
		_data.WriteEntered.store(true);
		WaitForRelease(_data.StallWrite);
		if (_data.FailWrite) return false;
		_data.Samples.insert(_data.Samples.end(), samples.begin(), samples.end());
		_data.Written.store(_data.Samples.size());
		return true;
	}
	io::OutputRecordingResult Close(bool publish, bool incomplete, std::string error) override
	{
		_data.WasPublished = publish;
		_data.Incomplete = incomplete;
		return {{}, std::move(error)};
	}
private:
	static void WaitForRelease(const std::atomic<bool>& stall)
	{
		const auto deadline = std::chrono::steady_clock::now() + 8s;
		while (stall.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
	}
	Data& _data;
};

class OutputRecorderTest : public testing::Test
{
protected:
	using State = audio::OutputRecorder::State;
	template<class Test>
	bool PumpUntil(Test condition)
	{
		const auto limit = std::chrono::steady_clock::now() + 3s;
		do
		{
			recorder.Pump();
			if (condition()) return true;
			std::this_thread::sleep_for(1ms);
		} while (std::chrono::steady_clock::now() < limit);
		return false;
	}
	void Start(unsigned channels = 2)
	{
		recorder.Start({16, channels}, 4, [this] { return std::make_unique<RecordingSinkProbe>(data); });
	}
	RecordingSinkProbe::Data data;
	audio::OutputRecorder recorder;
};

TEST_F(OutputRecorderTest, VaryingMultichannelBlocksWrapAndNullOutputIsIgnored)
{
	Start(3);
	ASSERT_TRUE(PumpUntil([&] { return recorder.Current() == State::Recording; }));
	std::array<float, 27> samples{};
	for (std::size_t i = 0; i < samples.size(); ++i) samples[i] = static_cast<float>(i) - 12.5f;
	recorder.Capture(samples.data(), 5);
	ASSERT_TRUE(PumpUntil([&] { return audio::OutputRecorderTestAccess::Empty(recorder); }));
	recorder.Capture(nullptr, 100);
	recorder.Capture(samples.data() + 15, 4);
	recorder.Stop();
	recorder.Join();
	EXPECT_EQ(data.Samples, (std::vector<float>(samples.begin(), samples.end())));
	EXPECT_TRUE(data.WasPublished);
	EXPECT_FALSE(data.Incomplete);
}

TEST_F(OutputRecorderTest, AlignsAdcWithEarlierDacAcrossWrappedBatchesAndDrainsTail)
{
	recorder.Start({16, 2}, 4, [this] { return std::make_unique<RecordingSinkProbe>(data); }, {3, 3});
	ASSERT_TRUE(PumpUntil([&] { return recorder.Current() == State::Recording; }));
	const std::array<float, 18> output{1, 10, 2, 20, 3, 30, 4, 40, 5, 50, 6, 60, 7, 70, 8, 80, 9, 90};
	const std::array<float, 15> input{
		0.25f, 0.5f, 0.125f, 0.25f, 0.5f, 0.125f, 0.25f, 0.5f, 0.125f,
		0.25f, 0.5f, 0.125f, 0.25f, 0.5f, 0.125f};
	recorder.Capture(output.data(), 5, input.data());
	ASSERT_TRUE(PumpUntil([&] { return audio::OutputRecorderTestAccess::Empty(recorder); }));
	recorder.Capture(output.data() + 10, 4); // Null input must clear the wrapped cells.
	recorder.Join();
	EXPECT_EQ(data.Samples, (std::vector<float>{
		0.375f, 0.5f, 0.375f, 0.5f, 0.375f, 0.5f, 1.375f, 10.5f, 2.375f, 20.5f,
		3, 30, 4, 40, 5, 50, 6, 60, 7, 70, 8, 80, 9, 90}));
	EXPECT_TRUE(data.WasPublished);
}

TEST_F(OutputRecorderTest, ShortRecordingKeepsRoundTripDelayBeforeOutputTail)
{
	recorder.Start({16, 2}, 4, [this] { return std::make_unique<RecordingSinkProbe>(data); }, {1, 7});
	ASSERT_TRUE(PumpUntil([&] { return recorder.Current() == State::Recording; }));
	const std::array<float, 4> output{0.5f, 1.0f, -0.25f, -1.0f};
	const std::array<float, 2> input{0.25f, -0.125f};
	recorder.Capture(output.data(), 2, input.data());
	recorder.Join();
	EXPECT_EQ(data.Samples, (std::vector<float>{
		0.25f, 0, -0.125f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0.5f, 1, -0.25f, -1}));
}

TEST_F(OutputRecorderTest, StereoPerformanceCopiesOnlyProgramPairAcrossWrap)
{
	using Mode = audio::OutputRecordingMode;
	recorder.Start({16, 2}, 4, [this] { return std::make_unique<RecordingSinkProbe>(data); },
		{3, 3, Mode::StereoPerformance, 4});
	ASSERT_TRUE(PumpUntil([&] { return recorder.Current() == State::Recording; }));
	const std::array<float, 36> playback{
		1, 10, 100, 1000, 2, 20, 100, 1000, 3, 30, 100, 1000,
		4, 40, 100, 1000, 5, 50, 100, 1000, 6, 60, 100, 1000,
		7, 70, 100, 1000, 8, 80, 100, 1000, 9, 90, 100, 1000};
	const std::array<float, 15> rawInput{500, 600, 700};
	recorder.Capture(playback.data(), 5, rawInput.data(), 4);
	ASSERT_TRUE(PumpUntil([&] { return audio::OutputRecorderTestAccess::Empty(recorder); }));
	recorder.Capture(playback.data() + 20, 4, rawInput.data(), 4);
	recorder.Join();
	EXPECT_EQ(data.Format.Channels, 2u);
	EXPECT_EQ(data.Samples, (std::vector<float>{
		1, 10, 2, 20, 3, 30,
		4, 40, 5, 50, 6, 60, 7, 70, 8, 80, 9, 90}));
	EXPECT_TRUE(data.WasPublished);
	EXPECT_FALSE(data.Incomplete);
}

TEST_F(OutputRecorderTest, StereoPerformanceNeedsNoExtraAlignmentDelay)
{
	recorder.Start({16, 2}, 4, [this] { return std::make_unique<RecordingSinkProbe>(data); },
		{0, 3, audio::OutputRecordingMode::StereoPerformance});
	ASSERT_TRUE(PumpUntil([&] { return recorder.Current() == State::Recording; }));
	const std::array<float, 4> playback{0.5f, 1.0f, -0.25f, -1.0f};
	recorder.Capture(playback.data(), 2);
	recorder.Join();
	EXPECT_EQ(data.Samples, (std::vector<float>{0.5f, 1, -0.25f, -1}));
}

TEST_F(OutputRecorderTest, ChangeToLatchedOutputChannelsKeepsIncompletePrefix)
{
	Start(3);
	ASSERT_TRUE(PumpUntil([&] { return recorder.Current() == State::Recording; }));
	const std::array<float, 3> prefix{0.25f, -0.5f, 0.75f};
	recorder.Capture(prefix.data(), 1, nullptr, 3);
	const std::array<float, 2> differentDevice{0.5f, 1};
	recorder.Capture(differentDevice.data(), 1, nullptr, 2);
	recorder.Capture(prefix.data(), 1, nullptr, 3);
	recorder.Join();
	EXPECT_EQ(data.Samples, (std::vector<float>(prefix.begin(), prefix.end())));
	EXPECT_TRUE(data.WasPublished);
	EXPECT_TRUE(data.Incomplete);
	EXPECT_EQ(recorder.Result().Error, "Recording incomplete: device output channels changed");
}

TEST_F(OutputRecorderTest, StopDrainsTheAdmittedCopyAndClosesStaleBorrow)
{
	Start();
	ASSERT_TRUE(PumpUntil([&] { return recorder.Current() == State::Recording; }));
	auto stale = audio::OutputRecorderTestAccess::Borrow(recorder);
	ASSERT_TRUE(stale && stale->TryEnter());
	recorder.Stop();
	for (int i = 0; i < 10; ++i) recorder.Pump();
	EXPECT_EQ(recorder.Current(), State::Finishing);
	const std::array<float, 2> last{0.25f, -0.5f};
	stale->Copy(last.data(), 1);
	stale->Leave();
	EXPECT_FALSE(stale->TryEnter());
	ASSERT_TRUE(PumpUntil([&] { return recorder.Current() == State::Idle; }));
	EXPECT_EQ(data.Samples, (std::vector<float>{0.25f, -0.5f}));
	EXPECT_TRUE(data.WasPublished);

	Start();
	ASSERT_TRUE(PumpUntil([&] { return recorder.Current() == State::Recording; }));
	EXPECT_FALSE(stale->TryEnter());
	recorder.Capture(last.data(), 1);
	recorder.Join();
	EXPECT_EQ(data.Samples, (std::vector<float>{0.25f, -0.5f, 0.25f, -0.5f}));
}

TEST_F(OutputRecorderTest, StopReturnsWhileWriterStallsAndAdmittedOverflowKeepsPrefix)
{
	data.StallWrite.store(true);
	Start();
	ASSERT_TRUE(PumpUntil([&] { return recorder.Current() == State::Recording; }));
	const std::array<float, 16> prefix{0.25f, -0.5f};
	recorder.Capture(prefix.data(), 8);
	ASSERT_TRUE(PumpUntil([&] { return data.WriteEntered.load(); }));
	auto admitted = audio::OutputRecorderTestAccess::Borrow(recorder);
	ASSERT_TRUE(admitted && admitted->TryEnter());
	recorder.Stop();
	EXPECT_TRUE(data.StallWrite.load());
	EXPECT_EQ(recorder.Current(), State::Finishing);
	admitted->Copy(prefix.data(), 1);
	admitted->Leave();
	data.StallWrite.store(false);
	recorder.Join();
	EXPECT_EQ(data.Samples, (std::vector<float>(prefix.begin(), prefix.end())));
	EXPECT_TRUE(data.WasPublished);
	EXPECT_TRUE(data.Incomplete);
}

TEST_F(OutputRecorderTest, StopDuringOpenCancelsPublication)
{
	data.StallOpen.store(true);
	Start();
	ASSERT_TRUE(PumpUntil([&] { return data.OpenEntered.load(); }));
	recorder.Stop();
	EXPECT_EQ(recorder.Current(), State::Finishing);
	const std::array<float, 2> block{0.25f, -0.5f};
	recorder.Capture(block.data(), 1);
	data.StallOpen.store(false);
	recorder.Join();
	EXPECT_FALSE(data.WasPublished);
	EXPECT_TRUE(data.Samples.empty());
}

TEST_F(OutputRecorderTest, SinkWriteFailureClosesRecording)
{
	data.FailWrite = true;
	Start();
	ASSERT_TRUE(PumpUntil([&] { return recorder.Current() == State::Recording; }));
	const std::array<float, 2> block{0.25f, -0.5f};
	recorder.Capture(block.data(), 1);
	ASSERT_TRUE(PumpUntil([&] { return recorder.Current() == State::Idle; }));
	EXPECT_FALSE(data.WasPublished);
	EXPECT_EQ(recorder.Result().Error, "Cannot write recording samples");
	EXPECT_EQ(block[1], -0.5f);
}

TEST(OutputRecordingLifecycle, QuiescenceAndReplacementDoNotWaitForStalledWriter)
{
	RecordingSinkProbe::Data data;
	audio::AudioHost outgoing(io::UserConfig{});
	audio::AudioHost successor(io::UserConfig{});
	auto& recorder = outgoing.Recording();
	recorder.Start({48000, 2}, 64, [&] { return std::make_unique<RecordingSinkProbe>(data); });
	const auto wait = [](auto ready) {
		const auto deadline = std::chrono::steady_clock::now() + 3s;
		while (!ready() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
		return ready();
	};
	ASSERT_TRUE(wait([&] { recorder.Pump(); return recorder.Current() == audio::OutputRecorder::State::Recording; }));
	data.StallWrite.store(true);
	const std::array<float, 2> block{0.25f, -0.5f};
	recorder.Capture(block.data(), 1);
	ASSERT_TRUE(wait([&] { return data.WriteEntered.load(); }));
	audio::AudioHost::QuiescenceState state;
	std::string error;
	EXPECT_TRUE(outgoing.BeginQuiescence(state, error));
	EXPECT_EQ(recorder.Current(), audio::OutputRecorder::State::Finishing);
	outgoing.Close();
	EXPECT_TRUE(outgoing.CallbackAdmissionIsQuiescent());
	outgoing.SetOutputGain(0.f);
	successor.RestoreOutputGain(0.37f);
	outgoing.TransferOutputTo(successor);
	EXPECT_FLOAT_EQ(successor.OutputGain(), 0.37f);
	EXPECT_EQ(&recorder, &successor.Recording());
	EXPECT_EQ(outgoing.Recording().Current(), audio::OutputRecorder::State::Idle);
	EXPECT_EQ(successor.Recording().Current(), audio::OutputRecorder::State::Finishing);
	EXPECT_EQ(data.Written.load(), 0u);
	data.StallWrite.store(false);
	successor.Recording().Join();
	EXPECT_TRUE(data.WasPublished);
	EXPECT_EQ(data.Samples, (std::vector<float>{0.25f, -0.5f}));
}

TEST(OutputRecordingLifecycle, InactiveDeviceCancelsPendingOpenWithoutAnotherCallback)
{
	RecordingSinkProbe::Data data;
	audio::AudioHost host(io::UserConfig{});
	data.StallOpen.store(true);
	auto& recorder = host.Recording();
	recorder.Start({48000, 2}, 64, [&] { return std::make_unique<RecordingSinkProbe>(data); });
	engine::OutputRecordingLifecycleTestAccess::ObserveInactiveOutput(host);
	EXPECT_EQ(recorder.Current(), audio::OutputRecorder::State::Finishing);
	data.StallOpen.store(false);
	recorder.Join();
	EXPECT_FALSE(data.WasPublished);
	EXPECT_TRUE(data.Samples.empty());
}

class FloatWaveWriterTest : public testing::Test
{
protected:
	void SetUp() override
	{
		const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
		directory = std::filesystem::temp_directory_path() / (L"Jamma-Wave-\u97f3-" + std::to_wstring(suffix));
		ASSERT_TRUE(std::filesystem::create_directory(directory));
	}
	void TearDown() override
	{
		std::error_code ec;
		std::filesystem::remove_all(directory, ec);
		EXPECT_FALSE(ec);
	}
	static std::string Read(const std::filesystem::path& path)
	{
		std::ifstream file(path, std::ios::binary);
		return {std::istreambuf_iterator<char>(file), {}};
	}
	template<class T>
	static T At(const std::string& bytes, std::size_t offset)
	{
		T value{};
		std::memcpy(&value, bytes.data() + offset, sizeof(T));
		return value;
	}
	std::filesystem::path directory;
};

TEST_F(FloatWaveWriterTest, MultichannelFilePreservesExactFloatPayloadAndGeometry)
{
	io::FloatWaveWriter writer(directory);
	ASSERT_TRUE(writer.Open({48000, 3}).Error.empty());
	const std::array<float, 6> samples{-1.2f, 0.0f, 0.25f, 0.125f, -0.375f, 1.0f};
	ASSERT_TRUE(writer.Write(samples));
	const auto outcome = writer.Close(true, false, {});
	ASSERT_TRUE(outcome.Error.empty()) << outcome.Error;
	const auto bytes = Read(outcome.Path);
	ASSERT_EQ(bytes.size(), 116 + sizeof(samples));
	EXPECT_EQ(bytes.substr(0, 4), "RIFF");
	EXPECT_EQ(At<std::uint32_t>(bytes, 4), bytes.size() - 8);
	EXPECT_EQ(bytes.substr(12, 4), "JUNK");
	EXPECT_EQ(At<std::uint16_t>(bytes, 56), 0xfffeu);
	EXPECT_EQ(At<std::uint16_t>(bytes, 58), 3u);
	EXPECT_EQ(At<std::uint32_t>(bytes, 60), 48000u);
	EXPECT_EQ(At<std::uint32_t>(bytes, 76), 0u);
	EXPECT_EQ(At<std::uint32_t>(bytes, 104), 2u);
	EXPECT_EQ(At<std::uint32_t>(bytes, 112), sizeof(samples));
	EXPECT_EQ(std::memcmp(bytes.data() + 116, samples.data(), sizeof(samples)), 0);
}

TEST_F(FloatWaveWriterTest, AllDeviceRecordingUsesRawInputWhenEveryProgramPathIsSilent)
{
	constexpr auto fadeFrames = audio::LiveInputMonitor::FadeFrames;
	constexpr auto frames = fadeFrames + 2u;
	constexpr auto inputChannels = 3u;
	constexpr auto outputChannels = 4u;
	engine::Station station(engine::StationParams{},
		engine::Station::GetMixerParams({200, 200}, audio::MergeMixBehaviourParams{}));
	const std::array routes{audio::LiveInputRoute{&station, 0u, 0u},
		audio::LiveInputRoute{&station, 0u, 1u}, audio::LiveInputRoute{&station, 1u, 2u}};
	audio::LiveInputMonitor monitor;
	monitor.Prepare(outputChannels, frames);
	std::array<float, frames * inputChannels> input{};
	for (auto frame = 0u; frame < frames; ++frame)
	{
		input[frame * inputChannels] = 0.5f;
		input[frame * inputChannels + 1u] = 0.125f; // Auxiliary only.
		input[frame * inputChannels + 2u] = -0.25f; // No monitor at all.
	}

	audio::OutputRecorder recorder;
	recorder.Start({48000, outputChannels}, frames,
		[&] { return std::make_unique<io::FloatWaveWriter>(directory); }, {inputChannels, 0});
	const auto deadline = std::chrono::steady_clock::now() + 3s;
	while (recorder.Current() == audio::OutputRecorder::State::Starting && std::chrono::steady_clock::now() < deadline)
	{
		recorder.Pump();
		std::this_thread::sleep_for(1ms);
	}
	ASSERT_EQ(recorder.Current(), audio::OutputRecorder::State::Recording);

	const auto render = [&](float leftBusGain, const float* leftGains, float rightMasterGain, bool muted) {
		ASSERT_TRUE(monitor.BeginBlock(input.data(), inputChannels, frames, 1u, routes));
		ASSERT_TRUE(monitor.SelectStation(&station));
		const std::array left{0u}, right{1u}, aux{3u};
		ASSERT_TRUE(monitor.SelectBus(0u, 1u, left, 0.5f, muted));
		monitor.MixBus(leftGains, leftBusGain, 2u, 0u);
		monitor.MixBus(leftGains ? leftGains + 2u : nullptr, leftBusGain, frames - 2u, 2u);
		ASSERT_TRUE(monitor.SelectBus(1u, 1u, right, rightMasterGain, muted));
		monitor.MixBus(nullptr, 0.25f, frames, 0u);
		ASSERT_TRUE(monitor.SelectBus(2u, 1u, aux, 1.f, false));
		monitor.MixBus(nullptr, 1.f, frames, 0u);

		std::array<float, frames * outputChannels> output{};
		for (auto channel = 0u; channel < 2u; ++channel)
		{
			const auto* samples = monitor.OutputChannel(channel);
			ASSERT_NE(samples, nullptr);
			for (auto frame = 0u; frame < frames; ++frame)
				output[frame * outputChannels + channel] = samples[frame];
		}
		recorder.Capture(output.data(), frames, input.data(), outputChannels, monitor.ProgramInputs());
		monitor.EndBlock(output.data(), outputChannels, 2u);
		EXPECT_FLOAT_EQ(output.back(), 0.125f);
	};

	render(0.5f, nullptr, 0.f, false); // Fade in. The first frame has zero program gain.
	std::array<float, frames> leftGains{};
	leftGains.fill(0.5f);
	leftGains[2] = 0.f; // Other program path still carries the input across mix spans.
	render(0.f, leftGains.data(), 1.f, false);
	render(0.5f, nullptr, 0.f, true); // Fade out. The last two frames use raw input.
	render(0.f, nullptr, 0.f, false); // Both program paths silent for the whole block.
	recorder.Join();
	ASSERT_TRUE(recorder.Result().Error.empty()) << recorder.Result().Error;
	const auto bytes = Read(recorder.Result().Path);
	constexpr auto payload = 116u;
	ASSERT_EQ(bytes.size(), payload + 4u * frames * outputChannels * sizeof(float));
	for (auto frame = 0u; frame < frames; ++frame)
	{
		const auto fade = static_cast<float>((std::min)(frame, fadeFrames)) / fadeFrames;
		const std::array expectedLeft{frame == 0u ? 0.5f : 0.125f * fade,
			frame == 2u ? 0.f : 0.125f, frame < fadeFrames ? 0.125f * (1.f - fade) : 0.5f, 0.5f};
		for (auto block = 0u; block < expectedLeft.size(); ++block)
		{
			const auto offset = payload + (block * frames + frame) * outputChannels * sizeof(float);
			EXPECT_FLOAT_EQ(At<float>(bytes, offset), expectedLeft[block]) << block << ':' << frame;
			EXPECT_FLOAT_EQ(At<float>(bytes, offset + sizeof(float)), block == 1u ? 0.25f : 0.125f);
			EXPECT_FLOAT_EQ(At<float>(bytes, offset + 2u * sizeof(float)), -0.25f);
			EXPECT_FLOAT_EQ(At<float>(bytes, offset + 3u * sizeof(float)), 0.f);
		}
	}
}

TEST_F(FloatWaveWriterTest, RF64FinalizationReplacesReservedChunkAndUsesWideLengths)
{
	io::FloatWaveWriter writer(directory);
	ASSERT_TRUE(writer.Open({44100, 2}).Error.empty());
	constexpr std::uint64_t frames = 0x20000000;
	io::FloatWaveWriterTestAccess::SetFrames(writer, frames);
	const auto outcome = writer.Close(true, true, {});
	const auto bytes = Read(outcome.Path);
	ASSERT_EQ(bytes.size(), 94);
	EXPECT_EQ(bytes.substr(0, 4), "RF64");
	EXPECT_EQ(bytes.substr(12, 4), "ds64");
	EXPECT_EQ(At<std::uint32_t>(bytes, 4), UINT32_MAX);
	EXPECT_EQ(At<std::uint64_t>(bytes, 20), frames * 8 + 86);
	EXPECT_EQ(At<std::uint64_t>(bytes, 28), frames * 8);
	EXPECT_EQ(At<std::uint64_t>(bytes, 36), frames);
	EXPECT_EQ(At<std::uint32_t>(bytes, 82), UINT32_MAX);
	EXPECT_EQ(At<std::uint32_t>(bytes, 90), UINT32_MAX);
	EXPECT_TRUE(outcome.Path.filename().wstring().ends_with(L".incomplete.wav"));
}

TEST_F(FloatWaveWriterTest, OpenFailureAndNoReplacePublishReportActualArtifact)
{
	std::ofstream(directory / L"blocked").put('x');
	io::FloatWaveWriter unavailable(directory / L"blocked");
	const auto failed = unavailable.Open({48000, 2});
	EXPECT_FALSE(failed.Error.empty());
	EXPECT_TRUE(failed.Path.empty());
	io::FloatWaveWriter writer(directory);
	ASSERT_TRUE(writer.Open({48000, 2}).Error.empty());
	const auto final = io::FloatWaveWriterTestAccess::Destination(writer);
	std::ofstream(std::filesystem::path(final)).put('x');
	const auto outcome = writer.Close(true, false, {});
	EXPECT_FALSE(outcome.Error.empty());
	EXPECT_TRUE(outcome.Path.filename().wstring().ends_with(L".wav.part"));
	EXPECT_TRUE(std::filesystem::exists(outcome.Path));
	EXPECT_EQ(Read(final), "x");
}

TEST_F(FloatWaveWriterTest, ShortWriteFlushAndCloseFailuresLeaveTemporaryFiles)
{
	using Access = io::FloatWaveWriterTestAccess;
	io::FloatWaveWriter shortWriter(directory);
	ASSERT_TRUE(shortWriter.Open({48000, 2}).Error.empty());
	Access::ShortWrite(shortWriter);
	const std::array<float, 2> block{0.25f, -0.5f};
	EXPECT_FALSE(shortWriter.Write(block));
	const auto shortResult = shortWriter.Close(false, false, "Cannot write recording samples");
	EXPECT_EQ(shortResult.Error, "Cannot write recording samples");
	EXPECT_EQ(std::filesystem::file_size(shortResult.Path), 94u + sizeof(block) - 1u);
	EXPECT_FALSE(std::filesystem::exists(Access::Destination(shortWriter)));

	io::FloatWaveWriter flushWriter(directory);
	ASSERT_TRUE(flushWriter.Open({48000, 2}).Error.empty());
	Access::FailFlush(flushWriter);
	const auto flushResult = flushWriter.Close(true, false, {});
	EXPECT_EQ(flushResult.Error, "Cannot flush recording");
	EXPECT_TRUE(std::filesystem::exists(flushResult.Path));
	EXPECT_FALSE(std::filesystem::exists(Access::Destination(flushWriter)));

	io::FloatWaveWriter closeWriter(directory);
	ASSERT_TRUE(closeWriter.Open({48000, 2}).Error.empty());
	Access::FailClose(closeWriter);
	const auto closeResult = closeWriter.Close(true, false, {});
	EXPECT_EQ(closeResult.Error, "Cannot close recording");
	EXPECT_TRUE(std::filesystem::exists(closeResult.Path));
	EXPECT_FALSE(std::filesystem::exists(Access::Destination(closeWriter)));
}
