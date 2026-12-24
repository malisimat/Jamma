#pragma once

#include <iostream>
#include <string>
#include <any>
#include <algorithm>
#include <atomic>
#include <memory>
#include <optional>
#include <functional>
#include <vector>
#include "AudioStreamParams.h"
#include "../base/AudioSource.h"
#include "../io/UserConfig.h"
#include "rtaudio/RtAudio.h"

namespace audio
{
	class AsioStream;

	struct AsioDeviceInfo
	{
		unsigned int Id = 0;
		std::string Name;
		bool Probed = false;
		std::string ProbeError;
		unsigned int InputChannels = 0;
		unsigned int OutputChannels = 0;
		std::vector<unsigned int> SampleRates;
		unsigned int PreferredSampleRate = 0;
		bool DefaultInput = false;
		bool DefaultOutput = false;
	};

	struct AsioInventory
	{
		std::vector<AsioDeviceInfo> Devices;
		std::optional<unsigned int> DefaultInputId;
		std::optional<unsigned int> DefaultOutputId;
		std::string EnumerationError;
	};

	struct AsioAttempt
	{
		unsigned int DeviceId = 0;
		std::string Name;
		unsigned int InputChannels = 0;
		unsigned int OutputChannels = 0;
		unsigned int SampleRate = 0;
		unsigned int BufferSize = 0;
		unsigned int NumBuffers = 0;
		bool Opened = false;
		bool Started = false;
		std::string Error;
	};

	struct AsioOpenReport
	{
		std::vector<AsioAttempt> Attempts;
		std::optional<AudioStreamParams> StartedParams;
		bool TeardownUncertain = false;
	};

	struct AsioConfiguration
	{
		unsigned int InputChannels;
		unsigned int OutputChannels;
		unsigned int SampleRate;
	};

	class AudioDevice
	{
	private:
		enum class StreamState
		{
			CLOSED,
			STOPPED,
			RUNNING,
			PAUSED
		};

	public:
		AudioDevice();
		AudioDevice(AudioStreamParams audioStreamParams,
			std::unique_ptr<AsioStream> stream);
		~AudioDevice();

	public:
		void SetDevice(std::unique_ptr<AsioStream> device);
		bool Start();
		void Stop();
		bool TryStop();
		bool Pause();
		bool Resume();
		bool IsRunning() const;
		bool IsOpen() const;
		bool ResetRequested() const;
		AudioStreamParams GetAudioStreamParams();
		AudioStreamParams ObserveLatencies(std::uint64_t settingsRevision);
		void SetResolvedLatencies(const AudioStreamParams& params) noexcept;
		static bool ValidateLatencyIntent(const io::UserConfig::AudioSettings& settings, std::string& error);
		static bool ResolveLatencies(AudioStreamParams& params,
			const io::UserConfig::AudioSettings& settings, std::string& error);
		static void LogLatencies(const char* reason, const AudioStreamParams& params,
			const io::UserConfig::AudioSettings& settings, const std::string& error = {}) noexcept;
		static void LogLatencyRejection(const char* reason, const io::UserConfig::AudioSettings& settings,
			std::uint64_t settingsRevision, const std::string& error) noexcept;

	private:
		static void ReportBackendError(RtAudioError::Type type, const std::string& message) noexcept;
		AudioStreamParams _audioStreamParams;
		std::unique_ptr<AsioStream> _stream;
		StreamState _streamState;
		static inline std::atomic<std::uint64_t> _nextLatencyRevision{0u};

	public:
		static std::optional<std::unique_ptr<AudioDevice>> Open(
			std::function<int(void*, void*, unsigned int, double, RtAudioStreamStatus, void*)> onAudio,
			std::function<void(RtAudioError::Type, const std::string&)> onError,
			io::UserConfig::AudioSettings audioSettings,
			void* AudioSink,
			bool generatedRig = false,
			const AsioInventory* inventory = nullptr,
			AsioOpenReport* report = nullptr,
			const std::function<void(const AudioStreamParams&)>& prepareForStart = {},
			bool exactSelection = false, std::uint64_t settingsRevision = 0u,
			const char* reason = "open", bool startImmediately = true);
		static std::optional<unsigned int> ValidateExactSelection(const AsioInventory& inventory,
			const io::UserConfig::AudioSettings& settings, std::string& error);
		static AsioInventory DiscoverAsio();
		static std::vector<unsigned int> OrderedCandidateIds(const AsioInventory& inventory,
			const io::UserConfig::AudioSettings& settings, bool generatedRig);
		static std::vector<unsigned int> OrderedRates(const std::vector<unsigned int>& rates, unsigned int preferred);
		static std::vector<std::pair<unsigned int, unsigned int>> GeneratedChannelPairs(
			unsigned int inputChannels, unsigned int outputChannels);
		static std::vector<AsioConfiguration> GeneratedAttemptPlan(
			unsigned int inputChannels, unsigned int outputChannels,
			const std::vector<unsigned int>& rates, bool stereoPass,
			std::size_t maxAttempts = 2048u);

	};
}
