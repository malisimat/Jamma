#include "ProgramFx.h"
#include "../vst/RackState.h"

using namespace audio;

float SendGain::Next(float target, unsigned int duration) noexcept
{
	if (_target != target)
	{
		_target = target;
		_remaining = duration;
		_step = (target - _current) / static_cast<float>(duration);
	}
	if (_remaining) _current = --_remaining ? _current + _step : _target;
	return _current;
}

ProgramFx::ProgramFx() :
	_left(constants::MaxBlockSize), _right(constants::MaxBlockSize), _envelope(constants::MaxBlockSize)
{
	Trim.Set(0.25118864f);
}

ProgramFx::~ProgramFx() { ClearAfterDrain(); }

void ProgramFx::ClearAfterDrain()
{
	_active.reset();
	if (auto prior = _rack.exchange(nullptr)) vst::RackState::RetireChain(prior->Chain);
	_rack.collect();
	Trim.ResetRamp();
	Trim.Set(0.25118864f);
	InputPeak = ReturnPeak = 0.f;
	Fault = false;
}

bool ProgramFx::Publish(std::shared_ptr<vst::VstChain> chain, unsigned int rate, unsigned int block)
{
	if (!chain || !rate || !block || chain->NumPlugins() > MaxSlots || !chain->CanProcessProgram()) return false;
	// A structural edit may reuse processors only in their prepared format.
	if (const auto prior = _rack.load(); prior && (prior->Rate != rate || prior->Block != block))
		for (std::size_t i = 0; i < chain->NumPlugins(); ++i)
			if (prior->Chain->ContainsPlugin(chain->GetPlugin(i).get())) return false;
	auto next = std::make_shared<Rack>();
	next->Chain = std::move(chain);
	next->Rate = rate;
	next->Block = block;
	if (auto prior = _rack.exchange(std::move(next)))
		for (std::size_t i = 0; i < prior->Chain->NumPlugins(); ++i)
			if (auto plugin = prior->Chain->GetPlugin(i); plugin && !_rack.load()->Chain->ContainsPlugin(plugin.get()))
				vst::QueueForUiThreadDestroy(std::move(plugin));
	return true;
}

bool ProgramFx::Begin(unsigned int channels, unsigned int frames, unsigned int rate, unsigned int block) noexcept
{
	auto lease = _rack.borrow();
	if (lease.ReadSucceeded() && lease.get() != _active.get())
	{
		_active = std::move(lease);
		++_sendEpoch;
		Trim.ResetRamp();
	}
	_frames = 0;
	if (!_active || !_active->Chain->NumPlugins())
	{
		if (Fault.load() || InputPeak.load() || ReturnPeak.load()) { Fault = false; InputPeak = ReturnPeak = 0.f; }
		return false;
	}
	const bool wasEnabled = _enabled;
	_enabled = _active->Enabled.load();
	if (!_enabled && wasEnabled) ++_sendEpoch;
	const bool ready = channels >= 2 && frames && frames <= block && frames <= _left.size() &&
		_active->Rate == rate && _active->Block == block && _active->Chain->CanProcessProgram();
	Fault.store(!ready);
	if (!ready) { _active->Enabled.store(false); Trim.ResetRamp(); }
	// VST3 needs process() to deliver editor edits even during wet setup.
	if (!ready || (!_enabled && Trim.Silent() && !_active->Chain->PendingProgramEdits()))
	{
		InputPeak = ReturnPeak = 0.f;
		return false;
	}
	_channels = channels;
	_frames = frames;
	_ramp = std::max(1u, rate / 200u);
	std::fill_n(_left.data(), frames, 0.f);
	std::fill_n(_right.data(), frames, 0.f);
	return _enabled;
}

bool ProgramFx::BeginSource(SendGain& send) noexcept
{
	send.Admit(_sendEpoch);
	const auto target = send.Value();
	if (!_frames || !_enabled || (target == 0.f && send.Silent())) return false;
	for (unsigned int i = 0; i < _frames; ++i) _envelope[i] = send.Next(target, _ramp);
	return true;
}

void ProgramFx::Tap(std::span<const unsigned int> outputs, const float* samples, float scale,
	unsigned int count, unsigned int offset) noexcept
{
	for (auto channel : outputs)
	{
		if (channel >= 2) continue;
		auto* dest = (channel ? _right : _left).data() + offset;
		for (unsigned int i = 0; i < count; ++i)
			dest[i] += samples[i] * scale * _envelope[offset + i];
	}
}

void ProgramFx::Finish(float* output, const vst::HostTimeState& time) noexcept
{
	if (!_frames) return;
	float input = 0.f, peak = 0.f;
	for (unsigned int i = 0; i < _frames; ++i)
		input = std::max({input, std::abs(_left[i]), std::abs(_right[i])});
	InputPeak.store(input);
	float* wet[] = {_left.data(), _right.data()};
	auto& chain = *_active->Chain;
	if (!chain.ProcessProgram(wet, _frames, time))
	{
		Fault.store(true);
		_active->Enabled.store(false);
		Trim.ResetRamp();
		ReturnPeak.store(0.f);
		return;
	}
	if (!_enabled && Trim.Silent()) { ReturnPeak.store(0.f); return; }
	const auto trim = _enabled ? Trim.Value() : 0.f;
	for (unsigned int i = 0; i < _frames; ++i)
	{
		const float gain = Trim.Next(trim, _ramp);
		for (auto channel = 0u; channel < 2; ++channel)
		{
			const auto sample = wet[channel][i] * gain;
			peak = std::max(peak, std::abs(sample));
			auto& dry = output[i * _channels + channel];
			if (std::isfinite(dry + sample)) dry += sample;
		}
	}
	ReturnPeak.store(peak);
}
