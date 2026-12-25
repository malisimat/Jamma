#include "ReaperTimeline.h"
#include "../audio/PlaybackRate.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <stdexcept>

using namespace io;

class ReaperPeriods
{
public:
	// Bound both the search and the exported editing timeline. A tiny rate
	// discrepancy must never turn an ordinary Jam into a multi-year project.
	static constexpr double MaxDuration = 6 * 3600;
	struct Period
	{
		const ProjectSnapshot::Leaf& Leaf;
		double Rate, Seconds;
	};
	std::vector<Period> Values;

	double JointCycle(unsigned int frequency, double minimumEnd) const
	{
		const double rate = Values.front().Rate;
		if (std::ranges::all_of(Values, [rate](const auto& p) { return p.Rate == rate; }))
		{
			std::uint64_t samples = 1;
			for (const auto& p : Values)
			{
				const auto factor = p.Leaf.Length / std::gcd(samples, p.Leaf.Length);
				if (samples > MaxDuration * frequency / rate / factor)
					throw std::runtime_error("Loop sample lengths require a cycle longer than six hours");
				samples *= factor;
			}
			return samples * rate / frequency;
		}

		// Reconstruct longest/period = wraps/multiplier, using the longest
		// source as the common ruler. Testing denominators in order avoids
		// rounding one rate and then multiplying its error by a second LCM.
		const double longest = std::ranges::max_element(Values, {}, &Period::Seconds)->Seconds;
		const auto limit = static_cast<unsigned int>(std::min(1000000.0, MaxDuration / longest));
		for (unsigned int n = 1; n <= limit; ++n)
		{
			const double candidate = n * longest;
			const double repeats = std::ceil(minimumEnd / candidate);
			if (std::ranges::all_of(Values, [&](const auto& p) {
				const auto wraps = std::round(candidate / p.Seconds);
				const auto residual = std::abs(candidate - wraps * p.Seconds);
				return residual * repeats * frequency / p.Rate <= 0.5;
			})) return candidate;
		}
		throw std::runtime_error("No joint cycle within six hours and one million repeats of the longest source");
	}

	static void MidiTicks(ReaperTimeline::Item& item, const Period& p, double tempo, double end)
	{
		const double beats = p.Seconds * tempo / 60;
		const double wraps = std::ceil((end + item.Offset) / p.Seconds);
		// Prefer an integral source end. Bound accumulated rounding over the
		// entire item, reserving half a tick for each rounded event.
		const int limit = static_cast<int>(std::min(960000.0, INT32_MAX / beats));
		// Keep distinct event positions distinct, even for a one-sample
		// note or a last attack just before the wrap.
		unsigned long previous = 0, shortest = p.Leaf.Length;
		const auto observe = [&](unsigned long position) {
			if (position < previous || position > p.Leaf.Length)
				throw std::runtime_error(p.Leaf.Name + " has invalid MIDI event positions");
			if (position > previous) shortest = std::min(shortest, position - previous);
			previous = position;
		};
		for (const auto& event : p.Leaf.Events) observe(event.sampleOffset);
		observe(p.Leaf.Length);
		const auto minimum = std::ceil(double(p.Leaf.Length) / shortest / beats);
		if (minimum > limit) throw std::runtime_error(p.Leaf.Name + " needs finer MIDI timing than REAPER can represent");
		for (int ppq = std::max(960, static_cast<int>(minimum)); ppq <= limit; ++ppq)
		{
			const double ticks = beats * ppq;
			const auto whole = std::round(ticks);
			if (whole * shortest < p.Leaf.Length || whole > INT32_MAX) continue;
			const double drift = std::abs(ticks - whole) * wraps;
			if (drift > 0.49) continue;
			item.Ppq = ppq;
			item.Ticks = static_cast<int>(whole);
			return;
		}
		throw std::runtime_error(p.Leaf.Name + " cannot repeat within one MIDI tick over the project");
	}
};

ReaperTimeline ReaperTimeline::Calculate(const ProjectSnapshot& project)
{
	if (!project.SampleRate || !project.MasterLength || !project.Beats)
		throw std::runtime_error("Choose a local master with a usable beat count before exporting");
	const auto validRate = audio::PlaybackRate::IsValid;
	if (!validRate(project.Rate) || !validRate(project.MasterRecordingRate) || !std::isfinite(project.MasterPhase))
		throw std::runtime_error("Invalid master rate or phase");
	ReaperTimeline result;
	result.Interval = project.MasterLength * project.MasterRecordingRate / project.SampleRate;
	result.Tempo = 60.0 * project.Beats / result.Interval;
	if (result.Tempo < 0.5 || result.Tempo > 240000)
		throw std::runtime_error("Master tempo is outside the verified REAPER range");

	ReaperPeriods periods;
	for (const auto& station : project.Stations)
		for (const auto& take : station.Takes)
			for (const auto& leaf : take.Leaves)
			{
				if (!leaf.Length || !validRate(take.RecordingRate) || !std::isfinite(leaf.Phase)
					|| (!leaf.Midi && leaf.Samples.size() != leaf.Length)
					|| (!leaf.RightSamples.empty() && (leaf.Midi || leaf.RightSamples.size() != leaf.Length)))
					throw std::runtime_error(leaf.Name + " has invalid loop length, rate or phase");
				periods.Values.push_back({leaf, take.RecordingRate, leaf.Length * take.RecordingRate / project.SampleRate});
			}
	if (periods.Values.empty()) throw std::runtime_error("No completed local Loops to export");
	result.Cycle = periods.JointCycle(project.SampleRate, 60 * project.Rate);
	result.End = std::max(60 * project.Rate, result.Cycle);
	for (const auto& p : periods.Values)
	{
		const auto& leaf = p.Leaf;
		double start = std::fmod(leaf.Phase - project.MasterPhase * project.MasterRecordingRate / p.Rate, leaf.Length);
		if (start < 0) start += leaf.Length;
		Item item{ start / project.SampleRate, 1 / p.Rate };
		double unit = project.SampleRate / p.Rate;
		double period = leaf.Length / (project.SampleRate * item.Rate);
		if (leaf.Midi)
		{
			item.Rate = 1;
			item.Offset *= p.Rate;
			ReaperPeriods::MidiTicks(item, p, result.Tempo, result.End);
			unit = item.Ppq * result.Tempo / 60;
			period = item.Ticks / unit;
		}
		// RPP uses max_digits10. Include double arithmetic and offset
		// conversion in addition to the per-wrap error in encoded periods.
		const auto wraps = std::round(result.Cycle / p.Seconds);
		const double recurrence = std::abs(result.Cycle - wraps * p.Seconds) * std::ceil(result.End / result.Cycle);
		const double drift = std::abs(period - p.Seconds) * std::ceil((result.End + item.Offset / item.Rate) / p.Seconds);
		const double precision = 16 * std::numeric_limits<double>::epsilon() * (result.End + result.Interval);
		const double error = unit * (recurrence + drift + precision);
		if (error > (leaf.Midi ? 0.5 : 1.0))
			throw std::runtime_error(leaf.Name + " exceeds the project timing error limit");
		if (error > 1e-5 || recurrence > precision) result.Approximate = true;
		result.Items.push_back(item);
	}
	return result;
}
