#include "MidiArp.h"
#include <cmath>
#include <algorithm>
#include <limits>

using namespace midi;

struct ArpGate
{
	static bool Valid(unsigned gate) noexcept { return gate && gate <= 100 && gate % 25 == 0; }
	static std::uint8_t Next(unsigned gate) noexcept { return static_cast<std::uint8_t>(gate % 100 + 25); }
};

bool ArpStep::HasOverrides() const noexcept
{
	return std::ranges::any_of(Gate, [](auto gate) { return gate != 0; });
}

bool ArpPattern::HasOverrides() const noexcept
{
	for (unsigned i = 0; i < Count && i < Steps.size(); ++i)
		if (Steps[i].HasOverrides()) return true;
	return false;
}

void ArpPattern::CycleGate() noexcept
{
	Gate = ArpGate::Next(Gate);
	for (auto& step : Steps) step.Gate.fill(0);
}

bool ArpStep::Valid() const noexcept
{
	if (Mask >= 2048 || RankOffset > 22 || RankOffset % Velocity.size()) return false;
	for (unsigned i = 0; i < Velocity.size(); ++i)
	{
		if (Velocity[i] > 127 || (Velocity[i] != 0) != ((Mask & (1u << i)) != 0)) return false;
		if (Gate[i] && (!Velocity[i] || !ArpGate::Valid(Gate[i]))) return false;
	}
	return true;
}

ArpPattern ArpPattern::Rising(unsigned count) noexcept
{
	ArpPattern pattern;
	pattern.Retrigger = true;
	pattern.Count = std::min(count, static_cast<unsigned>(pattern.Steps.size()));
	for (unsigned i = 0; i < pattern.Count; ++i)
	{
		auto& step = pattern.Steps[i];
		const auto row = i % step.Velocity.size();
		step.RankOffset = static_cast<std::uint8_t>(i - row);
		step.Mask = static_cast<std::uint16_t>(1u << row);
		step.Velocity[row] = 60;
	}
	return pattern;
}

std::uint8_t ArpChord::Pitch(unsigned rank) const noexcept
{
	if (rank < Count) return Notes[rank];
	// Start each repetition above the highest key, even for open voicings.
	const unsigned stride = 12 * (1 + (Notes[Count - 1] - Notes[0]) / 12);
	unsigned pitch = Source(rank) + (rank / Count) * stride;
	if (pitch > 127) pitch -= 12 * ((pitch - 116) / 12);
	return static_cast<std::uint8_t>(pitch);
}

bool ArpChord::OwnsPitch(const ArpStep& step, unsigned row, unsigned gate) const noexcept
{
	if (!Count || !step.Velocity[row]) return false;
	if (!(step.Mask & (step.Mask - 1))) return true;
	const auto pitch = Pitch(step.RankOffset + row);
	const auto length = step.GateAt(row, gate);
	for (unsigned i = 0; i < step.Velocity.size(); ++i)
		if (i != row && step.Velocity[i] && Pitch(step.RankOffset + i) == pitch
			&& (step.GateAt(i, gate) > length || (step.GateAt(i, gate) == length && i < row))) return false;
	return true;
}

bool ArpPattern::Valid() const noexcept
{
	if (StartStep >= Count || FirstCellDelay > 1000000 || Count > Steps.size() || !ArpGate::Valid(Gate)) return false;
	bool audible = false;
	for (unsigned i = 0; i < Count; ++i)
	{
		if (!Steps[i].Valid()) return false;
		audible |= Steps[i].Mask != 0;
	}
	return audible;
}

void ArpLesson::Accept(MidiEvent event) noexcept
{
	if ((!event.IsNoteOn() && !event.IsNoteOff()) || event.data1 > 127 || event.data2 > 127) return;
	const unsigned key = event.Channel() * 128u + event.data1;
	const unsigned rank = event.data1 % 12;
	if (event.IsNoteOff())
	{
		if (!_down[key]) return;
		_down.reset(key);
		--Fingers[rank];
		if (_down.none()) Close();
		return;
	}
	if (_down.none()) _discard = Draft.Count == Draft.Steps.size();
	if (!_down[key]) ++Fingers[rank];
	_down.set(key);
	if (_discard) return;
	if (rank == 11) Rest = true;
	else
	{
		Pending.Mask |= static_cast<std::uint16_t>(1u << rank);
		Pending.Velocity[rank] = std::max(Pending.Velocity[rank], event.data2);
	}
}

bool ArpLesson::ToggleCell(unsigned column, unsigned row, bool cycleGate) noexcept
{
	// Row zero writes a rest. Never move a shape still held on the keyboard.
	if (column >= Draft.Steps.size() || row > Pending.Velocity.size() ||
		(column >= Draft.Count && (Rest || Pending.Mask))) return false;
	Draft.Count = std::max(Draft.Count, column + 1);
	auto& step = Draft.Steps[column];
	if (!row) step = {};
	else if (cycleGate && step.Velocity[row - 1])
	{
		const auto gate = step.GateAt(row - 1, Draft.Gate);
		step.Gate[row - 1] = ArpGate::Next(gate);
	}
	else
	{
		auto& velocity = step.Velocity[row - 1];
		velocity = velocity ? 0 : ArpStep::MediumVelocity;
		step.Gate[row - 1] = 0;
		step.Mask ^= static_cast<std::uint16_t>(1u << (row - 1));
	}
	return true;
}

void ArpLesson::Close() noexcept
{
	if (!_discard && !Invalid() && (Rest || Pending.Mask) && Draft.Count < Draft.Steps.size())
		Draft.Steps[Draft.Count++] = Pending;
	Pending = {};
	Rest = false;
}

void ArpLesson::Undo() noexcept
{
	if (Rest || Pending.Mask)
	{
		_discard = true;
		Close();
	}
	else if (Draft.Count) Draft.Steps[--Draft.Count] = {};
}

ArpPattern ArpLesson::Finish() const noexcept
{
	auto copy = *this;
	copy.Close();
	return copy.Draft;
}

bool ArpCompiler::Compile(const ArpPattern& pattern, const MidiQuantisationSettings& grid,
	std::uint32_t length, std::int32_t shift, std::vector<Input> source, std::vector<Voice>& output, std::uint64_t transportStart)
{
	const auto interval = grid.GridInterval(), divisions = grid.GridDivisions();
	// Leave room for two interval remainders and the lap in BoundarySampleAt.
	if (!length || !pattern.Valid() || !divisions || interval < divisions ||
		divisions > (std::numeric_limits<std::int64_t>::max)() / 4u / interval ||
		MidiQuantisation::BoundarySampleAt(MaxCells, interval, divisions) < length) return false;

	// Work in logical coordinates, rotating both ends together only on output.
	const auto rotate = [length](std::int64_t t) {
		return static_cast<std::uint32_t>((t % length + length) % length);
	};
	for (auto& item : source)
		item.Event.sampleOffset = rotate(std::int64_t(item.Event.sampleOffset) - shift);
	std::stable_sort(source.begin(), source.end(), [](const Input& a, const Input& b) {
		if (a.Event.sampleOffset != b.Event.sampleOffset) return a.Event.sampleOffset < b.Event.sampleOffset;
		// Match dry playback, including implicit seam offs before CC64.
		if (a.Event.IsNoteOff() != b.Event.IsNoteOff()) return a.Event.IsNoteOff();
		return a.Event.IsNoteOn() < b.Event.IsNoteOn();
	});

	struct Key { std::uint16_t Owner = 0; bool Held = false; };
	std::array<Key, 2048> keys{};
	std::bitset<16> sustain;
	std::bitset<2048> sounding;
	unsigned phrase = pattern.StartStep;
	bool priming = true;
	const auto apply = [&](Input item) {
		const auto e = item.Event;
		const unsigned ch = e.Channel();
		const auto slot = ch * 128 + (e.data1 & 127);
		if (e.IsNoteOn())
		{
			keys[slot] = {item.Owner, true};
			sounding.set(slot);
		}
		else if (e.IsNoteOff() && keys[slot].Owner == item.Owner)
		{
			keys[slot].Held = false;
			if (!sustain[ch]) sounding.reset(slot);
		}
		else if (e.MessageType() == 0xb0 && e.data1 == 64)
		{
			sustain[ch] = e.data2 >= 64;
			if (!sustain[ch])
				for (unsigned i = ch * 128; i < (ch + 1) * 128; ++i)
					if (!keys[i].Held) sounding.reset(i);
		}
		if (pattern.Retrigger && sounding.none() && !priming && e.sampleOffset) phrase = 0;
	};
	// One lap establishes pedal position, another seeds any sustained tail.
	for (unsigned lap = 0; lap < 2; ++lap)
		for (auto item : source) apply(item);

	priming = false;
	// The first recording establishes transport zero. Later takes can begin
	// between ticks. Round each master boundary before mapping it into the lap.
	const auto origin = grid.HasRemoteGrid() ? grid.RemoteOriginSamps : 0;
	const auto relative = static_cast<std::int64_t>(transportStart % interval)
		- origin % static_cast<std::int64_t>(interval);
	auto firstCell = MidiQuantisation::NearestBoundaryIndex(relative, interval, divisions);
	if (MidiQuantisation::BoundarySampleAt(firstCell, interval, divisions) < relative) ++firstCell;
	std::vector<Voice> voices;
	std::size_t cursor = 0;
	for (unsigned k = 0; k < MaxCells; ++k)
	{
		const auto start = MidiQuantisation::BoundarySampleAt(firstCell + k, interval, divisions) - relative;
		if (start >= length) break;
		const auto next = MidiQuantisation::BoundarySampleAt(firstCell + k + 1, interval, divisions) - relative;
		const auto end = std::min<std::int64_t>(length, next);
		while (cursor < source.size() && source[cursor].Event.sampleOffset <= start) apply(source[cursor++]);
		if (pattern.Retrigger && sounding.none()) { phrase = 0; continue; }
		const auto& step = pattern.Steps[phrase];
		phrase = (phrase + 1) % pattern.Count;
		const auto first = voices.size();
		ArpChord chord;
		std::array<unsigned, 32> slots{};
		for (unsigned pitch = 0; pitch < 128 && chord.Count < chord.Notes.size() && step.Mask; ++pitch)
			for (unsigned ch = 0; ch < 16; ++ch)
			{
				const auto slot = ch * 128 + pitch;
				if (!sounding[slot]) continue;
				slots[chord.Count] = slot;
				chord.Notes[chord.Count++] = static_cast<std::uint8_t>(pitch);
				break;
			}
		std::array<unsigned, 11> sources{};
		for (unsigned row = 0; chord.Count && row < step.Velocity.size(); ++row)
		{
			const auto velocity = step.Velocity[row];
			if (!chord.OwnsPitch(step, row, pattern.Gate)) continue;
			if (voices.size() == 4096) return false;
			const unsigned rank = step.RankOffset + row;
			const auto slot = slots[rank % chord.Count];
			sources[voices.size() - first] = slot;
			const auto gate = step.GateAt(row, pattern.Gate);
			const auto duration = std::max<std::int64_t>(1, ((next - start) * gate + 50) / 100);
			voices.push_back({MidiEvent::MakeNoteOn(rotate(start + shift),
				static_cast<std::uint8_t>(slot / 128), chord.Pitch(rank), velocity),
				static_cast<std::uint32_t>(std::min<std::int64_t>(duration, end - start)), keys[slot].Owner});
		}
		while (cursor < source.size() && source[cursor].Event.sampleOffset < end)
		{
			const auto at = source[cursor].Event.sampleOffset;
			apply(source[cursor++]);
			for (auto i = first; i < voices.size(); ++i)
			{
				if (!sounding[sources[i - first]])
					voices[i].Duration = std::min(voices[i].Duration, static_cast<std::uint32_t>(at - start));
			}
		}
	}
	output.swap(voices);
	return true;
}
