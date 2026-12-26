#pragma once

#include "../base/PublishedAudioSnapshot.h"
#include <span>
namespace audio { struct PlaybackRateBlock; }

namespace vst
{
	// The chain owns the selection. An individual pass never moves to another
	// chain, even if a replacement has the same saved plugin identities.
	class RackFreeze
	{
	public:
		enum class State { Live, Waiting, Capturing, Checking, Switching, Releasing, Frozen,
			RestoreRequested, Warming, Cancelled, Changed, Skipped, Discontinuity, Invalid };
		enum class Failure { None, Headroom, Processing, Cancelled };
		struct Format
		{
			unsigned int Length, Channels;
			std::uint64_t Source;
			std::int64_t Offset = 0;
			int Latency = 0;
			bool Midi = false;
		};
		struct Print
		{
			Format Layout{};
			double Origin = 0.0;
			std::vector<float> Samples; // Planar, exactly Length frames per channel.
		};
		struct Pass
		{
			static constexpr unsigned int Window = 16u;
			Print Audio;
			std::uint64_t Id = 0;
			std::atomic<State> Status{State::Waiting};
			std::atomic<unsigned int> Copied{0u};
			// Single audio writer until release of Checking. No later writes.
			std::vector<float> Before, After;
			unsigned int History = 0u, Following = 0u;
			double Expected = -1.0;
			unsigned int ReleaseBlocks = 0u;
			unsigned int WarmFrames = 0u;
			std::atomic<bool> StopWarm{false};
			std::atomic<Failure> RestoreFailure{Failure::None};
		};

		// Structural writer only. Cancellation never waits for a callback.
		std::shared_ptr<Pass> Prepare(Format layout, std::uint64_t id, std::size_t available);
		std::shared_ptr<Pass> Current() const noexcept { return _pass.load(); }
		void Cancel();
		bool Validate(std::uint64_t id);
		bool Restore();
		void Boundary(bool headroom, bool interrupted) noexcept;
		bool Frozen() const noexcept;
		State AudioState() const noexcept;
		bool Read(std::span<float* const> channels, unsigned int frames, double phase,
			const audio::PlaybackRateBlock& rate, double baseline = 1.0) noexcept;
		void Collect() { _pass.collect(); }
		bool Active() const noexcept { return _pass.has_value(); }
		// Audio writer only. A missing lease always leaves the original signal alone.
		void Observe(Format layout, double phase, bool stable, bool processed,
			std::span<float* const> channels, unsigned int frames,
			const audio::PlaybackRateBlock* rate = nullptr, double baseline = 1.0) noexcept;
	private:
		static bool CleanSeam(const Pass& pass) noexcept;
		static void Render(const Print& print, std::span<float* const> channels, unsigned int frames,
			double phase, const audio::PlaybackRateBlock& rate, double baseline, bool blend, bool reverse = false) noexcept;
		base::PublishedAudioSnapshot<Pass> _pass;
	};
}
