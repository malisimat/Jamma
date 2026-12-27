#include "RackFreeze.h"
#include "VstChain.h"
#include "../audio/PlaybackDelay.h"
#include "../audio/PlaybackRate.h"
#include <algorithm>
#include <cmath>
#include <new>

using namespace vst;

unsigned int RackFreeze::Format::CaptureFrames() const noexcept
{
	if (!(Step > 0.0) || !std::isfinite(Step)) return 0u;
	const auto frames = std::ceil(Length / Step);
	return frames <= UINT_MAX ? static_cast<unsigned int>(frames) : 0u;
}

std::shared_ptr<RackFreeze::Pass> RackFreeze::Prepare(Format layout, std::uint64_t id, std::size_t available)
{
	const auto width = layout.Channels;
	const auto length = layout.CaptureFrames();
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

void RackFreeze::Invalidate(bool retry) noexcept
{
	auto pass = _pass.borrow();
	if (!pass) return;
	if (retry) _refreeze.store(true);
	pass->Invalidated.store(true, std::memory_order_release);
}

void RackFreeze::CheckInputs(std::uint64_t revision) noexcept
{
	auto pass = _pass.borrow();
	if (!pass) return;
	auto expected = pass->Audio.Layout.Inputs;
	if (pass->SampleRate)
	{
		expected = pass->ReopenedInputs.load(std::memory_order_acquire);
		if (!expected && pass->ReopenedInputs.compare_exchange_strong(expected, revision)) return;
	}
	if (expected && expected != revision)
		pass->Invalidated.store(true, std::memory_order_release);
}

void RackFreeze::_Retire()
{
	std::erase_if(_retired, [](const auto& entry) { return entry.expired(); });
	if (auto pass = _pass.exchange({})) _retired.emplace_back(pass);
}

std::size_t RackFreeze::RetainedBytes() const
{
	const auto bytes = [](const auto& pass) {
		return pass ? (pass->Audio.Samples.capacity() + pass->Before.capacity() + pass->After.capacity()) * sizeof(float) : 0u;
	};
	auto total = bytes(Current());
	for (const auto& entry : _retired) total += bytes(entry.lock());
	return total;
}

void RackFreeze::Cancel()
{
	if (const auto pass = Current())
	{
		// A boundary that wins this race keeps the adopted print.
		auto state = pass->Status.load();
		for (;;)
		{
			if (state == State::Frozen) return;
			if (state == State::RestoreRequested || state == State::FadingOut) return;
			if (state == State::FadingIn || state == State::Releasing)
			{
				if (pass->Status.compare_exchange_weak(state, State::RestoreRequested)) return;
				continue;
			}
			if (pass->Status.compare_exchange_weak(state, State::Cancelled)) break;
		}
		_Retire();
	}
}

bool RackFreeze::Restore()
{
	const auto pass = Current();
	if (!pass || pass->Incomplete || pass->Status.load() != State::Frozen) return false;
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

void RackFreeze::LiveInput(bool active, unsigned int frames) noexcept
{
	const auto prior = _quiet.load(std::memory_order_relaxed);
	_quiet.store(active ? 0u : (std::min)(prior, UINT_MAX - frames) + frames, std::memory_order_relaxed);
	if (!active || !Active()) return;
	auto pass = _pass.borrow();
	if (!pass) return;
	auto state = pass->Status.load();
	if (state == State::FadingIn)
	{
		// Recorded feeds are still joined. Reverse from the current gain and
		// hand the pass back only after its last audible sample.
		if (pass->Status.compare_exchange_strong(state, State::FadingOut)) pass->LiveReversal = true;
		return;
	}
	if (state != State::Waiting && state != State::Capturing && state != State::Checking && state != State::Switching) return;
	// The validator may finish during dispatch. Neither version may be adopted.
	if (!pass->Status.compare_exchange_strong(state, State::Interrupted) && state == State::Switching)
		pass->Status.compare_exchange_strong(state, State::Interrupted);
}

void RackFreeze::Boundary(bool, bool interrupted, const audio::DacRenderContext::Transport* timing,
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
	if (pass->Invalidated.load(std::memory_order_acquire))
	{
		if (state == State::Frozen || state == State::FadingIn || state == State::Releasing || state == State::RestoreRequested)
			pass->Status.store(State::FadingOut);
		else if (state != State::Live && state != State::FadingOut) pass->Status.store(State::Changed);
		return;
	}
	if (_priorFrames && state == State::Waiting && pass->Expected < 0.0 && !pass->Retried.load())
	{
		// Always observe a fresh pre-wrap seam window, even on a long-running rack.
		const auto length = pass->Audio.Layout.CaptureFrames();
		pass->History = (std::min)(_priorFrames, length - (std::min)(length, Pass::Window));
	}
	if (state == State::RestoreRequested)
		pass->Status.compare_exchange_strong(state, State::FadingOut);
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
	if (state == State::FadingIn || state == State::FadingOut)
	{
		const auto& saved = pass.Audio.Layout;
		const bool reverse = state == State::FadingOut;
		if (channels.size() != saved.Channels || !std::isfinite(phase))
		{
			pass.Status.store(State::Changed);
			return;
		}
		if (!processed && reverse && !pass.LiveReversal && !pass.Invalidated.load())
		{
			pass.RestoreFailure.store(Failure::Processing);
			pass.Status.store(saved.Midi ? State::Releasing : State::Frozen);
			Render(pass.Audio, channels, frames, phase, rate ? *rate : audio::PlaybackRateBlock{}, baseline, nullptr);
			return;
		}
		Render(pass.Audio, channels, frames, phase, rate ? *rate : audio::PlaybackRateBlock{}, baseline, &pass, reverse);
		if (reverse && !pass.FadePosition)
			pass.Status.compare_exchange_strong(state, pass.LiveReversal ? State::Interrupted : State::Live);
		if (!reverse && pass.FadePosition >= (std::max)(1u, saved.Rate / 200u))
			pass.Status.compare_exchange_strong(state, saved.Midi ? State::Releasing : State::Frozen);
		return;
	}
	if (state == State::Releasing && channels.size() == pass.Audio.Layout.Channels)
	{
		Render(pass.Audio, channels, frames, phase, rate ? *rate : audio::PlaybackRateBlock{}, baseline, nullptr, false, !QuietFrames());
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
	const auto step = rate ? rate->InitialRate * rate->SourceScale / baseline : 1.0;
	if (!stable || (rate && !rate->IsConstant()) || step != target.Step || layout.Length != target.Length || layout.Channels != target.Channels
		|| channels.size() != target.Channels || layout.Source != target.Source
		|| layout.Offset != target.Offset || layout.Latency != target.Latency || !processed)
	{
		reject(processed ? State::Changed : State::Skipped);
		return;
	}
	const auto difference = std::abs(phase - pass.Expected);
	if (!(phase >= 0.0 && phase < target.Length) || (pass.Expected >= 0.0
		&& (std::min)(difference, target.Length - difference) > audio::SourcePhaseCorrection::PositionTolerance))
	{
		reject(State::Discontinuity);
		return;
	}
	pass.Expected = std::fmod(phase + frames * step, target.Length);
	if (state == State::Checking) return;
	if (state == State::Switching)
	{
		if (pass.Invalidated.load()) return reject(State::Changed);
		if (pass.Status.compare_exchange_strong(state, State::FadingIn))
		{
			Render(pass.Audio, channels, frames, phase, rate ? *rate : audio::PlaybackRateBlock{}, baseline, &pass);
			state = State::FadingIn;
			if (pass.FadePosition >= (std::max)(1u, target.Rate / 200u))
				pass.Status.compare_exchange_strong(state, target.Midi ? State::Releasing : State::Frozen);
		}
		return;
	}
	const auto length = target.CaptureFrames();
	const auto window = (std::min)(length, Pass::Window);
	unsigned int start = 0u;
	if (state == State::Waiting)
	{
		// Wait for one continuous source period, then the first sample on or
		// after a wrap. Keep just the final window of preceding live audio.
		const auto left = length - pass.History;
		const auto readyPhase = std::fmod(phase + left * step, target.Length);
		const auto untilWrap = readyPhase < step ? 0.0 : std::ceil((target.Length - readyPhase) / step);
		start = static_cast<unsigned int>((std::min)(left + untilWrap, static_cast<double>(frames)));
		const auto keep = (std::min)(window, start);
		for (auto channel = 0u; keep && channel < target.Channels; ++channel)
		{
			auto* before = pass.Before.data() + channel * Pass::Window;
			std::move(before + keep, before + window, before);
			std::copy_n(channels[channel] + start - keep, keep, before + window - keep);
		}
		pass.History += (std::min)(left, start);
		if (start == frames) return;
		pass.Audio.Origin = std::fmod(phase + start * step, target.Length);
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

bool RackFreeze::CleanSeam(Pass& pass) noexcept
{
	auto& print = pass.Audio;
	const auto length = print.Layout.CaptureFrames();
	const auto window = (std::min)(length, Pass::Window);
	if (!length || !print.Layout.Channels || print.Samples.size() != std::size_t{length} * print.Layout.Channels
		|| pass.Before.size() != std::size_t{Pass::Window} * print.Layout.Channels || pass.After.size() != pass.Before.size()
		|| pass.Copied.load() != length || pass.Following != window) return false;
	for (const auto value : print.Samples) if (!std::isfinite(value)) return false;
	for (auto channel = 0u; channel < print.Layout.Channels; ++channel)
	{
		auto* data = print.Samples.data() + std::size_t{channel} * length;
		const auto* before = pass.Before.data() + channel * Pass::Window;
		const auto* after = pass.After.data() + channel * Pass::Window;
		// An intentional attack occurs at the same boundary on the live passes.
		// Blend only a new step, leaving repeatable attacks intact.
		float slope = 0.0f;
		for (auto i = 0u; i < window; ++i)
		{
			if (!std::isfinite(before[i]) || !std::isfinite(after[i])) return false;
			if (i) slope = (std::max)({slope, std::abs(before[i] - before[i-1]), std::abs(after[i] - after[i-1])});
		}
		const auto last = data[length - 1u];
		const auto natural = (std::max)(std::abs(data[0] - before[window - 1u]), std::abs(after[0] - last));
		if (std::abs(data[0] - last) > natural + 0.5f * slope + 0.001f)
			for (auto i = 0u; i < window; ++i)
				data[i] = std::lerp(after[i], data[i], static_cast<float>(i) / window);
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
	if (state != State::Frozen && state != State::RestoreRequested && state != State::FadingOut && state != State::FadingIn && state != State::Releasing)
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
	double phase, const audio::PlaybackRateBlock& rate, double baseline, Pass* fade, bool reverse, bool add) noexcept
{
	if (print.Samples.empty() || !std::isfinite(phase))
	{
		if (add) return;
		for (auto* channel : channels) std::fill_n(channel, frames, 0.0f);
		return;
	}
	const auto length = print.Layout.CaptureFrames();
	// The stored last frame may cover only part of a sample. Wrap on
	// the exact source period so rounding never moves the next downbeat.
	const auto period = print.Layout.Length / print.Layout.Step;
	auto position = std::fmod(phase - print.Origin, print.Layout.Length) / print.Layout.Step;
	if (position < 0.0) position += period;
	auto cursor = rate.Cursor();
	for (auto frame = 0u; frame < frames; ++frame)
	{
		if (position >= period) position = std::fmod(position, period);
		const auto first = static_cast<unsigned int>(position);
		const auto next = first + 1u < length ? first + 1u : 0u;
		const auto fraction = static_cast<float>((position - first) / (next ? 1.0 : period - first));
		const auto duration = (std::max)(1u, print.Layout.Rate / 200u);
		if (fade)
		{
			if (reverse) fade->FadePosition -= fade->FadePosition != 0;
			else fade->FadePosition = (std::min)(duration, fade->FadePosition + 1u);
		}
		const auto gain = fade ? static_cast<float>(fade->FadePosition) / duration : 1.0f;
		for (auto channel = 0u; channel < channels.size(); ++channel)
		{
			auto* data = print.Samples.data() + std::size_t{channel} * length;
			const auto sample = std::lerp(data[first], data[next], fraction);
			auto& output = channels[channel][frame];
			output = add ? output + sample : !fade ? sample : std::lerp(output, sample, gain);
		}
		position += cursor.Next() / (baseline * print.Layout.Step);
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
	Render(lease->Audio, channels, frames, phase, rate, baseline, nullptr, false, add);
	return true;
}
