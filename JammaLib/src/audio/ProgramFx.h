#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <span>
#include "../base/PublishedAudioSnapshot.h"
#include "../vst/VstChain.h"

namespace audio
{
	// The target belongs to the source. Only the DAC reader advances the ramp.
	class SendGain
	{
	public:
		void Set(float gain) noexcept
		{
			if (std::isfinite(gain)) _requested.store(std::clamp(gain, 0.f, 1.f));
		}
		float Value() const noexcept { return _requested.load(); }
		void ResetRamp() noexcept { _current = _target = _step = 0.f; _remaining = 0; }
		float Next(float target, unsigned int duration) noexcept;
		void Admit(std::uint64_t epoch) noexcept
		{
			if (_epoch != epoch) { _epoch = epoch; ResetRamp(); }
		}
		bool Silent() const noexcept { return _current == 0.f && !_remaining; }
	private:
		std::atomic<float> _requested{0.f};
		float _current = 0.f, _target = 0.f, _step = 0.f;
		unsigned int _remaining = 0;
		std::uint64_t _epoch = 0;
	};

	class ProgramFx
	{
	public:
		static constexpr unsigned int MaxSlots = 8;
		struct Rack
		{
			std::shared_ptr<vst::VstChain> Chain;
			unsigned int Rate = 0, Block = 0;
			std::atomic<bool> Enabled{false};
		};
		// Structural writers and collection serialized by the Scene lock.
		// A chain is sealed before publication. Slot edits build a new chain.
		bool Publish(std::shared_ptr<vst::VstChain> chain, unsigned int rate, unsigned int block);
		auto Current() const { return _rack.load(); }
		void Collect() { _rack.collect(); }
		void ClearAfterDrain();
		~ProgramFx();
		SendGain Trim;
		std::atomic<float> InputPeak{0.f}, ReturnPeak{0.f};
		std::atomic<bool> Fault{false};

		ProgramFx();
		// One audio reader. BeginSource reuses the same envelope across all buses.
		bool Begin(unsigned int channels, unsigned int frames, unsigned int rate, unsigned int block) noexcept;
		bool BeginSource(SendGain& send) noexcept;
		void Tap(std::span<const unsigned int> outputs, const float* samples, float scale,
			unsigned int count, unsigned int offset) noexcept;
		void Finish(float* output, const vst::HostTimeState& time) noexcept;
	private:
		base::PublishedAudioSnapshot<Rack> _rack;
		base::PublishedAudioSnapshot<Rack>::Lease _active;
		std::vector<float> _left, _right, _envelope;
		unsigned int _channels = 0, _frames = 0, _ramp = 1;
		bool _enabled = false;
		std::uint64_t _sendEpoch = 1;
	};
}
