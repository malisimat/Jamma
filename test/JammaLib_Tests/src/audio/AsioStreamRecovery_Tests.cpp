#define __WINDOWS_ASIO__
#include "audio/AsioStream.h"
#include "audio/AudioHost.h"
#include "engine/ManualTriggerRouting.h"
#include "engine/SessionControl.h"
#include "engine/Station.h"
#include "gui/FxPanel.h"
#include "io/IoSessionExporter.h"
#include "utils/StringUtils.h"
#include "../vst/InertVstPlugin.h"
#include "rtaudio/include/asio.h"
#include "../../TestPaths.h"
#include <gtest/gtest.h>
#include <fstream>
#include <future>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace audio
{
	// Real owned adapter and upstream metadata, with no opened device/buffers.
	// Native stop and query effects are injected; constructors initialize Windows COM
	// but never enumerate/probe/open hardware. All fake state is test-owned.
	class AsioStreamTestAccess
	{
	public:
		struct Calls
		{
			unsigned int Starts = 0u, Stops = 0u, Closes = 0u, Errors = 0u, LatencyQueries = 0u;
			long Result = ASE_OK, QueryResult = ASE_OK, InputLatency = 0, OutputLatency = 0;
			std::function<void()> OnStart, OnStop;
		};
		class FakeBackend : public AsioStream::Backend
		{
		public:
			explicit FakeBackend(Calls& calls) : Backend(&StopDriver, &QueryLatencies), _calls(calls)
			{
				_current = &calls;
				stream_.state = STREAM_RUNNING;
				stream_.mode = DUPLEX;
				stream_.callbackInfo.errorCallback = reinterpret_cast<void*>(&OnError);
			}
			~FakeBackend() override { stream_.state = STREAM_CLOSED; _current = nullptr; }
			void closeStream() override { ++_calls.Closes; Backend::closeStream(); }
			void startStream() override
			{
				++_calls.Starts;
				if (_calls.OnStart) _calls.OnStart();
				if (FailStart) return;
				stream_.state = STREAM_RUNNING;
				if (NotifyOnStart) stopStream();
			}
			void PrepareStopped() { stream_.state = STREAM_STOPPED; }
			void DrainCompleted() { stream_.state = STREAM_STOPPING; }
			bool NotifyOnStart = false;
			bool FailStart = false;
		private:
			static long StopDriver()
			{
				++_current->Stops;
				if (_current->OnStop) _current->OnStop();
				return _current->Result;
			}
			static long QueryLatencies(long* input, long* output)
			{
				++_current->LatencyQueries;
				*input = _current->InputLatency;
				*output = _current->OutputLatency;
				return _current->QueryResult;
			}
			static void OnError(RtAudioError::Type, const std::string&) { ++_current->Errors; }
			static inline Calls* _current = nullptr;
			Calls& _calls;
		};
		static std::unique_ptr<AudioDevice> Device(std::unique_ptr<FakeBackend> backend,
			unsigned int sampleRate = 48000u, unsigned int blockSize = 128u, std::string name = "Primary ASIO device")
		{
			AudioStreamParams params{std::move(name), sampleRate, 2u, blockSize, 0u, 0u, 2u, 2u};
			params.StreamRevision = 99u;
			return std::make_unique<AudioDevice>(params, std::unique_ptr<AsioStream>(new AsioStream(std::move(backend))));
		}
		static void Install(AudioHost& host, std::unique_ptr<AudioDevice> device)
		{
			const auto params = device->GetAudioStreamParams();
			host._publishedStreamParams.store(std::make_shared<const AudioStreamParams>(params));
			host._preparedStreamParams = params;
			host._acceptedStream = true;
			host._callbackOutputChannels.store(params.NumOutputChannels, std::memory_order_release);
			host._audioDevice = std::move(device);
		}
		static void Heartbeat(AudioHost& host) { host._audioCallbackHeartbeat.fetch_add(1u); }
		static void PrepareCallback(AudioHost& host, const std::shared_ptr<utils::Timer>& clock)
		{
			const auto params = host.GetStreamParams();
			host._channelMixer = std::make_shared<ChannelMixer>(ChannelMixerParams{params.BufSize,
				ChannelMixer::DefaultBufferSize, params.NumInputChannels, params.NumOutputChannels});
			host.PrepareStream(params);
			host.SetTimingClock(clock);
			host._tickCallback = [clock](auto, unsigned int frames, const auto&, const auto&) {
				AudioHost::AdvanceBlock(clock.get(), frames);
			};
		}
		static bool WaitForBlockEdit(const AudioHost& host)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
			do {
				if (host._pendingBlockEdit.load(std::memory_order_acquire)) return true;
				std::this_thread::yield();
			} while (std::chrono::steady_clock::now() < deadline);
			return false;
		}
		static bool EnterCallback(AudioHost& host) { return host.TryEnterCallback(); }
		static void LeaveCallback(AudioHost& host) { host.LeaveCallback(); }
		static bool AdmissionClosed(const AudioHost& host)
		{
			return (host._callbackAdmission.load(std::memory_order_acquire) & AudioHost::_CallbackAdmissionClosed) != 0;
		}
		static void RenderCallback(AudioHost& host, float* output, unsigned int frames)
		{
			AudioHost::AudioCallback(output, nullptr, frames, 0.0, 0u, &host);
		}
		static bool StaleAuthorizedReopen(AudioHost& host)
		{
			auto expected = AudioHost::_CallbackAdmissionClosed;
			return host._callbackAdmission.compare_exchange_strong(expected, 0u);
		}
		static bool LifetimeUncertain(const AudioHost& host) { return host._backendLifetimeUncertain; }
		static engine::SessionControl::Presentation PausePresentation(engine::SessionControl& control, AudioHost& host)
		{
			control._UpdateWindowPresentation(host.GetStreamParams(), false);
			return control.TakePresentation();
		}
		static engine::SessionControl::Presentation RecordingPresentation(engine::SessionControl& control, AudioHost& host)
		{
			control._audio = &host;
			control._PumpOutputRecording(host.GetStreamParams());
			return control.TakePresentation();
		}
		static void Begin(engine::SessionControl& control, engine::SessionControl::Kind kind) { control.Begin(kind); }
		static bool HoldForLoad(engine::SessionControl& control, AudioHost& host, std::string& error)
		{
			control.Begin(engine::SessionControl::Load);
			control._writer = std::unique_lock(control._lifecycleMutex);
			return control.PauseAudio(host, error);
		}
		static void BeginSave(engine::SessionControl& control, AudioHost& host,
			const std::filesystem::path& directory, bool asDefault,
			engine::SessionControl::StationAccess access, const engine::SessionControl::Effects& effects)
		{
			control.Begin(engine::SessionControl::Save);
			control.NextIdentity();
			control._writer = std::unique_lock(control._lifecycleMutex);
			control._pendingSaveFolder = directory.wstring();
			control._pendingSaveAsDefault = asDefault;
			control._CaptureSession(host.GetStreamParams(), access, effects);
		}
		static bool WaitForPublication(engine::SessionControl& control)
		{
			return control._savePublication.valid() &&
				control._savePublication.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
		}
		static void ContinueLoadAfterSave(engine::SessionControl& control) { control._loadAfterSave = true; }
		static void Inventory(engine::SessionControl& control) { control._deviceInventory.Devices = {{0u, "Primary ASIO device", true}}; }
	};
}

using Access = audio::AsioStreamTestAccess;

TEST(AsioStreamRecovery, LiveEditAdoptsBeforeRenderAndOwnerCommitDoesNotInterruptTransport)
{
	Access::Calls calls;
	audio::AudioHost host(io::UserConfig{});
	Access::Install(host, Access::Device(std::make_unique<Access::FakeBackend>(calls), 48000u, 4096u));
	auto clock = std::make_shared<utils::Timer>();
	Access::PrepareCallback(host, clock);
	const auto previous = host.GetStationsSnapshot();
	auto next = std::make_shared<audio::StationInventory>();
	next->TopologyRevision = 1u;
	std::promise<void> commitStarted, finishCommit;
	auto started = commitStarted.get_future();
	auto finish = finishCommit.get_future();
	bool adopted = false;
	auto edit = std::async(std::launch::async, [&] {
		return host.EditBetweenBlocks(next, [] { return true; }, [&] { adopted = true; }, [&] {
			commitStarted.set_value();
			finish.wait();
		});
	});

	EXPECT_TRUE(Access::WaitForBlockEdit(host));
	constexpr unsigned int frames = 32;
	float output[frames * 2u]{};
	Access::RenderCallback(host, output, frames);
	EXPECT_TRUE(adopted);
	const auto commitStatus = started.wait_for(std::chrono::seconds(1));
	EXPECT_EQ(commitStatus, std::future_status::ready);
	if (commitStatus == std::future_status::ready)
	{
		EXPECT_EQ(host.BorrowStationsSnapshot().get(), next.get());
		EXPECT_EQ(host.GetStationsSnapshot(), previous);
		Access::RenderCallback(host, output, frames);
		EXPECT_EQ(host.GetAudioSampleCounter(), frames * 2u);
		EXPECT_EQ(clock->SceneSamplePos(), frames * 2u);
	}
	finishCommit.set_value();
	EXPECT_TRUE(edit.get());
	EXPECT_EQ(host.GetStationsSnapshot().get(), next.get());
}

TEST(AsioStreamRecovery, LiveEditTimeoutAndCallbackRejectionPreservePublication)
{
	Access::Calls calls;
	audio::AudioHost host(io::UserConfig{});
	Access::Install(host, Access::Device(std::make_unique<Access::FakeBackend>(calls), 48000u, 4096u));
	Access::PrepareCallback(host, std::make_shared<utils::Timer>());
	const auto previous = host.GetStationsSnapshot();
	auto next = std::make_shared<const audio::StationInventory>();
	std::weak_ptr<const audio::StationInventory> abandoned = next;
	const auto unexpected = [] { ADD_FAILURE() << "Rejected edit must not adopt or commit"; };
	EXPECT_FALSE(host.EditBetweenBlocks(next, [] { return true; }, unexpected, unexpected));
	bool validated = false;
	auto edit = std::async(std::launch::async, [&] {
		return host.EditBetweenBlocks(next, [&] { validated = true; return false; }, unexpected, unexpected);
	});
	EXPECT_TRUE(Access::WaitForBlockEdit(host));
	constexpr unsigned int frames = 32;
	float output[frames * 2u]{};
	Access::RenderCallback(host, output, frames);
	EXPECT_FALSE(edit.get());
	EXPECT_TRUE(validated);
	next.reset();
	EXPECT_TRUE(abandoned.expired());
	EXPECT_EQ(host.GetStationsSnapshot(), previous);
	EXPECT_EQ(host.GetAudioSampleCounter(), frames);
}

TEST(AsioStreamRecovery, AdoptedSnapshotSurvivesOwnerExceptionAndReclaimsAfterReplacement)
{
	Access::Calls calls;
	audio::AudioHost host(io::UserConfig{});
	Access::Install(host, Access::Device(std::make_unique<Access::FakeBackend>(calls), 48000u, 4096u));
	Access::PrepareCallback(host, std::make_shared<utils::Timer>());
	auto next = std::make_shared<const audio::StationInventory>();
	std::weak_ptr<const audio::StationInventory> retained = next;
	auto edit = std::async(std::launch::async, [&] {
		return host.EditBetweenBlocks(std::move(next), [] { return true; }, [] {},
			[] { throw std::runtime_error("Injected handoff failure"); });
	});
	EXPECT_TRUE(Access::WaitForBlockEdit(host));
	float output[64]{};
	Access::RenderCallback(host, output, 32u);
	EXPECT_THROW(edit.get(), std::runtime_error);
	EXPECT_FALSE(retained.expired());
	EXPECT_EQ(host.BorrowStationsSnapshot().get(), retained.lock().get());

	host.SetStations({});
	Access::RenderCallback(host, output, 32u);
	host.CollectRetiredSnapshots();
	EXPECT_TRUE(retained.expired());
}

TEST(AsioStreamRecovery, FreshSignedReportDistinguishesZeroFromInvalidAndFailedValues)
{
	Access::Calls calls;
	auto device = Access::Device(std::make_unique<Access::FakeBackend>(calls));
	calls.OutputLatency = -1;
	auto report = device->ObserveLatencies(4u);
	EXPECT_EQ(report.LatencyReport.Status, ASE_OK);
	EXPECT_EQ(report.LatencyReport.InputSamples, 0u);
	EXPECT_EQ(report.LatencyReport.RawOutputSamples, -1);
	EXPECT_FALSE(report.LatencyReport.OutputSamples);
	calls.InputLatency = 333;
	calls.OutputLatency = 777;
	calls.QueryResult = ASE_HWMalfunction;
	report = device->ObserveLatencies(4u);
	EXPECT_EQ(report.LatencyReport.Status, ASE_HWMalfunction);
	EXPECT_EQ(report.LatencyReport.RawInputSamples, 333);
	EXPECT_FALSE(report.LatencyReport.InputSamples);
	EXPECT_FALSE(report.LatencyReport.OutputSamples);
	EXPECT_EQ(calls.LatencyQueries, 2u);
	device.reset();

	Access::Calls secondCalls;
	secondCalls.InputLatency = 637;
	secondCalls.OutputLatency = 93;
	auto second = Access::Device(std::make_unique<Access::FakeBackend>(secondCalls), 44100u, 256u, "Secondary ASIO device");
	auto observed = second->ObserveLatencies(5u);
	io::UserConfig::AudioSettings settings;
	settings.ManualOutputLatency = 654;
	std::string error;
	ASSERT_TRUE(audio::AudioDevice::ResolveLatencies(observed, settings, error));
	EXPECT_EQ(observed.Name, "Secondary ASIO device");
	EXPECT_EQ(observed.SampleRate, 44100u);
	EXPECT_EQ(observed.BufSize, 256u);
	EXPECT_EQ(observed.InputLatency, 637u);
	EXPECT_EQ(observed.OutputLatency, 654u);
	EXPECT_EQ(secondCalls.LatencyQueries, 1u);
}

TEST(AsioStreamRecovery, ResolvedLatencyHonorsInactiveDirectionsAndBoundedHistory)
{
	Access::Calls calls;
	auto device = Access::Device(std::make_unique<Access::FakeBackend>(calls));
	calls.InputLatency = 432;
	calls.OutputLatency = 654;
	auto params = device->ObserveLatencies(1u);
	io::UserConfig::AudioSettings config;
	config.ManualInputLatency = 321;
	std::string error;
	ASSERT_TRUE(audio::AudioDevice::ResolveLatencies(params, config, error));
	EXPECT_EQ(params.InputLatency, 321u);
	EXPECT_EQ(params.OutputLatency, 654u);

	params.NumInputChannels = 0u;
	ASSERT_TRUE(audio::AudioDevice::ResolveLatencies(params, config, error));
	EXPECT_EQ(params.InputLatency, 0u);
	EXPECT_EQ(params.InputLatencySource, audio::LatencySource::Inactive);
	EXPECT_EQ(config.ManualInputLatency, 321);

	params.NumInputChannels = 2u;
	config.ManualInputLatency = -1;
	EXPECT_FALSE(audio::AudioDevice::ResolveLatencies(params, config, error));
	config.ManualInputLatency = 200000;
	EXPECT_FALSE(audio::AudioDevice::ResolveLatencies(params, config, error));
}

TEST(AsioStreamRecovery, LatencyEditUsesManualOrFreshAutoWithoutStoppingTheStream)
{
	Access::Calls calls;
	io::UserConfig config;
	config.Audio.Name = "Primary ASIO device";
	config.Audio.SampleRate = 48000u;
	config.Audio.BufSize = 128u;
	config.Audio.NumBuffers = 2u;
	config.Audio.NumChannelsIn = config.Audio.NumChannelsOut = 2u;
	audio::AudioHost host(config);
	Access::Install(host, Access::Device(std::make_unique<Access::FakeBackend>(calls)));
	auto requested = config.Audio;
	requested.ManualInputLatency = 321;
	requested.ManualOutputLatency = 0;
	calls.QueryResult = ASE_HWMalfunction;
	std::string error;
	ASSERT_EQ(host.ApplyLatencySettings(requested, 1u, error), audio::AudioHost::LatencyChange::Applied) << error;
	const auto manual = host.GetStreamParams();
	EXPECT_EQ(manual.InputLatency, 321u);
	EXPECT_EQ(manual.OutputLatency, 0u);
	EXPECT_EQ(manual.InputLatencySource, audio::LatencySource::Manual);
	EXPECT_EQ(manual.OutputLatencySource, audio::LatencySource::Manual);

	requested.ManualInputLatency.reset();
	ASSERT_EQ(host.ApplyLatencySettings(requested, 2u, error), audio::AudioHost::LatencyChange::Failed);
	EXPECT_EQ(host.GetUserConfig().Audio.ManualInputLatency, 321);
	EXPECT_EQ(host.GetStreamParams().InputLatency, 321u);

	calls.QueryResult = ASE_OK;
	calls.InputLatency = 713;
	calls.OutputLatency = 902;
	ASSERT_EQ(host.ApplyLatencySettings(requested, 3u, error), audio::AudioHost::LatencyChange::Applied) << error;
	const auto mixed = host.GetStreamParams();
	EXPECT_EQ(mixed.SettingsRevision, 3u);
	EXPECT_EQ(mixed.StreamRevision, manual.StreamRevision);
	EXPECT_GT(mixed.LatencyRevision, manual.LatencyRevision);
	EXPECT_EQ(mixed.InputLatency, 713u);
	EXPECT_EQ(mixed.OutputLatency, 0u);
	EXPECT_EQ(mixed.InputLatencySource, audio::LatencySource::Device);
	EXPECT_EQ(mixed.LatencyReport.OutputSamples, 902u);
	EXPECT_EQ(mixed.OutputLatencySource, audio::LatencySource::Manual);
	EXPECT_EQ(calls.LatencyQueries, 4u);
	EXPECT_EQ(calls.Stops, 0u);
	EXPECT_EQ(calls.Closes, 0u);
	EXPECT_TRUE(host.GetDevice()->IsRunning());
}

TEST(AsioStreamRecovery, UnavailableAutoStopsAdmissionAndClearsActiveStream)
{
	Access::Calls calls;
	audio::AudioHost host(io::UserConfig{});
	Access::Install(host, Access::Device(std::make_unique<Access::FakeBackend>(calls)));
	auto requested = host.GetUserConfig().Audio;
	requested.ManualOutputLatency = 810;
	calls.QueryResult = ASE_HWMalfunction;
	std::string error;
	EXPECT_EQ(host.ApplyLatencySettings(requested, 1u, error), audio::AudioHost::LatencyChange::Failed);
	EXPECT_EQ(calls.LatencyQueries, 2u);
	EXPECT_EQ(calls.Stops, 1u);
	EXPECT_EQ(calls.Closes, 0u);
	EXPECT_EQ(host.GetStreamParams().SampleRate, 0u);
	EXPECT_FALSE(host.ReopenCallbackAdmission());
	EXPECT_FALSE(host.GetUserConfig().Audio.ManualOutputLatency);
}

TEST(OutputRecordingLifecycle, FailedSavePauseDisablesRecordingUntilCallbackRecovery)
{
	Access::Calls calls;
	audio::AudioHost host(io::UserConfig{});
	engine::SessionControl control;
	Access::Install(host, Access::Device(std::make_unique<Access::FakeBackend>(calls)));

	// Job-side source recovery can close admission briefly with an active backend.
	host.CloseCallbackAdmission();
	EXPECT_TRUE(Access::RecordingPresentation(control, host).RecordingEnabled);
	ASSERT_TRUE(host.ReopenCallbackAdmission());

	host.Recording().Start({48000u, 2u}, 128u, []() -> std::unique_ptr<io::OutputRecordingSink> {
		throw std::runtime_error("No recording sink in this fixture");
	});
	ASSERT_EQ(host.Recording().Current(), audio::OutputRecorder::State::Starting);
	auto requested = host.GetUserConfig().Audio;
	requested.ManualOutputLatency = 810;
	std::string latencyError;
	EXPECT_EQ(host.ApplyLatencySettings(requested, 1u, latencyError), audio::AudioHost::LatencyChange::Deferred);
	EXPECT_EQ(calls.LatencyQueries, 0u);
	EXPECT_EQ(calls.Stops, 0u);
	EXPECT_EQ(host.Recording().Current(), audio::OutputRecorder::State::Starting);
	host.Recording().Join();

	Access::Begin(control, engine::SessionControl::Save);
	calls.Result = ASE_HWMalfunction;
	audio::AudioHost::QuiescenceState state;
	std::string error;
	EXPECT_FALSE(host.BeginQuiescence(state, error));
	EXPECT_TRUE(host.GetDevice()->IsRunning());
	EXPECT_FALSE(host.ReopenCallbackAdmission());
	Access::Begin(control, engine::SessionControl::None);

	const auto recording = Access::RecordingPresentation(control, host);
	EXPECT_FALSE(recording.RecordingEnabled);
	EXPECT_FALSE(recording.RecordingCanStop);
	EXPECT_EQ(host.Recording().Current(), audio::OutputRecorder::State::Idle);

	calls.Result = ASE_OK;
}

TEST(AsioStreamRecovery, NormalPauseAndCloseNeedNoDrainCallbacksOrDuplicateStop)
{
	Access::Calls calls;
	auto device = Access::Device(std::make_unique<Access::FakeBackend>(calls));
	EXPECT_TRUE(device->Pause()); // No audio callbacks exist to drain.
	EXPECT_EQ(calls.Stops, 1u);
	EXPECT_FALSE(device->IsRunning());
	EXPECT_TRUE(device->TryStop());
	EXPECT_EQ(calls.Stops, 1u);
	EXPECT_FALSE(device->IsOpen());
}

TEST(AsioStreamRecovery, FailedNativeStopStaysActiveWithoutRecursiveAbortOrDisposal)
{
	Access::Calls calls;
	auto backend = std::make_unique<Access::FakeBackend>(calls);
	auto* fake = backend.get();
	auto device = Access::Device(std::move(backend));
	calls.Result = ASE_HWMalfunction;
	EXPECT_FALSE(device->TryStop());
	EXPECT_EQ(calls.Stops, 1u);
	EXPECT_EQ(calls.Errors, 1u);
	EXPECT_EQ(calls.Closes, 0u);
	EXPECT_TRUE(device->IsRunning());
	fake->DrainCompleted();
	fake->closeStream(); // Exercise the owned close guard for upstream STOPPING.
	EXPECT_TRUE(device->IsOpen());
	EXPECT_TRUE(device->IsRunning());
	EXPECT_EQ(calls.Stops, 2u);
	EXPECT_EQ(calls.Errors, 2u);
	calls.Result = ASE_OK;
	EXPECT_TRUE(device->TryStop());
	EXPECT_FALSE(device->IsOpen());
}

TEST(AsioStreamRecovery, DriverThreadStopOnlyPublishesAndWindowStopIsConfirmedBeforeClose)
{
	Access::Calls calls;
	auto backend = std::make_unique<Access::FakeBackend>(calls);
	auto* fake = backend.get();
	auto device = Access::Device(std::move(backend));
	std::thread driver([fake] { fake->stopStream(); });
	driver.join();
	EXPECT_TRUE(device->ResetRequested());
	EXPECT_TRUE(device->IsRunning());
	EXPECT_EQ(calls.Stops, 0u);
	EXPECT_EQ(calls.Errors, 0u);
	EXPECT_TRUE(device->TryStop());
	EXPECT_EQ(calls.Stops, 1u);
	EXPECT_FALSE(device->IsOpen());
}

TEST(AsioStreamRecovery, SynchronousOwnerThreadDriverNotificationAlsoOnlyPublishes)
{
	Access::Calls calls;
	auto backend = std::make_unique<Access::FakeBackend>(calls);
	auto* fake = backend.get();
	auto device = Access::Device(std::move(backend));
	RtApi* notificationTarget = fake;
	notificationTarget->stopStream(); // Upstream sampleRateChanged virtual dispatch.
	EXPECT_TRUE(device->ResetRequested());
	EXPECT_TRUE(device->IsRunning());
	EXPECT_EQ(calls.Stops, 0u);
	EXPECT_TRUE(device->TryStop());
	EXPECT_EQ(calls.Stops, 1u);
}

TEST(AsioStreamRecovery, FirstStartClearsPreparedNotificationButPreservesStartAndResumeNotifications)
{
	for (const bool notifyDuringStart : {false, true})
	{
		SCOPED_TRACE(notifyDuringStart);
		Access::Calls calls;
		auto backend = std::make_unique<Access::FakeBackend>(calls);
		auto* fake = backend.get();
		fake->PrepareStopped();
		fake->NotifyOnStart = notifyDuringStart;
		auto device = Access::Device(std::move(backend));
		fake->stopStream(); // Notification during buffer preparation.
		ASSERT_TRUE(device->ResetRequested());
		EXPECT_TRUE(device->Start());
		EXPECT_EQ(device->ResetRequested(), notifyDuringStart);
		EXPECT_TRUE(device->Pause());
		fake->stopStream(); // A later reset must survive Resume.
		EXPECT_TRUE(device->Resume());
		EXPECT_TRUE(device->ResetRequested());
		EXPECT_EQ(calls.Stops, 1u);
	}
}

TEST(AsioStreamRecovery, ChangeHintNeedsStalledHeartbeatAndIgnoresHealthyOrGatedCallbacks)
{
	Access::Calls calls;
	audio::AudioHost host(io::UserConfig{});
	Access::Install(host, Access::Device(std::make_unique<Access::FakeBackend>(calls)));
	const auto now = std::chrono::steady_clock::now();
	EXPECT_FALSE(host.ObserveBackendReset(true, now));
	Access::Heartbeat(host);
	EXPECT_FALSE(host.ObserveBackendReset(false, now + std::chrono::milliseconds(400)));
	Access::Heartbeat(host);
	EXPECT_FALSE(host.ObserveBackendReset(false, now + std::chrono::milliseconds(800)));
	Access::Heartbeat(host);
	EXPECT_FALSE(host.ObserveBackendReset(false, now + std::chrono::seconds(3)));
	EXPECT_FALSE(host.ObserveBackendReset(false, now + std::chrono::seconds(4))); // Hint expired.
	EXPECT_FALSE(host.ObserveBackendReset(true, now + std::chrono::seconds(5)));
	host.CloseCallbackAdmission();
	EXPECT_FALSE(host.ObserveBackendReset(false, now + std::chrono::milliseconds(5600)));
	ASSERT_TRUE(host.ReopenCallbackAdmission());
	EXPECT_FALSE(host.ObserveBackendReset(true, now + std::chrono::milliseconds(5700)));
	EXPECT_TRUE(host.ObserveBackendReset(true, now + std::chrono::milliseconds(6200))); // Repeated hint cannot postpone a real stall.
	EXPECT_EQ(calls.Stops, 0u); // Stall is observation, never a teardown barrier.
	std::string error;
	EXPECT_TRUE(host.SuspendResetStream(error));
	EXPECT_FALSE(host.HasOpenStream());
}

TEST(AsioStreamRecovery, FailedResetStopRetainsBackendAndClearsPublishedAvailability)
{
	Access::Calls calls;
	audio::AudioHost host(io::UserConfig{});
	auto backend = std::make_unique<Access::FakeBackend>(calls);
	auto* fake = backend.get();
	Access::Install(host, Access::Device(std::move(backend)));
	std::thread driver([fake] { fake->stopStream(); });
	driver.join();
	ASSERT_TRUE(host.ObserveBackendReset());
	calls.Result = ASE_HWMalfunction;
	std::string error;
	EXPECT_FALSE(host.SuspendResetStream(error));
	EXPECT_FALSE(error.empty());
	EXPECT_EQ(calls.Stops, 1u);
	EXPECT_EQ(calls.Closes, 0u);
	EXPECT_TRUE(host.HasOpenStream());
	EXPECT_EQ(host.GetStreamParams().SampleRate, 0u);
	EXPECT_TRUE(Access::LifetimeUncertain(host));
	EXPECT_FALSE(host.ReopenCallbackAdmission());
	calls.Result = ASE_OK; // Test-owned cleanup after a newly confirmed barrier.
	EXPECT_TRUE(host.SuspendResetStream(error));
	EXPECT_FALSE(host.HasOpenStream());
}

TEST(AsioStreamRecovery, LowRateLargeBlocksGetAtLeastThreeBlockIntervalsBeforeStall)
{
	Access::Calls calls;
	audio::AudioHost host(io::UserConfig{});
	Access::Install(host, Access::Device(std::make_unique<Access::FakeBackend>(calls), 4000u, 4096u));
	const auto now = std::chrono::steady_clock::now();
	EXPECT_FALSE(host.ObserveBackendReset(true, now));
	EXPECT_FALSE(host.ObserveBackendReset(false, now + std::chrono::seconds(2)));
	EXPECT_FALSE(host.ObserveBackendReset(false, now + std::chrono::milliseconds(3071)));
	EXPECT_TRUE(host.ObserveBackendReset(false, now + std::chrono::milliseconds(3072)));
	std::string error;
	EXPECT_TRUE(host.SuspendResetStream(error));
}

TEST(AsioStreamRecovery, WindowLossWaitsForInputJobBoundaryPreservesPreferencesAndCanRecover)
{
	for (const bool rigEditPending : {false, true})
	{
	SCOPED_TRACE(rigEditPending);
	Access::Calls calls;
	io::UserConfig config{};
	config.Audio.Name = "Saved preferred device";
	config.Audio.BufSize = 128u;
	config.Audio.NumBuffers = 2u;
	config.Audio.NumChannelsIn = config.Audio.NumChannelsOut = 2u;
	audio::AudioHost host(config);
	engine::SessionControl control;
	io::IoInputSubsystem input(config, io::LoggingConfig{});
	engine::RigCoordinator rig;
	std::mutex sceneMutex;
	const std::vector<std::shared_ptr<engine::Station>> stations;
	io::RigFile rigFile;
	rigFile.Name = "test";
	rigFile.User = config;
	ASSERT_TRUE(rig.BuildInitial(rigFile, {}, stations, 2u, {}, {}, {}));
	input.PublishRigInputDispatch(rig.Accepted());
	ASSERT_TRUE(input.OpenRigTriggerInput(rig.Accepted()->Revision));
	control.Bind(host, input, rig, config, 1u);
	control.InitializeCandidates(config.Audio, {});
	if (rigEditPending) ASSERT_EQ(rig.SubmitCandidate(rigFile), engine::RigCoordinator::EditResult::Pending);
	Access::Inventory(control);
	auto backend = std::make_unique<Access::FakeBackend>(calls);
	auto* fake = backend.get();
	Access::Install(host, Access::Device(std::move(backend)));
	unsigned int publications = 0u;
	engine::SessionControl::Effects effects;
	effects.CheckEligibility = [] { return engine::SessionControl::Eligibility{true, false, false}; };
	effects.ApplyRuntimeAvailabilityLocked = [&publications](const auto& availability) {
		++publications; EXPECT_EQ(availability.Inputs, 0u); EXPECT_TRUE(availability.ApplyWhileQuiescent);
	};
	std::thread driver([fake] { fake->stopStream(); });
	driver.join();
	ASSERT_TRUE(Access::EnterCallback(host));
	control.PumpOnWindow({sceneMutex, stations}, effects, false);
	EXPECT_EQ(calls.Stops, 0u);
	EXPECT_TRUE(control.AdmissionPending());
	input.AcknowledgeRigTriggerInputCloseFromJob();
	control.PumpOnWindow({sceneMutex, stations}, effects, false);
	EXPECT_EQ(calls.Stops, 0u);
	EXPECT_TRUE(control.AdmissionPending());
	EXPECT_FALSE(control.HoldsWriter()); // Waiting for a reader returns to the UI.
	Access::LeaveCallback(host);
	EXPECT_TRUE(Access::StaleAuthorizedReopen(host)); // Job had read permission before reset publication.
	control.PumpOnWindow({sceneMutex, stations}, effects, false);
	EXPECT_EQ(calls.Stops, 1u);
	EXPECT_EQ(publications, rigEditPending ? 0u : 1u);
	if (rigEditPending)
	{
		// Source loss and driver close must not wait for a staged edit that itself
		// needs the missing callback. Runtime publication waits for its own boundary.
		ASSERT_TRUE(rig.Staged());
		rig.CompleteTransition(rig.Staged()->Revision, false, {});
		control.PumpOnWindow({sceneMutex, stations}, effects, false);
		EXPECT_EQ(publications, 0u);
		input.AcknowledgeRigTriggerInputCloseFromJob();
		control.PumpOnWindow({sceneMutex, stations}, effects, false);
		EXPECT_EQ(publications, 1u);
	}
	EXPECT_FALSE(host.HasOpenStream());
	EXPECT_EQ(host.GetStreamParams().NumInputChannels, 0u);
	EXPECT_EQ(control.Current(), engine::SessionControl::None);
	EXPECT_FALSE(control.HoldsWriter());
	EXPECT_FALSE(control.DeviceInventory().Devices.front().Probed);
	EXPECT_NE(control.TakePresentation().DeviceStatus.find("unavailable"), std::string::npos);
	EXPECT_EQ(config.Audio.Name, "Saved preferred device");
	audio::AudioHost::QuiescenceState state;
	std::string error;
	EXPECT_TRUE(host.BeginQuiescence(state, error)); // Manual Rescan is no longer blocked by reset.
	EXPECT_FALSE(state.WasRunning);
	control.PumpOnWindow({sceneMutex, stations}, effects, false);
	EXPECT_EQ(calls.Stops, 1u); // No periodic recovery or discovery.
	}
}

TEST(AsioStreamRecovery, PausedStreamAppliesManualCutoverAndCancelsControlWithoutCallback)
{
	using namespace engine;
	Access::Calls calls;
	io::UserConfig config{};
	config.Audio.Name = "Primary ASIO device";
	config.Audio.BufSize = 128u;
	config.Audio.NumBuffers = 2u;
	config.Audio.NumChannelsIn = config.Audio.NumChannelsOut = 2u;
	audio::AudioHost host(config);
	SessionControl control;
	io::IoInputSubsystem input(config, io::LoggingConfig{});
	RigCoordinator rig;
	const std::vector<std::shared_ptr<Station>> stations;
	std::mutex sceneMutex;
	io::RigFile rigFile;
	rigFile.Name = "paused Manual controls";
	rigFile.User = config;
	auto& configured = rigFile.Triggers.emplace_back();
	configured.Id = "target";
	configured.Name = "Target";
	const std::string keyboard = "keyboard";
	configured.ControlBindings.Ditch.push_back({io::RigFile::BindingSource::Keyboard,
		keyboard, {113u, 1u}, {113u, 0u}});
	ASSERT_TRUE(rig.BuildInitial(rigFile, {}, stations, 2u, {}, {}, {}));
	const auto accepted = rig.Accepted();
	ASSERT_TRUE(accepted && accepted->Triggers.size() == 1u);
	const auto trigger = accepted->Triggers.front().Instance;
	ASSERT_TRUE(trigger);
	ManualTriggerRouting routing;
	routing.PublishRig(accepted);
	control.Bind(host, input, rig, config, 1u);
	host.PublishPendingRigSnapshot(accepted);
	Access::Install(host, Access::Device(std::make_unique<Access::FakeBackend>(calls)));
	SessionControl::Effects effects;
	effects.CheckEligibility = [] { return SessionControl::Eligibility{}; };
	const auto recover = [&] {
		std::scoped_lock lock(control.LifecycleMutex(), sceneMutex);
		control.RecoverSourcesLocked({sceneMutex, stations}, false, false);
		routing.Pump({});
	};

	Access::Heartbeat(host);
	control.ToggleAudioPause({sceneMutex, stations}, effects);
	ASSERT_FALSE(host.GetDevice()->IsRunning());
	const auto sample = host.GetAudioSampleCounter();
	ASSERT_TRUE(routing.Toggle(accepted->Revision, configured.Id));
	ASSERT_TRUE(routing.Applied()->Selected.empty());
	recover();
	EXPECT_EQ(routing.Applied()->Selected, std::vector<std::string>{configured.Id});
	EXPECT_EQ(host.GetAudioSampleCounter(), sample);

	control.ToggleAudioPause({sceneMutex, stations}, effects);
	ASSERT_TRUE(host.GetDevice()->IsRunning());
	ASSERT_TRUE(routing.Route(accepted->Revision, TRIGGER_INPUT_UI,
		{TRIGGER_KEY, 113u, 1u, 113u, keyboard, 10, {}}, true, true, {}));
	trigger->OnTick(utils::Timer::GetTime(), 0u, config, host.GetStreamParams(), accepted->Revision);
	ASSERT_TRUE(trigger->IsDitchInputDown());

	Access::Heartbeat(host);
	control.ToggleAudioPause({sceneMutex, stations}, effects);
	ASSERT_FALSE(host.GetDevice()->IsRunning());
	routing.RetireEndpoint(TRIGGER_KEY, std::nullopt, TRIGGER_INPUT_UI, false);
	ASSERT_FALSE(trigger->HasPendingSourceLoss());
	ASSERT_TRUE(trigger->IsDitchInputDown());
	recover();
	EXPECT_FALSE(trigger->IsDitchInputDown());
	EXPECT_EQ(trigger->DitchOutcomeCount(), 0u);
	EXPECT_EQ(host.GetAudioSampleCounter(), sample);
	EXPECT_EQ(routing.Applied()->Selected, std::vector<std::string>{configured.Id});
}

class ProgramFxLatencyEffect final : public test::InertVstPlugin
{
public:
	explicit ProgramFxLatencyEffect(int latency) : _latency(latency) {}
	bool Load(const std::wstring&, float, unsigned block, unsigned, vst::HostedLayoutMode) override
	{ return !RequiredBlock || block == RequiredBlock; }
	bool ReconfigureAudioFormat(float, unsigned block) override { return !RequiredBlock || block == RequiredBlock; }
	unsigned RequiredBlock = 0;
	vst::RenderRole Role() const noexcept override { return vst::RenderRole::Effect; }
	unsigned HostedChannelCount() const noexcept override { return 2; }
	std::string ProgramClass() const override { return "test/stereo"; }
	std::vector<std::uint8_t> GetState() const override { return _state; }
	void SetState(const std::vector<std::uint8_t>& state) override { _state = state; }
	int GetLatencySamples() const noexcept override { return _latency; }
	void SetBypassed(bool bypassed) noexcept override { Bypassed = bypassed; }
	bool IsBypassed() const noexcept override { return Bypassed; }
	void SetParameter(unsigned int, float value) noexcept override { Gain = value; }
	void ProcessBlockMulti(float* const* channels, int32_t width, int32_t frames) noexcept override
	{
		++Calls;
		for (int32_t channel = 0; channel < width; ++channel)
			for (int32_t frame = 0; frame < frames; ++frame) channels[channel][frame] *= Gain;
	}
	float Gain = 1.f;
	unsigned Calls = 0;
	bool Bypassed = false;
private:
	int _latency;
	std::vector<std::uint8_t> _state{3, 1, 4};
};

TEST(GuiVstRack, AudioOffAndBypassTrackProcessorStateWithoutBlockingSlotClicks)
{
	auto effect = std::make_shared<ProgramFxLatencyEffect>(0);
	effect->SetStateId("processor");
	auto view = std::make_shared<gui::GuiVstRack>();
	view->Init();
	gui::GuiVstRack::Model model;
	model.Editable = true;
	model.TotalSlots = 1;
	auto& slot = model.Slots.emplace_back();
	slot.Value.Plugin = effect;
	slot.Value.Identity = "processor";
	unsigned clicks = 0;
	const auto update = [&] { view->Update(model, [&](auto command) {
		EXPECT_EQ(gui::GuiVstRack::Command::Kind::Slot, command.Operation);
		++clicks;
	}); };
	update();
	EXPECT_EQ(std::string::npos, view->SlotButton(0)->Text().find("[bypassed]"));
	for (unsigned state = 0; state < 2; ++state)
	{
		effect->SetAudioEnabled(state != 0);
		effect->SetBypassed(state != 0);
		update();
		auto button = view->SlotButton(0);
		ASSERT_TRUE(button && button->IsEnabled());
		EXPECT_NE(std::string::npos, button->Text().find("[bypassed]"));
		actions::TouchAction press;
		press.Position = {10, 10};
		ASSERT_TRUE(button->OnAction(press).IsEaten);
		press.State = actions::TouchAction::TOUCH_UP;
		ASSERT_TRUE(button->OnAction(press).IsEaten);
	}
	EXPECT_EQ(2u, clicks);
	effect->SetBypassed(false);
	update();
	EXPECT_EQ(std::string::npos, view->SlotButton(0)->Text().find("[bypassed]"));
	view->DetachGuiOwnershipForRetirement();
}

TEST(ProgramFx, NegotiatedBlockRetriesMasterBeforeChoosingBetweenTwoValidRacks)
{
	audio::AudioHost host(io::UserConfig{});
	const auto create = [](const std::wstring& path) -> std::shared_ptr<vst::IVstPlugin> {
		auto effect = std::make_shared<ProgramFxLatencyEffect>(13000);
		if (path == L"master.vst3") effect->RequiredBlock = 256;
		return effect;
	};
	io::JamFile::Performance settings;
	settings.Enabled = true;
	auto& slot = settings.Slots.emplace_back();
	slot.Path = "master.vst3";
	slot.Id = utils::GetGuid();
	slot.ProgramClass = "test/stereo";
	slot.MidiEnabled = false;
	ASSERT_FALSE(host.Master.Restore(settings, 48000, 512, 0, 0, create).empty());
	slot.Path = "return.vst3";
	slot.Id = utils::GetGuid();
	slot.State = io::JamFile::VstEntry::EncodeState({3u, 1u, 4u});
	ASSERT_TRUE(host.Fx.Restore(settings, 48000, 512, 0, 0, create).empty());
	ASSERT_TRUE(host.Fx.ReconfigurePairAfterDrain(48000, 256, 2, true).empty());
	host.Fx.FinishLoadAfterDrain(true);
	host.Master.FinishLoadAfterDrain(true);
	ASSERT_TRUE(host.Fx.Current());
	ASSERT_TRUE(host.Fx.RetryPairOnUiThread(48000, 256, 2, create));
	ASSERT_TRUE(host.Master.Current());
	EXPECT_TRUE(host.Master.Current()->Enabled);
	EXPECT_TRUE(host.Master.ParkedReason.empty());
	EXPECT_EQ(host.GetStreamParams().ProgramDelay, 13000u);
	EXPECT_FALSE(host.Fx.Current());
	EXPECT_NE(host.Fx.ParkedReason.find("combined"), std::string::npos);
	io::JamFile::Performance saved;
	ASSERT_TRUE(host.Fx.Capture(saved));
	ASSERT_EQ(saved.Slots.size(), 1u);
	EXPECT_EQ(slot.State, saved.Slots.front().State);
	EXPECT_EQ(slot.Id, saved.Slots.front().Id);
	// If this driver fails its first start, a wider budget can recover FX A.
	host.Fx.PreparedStartFailed();
	ASSERT_TRUE(host.Fx.ReconfigurePairAfterDrain(96000, 256, 2, true).empty());
	ASSERT_TRUE(host.Fx.RetryPairOnUiThread(96000, 256, 2, create));
	EXPECT_TRUE(host.Fx.Current());
	EXPECT_TRUE(host.Master.Current());
	EXPECT_EQ(26000u, host.GetStreamParams().ProgramDelay);
}

TEST(ProgramFx, MasterStartsAudibleAndKeepsWetOutputOrBypassAcrossRackEdits)
{
	constexpr unsigned frames = 64;
	audio::ProgramFx master(true), fx;
	auto effect = std::make_shared<ProgramFxLatencyEffect>(0);
	effect->SetParameter(0, 0.25f);
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(effect);
	ASSERT_TRUE(master.Publish(chain, 48000, frames, {3, false}));
	ASSERT_TRUE(master.Current()->Enabled);
	ASSERT_TRUE(fx.Publish(chain, 48000, frames, {3, false}));
	EXPECT_TRUE(fx.Current()->Enabled); // New returns also start enabled.
	std::array<float, frames * 3> output{};
	const auto render = [&](float gain) {
		// Let the existing enable/bypass crossfade settle before checking output.
		for (unsigned block = 0; block < 5; ++block)
		{
			for (unsigned i = 0; i < frames; ++i)
			{
				output[i * 3] = 1.f;
				output[i * 3 + 1] = 0.5f;
				output[i * 3 + 2] = 0.75f;
			}
			master.Begin(3, frames, 48000, frames);
			master.FinishMaster(output.data(), {}, fx.Automation);
		}
		for (unsigned i = 0; i < frames; ++i)
		{
			EXPECT_FLOAT_EQ(gain, output[i * 3]);
			EXPECT_FLOAT_EQ(0.5f * gain, output[i * 3 + 1]);
			EXPECT_FLOAT_EQ(0.75f, output[i * 3 + 2]);
		}
	};
	render(0.25f);
	effect->SetParameter(0, 0.5f);
	render(0.5f);
	auto edited = std::make_shared<vst::VstChain>();
	edited->AddSlot(effect);
	auto second = std::make_shared<ProgramFxLatencyEffect>(0);
	second->SetParameter(0, 0.5f);
	edited->AddSlot(second);
	ASSERT_TRUE(master.Publish(edited, 48000, frames, {3, false}));
	EXPECT_TRUE(master.Current()->Enabled);
	render(0.25f);
	master.Current()->Enabled = false;
	render(1.f);
	const auto calls = effect->Calls;
	ASSERT_TRUE(master.Publish(chain, 48000, frames, {3, false}));
	EXPECT_FALSE(master.Current()->Enabled);
	render(1.f);
	EXPECT_GT(effect->Calls, calls); // A bypassed insert may still show active input meters.
	master.Current()->Enabled = true;
	render(0.5f);
}

TEST(FxPanel, MasterLatencyChangeUsesSessionBoundaryAndRetainsGlobalRack)
{
	Access::Calls calls;
	audio::AudioHost audio(io::UserConfig{});
	Access::Install(audio, Access::Device(std::make_unique<Access::FakeBackend>(calls), 48000, 256));
	for (auto* bus : {&audio.Fx, &audio.Master})
	{
		auto chain = std::make_shared<vst::VstChain>();
		chain->AddSlot(std::make_shared<ProgramFxLatencyEffect>(bus == &audio.Master ? 64 : 0));
		ASSERT_TRUE(bus->Publish(chain, 48000, 256, {2, true}));
		bus->Configuration.Slots.emplace_back().Id = utils::GetGuid();
	}
	const auto global = audio.Fx.Current();
	std::mutex mutex;
	const std::vector<std::shared_ptr<engine::Station>> stations;
	vst::VstEditorWindowManager editors;
	midi::PerformanceKnobs knobs;
	knobs.Bind(audio.Fx, &stations, &audio.Master);
	bool editing = false;
	unsigned boundaries = 0;
	gui::VstRackControls::Host host{mutex, stations, editors, [&] { return !editing; }};
	host.TimingEditable = [] { return false; };
	host.EditProgramFx = [&](const std::function<bool()>& edit) {
		++boundaries;
		editing = true;
		const bool result = edit();
		editing = false;
		return result;
	};
	auto panel = std::make_shared<gui::FxPanel>(host, audio, knobs);
	panel->Init();
	panel->UpdateLocked(base::DEPTH_STATION, {1000u, 640u}, true, false);
	auto handle = std::dynamic_pointer_cast<gui::GuiToggle>(panel->FindTopmostDescendant({32, 10}));
	ASSERT_TRUE(handle);
	handle->Toggle();
	panel->UpdateLocked(base::DEPTH_STATION, {1000u, 640u}, true, false);
	EXPECT_NE(std::string::npos,
		panel->Feedback(panel->TryGetChild(0)->TryGetChild(1).get()).find("Shift-click"));
	for (unsigned i = 0; i < 2; ++i)
	{
		auto rack = std::dynamic_pointer_cast<gui::GuiVstRack>(panel->TryGetChild(0)->TryGetChild(i));
		ASSERT_TRUE(rack);
		auto& bus = i ? audio.Master : audio.Fx;
		ASSERT_TRUE(bus.Current()->Enabled);
		for (unsigned bypass = 0; bypass < 2; ++bypass)
		{
			auto button = rack->SlotButton(0);
			ASSERT_TRUE(button && button->IsEnabled());
			actions::TouchAction press;
			press.Position = {10, 10};
			press.Modifiers = base::Action::MODIFIER_SHIFT;
			ASSERT_TRUE(button->OnAction(press).IsEaten);
			press.State = actions::TouchAction::TOUCH_UP;
			press.Modifiers = base::Action::MODIFIER_NONE; // Capture the press modifier.
			ASSERT_TRUE(button->OnAction(press).IsEaten);
			panel->Pump();
			EXPECT_EQ(bypass != 0, bus.Current()->Enabled.load());
			panel->UpdateLocked(base::DEPTH_STATION, {1000u, 640u}, true, false);
			button = rack->SlotButton(0);
			ASSERT_TRUE(button && button->IsEnabled()); // Grey slots can be re-enabled.
			EXPECT_EQ(bypass == 0, button->Text().find("[bypassed]") != std::string::npos);
			EXPECT_NE(std::string::npos, panel->Feedback(button.get()).find(bypass ? "on" : i ? "bypassed" : "muted"));
		}
	}
	EXPECT_EQ(0u, boundaries); // Bypass keeps the latency and requires no restart.
	auto view = std::dynamic_pointer_cast<gui::GuiVstRack>(panel->TryGetChild(0)->TryGetChild(1));
	ASSERT_TRUE(view);
	auto slot = view->SlotButton(0);
	ASSERT_TRUE(slot);
	actions::TouchAction click;
	click.Position = {10, 10};
	click.Modifiers = base::Action::MODIFIER_ALT;
	ASSERT_TRUE(slot->OnAction(click).IsEaten);
	click.State = actions::TouchAction::TOUCH_UP;
	ASSERT_TRUE(slot->OnAction(click).IsEaten);
	panel->Pump();
	EXPECT_EQ(1u, boundaries);
	EXPECT_TRUE(audio.Master.Configuration.Slots.empty());
	EXPECT_EQ(0u, audio.Master.Current()->Chain->NumPlugins());
	EXPECT_EQ(0u, audio.Master.Latency());
	EXPECT_EQ(global, audio.Fx.Current());
	panel->UpdateLocked(base::DEPTH_STATION, {1000u, 640u}, true, false);
	EXPECT_FALSE(view->SlotButton(0));
	panel->DetachGuiOwnershipForRetirement();
}

class FxPanelPersistenceTest : public testing::Test
{
protected:
	void SetUp() override
	{
		Access::Install(Audio, Access::Device(std::make_unique<Access::FakeBackend>(Calls), 48000, 256));
		engine::StationParams params;
		params.Name = "Test";
		params.Size = {200u, 200u};
		audio::MergeMixBehaviourParams merge;
		auto station = std::make_shared<engine::Station>(params, engine::Station::GetMixerParams(params.Size, merge));
		station->SetupBuffers(256u);
		station->SetNumDacChannels(2u);
		Stations.push_back(std::move(station));
		Knobs.Bind(Audio.Fx, &Stations, &Audio.Master);
		gui::VstRackControls::Host host{Mutex, Stations, Editors, [] { return true; }};
		host.EditProgramFx = [](const auto& edit) { return edit(); };
		host.PickPlugin = [&] { ++Picks; return PickedPath; };
		host.ShowError = [&](const auto& message) { Errors.push_back(message); };
		Panel = std::make_shared<gui::FxPanel>(host, Audio, Knobs, [](const std::wstring& path) -> std::shared_ptr<vst::IVstPlugin> {
			if (path != L"valid.vst3" && path != L"replacement.vst3") return {};
			auto effect = std::make_shared<ProgramFxLatencyEffect>(0);
			effect->Gain = 0.25f;
			return effect;
		});
		Panel->Init();
		Update();
		auto handle = std::dynamic_pointer_cast<gui::GuiToggle>(Panel->FindTopmostDescendant({32, 10}));
		ASSERT_TRUE(handle);
		handle->Toggle();
		Update();
		Directory = TestPaths::FixtureDirectory() / ("jamma-program-rack-" + utils::GetGuid());
		ASSERT_TRUE(std::filesystem::create_directory(Directory));
	}

	void TearDown() override
	{
		if (Panel) Panel->DetachGuiOwnershipForRetirement();
		if (!Directory.empty()) std::filesystem::remove_all(Directory);
	}

	void Update() { Panel->UpdateLocked(base::DEPTH_STATION, {1000u, 640u}, true, false); }

	std::shared_ptr<gui::GuiVstRack> View(bool master)
	{
		return std::dynamic_pointer_cast<gui::GuiVstRack>(Panel->TryGetChild(0)->TryGetChild(master));
	}

	void Click(const std::shared_ptr<gui::GuiButton>& button, base::Action::Modifiers modifiers = base::Action::MODIFIER_NONE)
	{
		ASSERT_TRUE(button && button->IsEnabled());
		actions::TouchAction press;
		press.Position = {10, 10};
		press.Modifiers = modifiers;
		ASSERT_TRUE(button->OnAction(press).IsEaten);
		press.State = actions::TouchAction::TOUCH_UP;
		press.Modifiers = base::Action::MODIFIER_NONE;
		ASSERT_TRUE(button->OnAction(press).IsEaten);
		Panel->Pump();
		Update();
	}

	std::optional<io::JamFile> Save()
	{
		using Exporter = io::IoSessionExporter;
		Exporter::ExportResult capture;
		auto destination = Exporter::PrepareDestination(Directory.wstring(), true, capture);
		auto publication = Exporter::CaptureForPublication(Stations, {}, Grid, io::JamFile::GlobalMidiQuantState::Off,
			0., {}, Audio.GetStreamParams(), &Audio, Mutex, std::move(destination), nullptr, capture);
		EXPECT_TRUE(publication) << capture.Error;
		if (!publication) return {};
		const auto saved = publication();
		EXPECT_TRUE(saved.Success) << saved.Error;
		if (!saved.Success) return {};
		std::ifstream file(std::filesystem::path(saved.Path), std::ios::binary);
		std::stringstream bytes;
		bytes << file.rdbuf();
		return io::JamFile::FromStream(std::move(bytes));
	}

	audio::ProgramFx& Bus(bool master) { return master ? Audio.Master : Audio.Fx; }

	Access::Calls Calls;
	audio::AudioHost Audio{io::UserConfig{}};
	std::vector<std::shared_ptr<engine::Station>> Stations;
	std::mutex Mutex;
	vst::VstEditorWindowManager Editors;
	midi::PerformanceKnobs Knobs;
	engine::Quantiser Grid;
	std::shared_ptr<gui::FxPanel> Panel;
	std::filesystem::path Directory;
	std::wstring PickedPath = L"valid.vst3";
	unsigned Picks = 0;
	std::vector<std::wstring> Errors;
};

TEST_F(FxPanelPersistenceTest, RemovingLastSlotSavesWithOppositeRackBindingOrNoPerformanceData)
{
	for (const bool master : {false, true})
	{
		SCOPED_TRACE(master);
		for (const auto remainder : {"rack", "binding", "empty"})
		{
			SCOPED_TRACE(remainder);
			const std::string_view remaining = remainder;
			if (remaining == "rack") Click(View(!master)->AppendButton());
			if (remaining == "binding") Audio.Fx.Configuration.Controls["trim"].Type = io::JamFile::KnobJob::Kind::Trim;
			Click(View(master)->AppendButton());
			ASSERT_TRUE(Bus(master).Current() && Bus(master).Current()->Enabled);
			Click(View(master)->SlotButton(0), base::Action::MODIFIER_ALT);
			EXPECT_FALSE(Bus(master).Current()->Enabled);
			const auto saved = Save();
			ASSERT_TRUE(saved);
			const auto& cleared = master ? saved->Master : saved->Fx;
			EXPECT_FALSE(cleared.Enabled);
			EXPECT_TRUE(cleared.WetId.empty());
			EXPECT_TRUE(cleared.Slots.empty());
			EXPECT_EQ(remaining != "empty", saved->FormatMajor == 1u && saved->FormatMinor == 2u);
			EXPECT_EQ(remaining == "binding", saved->Fx.Controls.contains("trim"));
			EXPECT_EQ(remaining == "rack", (master ? saved->Fx : saved->Master).Enabled);
			Click(View(master)->AppendButton());
			ASSERT_TRUE(Bus(master).Current()->Enabled);
			const auto reopened = Save();
			ASSERT_TRUE(reopened);
			EXPECT_TRUE((master ? reopened->Master : reopened->Fx).Enabled);
			Click(View(master)->SlotButton(0), base::Action::MODIFIER_ALT);
			if (remaining == "rack") Click(View(!master)->SlotButton(0), base::Action::MODIFIER_ALT);
			Audio.Fx.Configuration.Controls.clear();
		}
	}
	EXPECT_TRUE(Errors.empty());
}

TEST_F(FxPanelPersistenceTest, RemovingLastReturnReleasesAnUnheardFirstInsertMovement)
{
	Grid.SetClock(std::make_shared<utils::Timer>());
	Grid.ApplyTiming({128u, 1024ul, 8u, 120.f, 4u}, "pending FX send fixture");
	Click(View(false)->AppendButton());
	auto station = Stations.front();
	station->SetClock(Grid.Clock());
	auto take = station->AddTake();
	take->Record({}, station->Name(), {0u}, {"keys"});
	take->Play(0u, 1024u, 0u);
	station->CommitChanges();
	Knobs.Insert(true);
	Knobs.MoveSend(engine::SendSource::Whole(station), 0.25f, true);
	Knobs.Insert(false);
	ASSERT_TRUE(Knobs.HasPendingSends());
	Click(View(false)->SlotButton(0), base::Action::MODIFIER_ALT);
	ASSERT_FALSE(Knobs.HasPendingSends());
	EXPECT_FALSE(station->FxSend.Pending());
	EXPECT_FLOAT_EQ(station->FxSend.Value(), 0.25f);
	EXPECT_FLOAT_EQ(station->FxSend.SavedValue, 0.f);
	EXPECT_FALSE(take->GetMidiLoops().at(0)->GetLane(0).Mapping.IsActive());
	const auto saved = Save();
	ASSERT_TRUE(saved);
	EXPECT_FLOAT_EQ(saved->Stations.at(0).FxSend, 0.25f);
}

TEST_F(FxPanelPersistenceTest, SaveRejectsOnlyOutstandingRecordedEdges)
{
	auto& gain = Stations.front()->FxSend;
	auto& receipts = Audio.Fx.Automation.Receipts;
	auto take = Stations.front()->AddTake();
	Stations.front()->CommitChanges();
	receipts.Pin(1, take, 0, 128);
	gain.Schedule(0.25f, 512, true, 1);
	using Exporter = io::IoSessionExporter;
	Exporter::ExportResult capture;
	auto destination = Exporter::PrepareDestination(Directory.wstring(), true, capture);
	auto publication = Exporter::CaptureForPublication(Stations, {}, Grid, io::JamFile::GlobalMidiQuantState::Off,
		0., {}, Audio.GetStreamParams(), &Audio, Mutex, std::move(destination), nullptr, capture);
	EXPECT_FALSE(publication);
	EXPECT_NE(std::string::npos, capture.Error.find("Resume processing"));
	receipts.Release(1);
	gain.Schedule(0.5f, 520, false);
	const auto saved = Save();
	ASSERT_TRUE(saved);
	EXPECT_FLOAT_EQ(saved->Stations.at(0).FxSend, 0.5f);
}

TEST_F(FxPanelPersistenceTest, UnavailableRackRepairsOneSlotAndPublishesSavedBypass)
{
	for (const bool master : {false, true})
	{
		SCOPED_TRACE(master);
		io::JamFile::Performance settings;
		for (const auto& path : {"missing-first.vst3", "missing-second.vst3", "valid.vst3"})
		{
			auto& slot = settings.Slots.emplace_back();
			slot.Id = utils::GetGuid();
			slot.Path = path;
			slot.ProgramClass = "test/stereo";
			slot.MidiEnabled = false;
			slot.State = io::JamFile::VstEntry::EncodeState({static_cast<std::uint8_t>(settings.Slots.size()), 17u});
		}
		auto& bus = Bus(master);
		EXPECT_FALSE(bus.Restore(settings, 48000, 0, 2).empty());
		ASSERT_TRUE(Audio.Fx.RetryPairOnUiThread(48000, 256, 2));
		const auto unavailable = bus.ParkedReason;
		// A missing module must not trigger another format retry.
		EXPECT_FALSE(Audio.Fx.RetryPairOnUiThread(48000, 512, 2));
		EXPECT_NE(std::string::npos, unavailable.find("Slot 1 (missing-first.vst3)"));
		EXPECT_NE(std::string::npos, unavailable.find("missing or could not be opened"));
		ASSERT_FALSE(bus.Current());
		Update();
		EXPECT_FALSE(View(master)->AppendButton()->IsEnabled());
		const auto first = View(master)->SlotButton(0);
		const auto picksBefore = Picks;
		Click(first, base::Action::MODIFIER_SHIFT);
		EXPECT_EQ(picksBefore, Picks);
		PickedPath.clear();
		Click(View(master)->SlotButton(0));
		EXPECT_EQ(picksBefore + 1, Picks);
		Click(View(master)->SlotButton(0), static_cast<base::Action::Modifiers>(base::Action::MODIFIER_ALT | base::Action::MODIFIER_SHIFT));
		EXPECT_EQ(picksBefore + 1, Picks);
		ASSERT_FALSE(bus.Current());
		ASSERT_TRUE(View(master)->SlotButton(1));
		EXPECT_FALSE(View(master)->SlotButton(2));
		const auto pending = Save();
		ASSERT_TRUE(pending);
		const auto& retained = master ? pending->Master : pending->Fx;
		ASSERT_EQ(3u, retained.Slots.size());
		for (std::size_t i = 0; i < settings.Slots.size(); ++i)
		{
			EXPECT_EQ(settings.Slots[i].Id, retained.Slots[i].Id);
			EXPECT_EQ(settings.Slots[i].State, retained.Slots[i].State);
		}
		PickedPath = L"replacement.vst3";
		Click(View(master)->SlotButton(0));
		ASSERT_TRUE(bus.Current());
		EXPECT_TRUE(bus.ParkedReason.empty());
		EXPECT_FALSE(bus.Current()->Enabled);
		std::array<float, 512> output;
		output.fill(1.f);
		EXPECT_FALSE(bus.Begin(2, 256, 48000, 256));
		if (master) bus.FinishMaster(output.data(), {}, Audio.Fx.Automation);
		else bus.Finish(output.data(), {});
		for (const float sample : output) EXPECT_FLOAT_EQ(1.f, sample);
		const auto repaired = Save();
		ASSERT_TRUE(repaired);
		const auto& reopened = master ? repaired->Master : repaired->Fx;
		ASSERT_EQ(2u, reopened.Slots.size());
		EXPECT_FALSE(reopened.Enabled);
		EXPECT_EQ("replacement.vst3", reopened.Slots.front().Path);
		for (std::size_t i = 0; i < reopened.Slots.size(); ++i)
		{
			EXPECT_EQ(settings.Slots[i + 1].Id, reopened.Slots[i].Id);
			EXPECT_EQ(settings.Slots[i + 1].State, reopened.Slots[i].State);
		}
		bus.ClearAfterDrain();
		Update();
	}
}

TEST(AsioStreamRecovery, MasterLatencyEditDrainsRestoresAndPreservesBusyAndPausedState)
{
	Access::Calls calls;
	io::UserConfig config{};
	config.Audio.Name = "Primary ASIO device";
	config.Audio.BufSize = 128;
	config.Audio.NumBuffers = 2;
	config.Audio.NumChannelsIn = config.Audio.NumChannelsOut = 2;
	audio::AudioHost host(config);
	engine::SessionControl control;
	io::IoInputSubsystem input(config, io::LoggingConfig{});
	engine::RigCoordinator rig;
	const std::vector<std::shared_ptr<engine::Station>> stations;
	std::mutex sceneMutex;
	io::RigFile rigFile;
	rigFile.Name = "Master latency edit";
	rigFile.User = config;
	ASSERT_TRUE(rig.BuildInitial(rigFile, {}, stations, 2, {}, {}, {}));
	control.Bind(host, input, rig, config, 1);
	Access::Install(host, Access::Device(std::make_unique<Access::FakeBackend>(calls)));
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(std::make_shared<ProgramFxLatencyEffect>(64));
	ASSERT_FALSE(host.Master.Publish(chain, 48000, 128, {2, false}));
	bool busy = true;
	engine::SessionControl::Effects effects;
	effects.CheckEligibility = [&] { return engine::SessionControl::Eligibility{busy, false, false}; };
	unsigned edits = 0;
	const auto install = [&] {
		++edits;
		EXPECT_TRUE(control.HoldsWriter());
		EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
		EXPECT_FALSE(host.GetDevice()->IsRunning());
		EXPECT_FALSE(control.EditProgramFx([] { return true; }, effects)); // Native reentry.
		std::scoped_lock lock(sceneMutex);
		return host.Master.Publish(chain, 48000, 128, {2, true});
	};
	EXPECT_FALSE(control.EditProgramFx(install, effects));
	EXPECT_EQ(0u, calls.Stops);
	busy = false;
	calls.OnStop = [&] { busy = true; };
	EXPECT_FALSE(control.EditProgramFx(install, effects));
	EXPECT_EQ(0u, edits); // Capture became busy in the last block.
	EXPECT_TRUE(host.GetDevice()->IsRunning());
	calls.OnStop = {};
	busy = false;
	ASSERT_TRUE(control.EditProgramFx(install, effects));
	ASSERT_TRUE(host.Master.Current());
	EXPECT_EQ(chain, host.Master.Current()->Chain);
	EXPECT_EQ(64u, host.Master.Latency());
	EXPECT_FALSE(host.Fx.Current());
	EXPECT_TRUE(host.GetDevice()->IsRunning());
	EXPECT_FALSE(Access::AdmissionClosed(host));
	EXPECT_FALSE(control.HoldsWriter());
	EXPECT_FALSE(control.EditProgramFx([]() -> bool { throw std::runtime_error("failed edit"); }, effects));
	EXPECT_TRUE(host.GetDevice()->IsRunning());
	EXPECT_FALSE(control.HoldsWriter());
	control.ToggleAudioPause({sceneMutex, stations}, effects);
	const auto starts = calls.Starts;
	ASSERT_TRUE(control.EditProgramFx(install, effects));
	EXPECT_FALSE(host.GetDevice()->IsRunning());
	EXPECT_EQ(starts, calls.Starts);
	EXPECT_TRUE(Access::AdmissionClosed(host));
}

TEST(AsioStreamRecovery, SessionPauseResumesStreamAndHonoursBusyBoundaries)
{
	Access::Calls calls;
	io::UserConfig config{};
	config.Audio.Name = "Primary ASIO device";
	config.Audio.BufSize = 128u;
	config.Audio.NumBuffers = 2u;
	config.Audio.NumChannelsIn = config.Audio.NumChannelsOut = 2u;
	audio::AudioHost host(config);
	engine::SessionControl control;
	io::IoInputSubsystem input(config, io::LoggingConfig{});
	engine::RigCoordinator rig;
	const std::vector<std::shared_ptr<engine::Station>> stations;
	std::mutex sceneMutex;
	io::RigFile rigFile;
	rigFile.Name = "pause test";
	rigFile.User = config;
	ASSERT_TRUE(rig.BuildInitial(rigFile, {}, stations, 2u, {}, {}, {}));
	control.Bind(host, input, rig, config, 1u);
	auto backend = std::make_unique<Access::FakeBackend>(calls);
	auto* fake = backend.get();
	auto device = Access::Device(std::move(backend));
	auto* stream = device.get();
	Access::Install(host, std::move(device));
	bool structuralBusy = false;
	engine::SessionControl::Effects effects;
	effects.CheckEligibility = [&] { return engine::SessionControl::Eligibility{false, false, structuralBusy}; };

	ASSERT_TRUE(stream->IsRunning());
	EXPECT_EQ(audio::AudioHost::InitialPlayback::Playing, control.PlaybackForSessionLoad());
	const auto expectQuiescentOutsideSceneLock = [&] {
		EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
		const bool unlocked = sceneMutex.try_lock();
		EXPECT_TRUE(unlocked);
		if (unlocked) sceneMutex.unlock();
	};
	calls.OnStop = expectQuiescentOutsideSceneLock;
	calls.OnStart = [&] {
		expectQuiescentOutsideSceneLock();
		control.ToggleAudioPause({sceneMutex, stations}, effects); // Native message reentry.
	};
	ASSERT_TRUE(Access::EnterCallback(host));
	std::jthread draining([&] {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
		while (!Access::AdmissionClosed(host) && std::chrono::steady_clock::now() < deadline)
			std::this_thread::yield();
		EXPECT_TRUE(Access::AdmissionClosed(host));
		Access::LeaveCallback(host);
	});
	control.ToggleAudioPause({sceneMutex, stations}, effects);
	draining.join();
	EXPECT_FALSE(stream->IsRunning());
	EXPECT_EQ(audio::AudioHost::InitialPlayback::Paused, control.PlaybackForSessionLoad());
	EXPECT_TRUE(stream->IsOpen());
	EXPECT_EQ(1u, calls.Stops);
	std::array<float, 8> output;
	output.fill(1.0f);
	const auto sample = host.GetAudioSampleCounter();
	Access::RenderCallback(host, output.data(), 4u);
	EXPECT_EQ((std::array<float, 8>{}), output);
	EXPECT_EQ(sample, host.GetAudioSampleCounter());
	const auto paused = Access::PausePresentation(control, host);
	EXPECT_TRUE(paused.AudioPaused);
	EXPECT_TRUE(paused.AudioPauseEnabled);
	// An overlapping session operation cannot resume a paused stream.
	Access::Begin(control, engine::SessionControl::Save);
	control.ToggleAudioPause({sceneMutex, stations}, effects);
	EXPECT_FALSE(stream->IsRunning());
	Access::Begin(control, engine::SessionControl::None);
	structuralBusy = true;
	control.ToggleAudioPause({sceneMutex, stations}, effects);
	EXPECT_FALSE(stream->IsRunning());
	structuralBusy = false;
	calls.InputLatency = 517;
	control.ToggleAudioPause({sceneMutex, stations}, effects);
	EXPECT_TRUE(stream->IsRunning());
	EXPECT_EQ(1u, calls.Starts);
	EXPECT_EQ(1u, calls.Stops);
	EXPECT_EQ(calls.LatencyQueries, 1u);
	// Resume keeps the same prepared device and does not reopen hardware.
	EXPECT_EQ(stream, host.GetDevice());
	EXPECT_EQ(0u, calls.Closes);
	const auto running = Access::PausePresentation(control, host);
	ASSERT_TRUE(running.ActiveAudio);
	EXPECT_EQ(running.ActiveAudio->InputLatency, 517u);
	EXPECT_EQ(running.ActiveAudio->OutputLatency, 0u);
	EXPECT_EQ(running.ActiveAudio->InputLatencySource, audio::LatencySource::Device);
	EXPECT_FALSE(running.AudioPaused);
	EXPECT_TRUE(running.AudioPauseEnabled);

	std::string error;
	ASSERT_TRUE(Access::HoldForLoad(control, host, error)) << error;
	const auto held = Access::PausePresentation(control, host);
	EXPECT_TRUE(held.AudioPauseEnabled);
	EXPECT_FALSE(held.AudioPaused);
	control.ToggleAudioPause({sceneMutex, stations}, effects); // Cancel automatic resume.
	control.FinishSessionLoad(false, "fixture retains the old session", {sceneMutex, stations});
	EXPECT_FALSE(stream->IsRunning());
	EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
	EXPECT_EQ(1u, calls.Starts);
	control.ToggleAudioPause({sceneMutex, stations}, effects);
	EXPECT_TRUE(stream->IsRunning());
	EXPECT_EQ(2u, calls.Starts);

	control.ToggleAudioPause({sceneMutex, stations}, effects);
	ASSERT_FALSE(stream->IsRunning());
	fake->stopStream(); // Driver notification before the window pump observes it.
	control.ToggleAudioPause({sceneMutex, stations}, effects);
	EXPECT_FALSE(stream->IsRunning());
	EXPECT_EQ(2u, calls.LatencyQueries);
	EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
	EXPECT_TRUE(host.ObserveBackendReset());
	EXPECT_TRUE(host.SuspendResetStream(error));
	EXPECT_EQ(audio::AudioHost::InitialPlayback::Offline, control.PlaybackForSessionLoad());
}

TEST(AsioStreamRecovery, SupersededAndConsumedHoldsCannotRestartAudio)
{
	Access::Calls calls;
	audio::AudioHost host(io::UserConfig{});
	Access::Install(host, Access::Device(std::make_unique<Access::FakeBackend>(calls)));
	std::string error;
	audio::AudioHost::QuiescenceState original, newer;
	ASSERT_TRUE(host.BeginQuiescence(original, error)) << error;
	ASSERT_TRUE(host.BeginQuiescence(newer, error)) << error;
	EXPECT_FALSE(host.EndQuiescence(original, error));
	EXPECT_FALSE(host.GetDevice()->IsRunning());
	EXPECT_EQ(0u, calls.Starts);
	ASSERT_TRUE(host.EndQuiescence(newer, error)) << error;
	EXPECT_EQ(0u, calls.Starts);
	ASSERT_TRUE(host.EndQuiescence(original, error)) << error;
	EXPECT_EQ(1u, calls.Starts);
	EXPECT_FALSE(host.EndQuiescence(newer, error));
	ASSERT_TRUE(host.BeginQuiescence(original, error)) << error;
	host.Close();
	EXPECT_FALSE(host.EndQuiescence(original, error));
	EXPECT_EQ(1u, calls.Starts);
}

TEST(AsioStreamRecovery, FailedResumeKeepsCallbacksClosed)
{
	Access::Calls calls;
	audio::AudioHost host(io::UserConfig{});
	auto backend = std::make_unique<Access::FakeBackend>(calls);
	auto* fake = backend.get();
	Access::Install(host, Access::Device(std::move(backend)));
	std::string error;
	audio::AudioHost::QuiescenceState state;
	ASSERT_TRUE(host.BeginQuiescence(state, error)) << error;
	fake->FailStart = true;
	EXPECT_FALSE(host.EndQuiescence(state, error));
	EXPECT_NE(std::string::npos, error.find("failed to start"));
	EXPECT_EQ(1u, calls.Starts);
	EXPECT_FALSE(host.GetDevice()->IsRunning());
	EXPECT_TRUE(host.IsCallbackRecoveryBlocked());
	EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
	EXPECT_FALSE(host.ReopenCallbackAdmission());
}

TEST(AsioStreamRecovery, WindowCloseDuringDriverStartKeepsAudioGated)
{
	Access::Calls calls;
	audio::AudioHost host(io::UserConfig{});
	Access::Install(host, Access::Device(std::make_unique<Access::FakeBackend>(calls)));
	engine::SessionControl control;
	std::string error;
	audio::AudioHost::QuiescenceState state;
	ASSERT_TRUE(host.BeginQuiescence(state, error)) << error;
	calls.OnStart = [&] { control.BeginReplacement(); };
	EXPECT_TRUE(host.EndQuiescence(state, error, [&] { return !control.IsReplacing(); })) << error;
	EXPECT_EQ(1u, calls.Starts);
	EXPECT_EQ(2u, calls.Stops);
	EXPECT_FALSE(host.GetDevice()->IsRunning());
	EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
}

TEST(AsioStreamRecovery, PreparedLoadStartsOnceAndKeepsFailedStartGated)
{
	for (const bool fail : {false, true})
	{
		SCOPED_TRACE(fail);
		Access::Calls calls;
		io::UserConfig config{};
		audio::AudioHost host(config);
		io::IoInputSubsystem input(config, io::LoggingConfig{});
		engine::RigCoordinator rig;
		engine::SessionControl control;
		control.Bind(host, input, rig, config, 1u);
		auto backend = std::make_unique<Access::FakeBackend>(calls);
		backend->PrepareStopped();
		backend->FailStart = fail;
		backend->stopStream(); // Buffer preparation may signal the initial rate.
		backend->FinishPreparationFromOwner();
		Access::Install(host, Access::Device(std::move(backend)));
		host.CloseCallbackAdmission();
		const std::vector<std::shared_ptr<engine::Station>> stations;
		std::mutex sceneMutex;
		engine::SessionControl::Effects effects;
		effects.ApplyRuntimeAvailabilityLocked = [](const auto&) {};
		calls.OnStart = [&] {
			EXPECT_TRUE(control.HoldsWriter());
			EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
		};
		EXPECT_EQ(0u, calls.Starts);
		EXPECT_FALSE(host.GetDevice()->IsRunning());
		control.AcquireSessionActivationWriter();
		control.StartPreparedSessionAudio({sceneMutex, stations}, effects);
		control.ReleaseWriter();
		EXPECT_EQ(fail, host.AwaitingFirstStream());
		EXPECT_EQ(1u, calls.Starts);
		EXPECT_EQ(fail, host.CallbackAdmissionIsQuiescent());
		EXPECT_EQ(!fail, host.GetDevice()->IsRunning());
	}
}

TEST(AsioStreamRecovery, SessionSaveHoldsAudioUntilPublicationAndLocalFinalization)
{
	using engine::SessionControl;
	using Result = io::IoSessionExporter::ExportResult;
	enum class Scenario { Play, PauseWhileWriting, ResetWhileWriting, AlreadyPaused, FileFailure,
		StartFailure, DefaultFailure, CloseDuringDefault, DriverReset };
	for (const auto scenario : {Scenario::Play, Scenario::PauseWhileWriting, Scenario::ResetWhileWriting,
		Scenario::AlreadyPaused, Scenario::FileFailure, Scenario::StartFailure, Scenario::DefaultFailure,
		Scenario::CloseDuringDefault, Scenario::DriverReset})
	{
		SCOPED_TRACE(static_cast<int>(scenario));
		Access::Calls calls;
		io::UserConfig config{};
		config.Audio.Name = "Primary ASIO device";
		config.Audio.BufSize = 128u;
		config.Audio.NumBuffers = 2u;
		config.Audio.NumChannelsIn = config.Audio.NumChannelsOut = 2u;
		audio::AudioHost host(config);
		io::IoInputSubsystem input(config, io::LoggingConfig{});
		engine::RigCoordinator rig;
		SessionControl control;
		const std::vector<std::shared_ptr<engine::Station>> stations;
		std::mutex sceneMutex;
		const SessionControl::StationAccess access{sceneMutex, stations};
		io::RigFile rigFile;
		rigFile.Name = "save hold";
		rigFile.User = config;
		ASSERT_TRUE(rig.BuildInitial(rigFile, {}, stations, 2u, {}, {}, {}));
		control.Bind(host, input, rig, config, 1u);
		auto backend = std::make_unique<Access::FakeBackend>(calls);
		auto* fake = backend.get();
		Access::Install(host, Access::Device(std::move(backend)));

		SessionControl::Effects effects;
		effects.CheckEligibility = [] { return SessionControl::Eligibility{false, false, false}; };
		effects.ApplyRuntimeAvailabilityLocked = [](const auto&) {};
		std::promise<Result> finishWriting;
		const auto committed = finishWriting.get_future().share();
		auto workerStarted = std::make_shared<std::promise<std::thread::id>>();
		auto workerId = workerStarted->get_future();
		const auto windowId = std::this_thread::get_id();
		effects.CaptureSession = [&](auto, const auto&, auto&) {
			EXPECT_EQ(windowId, std::this_thread::get_id());
			EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
			return [workerStarted, committed] {
				workerStarted->set_value(std::this_thread::get_id());
				return committed.get();
			};
		};
		bool resetApplied = false;
		effects.ResetSessionWhileQuiescent = [&](engine::SessionResetMode) {
			EXPECT_FALSE(host.GetDevice()->IsRunning());
			EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
			resetApplied = true;
		};
		std::promise<bool> finishDefault;
		const auto defaultResult = finishDefault.get_future().share();
		auto defaultStarted = std::make_shared<std::promise<std::thread::id>>();
		auto defaultWorkerId = defaultStarted->get_future();
		bool defaultApplied = false;
		control.SetDefaultJamSaver(L"existing.jam", [defaultStarted, defaultResult](const std::wstring& path)
			-> SessionControl::DefaultJamWriteResult {
			defaultStarted->set_value(std::this_thread::get_id());
			if (!defaultResult.get()) return false;
			io::InitFile result{};
			result.Jam = path;
			return SessionControl::DefaultJamWriteResult{std::move(result)};
		}, [&](const io::InitFile&) {
			EXPECT_EQ(windowId, std::this_thread::get_id());
			EXPECT_FALSE(host.GetDevice() && host.GetDevice()->IsRunning());
			EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
			defaultApplied = true;
		});
		control.BindEffects(effects);

		if (scenario == Scenario::AlreadyPaused) control.ToggleAudioPause(access, effects);
		fake->FailStart = scenario == Scenario::StartFailure;
		const bool closing = scenario == Scenario::CloseDuringDefault;
		const bool updateDefault = scenario == Scenario::DefaultFailure || closing;
		const auto directory = TestPaths::FixtureDirectory();
		const auto committedPath = (directory / L"session-save-hold-fixture.jam").wstring();
		Access::BeginSave(control, host, directory, updateDefault, access, effects);
		ASSERT_TRUE(control.SavePublishing());
		const bool saveFirst = scenario == Scenario::Play || scenario == Scenario::FileFailure || scenario == Scenario::StartFailure;
		if (saveFirst) Access::ContinueLoadAfterSave(control);
		ASSERT_EQ(std::future_status::ready, workerId.wait_for(std::chrono::seconds(5)));
		EXPECT_NE(windowId, workerId.get());
		const auto operation = control.Identity();
		control.PumpOnWindow(access, effects, false);
		EXPECT_EQ(SessionControl::Save, control.Current());
		EXPECT_EQ(operation, control.Identity());
		EXPECT_FALSE(host.GetDevice()->IsRunning());
		EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
		EXPECT_EQ(0u, calls.Starts);
		EXPECT_FALSE(defaultApplied);

		if (scenario == Scenario::PauseWhileWriting) control.ToggleAudioPause(access, effects);
		if (scenario == Scenario::ResetWhileWriting) control.RequestReset(effects);
		if (scenario == Scenario::DriverReset)
		{
			fake->stopStream();
			control.PumpOnWindow(access, effects, false);
			EXPECT_TRUE(host.IsCallbackRecoveryBlocked());
		}
		EXPECT_FALSE(resetApplied);
		EXPECT_EQ(operation, control.Identity());
		const bool fileSuccess = scenario != Scenario::FileFailure;
		finishWriting.set_value({fileSuccess, false, true, committedPath,
			fileSuccess ? "" : "Manifest commit failed"});
		if (updateDefault)
		{
			ASSERT_EQ(std::future_status::ready, defaultWorkerId.wait_for(std::chrono::seconds(5)));
			EXPECT_NE(windowId, defaultWorkerId.get());
			control.PumpOnWindow(access, effects, false);
			EXPECT_EQ(SessionControl::Save, control.Current());
			EXPECT_FALSE(host.GetDevice()->IsRunning());
			EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
			EXPECT_FALSE(defaultApplied);
			if (closing)
			{
				control.RequestReset(effects);
				control.BeginReplacement();
			}
			finishDefault.set_value(closing);
		}
		if (closing)
		{
			control.ReleaseWriter();
			control.CloseAudio();
		}
		else
		{
			ASSERT_TRUE(Access::WaitForPublication(control));
			control.PumpOnWindow(access, effects, false);
		}

		EXPECT_FALSE(control.SavePublishing());
		EXPECT_EQ(saveFirst && fileSuccess, control.ConsumeSavedLoadContinuation());
		EXPECT_FALSE(control.ConsumeSavedLoadContinuation());
		EXPECT_FALSE(control.HoldsWriter());
		EXPECT_EQ(SessionControl::None, control.Current());
		EXPECT_FALSE(resetApplied);
		EXPECT_EQ(closing, defaultApplied);
		const bool held = scenario == Scenario::AlreadyPaused || scenario == Scenario::PauseWhileWriting ||
			scenario == Scenario::DriverReset || closing;
		EXPECT_EQ(held ? 0u : 1u, calls.Starts);
		EXPECT_EQ(!held && scenario != Scenario::StartFailure, host.GetDevice() && host.GetDevice()->IsRunning());
		if (closing) EXPECT_FALSE(host.GetDevice() && host.GetDevice()->IsOpen());
		const auto presentation = control.TakePresentation();
		if (scenario == Scenario::FileFailure)
			EXPECT_EQ("Manifest commit failed", presentation.FileStatus);
		if (scenario == Scenario::StartFailure)
		{
			EXPECT_EQ("Saved " + utils::EncodeUtf8(committedPath), presentation.FileStatus);
			EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
			EXPECT_TRUE(std::ranges::any_of(presentation.Notices, [](const auto& notice) {
				return notice.Title == "Audio" && notice.Message.find("failed to start") != std::string::npos;
			}));
		}
		if (scenario == Scenario::DefaultFailure)
			EXPECT_NE(std::string::npos, presentation.FileStatus.find("startup default unchanged"));
		if (closing) EXPECT_EQ("Saved startup jam " + utils::EncodeUtf8(committedPath), presentation.FileStatus);
	}
}
