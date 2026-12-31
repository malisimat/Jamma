#include "LiveArp.h"
#include "MidiBlockTiming.h"
#include "MidiLoop.h"
#include "../vst/ReservedMidiEvents.h"
#include <cmath>

using namespace midi;

struct LiveArpSettings::Keyboard
{
	unsigned Source = 0;
	std::atomic<unsigned> Losses{0};
	unsigned ObservedLosses = 0; // Audio owner.
	std::bitset<16> Active;
	struct Voice
	{
		std::bitset<128> Held, Sounding, Playing, Direct;
		bool Pedal = false, DirectPedal = false;
		unsigned Step = 0, Column = 0;
		std::array<std::uint8_t, 11> Pitch{}, Source{};
		std::array<std::uint8_t, 128> Velocity{};
		ArpChord Chord{};

		void UpdateChord() noexcept
		{
			Chord.Count = 0;
			for (unsigned pitch = 0; pitch < 128 && Chord.Count < Chord.Notes.size(); ++pitch)
				if (Sounding[pitch]) Chord.Notes[Chord.Count++] = static_cast<std::uint8_t>(pitch);
			if (Playing.none()) return;
			Playing.reset();
			for (unsigned row = 0; row < Pitch.size(); ++row)
				if (Pitch[row] < 128)
				{
					if (Sounding[Source[row]]) Playing.set(Pitch[row]);
					else Pitch[row] = 255;
				}
		}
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
	struct Tick
	{
		std::atomic<std::uint32_t> Frame{};
		std::array<std::atomic<std::uint8_t>, 16> Steps{};
	};
	std::array<Tick, 512> History{};
	std::atomic<std::uint64_t> Written{};
	std::array<Voice, 16> Channels{};
	std::array<std::atomic<std::uint32_t>, 16> Attack{};
	std::array<std::atomic<std::uint64_t>, 16> Phase{};
};

struct LiveArpSettings::Starter
{
	// A single audio writer fills each chord size at most once. Previously
	// published rows stay immutable for concurrent editor and capture readers.
	std::array<std::array<std::uint8_t, 32>, 32> Velocities{};
	std::atomic<unsigned> Count{0};
	bool Finished = false; // Audio thread only.

	void FinishIfReleased(const std::vector<std::shared_ptr<Keyboard>>& keyboards) noexcept
	{
		if (Finished || !Count.load(std::memory_order_relaxed)) return;
		// Sustain can keep notes sounding after the first physical chord ends.
		for (const auto& keyboard : keyboards)
			for (const auto& voice : keyboard->Channels)
				if (voice.Held.any()) return;
		Finished = true;
	}

	ArpPattern Resolve(unsigned count, bool enabled) const noexcept
	{
		auto pattern = ArpPattern::Rising(count);
		pattern.Enabled = enabled;
		for (unsigned i = 0; i < count; ++i)
		{
			auto& step = pattern.Steps[i];
			step.Velocity[i - step.RankOffset] = Velocities[count - 1][i];
		}
		return pattern;
	}

	void Grow(const Keyboard::Voice& voice, ArpPattern& pattern) noexcept
	{
		const auto& chord = voice.Chord;
		if (Finished || chord.Count <= Count.load(std::memory_order_relaxed)) return;
		auto& row = Velocities[chord.Count - 1];
		for (unsigned i = 0; i < chord.Count; ++i) row[i] = voice.Velocity[chord.Notes[i]];
		pattern = Resolve(chord.Count, true);
		Count.store(chord.Count, std::memory_order_release);
	}
};

ArpPattern LiveArpSettings::ResolvedPattern() const noexcept
{
	if (_starter)
		if (const auto count = _starter->Count.load(std::memory_order_acquire))
			return _starter->Resolve(count, Pattern.Enabled);
	return Pattern;
}

LiveArpSettings LiveArpSettings::Rising(const std::string& device)
{
	LiveArpSettings settings;
	settings.Devices.push_back(device);
	settings.Pattern = ArpPattern::Rising(1);
	settings._fresh = true;
	return settings;
}

void LiveArp::Set(LiveArpSettings settings)
{
	if (settings.Channel > 16 || (settings.Pattern.Count && !settings.Pattern.Valid()) ||
		MidiQuantisation::FractionIndex(settings.Fraction) >= MidiQuantisationFractionCount) return;
	// Playback edits must not retire held keys or orphan their queued releases.
	// Capture still needs a new revision for every change of phrase or grid.
	const auto previous = Settings();
	// Only a new, untouched rising phrase listens for starter velocities.
	auto initial = ArpPattern::Rising(1);
	initial.Enabled = settings.Pattern.Enabled;
	settings._fresh = settings._fresh && (!previous || previous->_fresh) && settings.Pattern == initial;
	if (settings._fresh)
		settings._starter = previous ? previous->_starter : std::make_shared<LiveArpSettings::Starter>();
	else settings._starter.reset();
	settings.Revision = ++_revision;
	settings.InputRevision = previous &&
		previous->Channel == settings.Channel
		? previous->InputRevision : settings.Revision;
	settings.TimingRevision = previous && settings.InputRevision == previous->InputRevision &&
		settings.Fraction == previous->Fraction && settings.Pattern.Count == previous->Pattern.Count &&
		settings.Pattern.Retrigger == previous->Pattern.Retrigger ? previous->TimingRevision : settings.Revision;
	settings._keyboards.clear();
	for (const auto& device : settings.Devices)
	{
		if (previous && settings.InputRevision == previous->InputRevision)
		{
			const auto it = std::ranges::find(previous->Devices, device);
			if (it != previous->Devices.end())
			{
				settings._keyboards.push_back(previous->_keyboards[it - previous->Devices.begin()]);
				continue;
			}
		}
		auto keyboard = std::make_shared<LiveArpSettings::Keyboard>();
		keyboard->Source = _nextSource++;
		settings._keyboards.push_back(std::move(keyboard));
	}
	_settings.store(std::make_shared<const LiveArpSettings>(std::move(settings)));
}

void LiveArp::Clear()
{
	_settings.store(nullptr);
	_tap.store(0);
	Silence();
}

void LiveArp::LoseDevice(std::string_view device) noexcept
{
	const auto settings = _settings.borrow();
	if (!settings.ReadSucceeded()) { Silence(); return; }
	if (!settings) return;
	const auto it = std::ranges::find(settings->Devices, device);
	if (it != settings->Devices.end())
		settings->_keyboards[it - settings->Devices.begin()]->Losses.fetch_add(1, std::memory_order_release);
}

std::uint64_t LiveArp::InputRevision(std::string_view device, unsigned channel, unsigned* source) const noexcept
{
	const auto settings = _settings.borrow();
	if (!settings.ReadSucceeded())
	{
		// Never classify an unverified attack as dry, or leave a possibly
		// missed release repeating. The next callback retires the generation.
		Silence();
		_overloaded.store(true, std::memory_order_relaxed);
		return UINT64_MAX;
	}
	if (!settings || (settings->Channel && settings->Channel != channel + 1)) return 0;
	const auto it = std::ranges::find(settings->Devices, device);
	if (it == settings->Devices.end()) return 0;
	const auto& keyboard = settings->_keyboards[it - settings->Devices.begin()];
	if (source) *source = keyboard->Source;
	return (settings->InputRevision << 32) | (_epoch.load() + keyboard->Losses.load());
}

ArpPattern LiveArp::Capture(const LiveArpSettings& settings, unsigned channel, std::uint32_t start,
	std::string_view device) const noexcept
{
	auto result = settings.ResolvedPattern();
	if (channel >= 16 || !result.Count) return result;
	const auto index = device.empty() ? 0u : static_cast<unsigned>(
		std::ranges::find(settings.Devices, device) - settings.Devices.begin());
	if (index >= settings._keyboards.size()) return result;
	const auto& keyboard = settings._keyboards[index];
	const auto sequence = _sequence.load();
	if (sequence & 1) return result;
	const auto attack = keyboard->Attack[channel].load();
	const auto revision = (settings.TimingRevision << 32) | _epoch.load();
	const auto phase = keyboard->Phase[channel].load();
	const auto period = _cellSamples.load();
	if (_phaseRevision.load() != revision || period <= 0) return result;
	// A delayed START may refer to a different chord or tempo. Use the
	// first actual tick on or after the edge, including a rounded boundary.
	const auto written = keyboard->Written.load();
	std::optional<unsigned> historical;
	for (auto i = written; i && written - i < keyboard->History.size(); --i)
	{
		const auto& tick = keyboard->History[(i - 1) % keyboard->History.size()];
		const auto distance = MidiSampleDelta(tick.Frame.load(), start);
		if (distance < 0) break;
		historical = tick.Steps[channel].load();
		if (!distance) break;
		if (written - i + 1 == keyboard->History.size()) return result;
	}
	if (_sequence.load() != sequence) return result;
	if (historical)
	{
		result.StartStep = *historical % result.Count;
		result.FirstCellDelay = 0;
		return result;
	}
	const auto delta = MidiSampleDelta(start, static_cast<std::uint32_t>(phase));
	// Round the boundary, not the period. A 5512.5-frame grid alternates
	// short and long cells, and a recording can start exactly on either.
	const auto fraction = (int((phase >> 32) & 65535) - 32768) / 65536.0;
	const auto cells = static_cast<int>(std::ceil((delta - fraction - .5) / period));
	// Capture the phrase step only. Preview time may precede the master clock.
	result.FirstCellDelay = 0;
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
	if (!all) for (const auto& keyboard : _block->_keyboards)
		if (keyboard->Active[channel]) retained |= keyboard->Channels[channel].Playing;
	const auto stopped = playing & ~retained;
	playing = retained;
	for (unsigned pitch = 0; pitch < 128; ++pitch)
		if (stopped[pitch]) sink.OnEvent(0, MidiEvent::MakeNoteOff(sample, static_cast<std::uint8_t>(channel),
			static_cast<std::uint8_t>(pitch)));
}

// PPQ uses the first increment for tempo. Invert the callback's integrated
// increments in those same units, rounding only the final device edge.
double LiveArp::DeviceFrame(double progress) const noexcept
{
	if (!_frames || progress <= 0) return progress;
	const auto edge = std::lower_bound(_progress.begin() + 1, _progress.begin() + _frames, progress);
	const auto i = static_cast<unsigned>(edge - _progress.begin());
	return i - 1 + (progress - _progress[i - 1]) / (_progress[i] - _progress[i - 1]);
}

// Four shared deadlines bound the work regardless of chord size. Remember
// the rank of each sounding attack so gate edits can retime it mid-cell.
void LiveArp::ScheduleGates(std::uint32_t start) noexcept
{
	_offs = {};
	for (const auto& keyboard : _block->_keyboards)
		if (keyboard->Active.any()) for (const auto& voice : keyboard->Channels)
		{
			if (voice.Playing.none()) continue;
			const auto& step = _pattern.Steps[voice.Column];
			for (unsigned rank = 0; rank < voice.Pitch.size(); ++rank)
			{
				const auto pitch = voice.Pitch[rank];
				if (pitch >= 128 || !voice.Playing[pitch]) continue;
				const auto gate = voice.Column < _pattern.Count ? step.GateAt(rank, _pattern.Gate) : _pattern.Gate;
				auto end = _cellStart + std::max(1u, (_cellLength * gate + 50) / 100);
				if (_frames)
				{
					const auto target = _next - _period * (100 - gate) / 100;
					end = _start + static_cast<std::uint32_t>(std::max(0.0, std::floor(DeviceFrame(target) + .5)));
					if (end == _cellStart) ++end;
				}
				_offs[gate / 25 - 1] = MidiSampleDelta(end, start) < 0 ? start : end;
			}
		}
}

void LiveArp::ReleaseGate(unsigned gate, std::uint32_t sample, IMidiOutputSink& sink) noexcept
{
	for (auto& keyboard : _block->_keyboards)
		if (keyboard->Active.any()) for (auto& voice : keyboard->Channels)
		{
			if (voice.Playing.none()) continue;
			const auto& step = _pattern.Steps[voice.Column];
			for (unsigned rank = 0; rank < voice.Pitch.size(); ++rank)
			{
				const auto length = voice.Column < _pattern.Count ? step.GateAt(rank, _pattern.Gate) : _pattern.Gate;
				if (voice.Pitch[rank] < 128 && length == gate)
				{
					voice.Playing.reset(voice.Pitch[rank]);
					voice.Pitch[rank] = 255;
				}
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
	// Hold the last valid lease across a failed read. A successful null
	// publication, in contrast, really does end the session.
	auto read = _settings.borrow();
	if (read.ReadSucceeded()) _block = std::move(read);
	else _overloaded.store(true, std::memory_order_relaxed);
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
		_pattern = settings->ResolvedPattern();
	}
	bool reconcile = edited;
	for (auto& keyboard : settings->_keyboards)
	{
		const auto losses = keyboard->Losses.load(std::memory_order_acquire);
		const bool lost = losses != keyboard->ObservedLosses;
		keyboard->ObservedLosses = losses;
		if (lost)
		{
			keyboard->Written.store(0);
			reconcile = true;
		}
		for (unsigned ch = 0; ch < 16; ++ch)
		{
			auto& channel = keyboard->Channels[ch];
			if (reset || lost || !(enabled & (1u << ch))) channel = {};
			else if (restart)
			{
				channel.Playing.reset();
				channel.Step = 0;
				if (running && settings->_starter) settings->_starter->Grow(channel, _pattern);
				if (running && direct) channel.ReleaseDirect(start, static_cast<std::uint8_t>(ch), *direct);
			}
			else if (edited && running) channel.Step = channel.Sounding.none() && _pattern.Retrigger ? 0 : channel.Step % _pattern.Count;
			keyboard->Active[ch] = channel.Sounding.any();
		}
	}
	if (reconcile && !restart)
		for (unsigned ch = 0; ch < 16; ++ch) Release(ch, start, sink, false);
	if (settings->_starter) settings->_starter->FinishIfReleased(settings->_keyboards);
	if (!running) return;
	if (_phaseRevision.load() != ((settings->TimingRevision << 32) | epoch))
	{
		_sequence.fetch_add(1);
		_phaseRevision.store(0);
		for (auto& keyboard : settings->_keyboards) keyboard->Written.store(0);
		_sequence.fetch_add(1);
	}
	const auto divisor = MidiQuantisation::Divisor(settings->Fraction);
	_start = start;
	_period = std::max(1.0, clock.SamplesPerBeat / divisor);
	const auto position = clock.Beats * divisor;
	// Recompute from PPQ each block, including a crossing rounded onto frame zero.
	_next = (std::ceil(position - .5 / _period) - position) * _period;
	if (_next < -.5) _next += _period;
	const bool wasRamping = _frames != 0;
	_frames = clock.Rate ? std::min(clock.Rate->Frames, constants::MaxBlockSize) : 0;
	if (_frames)
	{
		auto cursor = clock.Rate->Cursor();
		const auto scale = 1.0 / clock.Rate->RateAt(0);
		for (unsigned i = 0; i < _frames; ++i)
			_progress[i + 1] = _progress[i] + cursor.Next() * scale;
	}
	if (!restart && (edited || _frames || wasRamping))
	{
		if (wasRamping && !_frames)
		{
			_cellStart = _start + static_cast<std::int32_t>(std::floor(_next - _period + .5));
			_cellLength = _start + static_cast<std::uint32_t>(std::floor(DeviceFrame(_next) + .5)) - _cellStart;
		}
		ScheduleGates(start);
	}
	// Limit full keyboard scans independently of the adapter's attack quota.
	// Even at 255 connected devices a callback visits at most 1024 keyboard
	// cells. Releases and recovery are never charged to the attack budget.
	_budget = std::min(64u, 1024u / std::max(1u, static_cast<unsigned>(settings->_keyboards.size())));
	_attacks = vst::MidiBlockCapacity::Ordinary;
	_exhausted = false;
}

bool LiveArp::Accept(const MidiEvent& event, std::uint64_t revision, IMidiOutputSink& sink, unsigned source) noexcept
{
	if (!revision) return false;
	const bool pedal = event.MessageType() == 0xb0 && event.data1 == 64;
	if (!pedal && !event.IsNoteOn() && !event.IsNoteOff()) return false;
	const bool attack = event.IsNoteOn() || (pedal && event.data2 >= 64);
	if (!_block) return attack;
	const auto it = std::ranges::find_if(_block->_keyboards, [source](const auto& key) { return key->Source == source; });
	if (it == _block->_keyboards.end() || revision != ((_active & 0xffffffff00000000ULL)
		| (static_cast<unsigned>(_active) + (*it)->ObservedLosses))) return attack;
	auto& channel = (*it)->Channels[event.Channel()];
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
		if (event.IsNoteOn() && !channel.Held[pitch]) channel.Velocity[pitch] = event.data2;
		channel.Held[pitch] = event.IsNoteOn();
		channel.Direct[pitch] = !_running && event.IsNoteOn();
		if (!channel.Pedal || event.IsNoteOn()) channel.Sounding[pitch] = event.IsNoteOn();
	}
	channel.UpdateChord();
	(*it)->Active[event.Channel()] = channel.Sounding.any();
	if (_block->_starter)
	{
		if (_running && event.IsNoteOn()) _block->_starter->Grow(channel, _pattern);
		else if (event.IsNoteOff() && channel.Held.none()) _block->_starter->FinishIfReleased(_block->_keyboards);
	}
	if (!_running) return false;
	Release(event.Channel(), event.sampleOffset, sink, false);
	if (channel.Sounding.none() && _pattern.Retrigger) channel.Step = 0;
	return true;
}

void LiveArp::Advance(std::uint32_t until, IMidiOutputSink& sink) noexcept
{
	if (!_running || !_block || _exhausted) return;
	for (;;)
	{
		const auto at = _start + static_cast<std::uint32_t>(std::floor(DeviceFrame(_next) + .5));
		for (unsigned i = 0; i < _offs.size(); ++i)
		{
			auto& off = _offs[i];
			if (!off || MidiSampleDelta(*off, until) >= 0 || MidiSampleDelta(*off, at) > 0) continue;
			ReleaseGate((i + 1) * 25, *off, sink);
			off.reset();
		}
		if (MidiSampleDelta(at, until) >= 0) break;
		if (!_budget)
		{
			_overloaded.store(true, std::memory_order_relaxed);
			for (unsigned ch = 0; ch < 16; ++ch) Release(ch, at, sink, true);
			for (auto& keyboard : _block->_keyboards)
				for (auto& channel : keyboard->Channels) channel.Playing.reset();
			_offs = {};
			_phaseRevision.store(0);
			_exhausted = true;
			return;
		}
		--_budget;
		_next += _period;
		const auto next = _start + static_cast<std::uint32_t>(std::floor(DeviceFrame(_next) + .5));
		_cellStart = at;
		_cellLength = next - at;
		_sequence.fetch_add(1);
		for (auto& keyboard : _block->_keyboards)
		{
			if (_pattern.Retrigger && keyboard->Active.none()) continue;
			const auto written = keyboard->Written.load(std::memory_order_relaxed);
			auto& tick = keyboard->History[written % keyboard->History.size()];
			tick.Frame.store(at, std::memory_order_relaxed);
			for (unsigned ch = 0; ch < 16; ++ch)
				tick.Steps[ch].store(static_cast<std::uint8_t>(keyboard->Channels[ch].Step), std::memory_order_relaxed);
			keyboard->Written.store(written + 1, std::memory_order_relaxed);
		}
		_sequence.fetch_add(1);
		for (unsigned ch = 0; ch < 16; ++ch) Release(ch, at, sink, true);
		for (auto& keyboard : _block->_keyboards)
		{
			if (_pattern.Retrigger && keyboard->Active.none()) continue;
			for (unsigned ch = 0; ch < 16; ++ch)
			{
				auto& channel = keyboard->Channels[ch];
				channel.Playing.reset();
				channel.Column = channel.Step;
				const auto& step = _pattern.Steps[channel.Column];
				if (channel.Sounding.none() && _pattern.Retrigger) continue;
				channel.Step = (channel.Step + 1) % _pattern.Count;
				channel.Pitch.fill(255);
				const auto& chord = channel.Chord;
				for (unsigned row = 0; chord.Count && row < step.Velocity.size(); ++row)
				{
					if (!step.Velocity[row]) continue;
					if (!_attacks)
					{
						_overloaded.store(true, std::memory_order_relaxed);
						break;
					}
					const auto velocity = step.Velocity[row];
					if (!chord.OwnsPitch(step, row, _pattern.Gate)) continue;
					--_attacks;
					const unsigned rank = step.RankOffset + row;
					const auto pitch = chord.Pitch(rank);
					channel.Source[row] = chord.Source(rank);
					channel.Pitch[row] = pitch;
					channel.Playing.set(pitch);
					_playing[ch].set(pitch);
					sink.OnEvent(0, MidiEvent::MakeNoteOn(at, static_cast<std::uint8_t>(ch), pitch, velocity));
				}
			}
		}
		ScheduleGates(at);
	}
}

void LiveArp::End(std::uint32_t until, IMidiOutputSink& sink) noexcept
{
	if (!_running || !_block) return;
	Advance(until, sink);
	if (_exhausted) return;
	_sequence.fetch_add(1);
	// Coherent capture receipt: next device frame, sub-frame fraction and next
	// phrase step. An idle retriggered channel starts on step zero.
	const auto frame = _start + static_cast<std::uint32_t>(std::floor(DeviceFrame(_next) + .5));
	const auto fraction = static_cast<std::uint64_t>(std::clamp(
		32768LL + std::llround((DeviceFrame(_next) - std::floor(DeviceFrame(_next) + .5)) * 65536), 0LL, 65535LL));
	_cellSamples.store(_period);
	for (auto& keyboard : _block->_keyboards)
		for (unsigned ch = 0; ch < 16; ++ch)
		{
			const auto& channel = keyboard->Channels[ch];
			const std::uint64_t step = channel.Sounding.none() && _pattern.Retrigger ? 255 : channel.Step;
			keyboard->Attack[ch].store(channel.FirstAttack);
			keyboard->Phase[ch].store(frame | (fraction << 32) | (step << 56));
		}
	_phaseRevision.store((_block->TimingRevision << 32) | static_cast<unsigned>(_playingRevision));
	_sequence.fetch_add(1);
}
