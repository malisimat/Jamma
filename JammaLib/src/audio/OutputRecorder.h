#pragma once

#include "../base/PublishedAudioSnapshot.h"
#include "../io/FloatWaveWriter.h"
#include <functional>
#include <thread>

namespace audio
{
	enum class OutputRecordingMode { AllDeviceChannels, StereoPerformance };

	struct OutputRecordingInputs
	{
		unsigned int Channels = 0;
		std::uint64_t OutputDelayFrames = 0;
		OutputRecordingMode Mode = OutputRecordingMode::AllDeviceChannels;
		unsigned int DeviceOutputChannels = 0;
	};

	// Control calls are serialized by the window owner. Capture has one reader
	// (AudioHost's CallbackLease); destruction requires that reader to be stopped.
	class OutputRecorder
	{
	public:
		enum class State { Idle, Starting, Recording, Finishing };
		using MakeSink = std::function<std::unique_ptr<io::OutputRecordingSink>()>;

		~OutputRecorder();
		void Start(io::FloatWaveFormat format, unsigned int blockFrames, MakeSink makeSink,
			OutputRecordingInputs inputs = {});
		static bool CanBuffer(unsigned int sampleRate, unsigned int blockFrames, unsigned int outputChannels,
			unsigned int inputChannels, std::uint64_t delayFrames) noexcept;
		void Stop();
		void Pump();
		void Join();
		// A zero stride uses the latched device stride. Stereo performance copies DAC
		// 1/2 at the device stride and takes its input from the routed monitor.
		void Capture(const float* output, unsigned int frames, const float* input = nullptr,
			unsigned int outputStride = 0, const float* monitorLeft = nullptr,
			const float* monitorRight = nullptr) noexcept;
		State Current() const noexcept { return _state; }
		const io::OutputRecordingResult& Result() const noexcept { return _result; }

	private:
		friend class OutputRecorderTestAccess;
		struct Session
		{
			Session(io::FloatWaveFormat format, std::size_t capacity, OutputRecordingInputs inputs);
			bool TryEnter() noexcept;
			void Leave() noexcept;
			void Close() noexcept;
			bool Closed() const noexcept;
			bool Drained() const noexcept;
			void Copy(const float* output, std::size_t frames, const float* input = nullptr,
				unsigned int outputStride = 0, const float* monitorLeft = nullptr,
				const float* monitorRight = nullptr) noexcept;
			static void CopyFrames(std::vector<float>& buffer, const float* source, unsigned int channels,
				std::size_t at, std::size_t first, std::size_t frames) noexcept;
			void CopyStereo(const float* output, unsigned int outputStride, const float* left,
				const float* right, std::size_t at, std::size_t first, std::size_t frames) noexcept;
			void MixInputs(std::size_t at, std::size_t frames, std::uint64_t consumed) noexcept;
			bool WriteAvailable(io::OutputRecordingSink& sink);
			bool WriteOutputTail(io::OutputRecordingSink& sink);
			void Run(MakeSink makeSink) noexcept;

			static constexpr unsigned int Entered = 1, Closing = 2, Incomplete = 4, OutputGeometryChanged = 8;
			static constexpr std::size_t WriterBatchFrames = 4096;
			const io::FloatWaveFormat Format;
			const std::size_t Capacity;
			const OutputRecordingMode Mode;
			const unsigned int OutputStride;
			const unsigned int InputChannels;
			const std::size_t OutputDelayFrames;
			std::vector<float> Samples, InputSamples, DelayedOutput;
			std::atomic<unsigned int> Gate{0};
			alignas(64) std::atomic<std::uint64_t> Produced{0};
			alignas(64) std::atomic<std::uint64_t> Consumed{0};
			std::atomic<bool> Ready{false}, Armed{false}, Done{false};
			io::OutputRecordingResult Result;
		};

		static_assert(std::atomic<unsigned int>::is_always_lock_free);
		static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
		base::PublishedAudioSnapshot<Session> _tap;
		std::shared_ptr<Session> _session;
		std::thread _worker;
		State _state = State::Idle;
		io::OutputRecordingResult _result;
	};
}
