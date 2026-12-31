#include "LiveArp.h"
#include "MidiBlockTiming.h"
#include "MidiLoop.h"
#include <cmath>

using namespace midi;

struct LiveArpSettings::Keyboard
{
	struct Voice
	{
		std::bitset<128> Held, Sounding, Playing, Direct;
		bool Pedal = false, DirectPedal = false;
		unsigned Step = 0, Column = 0;
		std::array<std::uint8_t, 11> Pitch{};
		std::uint32_t FirstAttack = 0;

		// Retire dry ownership before the first gated attack. Keep the physical chord.
		void ReleaseDirect(std::uint32_t start, std::uint8_t channel, IMidiOutputSink& sink) noexcept
		{
			if (Direct.any())
			{
				for (unsigned pitch = 0; pitch < 128; ++pitch)
					if (Direct[pitch]) sink.OnEvent(0, MidiEvent::MakeNoteOff(start, channel, static_cast<std::uint8_t>(pitch)));
				Direct.reset();
			}
			if (DirectPedal) sink.OnEvent(0, {start, static_cast<std::uint8_t>(0xb0 | channel), 64, 0});
			DirectPedal = false;
		}
	};
	std::array<Voice, 16> Channels{};
	std::array<std::atomic<std::uint32_t>, 16> Attack{};
	std::array<std::atomic<std::uint64_t>, 16> Phase{};
};

LiveArpSettings LiveArpSettings::Rising(const std::string& device)
{
	LiveArpSettings settings;
	settings.Devices.push_back(device);
	settings.Pattern.Retrigger = true;
	settings.Pattern.Count = 3;
	for (unsigned i = 0; i < 3; ++i)
	{
		settings.Pattern.Steps[i].Mask = static_cast<std::uint16_t>(1u << i);
		settings.Pattern.Steps[i].Velocity[i] = ArpStep::MediumVelocity;
	}
	return settings;
}

void LiveArp::Set(LiveArpSettings settings)
{
	if (settings.Devices.empty() || settings.Channel > 16 || (settings.Pattern.Count && !settings.Pattern.Valid()) ||
		MidiQuantisation::FractionIndex(settings.Fraction) >= MidiQuantisationFractionCount) return;
	// Playback edits must not retire held keys or orphan their queued releases.
	// Capture still needs a new revision for every change of phrase or grid.
	const auto previous = Settings();
	settings.Revision = ++_revision;
	settings.InputRevision = previous &&
		previous->Devices == settings.Devices && previous->Channel == settings.Channel
		? previous->InputRevision : settings.Revision;
	settings.TimingRevision = previous && settings.InputRevision == previous->InputRevision &&
		settings.Fraction == previous->Fraction && settings.Pattern.Count == previous->Pattern.Count &&
		settings.Pattern.Retrigger == previous->Pattern.Retrigger ? previous->TimingRevision : settings.Revision;
	settings._keyboards = previous && settings.InputRevision == previous->InputRevision
		? previous->_keyboards : std::make_shared<std::vector<LiveArpSettings::Keyboard>>(settings.Devices.size());
	_settings.store(std::make_shared<const LiveArpSettings>(std::move(settings)));
}

void LiveArp::Clear()
{
	_settings.store(nullptr);
	_tap.store(0);
	Silence();
}

std::uint64_t LiveArp::InputRevision(std::string_view device, unsigned channel, unsigned* source) const noexcept
{
	const auto settings = _settings.borrow();
	if (!settings || (settings->Channel && settings->Channel != channel + 1)) return 0;
	const auto it = std::ranges::find(settings->Devices, device);
	if (it == settings->Devices.end()) return 0;
	if (source) *source = static_cast<unsigned>(it - settings->Devices.begin());
	return (settings->InputRevision << 32) | _epoch.load();
}

ArpPattern LiveArp::Capture(const LiveArpSettings& settings, unsigned channel, std::uint32_t start,
	std::string_view device) const noexcept
{
	auto result = settings.Pattern;
	if (channel >= 16 || !result.Count || !settings._keyboards) return result;
	const auto index = device.empty() ? 0u : static_cast<unsigned>(
		std::ranges::find(settings.Devices, device) - settings.Devices.begin());
	if (index >= settings._keyboards->size()) return result;
	const auto& keyboard = (*settings._keyboards)[index];
	const auto sequence = _sequence.load();
	if (sequence & 1) return result;
	const auto attack = keyboard.Attack[channel].load();
	const auto revision = (settings.TimingRevision << 32) | _epoch.load();
	const auto phase = keyboard.Phase[channel].load();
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

void LiveArp::Release(unsigned channel, std::uint32_t sample, IMidiOutputSink& sink, bool all) noexcept
{
	auto& playing = _playing[channel];
	if (playing.none()) return;
	// Coincident attacks share one destination note. Keep it until the last
	// contributing keyboard releases it, or the common gate closes.
	std::bitset<128> retained;
	if (!all) for (const auto& keyboard : *_block->_keyboards) retained |= keyboard.Channels[channel].Playing;
	const auto stopped = playing & ~retained;
	playing = retained;
	for (unsigned pitch = 0; pitch < 128; ++pitch)
		if (stopped[pitch]) sink.OnEvent(0, MidiEvent::MakeNoteOff(sample, static_cast<std::uint8_t>(channel),
			static_cast<std::uint8_t>(pitch)));
}

// Four shared deadlines bound the work regardless of chord size. Remember
// the rank of each sounding attack so gate edits can retime it mid-cell.
void LiveArp::ScheduleGates(std::uint32_t start) noexcept
{
	_offs = {};
	for (const auto& keyboard : *_block->_keyboards)
		for (const auto& voice : keyboard.Channels)
		{
			if (voice.Playing.none()) continue;
			const auto& step = _pattern.Steps[voice.Column];
			for (unsigned rank = 0; rank < voice.Pitch.size(); ++rank)
			{
				const auto pitch = voice.Pitch[rank];
				if (pitch >= 128 || !voice.Playing[pitch]) continue;
				const auto gate = voice.Column < _pattern.Count ? step.GateAt(rank, _pattern.Gate) : _pattern.Gate;
				const auto end = _cellStart + std::max(1u, (_cellLength * gate + 50) / 100);
				_offs[gate / 25 - 1] = MidiSampleDelta(end, start) < 0 ? start : end;
			}
		}
}

void LiveArp::ReleaseGate(unsigned gate, std::uint32_t sample, IMidiOutputSink& sink) noexcept
{
	for (auto& keyboard : *_block->_keyboards)
		for (auto& voice : keyboard.Channels)
		{
			if (voice.Playing.none()) continue;
			const auto& step = _pattern.Steps[voice.Column];
			for (unsigned rank = 0; rank < voice.Pitch.size(); ++rank)
			{
				const auto length = voice.Column < _pattern.Count ? step.GateAt(rank, _pattern.Gate) : _pattern.Gate;
				if (voice.Pitch[rank] < 128 && length == gate) voice.Playing.reset(voice.Pitch[rank]);
			}
		}
	for (unsigned ch = 0; ch < 16; ++ch) Release(ch, sample, sink, false);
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

void LiveArp::Begin(Clock clock, std::uint32_t start, std::uint16_t enabled, IMidiOutputSink& sink,
	IMidiOutputSink* direct) noexcept
{
	_block = _settings.borrow();
	const auto& settings = _block;
	const auto epoch = _epoch.load();
	const auto revision = settings ? (settings->InputRevision << 32) | epoch : 0;
	const bool reset = revision != _active;
	if (!revision && !_active) return;
	const bool running = settings && settings->Playing() && clock.SamplesPerBeat > 0;
	const bool restart = reset || running != _running;
	_running = running;
	for (unsigned ch = 0; ch < 16; ++ch)
		if (restart || !(enabled & (1u << ch))) Release(ch, start, sink, true);
	if (restart) { _offs = {}; _phaseRevision.store(0); }
	_active = revision;
	if (!_active) return;
	const auto playing = (settings->Revision << 32) | epoch;
	const bool edited = restart || playing != _playingRevision;
	if (edited)
	{
		_playingRevision = playing;
		_pattern = settings->Pattern;
		if (!restart && running) ScheduleGates(start);
	}
	for (auto& keyboard : *settings->_keyboards)
		for (unsigned ch = 0; ch < 16; ++ch)
		{
			auto& channel = keyboard.Channels[ch];
			if (reset || !(enabled & (1u << ch))) channel = {};
			else if (restart)
			{
				channel.Playing.reset();
				channel.Step = 0;
				if (running && direct) channel.ReleaseDirect(start, static_cast<std::uint8_t>(ch), *direct);
			}
			else if (edited && running) channel.Step = channel.Sounding.none() && _pattern.Retrigger ? 0 : channel.Step % _pattern.Count;
		}
	if (!running) return;
	const auto divisor = MidiQuantisation::Divisor(settings->Fraction);
	_start = start;
	_period = std::max(1.0, clock.SamplesPerBeat / divisor);
	const auto position = clock.Beats * divisor;
	// Recompute from PPQ each block, including a crossing rounded onto frame zero.
	_next = (std::ceil(position - .5 / _period) - position) * _period;
	if (_next < -.5) _next += _period;
	_budget = 64;
}

bool LiveArp::Accept(const MidiEvent& event, std::uint64_t revision, IMidiOutputSink& sink, unsigned source) noexcept
{
	if (!revision) return false;
	const bool pedal = event.MessageType() == 0xb0 && event.data1 == 64;
	if (!pedal && !event.IsNoteOn() && !event.IsNoteOff()) return false;
	if (revision != _active || !_block || source >= _block->_keyboards->size()) return event.IsNoteOn() || (pedal && event.data2 >= 64);
	auto& channel = (*_block->_keyboards)[source].Channels[event.Channel()];
	// Untracked releases still belong to direct delivery.
	if ((pedal && event.data2 < 64 && !channel.Pedal) ||
		(event.IsNoteOff() && !channel.Held[event.data1 & 127])) return false;
	if (pedal)
	{
		channel.Pedal = event.data2 >= 64;
		channel.DirectPedal = !_running && channel.Pedal;
		if (!channel.Pedal) channel.Sounding = channel.Held;
	}
	else
	{
		const auto pitch = event.data1 & 127;
		if (channel.Sounding.none() && event.IsNoteOn()) channel.FirstAttack = event.sampleOffset;
		channel.Held[pitch] = event.IsNoteOn();
		channel.Direct[pitch] = !_running && event.IsNoteOn();
		if (!channel.Pedal || event.IsNoteOn()) channel.Sounding[pitch] = event.IsNoteOn();
	}
	if (!_running) return false;
	channel.Playing &= channel.Sounding;
	Release(event.Channel(), event.sampleOffset, sink, false);
	if (channel.Sounding.none() && _pattern.Retrigger) channel.Step = 0;
	return true;
}

void LiveArp::Advance(std::uint32_t until, IMidiOutputSink& sink) noexcept
{
	if (!_running || !_block) return;
	while (_budget)
	{
		const auto at = _start + static_cast<std::uint32_t>(std::floor(_next + .5));
		for (unsigned i = 0; i < _offs.size(); ++i)
		{
			auto& off = _offs[i];
			if (!off || MidiSampleDelta(*off, until) >= 0 || MidiSampleDelta(*off, at) > 0) continue;
			ReleaseGate((i + 1) * 25, *off, sink);
			off.reset();
		}
		if (MidiSampleDelta(at, until) >= 0) break;
		--_budget;
		_next += _period;
		const auto next = _start + static_cast<std::uint32_t>(std::floor(_next + .5));
		_cellStart = at;
		_cellLength = next - at;
		for (unsigned ch = 0; ch < 16; ++ch) Release(ch, at, sink, true);
		for (auto& keyboard : *_block->_keyboards)
			for (unsigned ch = 0; ch < 16; ++ch)
			{
				auto& channel = keyboard.Channels[ch];
				channel.Playing.reset();
				channel.Column = channel.Step;
				const auto& step = _pattern.Steps[channel.Column];
				if (channel.Sounding.none() && _pattern.Retrigger) continue;
				channel.Step = (channel.Step + 1) % _pattern.Count;
				channel.Pitch.fill(255);
				unsigned rank = 0;
				for (unsigned pitch = 0; pitch < 128 && rank < 11 && step.Mask; ++pitch)
				{
					if (!channel.Sounding[pitch]) continue;
					if (const auto velocity = step.Velocity[rank++])
					{
						channel.Pitch[rank - 1] = static_cast<std::uint8_t>(pitch);
						channel.Playing.set(pitch);
						// Match recorded stream delivery. Each device owns its attack
						// velocity, and the last sounding owner sends the release.
						_playing[ch].set(pitch);
						sink.OnEvent(0, MidiEvent::MakeNoteOn(at, static_cast<std::uint8_t>(ch),
							static_cast<std::uint8_t>(pitch), velocity));
					}
				}
			}
		ScheduleGates(at);
	}
}

void LiveArp::End(std::uint32_t until, IMidiOutputSink& sink) noexcept
{
	if (!_running || !_block) { _block.reset(); return; }
	Advance(until, sink);
	_sequence.fetch_add(1);
	// Coherent capture receipt: next device frame, sub-frame fraction and next
	// phrase step. An idle retriggered channel starts on step zero.
	const auto frame = _start + static_cast<std::uint32_t>(std::floor(_next + .5));
	const auto fraction = static_cast<std::uint64_t>(std::clamp(
		32768LL + std::llround((_next - std::floor(_next + .5)) * 65536), 0LL, 65535LL));
	_cellSamples.store(_period);
	for (auto& keyboard : *_block->_keyboards)
		for (unsigned ch = 0; ch < 16; ++ch)
		{
			const auto& channel = keyboard.Channels[ch];
			const std::uint64_t step = channel.Sounding.none() && _pattern.Retrigger ? 255 : channel.Step;
			keyboard.Attack[ch].store(channel.FirstAttack);
			keyboard.Phase[ch].store(frame | (fraction << 32) | (step << 56));
		}
	_phaseRevision.store((_block->TimingRevision << 32) | static_cast<unsigned>(_playingRevision));
	_block.reset();
	_sequence.fetch_add(1);
}
