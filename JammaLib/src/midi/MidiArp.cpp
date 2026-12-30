#include "MidiArp.h"
#include <cmath>

using namespace midi;

bool ArpStep::Valid() const noexcept
{
	if (Mask >= 2048) return false;
	for (unsigned i = 0; i < Velocity.size(); ++i)
		if (Velocity[i] > 127 || (Velocity[i] != 0) != ((Mask & (1u << i)) != 0)) return false;
	return true;
}

bool ArpPattern::Valid() const noexcept
{
	if (StartStep >= Count || FirstCellDelay > 1000000 || Count > Steps.size() || !Gate || Gate > 100 || Gate % 25) return false;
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

bool ArpLesson::ToggleCell(unsigned column, unsigned row) noexcept
{
	// Row zero writes a rest. Never move a shape still held on the keyboard.
	if (column >= Draft.Steps.size() || row > Pending.Velocity.size() ||
		(column >= Draft.Count && (Rest || Pending.Mask))) return false;
	Draft.Count = std::max(Draft.Count, column + 1);
	auto& step = Draft.Steps[column];
	if (!row) step = {};
	else
	{
		auto& velocity = step.Velocity[row - 1];
		velocity = velocity ? 0 : 100;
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
	std::uint32_t length, std::int32_t shift, std::vector<Input> source, std::vector<Voice>& output)
{
	const auto interval = grid.GridInterval(), divisions = grid.GridDivisions();
	if (!length || !pattern.Valid() || !divisions || interval < divisions ||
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
	const auto delay = static_cast<std::int64_t>(std::llround(
		double(interval) * pattern.FirstCellDelay / (1000000.0 * divisions)));
	std::vector<Voice> voices;
	std::size_t cursor = 0;
	for (unsigned k = 0; k < MaxCells; ++k)
	{
		const auto start = delay + MidiQuantisation::BoundarySampleAt(k, interval, divisions);
		if (start >= length) break;
		const auto next = delay + MidiQuantisation::BoundarySampleAt(k + 1, interval, divisions);
		const auto gate = std::max<std::int64_t>(1, ((next - start) * pattern.Gate + 50) / 100);
		const auto end = std::min<std::int64_t>(length, start + gate);
		while (cursor < source.size() && source[cursor].Event.sampleOffset <= start) apply(source[cursor++]);
		if (pattern.Retrigger && sounding.none()) { phrase = 0; continue; }
		const auto& step = pattern.Steps[phrase];
		phrase = (phrase + 1) % pattern.Count;
		const auto first = voices.size();
		unsigned rank = 0;
		for (unsigned pitch = 0; pitch < 128 && rank < 11 && step.Mask; ++pitch)
			for (unsigned ch = 0; ch < 16; ++ch)
			{
				const auto slot = ch * 128 + pitch;
				if (!sounding[slot]) continue;
				if (const auto velocity = step.Velocity[rank++])
				{
					if (voices.size() == 4096) return false;
					voices.push_back({MidiEvent::MakeNoteOn(rotate(start + shift),
						static_cast<std::uint8_t>(ch), static_cast<std::uint8_t>(pitch), velocity),
						static_cast<std::uint32_t>(end - start), keys[slot].Owner});
				}
				break;
			}
		while (cursor < source.size() && source[cursor].Event.sampleOffset < end)
		{
			const auto at = source[cursor].Event.sampleOffset;
			apply(source[cursor++]);
			for (auto i = first; i < voices.size(); ++i)
			{
				const auto& e = voices[i].Attack;
				if (!sounding[e.Channel() * 128u + e.data1])
					voices[i].Duration = std::min(voices[i].Duration, static_cast<std::uint32_t>(at - start));
			}
		}
	}
	output.swap(voices);
	return true;
}
