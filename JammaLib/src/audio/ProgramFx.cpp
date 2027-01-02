#include "ProgramFx.h"
#include "PlaybackDelay.h"
#include <stdexcept>
#include "../midi/MidiLoop.h"
#include "../engine/LoopTake.h"
#include "../vst/RackState.h"

using namespace audio;

void SendGain::Schedule(float gain, std::uint32_t sample, bool insert, std::uint64_t ticket, bool manual) noexcept
{
	if (!std::isfinite(gain)) return;
	const auto serial = (_latest.load(std::memory_order_relaxed) >> 32) + 1;
	const auto word = (serial << 32) | std::bit_cast<std::uint32_t>(std::clamp(gain, 0.f, 1.f));
	if (!_edges.Push({word, sample, insert ? ticket : 0, manual}))
		_overflowTime.store((word & OverflowSerial) | (manual ? OverflowManual : 0) | sample, std::memory_order_release);
	_latest.store(word, std::memory_order_release);
}

void SendGain::Render(float* envelope, unsigned int frames, unsigned int ramp, std::uint32_t start) noexcept
{
	const auto latest = _latest.load(std::memory_order_acquire);
	unsigned int at = 0;
	const auto advance = [&](unsigned int end) {
		while (at < end) envelope[at++] = Next(_applied, ramp);
	};
	// Manual events carry real clock samples, including zero at wrap.
	// Non-manual Set() calls take effect immediately.
	auto queued = _edges.Size();
	// Schedule publishes the queue tail first. Restrict both the deadline
	// search and consumption to the same committed serial, even at wrap.
	while (queued && static_cast<std::int32_t>((_edges.At(queued - 1).Word >> 32) - (latest >> 32)) > 0) --queued;
	// A full ring retains only the final movement, without an Insert
	// ticket. If a newer writer replaced its time, defer until the next
	// block. Otherwise include it in the same deadline and ramp logic.
	Edge fallback{};
	auto count = queued;
	if (_consumed != latest && (!queued || _edges.At(queued - 1).Word != latest))
	{
		const auto time = _overflowTime.load(std::memory_order_acquire);
		if ((time & OverflowSerial) == (latest & OverflowSerial))
		{
			fallback = {latest, static_cast<std::uint32_t>(time), 0, (time & OverflowManual) != 0};
			++count;
		}
	}
	const auto planned = [&](std::size_t i) -> const Edge& { return i < queued ? _edges.At(i) : fallback; };
	// Preserve spacing within a late throw, bounded by the first real
	// deadline. Never rebase the block clock or move a current edge.
	std::uint32_t lateOrigin = start;
	unsigned lateLimit = frames ? frames - 1 : 0;
	if (!_resumed && count && planned(0).Manual && static_cast<std::int32_t>(planned(0).Sample - start) < 0)
	{
		lateOrigin = planned(0).Sample;
		for (std::size_t i = 1; i < count; ++i)
		{
			const auto& next = planned(i);
			const auto offset = next.Manual ? static_cast<std::int32_t>(next.Sample - start) : 0;
			if (offset < 0) continue;
			lateLimit = std::min(lateLimit, static_cast<unsigned>(offset));
			break;
		}
	}
	for (std::size_t i = 0; i < count; ++i)
	{
		Edge edge = i < queued ? _edges.At(0) : fallback;
		if (edge.Manual && static_cast<std::int32_t>(edge.Sample - start) >= static_cast<std::int32_t>(frames))
		{
			advance(frames);
			return;
		}
		if (i < queued) _edges.Pop(edge);
		// A throw made while muted or hidden must not start a new tail
		// or leave an Insert receipt on the first audible block.
		if (_resumed && edge.Manual && static_cast<std::int32_t>(edge.Sample - start) < 0)
		{
			_consumed = edge.Word;
			_applied = std::bit_cast<float>(static_cast<std::uint32_t>(edge.Word));
			continue;
		}
		const auto delta = edge.Manual ? static_cast<std::int32_t>(edge.Sample - start) : 0;
		if (delta < 0)
		{
			const auto relative = static_cast<std::int32_t>(edge.Sample - lateOrigin);
			if (relative > 0) advance(std::min(lateLimit, static_cast<unsigned>(relative)));
		}
		else advance(static_cast<unsigned>(delta));
		midi::ControlBlock::Applied(edge.Ticket, static_cast<int>(at));
		if (edge.Manual) _hold = ramp * 160;
		_consumed = edge.Word;
		_applied = std::bit_cast<float>(static_cast<std::uint32_t>(edge.Word));
	}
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

ProgramFx::ProgramFx(bool serial) : _serial(serial),
	_left(constants::MaxBlockSize), _right(constants::MaxBlockSize), _envelope(constants::MaxBlockSize)
{
	Trim.SeedAfterDrain(0.25118864f);
}

ProgramFx::~ProgramFx() { ClearAfterDrain(); }

void ProgramFx::Link(ProgramFx& master, std::atomic<unsigned>& programDelay) noexcept
{
	_partner = &master;
	master._partner = this;
	_programDelay = master._programDelay = &programDelay;
}

void ProgramFx::ClearAfterDrain()
{
	_active.reset();
	const auto previous = _latency.exchange(0);
	if (_programDelay) _programDelay->fetch_sub(previous);
	_formatDirty = false;
	if (auto prior = _rack.exchange(nullptr)) vst::RackState::RetireChain(prior->Chain);
	_rack.collect();
	Automation.Reset();
	Configuration = {};
	ParkedReason.clear();
	_rejectedFormat.reset();
	_deviceRejected = false;
	MonitorSend.SeedAfterDrain(0.f);
	Trim.SeedAfterDrain(0.25118864f);
	InputPeak = ReturnPeak = 0.f;
	Fault = false;
}

ProgramFx::Alignment::Alignment(unsigned delay, unsigned channels, unsigned capacity) :
	Channels(channels), Capacity(std::max(delay, capacity)), Delay(delay), Previous(delay),
	Dry((static_cast<size_t>(Capacity) + 1) * channels), Click(static_cast<size_t>(Capacity) + 1) {}

void ProgramFx::Alignment::SetDelay(unsigned delay, unsigned ramp) noexcept
{
	if (delay == Delay) return;
	Previous = Delay;
	Delay = delay;
	Ramp = std::max(1u, ramp);
	DryTransition = ClickTransition = Ramp;
}

void ProgramFx::Alignment::Process(float* output, unsigned frames) noexcept
{
	const auto length = static_cast<size_t>(Capacity) + 1;
	for (unsigned i = 0; i < frames; ++i)
	{
		const auto mix = DryTransition ? 1.f - static_cast<float>(--DryTransition) / Ramp : 1.f;
		const auto currentFrame = (DryHead + length - Delay) % length;
		const auto priorFrame = (DryHead + length - Previous) % length;
		for (unsigned c = 0; c < Channels; ++c)
		{
			auto& sample = output[static_cast<size_t>(i) * Channels + c];
			Dry[DryHead * Channels + c] = sample;
			const auto current = Dry[currentFrame * Channels + c];
			const auto prior = Dry[priorFrame * Channels + c];
			sample = std::lerp(prior, current, mix);
		}
		if (++DryHead == length) DryHead = 0;
	}
}

void ProgramFx::Alignment::DelayClick(float* mono, unsigned frames) noexcept
{
	for (unsigned i = 0; i < frames; ++i)
	{
		Click[ClickHead] = mono[i];
		const auto mix = ClickTransition ? 1.f - static_cast<float>(--ClickTransition) / Ramp : 1.f;
		mono[i] = std::lerp(Click[(ClickHead + Click.size() - Previous) % Click.size()],
			Click[(ClickHead + Click.size() - Delay) % Click.size()], mix);
		if (++ClickHead == Click.size()) ClickHead = 0;
	}
}

void ProgramFx::DelayClick(float* mono, unsigned frames) noexcept
{
	if (_active && _active->Delay && frames == _alignFrames) _active->Delay->DelayClick(mono, frames);
}

bool ProgramFx::Publish(std::shared_ptr<vst::VstChain> chain, unsigned int rate, unsigned int block, Geometry format)
{
	std::shared_ptr<Rack> next;
	if (!_Prepare(std::move(chain), rate, block, format, next)) return false;
	_Install(std::move(next), format.Drained);
	return true;
}

unsigned ProgramFx::_HistoryFrames(unsigned channels) noexcept
{
	return static_cast<unsigned>((32u * 1024u * 1024u / sizeof(float)) /
		(static_cast<std::uint64_t>(channels) + 1));
}

bool ProgramFx::_DelayFits(unsigned latency, unsigned rate, Geometry format) noexcept
{
	const auto total = static_cast<std::uint64_t>(format.Channels < 2 ? 0u : latency) + format.OtherDelay;
	// Both rings need one extra frame, including at zero processing delay.
	return total <= PlaybackDelay::MaxDelaySamps && total <= rate / 2 &&
		total + 2 <= _HistoryFrames(format.Channels);
}

bool ProgramFx::_Prepare(std::shared_ptr<vst::VstChain> chain, unsigned rate, unsigned block, Geometry format, std::shared_ptr<Rack>& next, bool pairing)
{
	if (!chain || !rate || !block || block > constants::MaxBlockSize || chain->NumPlugins() > MaxSlots) return false;
	const auto reported = chain->ProgramLatency();
	if (!reported || (*reported && !format.Channels && !format.Drained)) return false;
	const auto latency = format.Channels < 2 ? 0u : *reported;
	const auto partner = !pairing && _partner ? _partner->Current() : nullptr;
	const bool matchingPartner = partner && partner->Rate == rate && partner->Block == block &&
		partner->Delay && partner->Delay->Channels == format.Channels;
	if (matchingPartner) format.OtherDelay = _partner->Latency();
	if ((latency != Latency() && !format.Drained) || !_DelayFits(latency, rate, format)) return false;
	// A structural edit may reuse processors only in their prepared format.
	const auto old = _rack.load();
	if (old && !format.Drained && (old->Rate != rate || old->Block != block))
		for (std::size_t i = 0; i < chain->NumPlugins(); ++i)
			if (old->Chain->ContainsPlugin(chain->GetPlugin(i).get())) return false;
	next = std::make_shared<Rack>();
	next->Chain = std::move(chain);
	next->Rate = rate;
	next->Block = block;
	// Recover saved enable intent before publication. Adding to an empty rack
	// starts audible, while edits to a live rack retain its current bypass.
	next->Enabled = next->Chain->NumPlugins() && (old && old->Chain->NumPlugins()
		? old->Enabled.load() : Configuration.Slots.empty() || Configuration.Enabled);
	next->Latency = latency;
	if (format.Channels >= 2)
	{
		if (!format.Drained && old && old->Delay && old->Delay->Channels == format.Channels)
			next->Delay = old->Delay;
		else
		{
			const auto available = _HistoryFrames(format.Channels) - 2u;
			const auto limit = std::min(PlaybackDelay::MaxDelaySamps, rate / 2);
			// A first live installation cannot reclaim its peer's spare history,
			// even when the peer has since reported a much shorter delay.
			const auto occupied = matchingPartner && !format.Drained ? partner->Delay->Capacity : format.OtherDelay;
			if (occupied > available || latency > available - occupied) return false;
			const auto reserve = _partner
				? std::clamp(_serial ? available - available / 2 : available / 2, latency, available - occupied)
				: available;
			try
			{
				next->Delay = std::make_shared<Alignment>(latency, format.Channels, std::min(limit, reserve));
				// A drained structural edit can repartition a wide device's shared reserve.
				// Live edits with an existing history always reuse it.
				const auto partnerCapacity = std::min(limit, available - reserve);
				if (matchingPartner && format.Drained && partner->Delay->Capacity != partnerCapacity)
				{
					Alignment resized(format.OtherDelay, format.Channels, partnerCapacity);
					*partner->Delay = std::move(resized);
					_partner->_PrimeReturn(format.OtherDelay);
					if (_partner->_serial) _partner->Trim.ResetRamp();
				}
			}
			catch (const std::bad_alloc&) { return false; }
		}
	}
	return true;
}

void ProgramFx::_Install(std::shared_ptr<Rack> next, bool drained, bool pairing)
{
	ParkedReason.clear();
	_rejectedFormat.reset();
	_deviceRejected = false;
	const auto latency = next->Latency;
	if (auto prior = _rack.exchange(std::move(next)))
		for (std::size_t i = 0; i < prior->Chain->NumPlugins(); ++i)
			if (auto plugin = prior->Chain->GetPlugin(i); plugin && !_rack.load()->Chain->ContainsPlugin(plugin.get()))
				vst::QueueForUiThreadDestroy(std::move(plugin));
	if (drained)
	{
		// Pin the first compatible graph before reopening admission. Even a
		// racing same-delay edit on the first block can then keep old timing.
		_active = _rack.borrow();
		_quarantined = false;
		++_sendEpoch;
		Trim.ResetRamp();
		_PrimeReturn(latency);
		_latency = latency;
		if (!pairing && _programDelay) _programDelay->store(latency + _partner->Latency());
		_rack.collect();
	}
	Fault = false;
}

bool ProgramFx::_Configure(const std::shared_ptr<Rack>& current, unsigned rate, unsigned block)
{
	if (!current) return true;
	if (_formatDirty || current->Rate != rate || current->Block != block)
	{
		// A failed partial SDK update leaves the old metadata in place.
		// Rollback must configure every processor even at the old geometry.
		_formatDirty = true;
		if (!current->Chain->ReconfigureAudioFormat(static_cast<float>(rate), block)) return false;
	}
	return true;
}

std::string ProgramFx::ReconfigurePairAfterDrain(unsigned rate, unsigned block, unsigned channels, bool loading)
{
	if (!_partner) return "FX A and Master are not linked.";
	// Only a fresh JAM has the original slot state to fall back on. A live
	// Settings change must roll back without losing unsaved processor edits.
	auto fx = Current();
	auto insert = _partner->Current();
	for (;;)
	{
		const auto [rejected, error] = _PreparePair(rate, block, channels, fx, insert);
		if (!rejected) return {};
		auto& candidate = rejected == this ? fx : insert;
		if (!loading || !candidate || rejected->Configuration.Slots.empty()) return error;
		rejected->ParkedReason = error;
		// Each retry omits one more graph from this candidate only. A later
		// ASIO candidate can still accept both graphs if this driver fails.
		candidate.reset();
	}
}

void ProgramFx::FinishLoadAfterDrain(bool accepted)
{
	if (!accepted)
	{
		// No candidate won. Keep the original graph available for a later
		// Settings retry. Initial missing-slot diagnostics still apply.
		if (Current()) ParkedReason.clear();
		_programDelay->store(Latency() + _partner->Latency());
		return;
	}
	if (ParkedReason.empty()) return;
	if (auto prior = _rack.exchange(nullptr))
	{
		_deviceRejected = true;
		_active.reset();
		_latency = 0;
		vst::RackState::RetireChain(prior->Chain);
		_rack.collect();
	}
}

void ProgramFx::PreparedStartFailed() noexcept
{
	// The prepared driver never became usable. Retry its rejected slots
	// on the next device, including the same rate with a different width.
	if (_deviceRejected) _rejectedFormat.emplace(0u, 0u);
}

ProgramFx::FormatFailure ProgramFx::_PreparePair(unsigned rate, unsigned block, unsigned channels,
	const std::shared_ptr<Rack>& fx, const std::shared_ptr<Rack>& insert)
{
	auto& master = *_partner;
	// Either SDK can change its delay during a format change. Plan the
	// final pair before publishing either graph or resizing any history.
	if (!_Configure(fx, rate, block)) return {this, "FX A rejected the device sample rate or buffer size."};
	if (!master._Configure(insert, rate, block)) return {&master, "Master rejected the device sample rate or buffer size."};
	const auto f = fx && channels >= 2 ? fx->Chain->ProgramLatency() : std::optional<unsigned>{0};
	const auto m = insert && channels >= 2 ? insert->Chain->ProgramLatency() : std::optional<unsigned>{0};
	if (!f) return {this, "FX A has an unsupported processor or delay."};
	if (!_DelayFits(*f, rate, {channels, true, 0})) return {this, "FX A exceeds the device delay budget."};
	if (!m) return {&master, "Master has an unsupported processor or delay."};
	if (!_DelayFits(*m, rate, {channels, true, 0})) return {&master, "Master exceeds the device delay budget."};
	// If each fits alone, keep the final output processor (possibly a limiter).
	if (!_DelayFits(*f, rate, {channels, true, *m}))
		return {this, "The combined FX A and Master delay exceeds the budget for this device format."};
	std::shared_ptr<Rack> sendNext, masterNext;
	if (fx && (!_Prepare(fx->Chain, rate, block, {channels, true, *m}, sendNext, true) || sendNext->Latency != *f))
		return {this, "FX A could not prepare its delay history for this device format."};
	if (insert && (!master._Prepare(insert->Chain, rate, block, {channels, true, *f}, masterNext, true) || masterNext->Latency != *m))
		return {&master, "Master could not prepare its delay history for this device format."};
	if (sendNext) _Install(std::move(sendNext), true, true);
	if (masterNext) master._Install(std::move(masterNext), true, true);
	if (fx) _formatDirty = false;
	if (insert) master._formatDirty = false;
	_programDelay->store(*f + *m);
	return {};
}

bool ProgramFx::ReconfigureAfterDrain(unsigned rate, unsigned block, unsigned channels, unsigned otherDelay)
{
	const auto current = Current();
	if (!current) return true;
	if (!_Configure(current, rate, block) || !Publish(current->Chain, rate, block, {channels, true, otherDelay})) return false;
	_formatDirty = false;
	return true;
}

std::optional<unsigned> ProgramFx::_Inspect(unsigned channels, unsigned frames, unsigned rate, unsigned block) noexcept
{
	auto lease = _rack.borrow();
	if (lease.ReadSucceeded() && lease.get() != _active.get())
	{
		_active = std::move(lease);
		_quarantined = false;
		++_sendEpoch;
		Trim.ResetRamp();
	}
	_frames = _alignFrames = 0;
	_channels = channels;
	const bool compatible = _active && _active->Block == block && _active->Rate == rate && frames <= block;
	if (compatible && _active->Delay && _active->Delay->Channels == channels) _alignFrames = frames;
	if (!_active || !_active->Chain->NumPlugins() || channels < 2) return 0u;
	if (_quarantined || !compatible || !frames || frames > _left.size()) return {};
	return _active->Chain->ProgramLatency();
}

bool ProgramFx::_HasHistoryFor(unsigned delay) const noexcept
{
	return !delay || (_alignFrames && delay <= _active->Delay->Capacity);
}

void ProgramFx::_AdoptDelay(unsigned delay, unsigned rate) noexcept
{
	if (delay == Latency()) return;
	if (_alignFrames) _active->Delay->SetDelay(delay, std::max(1u, rate / 200u));
	_latency = delay;
	_PrimeReturn(delay);
	if (_serial) Trim.ResetRamp();
}

bool ProgramFx::Begin(unsigned channels, unsigned frames, unsigned rate, unsigned block, std::uint32_t start, unsigned otherDelay) noexcept
{
	const auto reported = _Inspect(channels, frames, rate, block);
	if (reported && _HasHistoryFor(*reported) && _DelayFits(*reported, rate, {channels, false, otherDelay}))
		_AdoptDelay(*reported, rate);
	return _Begin(reported, frames, rate, start);
}

bool ProgramFx::BeginPair(unsigned channels, unsigned frames, unsigned rate, unsigned block, std::uint32_t start) noexcept
{
	auto& master = *_partner;
	const auto send = _Inspect(channels, frames, rate, block);
	const auto insert = master._Inspect(channels, frames, rate, block);
	// Invalid reports retain the accepted timing. Finite reports can move
	// both taps only when the full proposed pair fits this block.
	const auto fxDelay = send.value_or(Latency());
	const auto masterDelay = insert.value_or(master.Latency());
	if ((!send || _HasHistoryFor(fxDelay)) && (!insert || master._HasHistoryFor(masterDelay)) &&
		_DelayFits(fxDelay, rate, {channels, false, masterDelay}))
	{
		if (send) _AdoptDelay(fxDelay, rate);
		if (insert) master._AdoptDelay(masterDelay, rate);
		_programDelay->store(fxDelay + masterDelay);
	}
	master._Begin(insert, frames, rate, start);
	return _Begin(send, frames, rate, start);
}

bool ProgramFx::_Begin(std::optional<unsigned> reported, unsigned frames, unsigned rate, std::uint32_t start) noexcept
{
	++_blockSerial;
	_start = start;
	Automation.Begin();
	if (!_active || !_active->Chain->NumPlugins())
	{
		if (Fault.load() || InputPeak.load() || ReturnPeak.load()) { Fault = false; InputPeak = ReturnPeak = 0.f; }
		return false;
	}
	if (_channels < 2)
	{
		InputPeak = ReturnPeak = 0.f;
		return false;
	}
	const bool wasEnabled = _enabled;
	_enabled = _active->Enabled.load();
	if (!_enabled && wasEnabled) ++_sendEpoch;
	const bool ready = !_quarantined && reported == Latency() && _HasHistoryFor(*reported);
	Fault.store(!ready);
	if (!ready) { _quarantined = true; _active->Enabled.store(false); Trim.ResetRamp(); }
	// VST3 needs process() to deliver editor edits even during wet setup.
	if (!ready || (!_serial && !_enabled && Trim.Silent() && !_active->Chain->PendingProgramEdits()))
	{
		InputPeak = ReturnPeak = 0.f;
		return false;
	}
	_frames = frames;
	_ramp = std::max(1u, rate / 200u);
	std::fill_n(_left.data(), frames, 0.f);
	std::fill_n(_right.data(), frames, 0.f);
	return _enabled;
}

bool ProgramFx::BeginSource(SendGain& send) noexcept
{
	send.Admit(_sendEpoch, _blockSerial);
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

void ProgramFx::_PrimeReturn(unsigned delay) noexcept
{
	_prime = delay;
	_returnFade = 0;
}

bool ProgramFx::_Completed(vst::VstChain::ProgramResult result) noexcept
{
	using Result = vst::VstChain::ProgramResult;
	if (result == Result::Complete) return true;
	if (result == Result::Invalid)
	{
		_quarantined = true;
		_active->Enabled = false;
	}
	_PrimeReturn(Latency());
	Fault = true;
	Trim.ResetRamp();
	ReturnPeak = 0.f;
	return false;
}

void ProgramFx::Finish(float* output, const vst::HostTimeState& time) noexcept
{
	if (_alignFrames) _active->Delay->Process(output, _alignFrames);
	if (!_frames) return;
	float input = 0.f, peak = 0.f;
	for (unsigned int i = 0; i < _frames; ++i)
		input = std::max({input, std::abs(_left[i]), std::abs(_right[i])});
	InputPeak.store(input);
	float* wet[] = {_left.data(), _right.data()};
	auto& chain = *_active->Chain;
	Automation.Parameters(chain, _start, _frames);
	if (!_Completed(chain.ProcessProgram(wet, _frames, time, Latency()))) return;
	if (!_enabled && Trim.Silent()) { ReturnPeak.store(0.f); return; }
	if (_enabled) Trim.Admit(_sendEpoch, _blockSerial);
	if (_enabled && !Trim.Replay(Automation.For(Trim), _envelope.data(), _frames, _ramp, _start)) Trim.Render(_envelope.data(), _frames, _ramp, _start);
	for (unsigned int i = 0; i < _frames; ++i)
	{
		const float trim = _enabled ? _envelope[i] : Trim.Next(0.f, _ramp);
		// Trim keeps its musical timeline while the delayed return primes.
		if (i >= _prime && _returnFade < _ramp) ++_returnFade;
		const auto gain = trim * (static_cast<float>(_returnFade) / _ramp);
		for (auto channel = 0u; channel < 2; ++channel)
		{
			const auto sample = i < _prime ? 0.f : wet[channel][i] * gain;
			peak = std::max(peak, std::abs(sample));
			auto& dry = output[i * _channels + channel];
			if (std::isfinite(dry + sample)) dry += sample;
		}
	}
	_prime -= std::min(_prime, _frames);
	ReturnPeak.store(peak);
}

void ProgramFx::FinishMaster(float* output, const vst::HostTimeState& time, const midi::PerformanceAutomation& controls) noexcept
{
	float peak = 0.f;
	for (unsigned i = 0; i < _frames; ++i)
	{
		_left[i] = output[i * _channels];
		_right[i] = output[i * _channels + 1];
		peak = std::max({peak, std::abs(_left[i]), std::abs(_right[i])});
	}
	// Keep the bypass continuously primed, including through a failed block.
	// Only the matched dry and the other stems pass through this host delay.
	if (_alignFrames) _active->Delay->Process(output, _alignFrames);
	if (!_frames) return;
	InputPeak = peak;
	float* pair[] = {_left.data(), _right.data()};
	auto& chain = *_active->Chain;
	controls.Parameters(chain, _start, _frames);
	if (!_Completed(chain.ProcessProgram(pair, _frames, time, Latency()))) return;
	peak = 0.f;
	for (unsigned i = 0; i < _frames; ++i)
	{
		const auto mix = i < _prime ? 0.f : Trim.Next(_enabled ? 1.f : 0.f, _ramp);
		for (unsigned c = 0; c < 2; ++c)
		{
			auto& sample = output[i * _channels + c];
			if (mix > 0.f) sample = std::lerp(sample, pair[c][i], mix);
			peak = std::max(peak, std::abs(sample));
		}
	}
	_prime -= std::min(_prime, _frames);
	ReturnPeak = peak;
}

void ProgramFx::_SetRackSettings(io::JamFile::Performance& settings, bool enabled) const
{
	settings.Enabled = !settings.Slots.empty() && enabled;
	settings.WetId = !_serial && !settings.Slots.empty() ? settings.Slots.front().Id : std::string{};
}

void ProgramFx::SetSlots(std::vector<io::JamFile::VstEntry> slots)
{
	Configuration.Slots = std::move(slots);
	const auto rack = Current();
	_SetRackSettings(Configuration, rack && rack->Enabled.load());
}

bool ProgramFx::Capture(io::JamFile::Performance& out) const
{
	out = Configuration;
	out.Trim = Trim.Value();
	out.MonitorSend = MonitorSend.Value();
	const auto rack = Current();
	if (rack && (rack->Chain->PendingProgramEdits() ||
		!vst::RackState::CaptureEntries(*rack->Chain, out.Slots, vst::RackState::StateCapture::RackCopy) ||
		rack->Chain->PendingProgramEdits() || rack != Current())) return false;
	_SetRackSettings(out, rack ? rack->Enabled.load() : Configuration.Enabled);
	return true;
}

std::string ProgramFx::Restore(io::JamFile::Performance settings, unsigned int rate, unsigned int block, unsigned channels,
	unsigned otherDelay, PluginFactory create)
{
	Configuration = std::move(settings);
	_deviceRejected = false;
	_SetRackSettings(Configuration, Configuration.Enabled);
	Trim.SeedAfterDrain(Configuration.Trim);
	MonitorSend.SeedAfterDrain(Configuration.MonitorSend);
	_rejectedFormat.reset();
	ParkedReason = _Restore(rate, block, channels, otherDelay, create);
	return ParkedReason;
}

bool ProgramFx::RetryPairOnUiThread(unsigned rate, unsigned block, unsigned channels, PluginFactory create)
{
	if (!_partner) return false;
	// One retry on the accepted format. Never repeat missing-module or
	// state failures. Defer the joint budget until both graphs are ready.
	const auto retry = [&](ProgramFx& bus) {
		if (!bus._rejectedFormat || *bus._rejectedFormat == std::pair{rate, block} || bus.Current()) return false;
		bus._rejectedFormat.reset();
		bus._deviceRejected = false;
		bus.ParkedReason = bus._Restore(rate, block, 0u, 0u, create);
		return true;
	};
	const bool master = retry(*_partner);
	const bool fx = retry(*this);
	if (!master && !fx) return false;
	if ((master && _partner->Current()) || (fx && Current()))
	{
		const auto error = ReconfigurePairAfterDrain(rate, block, channels, true);
		if (!error.empty()) throw std::runtime_error(error);
		FinishLoadAfterDrain(true);
		_partner->FinishLoadAfterDrain(true);
	}
	return true;
}

std::string ProgramFx::_Restore(unsigned rate, unsigned block, unsigned channels, unsigned otherDelay, PluginFactory create)
{
	if (Configuration.Slots.empty()) return {};
	if (!rate || !block || block > constants::MaxBlockSize)
	{
		_rejectedFormat.emplace(rate, block);
		return "No usable audio stream format is configured.";
	}
	const auto slotIssue = [&](std::size_t index, const std::string& reason) {
		return "Slot " + std::to_string(index + 1) + " (" + Configuration.Slots[index].Path + "): " + reason;
	};
	vst::RackGroupLoad load;
	load.CreatePlugin = create;
	load.Configuration.Entries = Configuration.Slots;
	load.TargetFormat = {static_cast<float>(rate), block, 2};
	if (!load.PrepareOnUiThread())
	{
		if (load.FormatRejected) _rejectedFormat.emplace(rate, block);
		if (load.FailureReason.empty()) return "The saved rack could not be prepared.";
		return load.FailedSlot ? slotIssue(*load.FailedSlot, load.FailureReason) : load.FailureReason;
	}
	const Geometry format{channels, true, otherDelay};
	unsigned latency = 0;
	for (std::size_t i = 0; i < load.PreparedChain->NumPlugins(); ++i)
	{
		const auto plugin = load.PreparedChain->GetPlugin(i);
		if (!plugin->StereoEffect() || plugin->IsBypassed() || !plugin->AudioEnabled())
			return slotIssue(i, "The processor is unavailable as an active stereo effect.");
		const auto delay = plugin->GetLatencySamples();
		if (delay < 0 || static_cast<unsigned>(delay) > PlaybackDelay::MaxDelaySamps - latency)
			return slotIssue(i, "The processor reports a delay outside the program budget.");
		latency += static_cast<unsigned>(delay);
		if (!_DelayFits(latency, rate, format))
			return slotIssue(i, "The cumulative rack delay exceeds the budget for this audio format.");
	}
	if (!Publish(load.PreparedChain, rate, block, format))
		return "The program rack could not be installed for this audio format.";
	load.Installed = true;
	return {};
}

bool SendGain::Replay(const midi::PerformanceAutomation::Route* route, float* out, unsigned frames,
	unsigned ramp, std::uint32_t start) noexcept
{
	if (_hold) { _hold -= std::min(frames, _hold); return false; }
	if (!route || Pending()) return false;
	const auto points = route->Lane->PublishedPoints.borrow();
	if (!points || !points->PointCount || route->Binding != route->Lane->Binding.load()) return false;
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
