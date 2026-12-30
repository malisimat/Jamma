#include "LiveArp.h"
#include "MidiBlockTiming.h"
#include "MidiLoop.h"
#include <cmath>

using namespace midi;

LiveArpSettings LiveArpSettings::Rising(const std::string& device)
{
	LiveArpSettings settings;
	settings.Device = device;
	settings.Pattern.Retrigger = true;
	settings.Pattern.Count = 3;
	for (unsigned i = 0; i < 3; ++i)
	{
		settings.Pattern.Steps[i].Mask = static_cast<std::uint16_t>(1u << i);
		settings.Pattern.Steps[i].Velocity[i] = 100;
	}
	return settings;
}

void LiveArp::Set(LiveArpSettings settings)
{
	if (settings.Device.empty() || settings.Channel > 16 || !settings.Pattern.Valid() ||
		MidiQuantisation::FractionIndex(settings.Fraction) >= MidiQuantisationFractionCount) return;
	settings.Revision = ++_revision;
	_settings.store(std::make_shared<const LiveArpSettings>(std::move(settings)));
}

void LiveArp::Clear()
{
	_settings.store(nullptr);
	_tap.store(0);
	Silence();
}

std::uint64_t LiveArp::InputRevision(std::string_view device, unsigned channel) const noexcept
{
	const auto settings = _settings.borrow();
	return settings && settings->Matches(device, channel) ? (settings->Revision << 32) | _epoch.load() : 0;
}

ArpPattern LiveArp::Capture(const LiveArpSettings& settings, unsigned channel, std::uint32_t start) const noexcept
{
	auto result = settings.Pattern;
	if (channel >= 16 || !result.Count) return result;
	const auto sequence = _sequence.load();
	if (sequence & 1) return result;
	const auto attack = _attack[channel].load();
	const auto revision = (settings.Revision << 32) | _epoch.load();
	const auto phase = _phase[channel].load();
	const auto period = _cellSamples.load();
	if (_phaseRevision.load() != revision || _sequence.load() != sequence || period <= 0) return result;
	const auto delta = MidiSampleDelta(start, static_cast<std::uint32_t>(phase));
	// Round the boundary, not the period. A 5512.5-frame grid alternates
	// short and long cells, and a recording can start exactly on either.
	const auto fraction = (int((phase >> 32) & 65535) - 32768) / 65536.0;
	const auto cells = static_cast<int>(std::ceil((delta - fraction - .5) / period));
	const auto delay = std::max(0LL, static_cast<long long>(std::floor(fraction + cells * period + .5)) - delta);
	result.FirstCellDelay = static_cast<unsigned>(std::min(1000000.0, delay * 1000000 / period));
	const int count = static_cast<int>(result.Count);
	const auto step = static_cast<int>(phase >> 56);
	result.StartStep = step == 255 || (settings.Pattern.Retrigger && MidiSampleDelta(start, attack) < 0)
		? 0 : ((step + cells) % count + count) % count;
	return result;
}

void LiveArp::Channel::Release(unsigned channel, std::uint32_t sample, IMidiOutputSink& sink, bool all) noexcept
{
	if (Playing.none()) return;
	for (unsigned pitch = 0; pitch < 128; ++pitch)
		if (Playing[pitch] && (all || !Sounding[pitch]))
		{
			Playing.reset(pitch);
			sink.OnEvent(0, MidiEvent::MakeNoteOff(sample, static_cast<std::uint8_t>(channel),
				static_cast<std::uint8_t>(pitch)));
		}
}

void LiveArp::Tap(std::uint32_t sample, unsigned beat) noexcept
{
	_tap.store((std::uint64_t(beat) << 32) | sample);
}

LiveArp::Clock LiveArp::Preview(std::uint32_t sample, unsigned rate) const noexcept
{
	const auto tap = _tap.load();
	const double beat = tap ? static_cast<double>(tap >> 32) : rate * .5;
	return {beat ? MidiSampleDelta(sample, static_cast<std::uint32_t>(tap)) / beat : 0, beat};
}

void LiveArp::Begin(Clock clock, std::uint32_t start, std::uint16_t enabled, IMidiOutputSink& sink) noexcept
{
	const auto settings = _settings.borrow();
	const auto revision = settings && settings->Pattern.Enabled && clock.SamplesPerBeat > 0 ? (settings->Revision << 32) | _epoch.load() : 0;
	const bool reset = revision != _active;
	if (!revision && !_active) return;
	for (unsigned ch = 0; ch < 16; ++ch)
		if (reset || !(enabled & (1u << ch)))
		{
			_channels[ch].Release(ch, start, sink, true);
			_channels[ch] = {};
		}
	if (reset) { _off.reset(); _phaseRevision.store(0); }
	_active = revision;
	if (!_active) return;
	if (reset) _pattern = settings->Pattern;
	const auto divisor = MidiQuantisation::Divisor(settings->Fraction);
	_start = start;
	_period = std::max(1.0, clock.SamplesPerBeat / divisor);
	const auto position = clock.Beats * divisor;
	// Recompute from PPQ each block, including a crossing rounded onto frame zero.
	_next = (std::ceil(position - .5 / _period) - position) * _period;
	if (_next < -.5) _next += _period;
	_budget = 64;
}

bool LiveArp::Accept(const MidiEvent& event, std::uint64_t revision, IMidiOutputSink& sink) noexcept
{
	if (!revision) return false;
	const bool pedal = event.MessageType() == 0xb0 && event.data1 == 64;
	if (!pedal && !event.IsNoteOn() && !event.IsNoteOff()) return false;
	if (revision != _active) return event.IsNoteOn() || (pedal && event.data2 >= 64);
	auto& channel = _channels[event.Channel()];
	// A key or pedal pressed before arming still belongs to direct delivery.
	if ((pedal && event.data2 < 64 && !channel.Pedal) ||
		(event.IsNoteOff() && !channel.Held[event.data1 & 127])) return false;
	if (pedal)
	{
		channel.Pedal = event.data2 >= 64;
		if (!channel.Pedal) channel.Sounding = channel.Held;
	}
	else
	{
		const auto pitch = event.data1 & 127;
		if (channel.Sounding.none() && event.IsNoteOn()) channel.FirstAttack = event.sampleOffset;
		channel.Held[pitch] = event.IsNoteOn();
		if (!channel.Pedal || event.IsNoteOn()) channel.Sounding[pitch] = event.IsNoteOn();
	}
	channel.Release(event.Channel(), event.sampleOffset, sink, false);
	if (channel.Sounding.none() && _pattern.Retrigger) channel.Step = 0;
	return true;
}

void LiveArp::Advance(std::uint32_t until, IMidiOutputSink& sink) noexcept
{
	if (!_active) return;
	while (_budget)
	{
		const auto at = _start + static_cast<std::uint32_t>(std::floor(_next + .5));
		if (_off && MidiSampleDelta(*_off, until) < 0 && MidiSampleDelta(*_off, at) <= 0)
		{
			for (unsigned ch = 0; ch < 16; ++ch)
				_channels[ch].Release(ch, *_off, sink, true);
			_off.reset();
		}
		if (MidiSampleDelta(at, until) >= 0) break;
		--_budget;
		_next += _period;
		const auto next = _start + static_cast<std::uint32_t>(std::floor(_next + .5));
		_off = at + std::max(1u, ((next - at) * _pattern.Gate + 50) / 100);
		for (unsigned ch = 0; ch < 16; ++ch)
		{
			auto& channel = _channels[ch];
			channel.Release(ch, at, sink, true);
			const auto& step = _pattern.Steps[channel.Step];
			if (channel.Sounding.none() && _pattern.Retrigger) continue;
			channel.Step = (channel.Step + 1) % _pattern.Count;
			unsigned rank = 0;
			for (unsigned pitch = 0; pitch < 128 && rank < 11 && step.Mask; ++pitch)
			{
				if (!channel.Sounding[pitch]) continue;
				if (const auto velocity = step.Velocity[rank++])
				{
					channel.Playing.set(pitch);
					sink.OnEvent(0, MidiEvent::MakeNoteOn(at, static_cast<std::uint8_t>(ch),
						static_cast<std::uint8_t>(pitch), velocity));
				}
			}
		}
	}
}

void LiveArp::End(std::uint32_t until, IMidiOutputSink& sink) noexcept
{
	if (!_active) return;
	Advance(until, sink);
	_sequence.fetch_add(1);
	// Coherent capture receipt: next device frame, sub-frame fraction and next
	// phrase step. An idle retriggered channel starts on step zero.
	const auto frame = _start + static_cast<std::uint32_t>(std::floor(_next + .5));
	const auto fraction = static_cast<std::uint64_t>(std::clamp(
		32768LL + std::llround((_next - std::floor(_next + .5)) * 65536), 0LL, 65535LL));
	_cellSamples.store(_period);
	for (unsigned ch = 0; ch < 16; ++ch)
	{
		const auto& channel = _channels[ch];
		const std::uint64_t step = channel.Sounding.none() && _pattern.Retrigger ? 255 : channel.Step;
		_attack[ch].store(channel.FirstAttack);
		_phase[ch].store(frame | (fraction << 32) | (step << 56));
	}
	_phaseRevision.store(_active);
	_sequence.fetch_add(1);
}
