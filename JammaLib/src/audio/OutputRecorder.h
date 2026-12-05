#pragma once

#include "../base/PublishedAudioSnapshot.h"
#include "../io/FloatWaveWriter.h"
#include <functional>
#include <thread>

namespace audio
{
	// Control calls are serialized by the window owner. Capture has one reader
	// (AudioHost's CallbackLease); destruction requires that reader to be stopped.
	class OutputRecorder
	{
	public:
		enum class State { Idle, Starting, Recording, Finishing };
		using MakeSink = std::function<std::unique_ptr<io::OutputRecordingSink>()>;

		~OutputRecorder();
		void Start(io::FloatWaveFormat format, unsigned int blockFrames, MakeSink makeSink);
		void Stop();
		void Pump();
		void Join();
		void Capture(const float* output, unsigned int frames) noexcept;
		State Current() const noexcept { return _state; }
		const io::OutputRecordingResult& Result() const noexcept { return _result; }

	private:
		friend class OutputRecorderTestAccess;
		struct Session
		{
			Session(io::FloatWaveFormat format, std::size_t capacity);
			bool TryEnter() noexcept;
			void Leave() noexcept;
			void Close() noexcept;
			bool Closed() const noexcept;
			bool Drained() const noexcept;
			void Copy(const float* output, std::size_t frames) noexcept;
			bool WriteAvailable(io::OutputRecordingSink& sink);
			void Run(MakeSink makeSink) noexcept;

			static constexpr unsigned int Entered = 1, Closing = 2, Overflow = 4;
			const io::FloatWaveFormat Format;
			const std::size_t Capacity;
			std::vector<float> Samples;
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
