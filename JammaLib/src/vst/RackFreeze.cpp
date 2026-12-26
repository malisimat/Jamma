#include "RackFreeze.h"
#include "VstChain.h"
#include "../audio/PlaybackDelay.h"
#include "../audio/PlaybackRate.h"
#include <algorithm>
#include <cmath>
#include <new>

using namespace vst;

std::shared_ptr<RackFreeze::Pass> RackFreeze::Prepare(Format layout, std::uint64_t id, std::size_t available)
{
	const auto width = layout.Channels;
	const auto length = layout.Length;
	if (!length || !width || !id || Active() || layout.Latency < 0
		|| layout.Latency > static_cast<int>(audio::PlaybackDelay::MaxDelaySamps)
		|| (std::uint64_t{length} + 2u * Pass::Window) > available / sizeof(float) / width) return {};
	try
	{
		auto pass = std::make_shared<Pass>();
		pass->Id = id;
		pass->Audio.Layout = layout;
		pass->Audio.Reference = _reference;
		if (_owner)
		{
			if ((layout.Grouped ? _owner->PrintLatency() : _owner->GetLatencySamples()) != layout.Latency) return {};
			for (auto slot = std::size_t{0u}; slot < _owner->NumPlugins(); ++slot)
			{
				const auto plugin = _owner->GetPlugin(slot);
				if (!plugin || plugin->IsBypassed() || !plugin->IsLoaded()) return {};
				pass->SlotLatency.push_back(plugin->GetLatencySamples());
				const auto path = layout.Grouped ? _owner->PrintLatency(slot) : _owner->GetLatencySamplesFrom(slot);
				if (path > static_cast<int>(audio::PlaybackDelay::MaxDelaySamps)) return {};
				pass->Audio.SuffixLatency.push_back(path);
			}
		}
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
		// A boundary that wins this race keeps the adopted print.
		auto state = pass->Status.load();
		do
		{
			if (state == State::Frozen) return;
			if (state == State::RestoreRequested || state == State::Warming ||
				(state == State::Releasing && pass->RestoreFailure.load() != Failure::None))
			{
				pass->StopWarm.store(true);
				return;
			}
		} while (!pass->Status.compare_exchange_weak(state, State::Cancelled));
		_pass.store({});
	}
}

bool RackFreeze::Restore()
{
	const auto pass = Current();
	if (!pass || pass->Incomplete || pass->Status.load() != State::Frozen) return false;
	pass->StopWarm.store(false);
	pass->RestoreFailure.store(Failure::None);
	pass->Status.store(State::RestoreRequested, std::memory_order_release);
	return true;
}

bool RackFreeze::Retry(std::uint64_t id)
{
	const auto pass = Current();
	if (!pass || pass->Id != id || pass->Status.load() != State::Discontinuity
		|| pass->Retried.exchange(true)) return false;
	// The audio writer handed back the entire failed pass. The next pass
	// overwrites every frame and both windows before validation may read it.
	pass->History = pass->Following = 0u;
	pass->Expected = -1.0;
	pass->NextDeviceFrame.reset();
	pass->Copied.store(0u);
	pass->Status.store(State::Waiting, std::memory_order_release);
	return true;
}

void RackFreeze::Boundary(bool headroom, bool interrupted, const audio::DacRenderContext::Transport* timing,
	std::uint32_t start, unsigned int frames) noexcept
{
	if (!_played || interrupted || _priorEnd != start || (timing && _priorTiming != *timing))
	{
		_priorFrames = 0u;
		if (timing) _priorTiming = *timing;
	}
	_played = false;
	_priorEnd = start + frames;
	if (!Active()) return;
	auto pass = _pass.borrow();
	if (!pass) return;
	auto state = pass->Status.load();
	if (_priorFrames && state == State::Waiting && pass->Expected < 0.0 && !pass->Retried.load())
	{
		// Always observe a fresh pre-wrap seam window, even on a long-running rack.
		const auto length = pass->Audio.Layout.Length;
		pass->History = (std::min)(_priorFrames, length - (std::min)(length, Pass::Window));
	}
	if (state == State::RestoreRequested || state == State::Warming)
	{
		const bool cancelled = pass->StopWarm.load();
		if (cancelled || interrupted || !headroom)
		{
			pass->RestoreFailure.store(cancelled ? Failure::Cancelled : Failure::Headroom);
			pass->ReleaseBlocks = 0u;
			pass->Status.store(state == State::Warming && pass->Audio.Layout.Midi ? State::Releasing : State::Frozen);
		}
		else if (state == State::RestoreRequested)
		{
			pass->WarmFrames = 0u;
			pass->Status.store(State::Warming);
		}
	}
	else if (state == State::Waiting || state == State::Capturing || state == State::Checking || state == State::Switching)
	{
		if (timing && !pass->Timing) pass->Timing = *timing;
		const bool stale = timing && *pass->Timing != *timing;
		const bool gap = frames && pass->NextDeviceFrame && *pass->NextDeviceFrame != start;
		if (frames) pass->NextDeviceFrame = start + frames;
		if (stale || interrupted || gap)
		{
			const auto failure = stale || interrupted ? State::Changed : State::Discontinuity;
			if (!pass->Status.compare_exchange_strong(state, failure) && state == State::Switching)
				pass->Status.compare_exchange_strong(state, failure);
		}
	}
}

void RackFreeze::Observe(Format layout, double phase, bool stable, bool processed,
	std::span<float* const> channels, unsigned int frames, const audio::PlaybackRateBlock* rate, double baseline) noexcept
{
	auto lease = _pass.borrow();
	if (!lease || !frames) return;
	auto& pass = *lease;
	auto state = pass.Status.load(std::memory_order_acquire);
	if (state == State::Warming)
	{
		const auto& saved = pass.Audio.Layout;
		const bool good = processed && channels.size() == saved.Channels && layout.Latency == saved.Latency
			&& layout.Length == saved.Length && (pass.SampleRate || layout.Source == saved.Source) && std::isfinite(phase);
		const bool cancel = pass.StopWarm.load();
		const bool ready = good && !cancel && pass.WarmFrames >= (std::min)(saved.Length, 88200u);
		if (channels.size() == saved.Channels)
			Render(pass.Audio, channels, frames, phase, rate ? *rate : audio::PlaybackRateBlock{}, baseline, ready, true);
		else for (auto* channel : channels) std::fill_n(channel, frames, 0.0f);
		if (ready) pass.Status.store(State::Live, std::memory_order_release);
		else if (!good || cancel)
		{
			pass.RestoreFailure.store(cancel ? Failure::Cancelled : Failure::Processing);
			pass.ReleaseBlocks = 0u;
			pass.Status.store(saved.Midi ? State::Releasing : State::Frozen);
		}
		else pass.WarmFrames += frames;
		return;
	}
	if (state == State::Releasing && channels.size() == pass.Audio.Layout.Channels)
	{
		Render(pass.Audio, channels, frames, phase, rate ? *rate : audio::PlaybackRateBlock{}, baseline, false);
		if (processed || ++pass.ReleaseBlocks >= 8u)
			pass.Status.compare_exchange_strong(state, processed || pass.RestoreFailure.load() != Failure::None
				? State::Frozen : State::Skipped);
		return;
	}
	if (state != State::Waiting && state != State::Capturing && state != State::Checking && state != State::Switching) return;
	const auto reject = [&](State failure) {
		// Validation may publish Switching concurrently with this last live block.
		if (!pass.Status.compare_exchange_strong(state, failure) && state == State::Switching)
			pass.Status.compare_exchange_strong(state, failure);
	};
	const auto& target = pass.Audio.Layout;
	const auto length = target.Length;
	if (!stable || layout.Length != length || layout.Channels != target.Channels
		|| channels.size() != target.Channels || layout.Source != target.Source
		|| layout.Offset != target.Offset || layout.Latency != target.Latency || !processed)
	{
		reject(processed ? State::Changed : State::Skipped);
		return;
	}
	if (!(phase >= 0.0 && phase < length) || (pass.Expected >= 0.0 && std::abs(phase - pass.Expected) > 1e-7))
	{
		reject(State::Discontinuity);
		return;
	}
	pass.Expected = std::fmod(phase + frames, length);
	if (state == State::Checking) return;
	if (state == State::Switching)
	{
		if (pass.Status.compare_exchange_strong(state, target.Midi ? State::Releasing : State::Frozen))
			Render(pass.Audio, channels, frames, phase, {}, 1.0, true);
		return;
	}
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

bool RackFreeze::CleanSeam(const Pass& pass) noexcept
{
	const auto& print = pass.Audio;
	const auto length = print.Layout.Length;
	const auto window = (std::min)(length, Pass::Window);
	if (pass.Copied.load() != length || pass.Following != window) return false;
	for (const auto value : print.Samples) if (!std::isfinite(value)) return false;
	for (auto channel = 0u; channel < print.Layout.Channels; ++channel)
	{
		const auto* data = print.Samples.data() + std::size_t{channel} * length;
		const auto* before = pass.Before.data() + channel * Pass::Window;
		const auto* after = pass.After.data() + channel * Pass::Window;
		// An intentional attack occurs at the same boundary on the live passes.
		// Reject a new step larger than both natural joins and nearby slopes.
		float slope = 0.0f;
		for (auto i = 0u; i < window; ++i)
		{
			if (!std::isfinite(before[i]) || !std::isfinite(after[i])) return false;
			if (i) slope = (std::max)({slope, std::abs(before[i] - before[i-1]), std::abs(after[i] - after[i-1])});
		}
		const auto last = data[length - 1u];
		const auto natural = (std::max)(std::abs(data[0] - before[window - 1u]), std::abs(after[0] - last));
		if (std::abs(data[0] - last) > natural + 0.5f * slope + 0.001f) return false;
	}
	return true;
}

bool RackFreeze::Validate(std::uint64_t id)
{
	const auto pass = Current();
	auto checking = State::Checking;
	if (!pass || pass->Id != id || pass->Status.load(std::memory_order_acquire) != checking) return false;
	const auto valid = CleanSeam(*pass);
	return pass->Status.compare_exchange_strong(checking, valid ? State::Switching : State::Invalid) && valid;
}

bool RackFreeze::Frozen() const noexcept
{
	const auto state = AudioState();
	return state == State::Frozen || state == State::RestoreRequested;
}

bool RackFreeze::CanSetReference(unsigned int reference) const noexcept
{
	if (!Active()) return true;
	auto pass = _pass.borrow();
	return pass && (pass->Status.load() == State::Live || pass->Audio.Reference == reference);
}

int RackFreeze::FixedLatency(std::size_t start) const noexcept
{
	if (!Active()) return -1;
	auto pass = _pass.borrow();
	if (!pass) return -1;
	const auto state = pass->Status.load();
	if (state != State::Frozen && state != State::RestoreRequested && state != State::Warming && state != State::Releasing)
		return -1;
	if (start == SIZE_MAX) return pass->Audio.Layout.Latency;
	return start < pass->Audio.SuffixLatency.size() ? pass->Audio.SuffixLatency[start] : -1;
}

bool RackFreeze::Compatible(std::size_t slot, int latency) const noexcept
{
	auto pass = _pass.borrow();
	return pass && slot < pass->SlotLatency.size() && pass->SlotLatency[slot] == latency;
}

RackFreeze::State RackFreeze::AudioState() const noexcept
{
	if (!Active()) return State::Live;
	auto lease = _pass.borrow();
	return lease ? lease->Status.load(std::memory_order_acquire) : State::Live;
}

void RackFreeze::Render(const Print& print, std::span<float* const> channels, unsigned int frames,
	double phase, const audio::PlaybackRateBlock& rate, double baseline, bool blend, bool reverse, bool add) noexcept
{
	if (print.Samples.empty() || !std::isfinite(phase))
	{
		if (add) return;
		for (auto* channel : channels) std::fill_n(channel, frames, 0.0f);
		return;
	}
	const auto length = print.Layout.Length;
	auto position = std::fmod(phase - print.Origin, length);
	if (position < 0.0) position += length;
	auto cursor = rate.Cursor();
	for (auto frame = 0u; frame < frames; ++frame)
	{
		if (position >= length) position = std::fmod(position, length);
		const auto first = static_cast<unsigned int>(position);
		const auto next = first + 1u < length ? first + 1u : 0u;
		const auto fraction = static_cast<float>(position - first);
		const auto gain = blend ? static_cast<float>(frame + 1u) / frames : 1.0f;
		for (auto channel = 0u; channel < channels.size(); ++channel)
		{
			const auto* data = print.Samples.data() + std::size_t{channel} * length;
			const auto sample = std::lerp(data[first], data[next], fraction);
			auto& output = channels[channel][frame];
			output = add ? output + sample : !blend ? sample : reverse ? std::lerp(sample, output, gain) : std::lerp(output, sample, gain);
		}
		position += cursor.Next() / baseline;
	}
}

bool RackFreeze::Read(std::span<float* const> channels, unsigned int frames, double phase,
	const audio::PlaybackRateBlock& rate, double baseline, bool add) noexcept
{
	auto lease = _pass.borrow();
	if (!lease) return false;
	const auto state = lease->Status.load(std::memory_order_acquire);
	if (state != State::Frozen && state != State::RestoreRequested) return false;
	if (channels.size() != lease->Audio.Layout.Channels)
	{
		for (auto* channel : channels) std::fill_n(channel, frames, 0.0f);
		return true;
	}
	Render(lease->Audio, channels, frames, phase, rate, baseline, false, false, add);
	return true;
}
