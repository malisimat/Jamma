#include "ProgramFx.h"
#include "../midi/MidiLoop.h"
#include "../engine/LoopTake.h"
#include "../vst/RackState.h"

using namespace audio;

void SendGain::Schedule(float gain, std::uint32_t sample, bool insert, std::uint64_t ticket) noexcept
{
	if (!std::isfinite(gain)) return;
	const auto serial = (_latest.load(std::memory_order_relaxed) >> 32) + 1;
	const auto word = (serial << 32) | std::bit_cast<std::uint32_t>(std::clamp(gain, 0.f, 1.f));
	if (!_edges.Push({word, sample, insert ? ticket : 0})) _overflowTime.store((serial << 32) | sample);
	_latest.store(word, std::memory_order_release);
}

void SendGain::Render(float* envelope, unsigned int frames, unsigned int ramp, std::uint32_t start) noexcept
{
	const auto latest = _latest.load(std::memory_order_acquire);
	unsigned int at = 0;
	const auto advance = [&](unsigned int end) {
		while (at < end) envelope[at++] = Next(_applied, ramp);
	};
	Edge edge{};
	const auto closed = _closed.load();
	bool first = true;
	for (auto left = _edges.Size(); left && _consumed != latest && _edges.Peek(edge); --left)
	{
		if (static_cast<std::int32_t>((edge.Word >> 32) - (latest >> 32)) > 0) break;
		if (closed && static_cast<std::int32_t>((edge.Word >> 32) - (closed >> 32)) <= 0)
		{
			_edges.Pop(edge);
			_applied = 0;
			_consumed = edge.Word;
			continue;
		}
		if (edge.Sample && static_cast<std::int32_t>(edge.Sample - start) >= static_cast<std::int32_t>(frames))
		{
			advance(frames);
			return;
		}
		_edges.Pop(edge);
		if (edge.Sample && first && static_cast<std::int32_t>(edge.Sample - start) < 0) start = edge.Sample;
		first = false;
		const auto delta = edge.Sample ? static_cast<std::int32_t>(edge.Sample - start) : 0;
		if (delta > 0) advance(std::min(frames - 1u, static_cast<unsigned int>(delta)));
		midi::ControlBlock::Applied(edge.Ticket, static_cast<int>(at));
		if (edge.Sample || edge.Ticket) _hold = ramp * 160;
		_consumed = edge.Word;
		_applied = std::bit_cast<float>(static_cast<std::uint32_t>(edge.Word));
	}
	const auto overflow = _overflowTime.load();
	if (_consumed != latest && (overflow >> 32) == (latest >> 32) &&
		static_cast<std::uint32_t>(overflow) && static_cast<std::int32_t>(overflow - start) >= static_cast<std::int32_t>(frames))
	{
		advance(frames);
		return;
	}
	if (_consumed != latest) _applied = std::bit_cast<float>(static_cast<std::uint32_t>(latest));
	_consumed = latest;
	advance(frames);
}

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
	Trim.SeedAfterDrain(0.25118864f);
}

ProgramFx::~ProgramFx() { ClearAfterDrain(); }

void ProgramFx::ClearAfterDrain()
{
	_active.reset();
	if (auto prior = _rack.exchange(nullptr)) vst::RackState::RetireChain(prior->Chain);
	_rack.collect();
	Automation.Reset();
	Configuration = {};
	Trim.ClearAfterDrain();
	Trim.SeedAfterDrain(0.25118864f);
	InputPeak = ReturnPeak = 0.f;
	Fault = false;
}

bool ProgramFx::Publish(std::shared_ptr<vst::VstChain> chain, unsigned int rate, unsigned int block)
{
	if (!chain || !rate || !block || chain->NumPlugins() > MaxSlots || !chain->CanProcessProgram()) return false;
	// A structural edit may reuse processors only in their prepared format.
	if (const auto prior = _rack.load(); prior && (prior->Killed.load() || prior->Rate != rate || prior->Block != block))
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

bool ProgramFx::Begin(unsigned int channels, unsigned int frames, unsigned int rate, unsigned int block, std::uint32_t start) noexcept
{
	_start = start;
	Automation.Begin();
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
	_enabled = _active->Enabled.load() && !_active->Killed.load();
	if (!_enabled && wasEnabled) ++_sendEpoch;
	const bool ready = channels >= 2 && frames && frames <= block && frames <= _left.size() &&
		_active->Rate == rate && _active->Block == block && _active->Chain->CanProcessProgram();
	Fault.store(!ready);
	if (!ready) { _active->Enabled.store(false); Trim.ResetRamp(); }
	// VST3 needs process() to deliver editor edits even during wet setup.
	if (!ready || (!_enabled && Trim.Silent() && (_active->Killed.load() || !_active->Chain->PendingProgramEdits())))
	{
		_active->Quiet.store(true);
		InputPeak = ReturnPeak = 0.f;
		return false;
	}
	_active->Quiet.store(false);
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
	if (!_frames || !_enabled) return false;
	if (send.Replay(Automation.For(send), _envelope.data(), _frames, _ramp, _start)) return true;
	if (target == 0.f && send.Silent() && !send.Pending()) return false;
	send.Render(_envelope.data(), _frames, _ramp, _start);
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
	Automation.Parameters(chain, _start, _frames);
	if (!chain.ProcessProgram(wet, _frames, time))
	{
		Fault.store(true);
		_active->Enabled.store(false);
		Trim.ResetRamp();
		ReturnPeak.store(0.f);
		return;
	}
	if (!_enabled && Trim.Silent()) { ReturnPeak.store(0.f); return; }
	if (_enabled && !Trim.Replay(Automation.For(Trim), _envelope.data(), _frames, _ramp, _start)) Trim.Render(_envelope.data(), _frames, _ramp, _start);
	for (unsigned int i = 0; i < _frames; ++i)
	{
		const float gain = _enabled ? _envelope[i] : Trim.Next(0.f, _ramp);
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

bool ProgramFx::Capture(io::JamFile::Performance& out) const
{
	out = Configuration;
	out.Trim = Trim.Value();
	const auto rack = Current();
	if (!rack) return true; // retain the original unavailable chain
	out.Enabled = rack->Enabled.load() && !rack->Killed.load();
	return vst::RackState::CaptureEntries(*rack->Chain, out.Slots) && rack == Current();
}

bool ProgramFx::Restore(io::JamFile::Performance settings, unsigned int rate, unsigned int block)
{
	Configuration = std::move(settings);
	Trim.SeedAfterDrain(Configuration.Trim);
	if (Configuration.Slots.empty()) return true;
	vst::RackGroupLoad load;
	load.Configuration.Entries = Configuration.Slots;
	load.TargetFormat = {static_cast<float>(rate), block, 2};
	if (!rate || !block || !load.PrepareOnUiThread() || !Publish(load.PreparedChain, rate, block)) return false;
	load.Installed = true;
	Current()->Enabled.store(Configuration.Enabled);
	return true;
}

bool SendGain::Replay(const midi::PerformanceAutomation::Route* route, float* out, unsigned frames,
	unsigned ramp, std::uint32_t start) noexcept
{
	if (_hold) { _hold -= std::min(frames, _hold); return false; }
	if (!route || Pending()) return false;
	const auto points = route->Lane->PublishedPoints.borrow();
	if (!points || !points->PointCount) return false;
	const auto begin = points->Points.begin();
	const auto end = begin + points->PointCount;
	// Zero-order hold, including across the seam. Binary search is bounded
	// by the 512-point lane cap. Each edge starts the same ramp as live input.
	const auto length = static_cast<double>(route->Length);
	double source = route->Phase(start, 0) * length;
	const bool rated = route->Take->HasPlaybackRateBlock();
	auto cursor = route->Take->MidiRateCursor();
	for (unsigned i = 0; i < frames; ++i)
	{
		const auto phase = static_cast<float>(source / length);
		source += rated ? cursor.Next() : 1.0;
		if (source >= length) source = std::fmod(source, length);
		const auto after = std::upper_bound(begin, end, phase, [](float frac, const auto& point) { return frac < point.first; });
		_applied = (after == begin ? end - 1 : after - 1)->second;
		out[i] = Next(_applied, ramp);
	}
	_readback.store((_consumed & 0xffffffff00000000ull) | std::bit_cast<std::uint32_t>(_applied) | 0x80000000u);
	return true;
}
