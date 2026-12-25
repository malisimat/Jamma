#include "RackFreeze.h"
#include <algorithm>
#include <cmath>
#include <new>

using namespace vst;

std::shared_ptr<RackFreeze::Pass> RackFreeze::Prepare(Format layout, std::uint64_t id, std::size_t available)
{
	const auto width = layout.Channels;
	const auto length = layout.Length;
	if (!length || !width || !id || Active() || layout.Latency != 0
		|| (std::uint64_t{length} + 2u * Pass::Window) > available / sizeof(float) / width) return {};
	try
	{
		auto pass = std::make_shared<Pass>();
		pass->Id = id;
		pass->Audio.Layout = layout;
		pass->Audio.Samples.resize(std::size_t{length} * width);
		pass->Before.resize(std::size_t{Pass::Window} * width);
		pass->After.resize(pass->Before.size());
		_pass.store(pass);
		return pass;
	}
	catch (const std::bad_alloc&) { return {}; }
}

void RackFreeze::Cancel()
{
	if (const auto pass = Current())
	{
		pass->Status.store(State::Cancelled, std::memory_order_release);
		_pass.store({});
	}
}

void RackFreeze::Observe(Format layout, double phase, bool stable, bool processed,
	std::span<float* const> channels, unsigned int frames) noexcept
{
	auto lease = _pass.borrow();
	if (!lease || !frames) return;
	auto& pass = *lease;
	auto state = pass.Status.load(std::memory_order_acquire);
	if (state != State::Waiting && state != State::Capturing) return;
	const auto& target = pass.Audio.Layout;
	const auto length = target.Length;
	if (!stable || layout.Length != length || layout.Channels != target.Channels
		|| channels.size() != target.Channels || layout.Source != target.Source
		|| layout.Offset != target.Offset || layout.Latency != target.Latency || !processed)
	{
		pass.Status.compare_exchange_strong(state, processed ? State::Changed : State::Skipped);
		return;
	}
	if (!(phase >= 0.0 && phase < length) || (pass.Expected >= 0.0 && std::abs(phase - pass.Expected) > 1e-7))
	{
		pass.Status.compare_exchange_strong(state, State::Discontinuity);
		return;
	}
	pass.Expected = std::fmod(phase + frames, length);
	const auto window = (std::min)(length, Pass::Window);
	unsigned int start = 0u;
	if (state == State::Waiting)
	{
		// Wait for one continuous source period, then the first sample on or
		// after a wrap. Keep just the final window of preceding live audio.
		const auto head = static_cast<unsigned int>(phase);
		const auto left = length - pass.History;
		const auto untilWrap = (length - head) % length;
		const auto offset = std::uint64_t{untilWrap} + (untilWrap < left ? length : 0u);
		start = static_cast<unsigned int>((std::min)(offset, std::uint64_t{frames}));
		const auto keep = (std::min)(window, start);
		for (auto channel = 0u; keep && channel < target.Channels; ++channel)
		{
			auto* before = pass.Before.data() + channel * Pass::Window;
			std::move(before + keep, before + window, before);
			std::copy_n(channels[channel] + start - keep, keep, before + window - keep);
		}
		pass.History += (std::min)(left, start);
		if (start == frames) return;
		pass.Audio.Origin = phase - head;
		if (!pass.Status.compare_exchange_strong(state, State::Capturing)) return;
		state = State::Capturing;
	}
	const auto copied = pass.Copied.load(std::memory_order_relaxed);
	const auto count = (std::min)(frames - start, length - copied);
	const auto tail = (std::min)(frames - start - count, window - pass.Following);
	for (auto channel = 0u; channel < target.Channels; ++channel)
	{
		auto* source = channels[channel] + start;
		std::copy_n(source, count, pass.Audio.Samples.data() + std::size_t{channel} * length + copied);
		std::copy_n(source + count, tail, pass.After.data() + channel * Pass::Window + pass.Following);
	}
	pass.Copied.store(copied + count, std::memory_order_release);
	pass.Following += tail;
	if (pass.Following == window) pass.Status.compare_exchange_strong(state, State::Checking);
}
