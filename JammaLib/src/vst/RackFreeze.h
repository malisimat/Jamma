#pragma once

#include "../base/PublishedAudioSnapshot.h"
#include "../audio/InputHistory.h"
#include <optional>
#include <span>
namespace io { class FreezeFile; }
namespace audio { struct PlaybackRateBlock; }

namespace vst
{
	class VstChain;
	// The chain owns the selection. An individual pass never moves to another
	// chain, even if a replacement has the same saved plugin identities.
	class RackFreeze
	{
	public:
		friend class io::FreezeFile;
		explicit RackFreeze(const VstChain* owner = nullptr) noexcept : _owner(owner) {}
		enum class State { Live, Waiting, Capturing, Checking, Switching, Releasing, Frozen,
			RestoreRequested, FadingIn, FadingOut, Interrupted, Cancelled, Changed, Skipped, Discontinuity, Invalid };
		enum class Failure { None, Processing };
		struct Format
		{
			unsigned int Length, Channels;
			std::uint64_t Source;
			std::int64_t Offset = 0;
			int Latency = 0;
			bool Midi = false;
			bool Bus = false;
			unsigned int TakeIndex = 0u;
			unsigned int LoopIndex = UINT_MAX; // Otherwise use the take's MIDI clock.
			bool Grouped = false;
			unsigned int Rate = 44100u;
			std::uint64_t Inputs = 0;
			bool SeparateInput = false;
			double Step = 1.0; // Source samples per device frame at capture.
			unsigned int CaptureFrames() const noexcept;
		};
		struct Print
		{
			Format Layout{};
			double Origin = 0.0;
			std::vector<float> Samples; // Planar, one device-rate lap per channel.
			std::vector<int> SuffixLatency;
			unsigned int Reference = 0u;
		};
		struct Pass
		{
			static constexpr unsigned int Window = 16u;
			Print Audio;
			bool Missing = false;
			bool Incomplete = false;
			bool MissingPlugin = false;
			unsigned int SampleRate = 0u;
			std::atomic<std::uint64_t> ReopenedInputs{0u};
			std::uint64_t Id = 0;
			std::atomic<State> Status{State::Waiting};
			std::atomic<unsigned int> Copied{0u};
			// Single audio writer until release of Checking. No later writes.
			std::vector<float> Before, After;
			unsigned int History = 0u, Following = 0u;
			double Expected = -1.0;
			unsigned int ReleaseBlocks = 0u;
			bool LiveReversal = false; // Audio writer only.
			unsigned int FadePosition = 0u; // Callback owned, shared by both directions.
			std::atomic<bool> Invalidated{false};
			std::atomic<Failure> RestoreFailure{Failure::None};
			std::vector<int> SlotLatency;
			std::optional<audio::DacRenderContext::Transport> Timing;
			std::optional<std::uint32_t> NextDeviceFrame;
			std::atomic<bool> Retried{false};
		};

		// Structural writer only. Cancellation never waits for a callback.
		std::shared_ptr<Pass> Prepare(Format layout, std::uint64_t id, std::size_t available);
		std::shared_ptr<Pass> Current() const noexcept { return _pass.load(); }
		void Cancel();
		void Invalidate(bool retry = false) noexcept;
		void CheckInputs(std::uint64_t revision) noexcept;
		bool Refreeze() const noexcept { return _refreeze.load(); }
		void ClearIntent() noexcept { _refreeze.store(false); }
		void Discard() { ClearIntent(); _Retire(); } // Structural removal of the source hierarchy.
		bool Validate(std::uint64_t id);
		bool Restore();
		bool CanSetReference(unsigned int reference) const noexcept;
		void SetReference(unsigned int reference) noexcept { _reference = reference; }
		int FixedLatency(std::size_t start = SIZE_MAX) const noexcept;
		bool Compatible(std::size_t slot, int latency) const noexcept;
		// Audio-thread only. Count prior clean DAC frames without buffering idle audio.
		void RememberPlayback(unsigned int frames, bool clean) noexcept
		{
			_priorFrames = clean ? (std::min)(UINT_MAX - frames, _priorFrames) + frames : 0u;
			_played = clean;
		}
		void LiveInput(bool active, unsigned int frames) noexcept;
		unsigned int QuietFrames() const noexcept { return _quiet.load(std::memory_order_relaxed); }
		void Boundary(bool headroom, bool interrupted, const audio::DacRenderContext::Transport* timing = nullptr,
			std::uint32_t start = 0u, unsigned int frames = 0u) noexcept;
		bool Retry(std::uint64_t id);
		bool Frozen() const noexcept;
		Format Layout() const noexcept
		{
			auto pass = _pass.borrow();
			return pass ? pass->Audio.Layout : Format{};
		}
		State AudioState() const noexcept;
		bool Read(std::span<float* const> channels, unsigned int frames, double phase,
			const audio::PlaybackRateBlock& rate, double baseline = 1.0, bool add = false) noexcept;
		void Collect() { _pass.collect(); }
		std::size_t RetainedBytes() const;
		bool Active() const noexcept { return _pass.has_value(); }
		// Audio writer only. A missing lease always leaves the original signal alone.
		void Observe(Format layout, double phase, bool stable, bool processed,
			std::span<float* const> channels, unsigned int frames,
			const audio::PlaybackRateBlock* rate = nullptr, double baseline = 1.0) noexcept;
	private:
		void _Retire();
		std::vector<std::weak_ptr<Pass>> _retired;
		static bool CleanSeam(Pass& pass) noexcept;
		static void Render(const Print& print, std::span<float* const> channels, unsigned int frames,
			double phase, const audio::PlaybackRateBlock& rate, double baseline, Pass* fade, bool reverse = false, bool add = false) noexcept;
		std::atomic<bool> _refreeze{false};
		std::atomic<unsigned int> _quiet{0u};
		unsigned int _priorFrames = 0u;
		std::uint32_t _priorEnd = 0u;
		bool _played = false;
		audio::DacRenderContext::Transport _priorTiming{};
		base::PublishedAudioSnapshot<Pass> _pass;
		const VstChain* const _owner; // Enclosing chain, never retained by a pass.
		unsigned int _reference = 0u; // Serialized structural writer only.
	};
}
