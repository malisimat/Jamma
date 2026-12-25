#pragma once

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

namespace audio
{
	struct StereoLink
	{
		unsigned Left;
		float Balance;
		bool operator==(const StereoLink&) const = default;
	};

	using StereoLinks = std::vector<StereoLink>;
	using StereoRows = std::vector<std::vector<unsigned long>>;

	struct StereoLayout
	{
		static std::pair<double, double> Gains(double gain, float balance)
		{
			return {gain * (1.0 - (std::max)(0.f, balance)), gain * (1.0 + (std::min)(0.f, balance))};
		}

		static bool Valid(const StereoLinks& links, size_t width)
		{
			size_t next = 0;
			for (const auto& [left, balance] : links)
			{
				if (left < next || left >= width || width - left < 2 ||
					!std::isfinite(balance) || std::abs(balance) > 1.f) return false;
				next = size_t(left) + 2;
			}
			return true;
		}

		static bool ValidLevels(const StereoLinks& links, const std::vector<double>& levels)
		{
			if (!StereoLayout::Valid(links, levels.size())) return false;
			for (const auto& [left, balance] : links)
			{
				const auto l = levels[left], r = levels[left + 1];
				const auto gain = (std::max)(l, r);
				auto [a, b] = StereoLayout::Gains(gain, balance);
				if (!std::isfinite(l) || !std::isfinite(r) || l < 0 || r < 0 || gain > 10.0 ||
					std::abs(a - l) > 1e-6 || std::abs(b - r) > 1e-6) return false;
			}
			return true;
		}

		static bool Reserve(std::vector<unsigned>& gaps, unsigned left)
		{
			for (auto other : gaps)
			{
				if (other == left) return true;
				if ((std::max)(other, left) - (std::min)(other, left) == 1) return false;
			}
			gaps.push_back(left);
			return true;
		}

		static bool ReserveDestinations(std::vector<unsigned>& gaps, const StereoLinks& links, const StereoRows& rows)
		{
			for (const auto& link : links)
			{
				if (link.Left >= rows.size()) return false;
				for (auto bus : rows[link.Left])
					if (!Reserve(gaps, bus)) return false;
			}
			return true;
		}

		static bool Compatible(const StereoLinks& links, const StereoRows& rows, unsigned outputs)
		{
			if (!Valid(links, rows.size())) return false;
			std::vector<unsigned> gaps;
			for (const auto& [left, balance] : links)
			{
				const auto& l = rows[left];
				const auto& r = rows[left + 1];
				if (l.size() != r.size()) return false;
				for (auto d : l)
					if (d >= outputs || outputs - d < 2 || std::count(l.begin(), l.end(), d) != 1 ||
						std::count(r.begin(), r.end(), d + 1) != 1 || !Reserve(gaps, d)) return false;
			}
			return true;
		}

		static const StereoLink* Member(const StereoLinks& links, unsigned index)
		{
			for (const auto& link : links)
				if (index == link.Left || (index && index - 1 == link.Left)) return &link;
			return nullptr;
		}

		static bool Toggle(StereoRows& rows, const StereoLinks& links, unsigned input, unsigned output, unsigned width)
		{
			if (input >= rows.size() || output >= width || !Compatible(links, rows, width)) return false;
			auto candidate = rows;
			auto toggle = [&](unsigned i, unsigned d) {
				auto& row = candidate[i];
				if (!std::erase(row, d)) row.push_back(d);
			};
			toggle(input, output);
			if (const auto* pair = Member(links, input))
			{
				if (input == pair->Left)
				{
					if (width - output < 2) return false;
					toggle(input + 1, output + 1);
				}
				else
				{
					if (!output) return false;
					toggle(input - 1, output - 1);
				}
			}
			if (!Compatible(links, candidate, width)) return false;
			rows.swap(candidate);
			return true;
		}

		static void Clear(StereoRows& rows, const StereoLinks& links, bool source, unsigned index)
		{
			if (!Valid(links, rows.size())) return;
			if (source)
			{
				if (index >= rows.size()) return;
				rows[index].clear();
				if (const auto* pair = Member(links, index))
					rows[pair->Left + (index == pair->Left)].clear();
				return;
			}
			for (const auto& [left, balance] : links)
			{
				if (std::erase(rows[left], index)) std::erase(rows[left + 1], index + 1);
				if (std::erase(rows[left + 1], index) && index) std::erase(rows[left], index - 1);
			}
			for (auto& row : rows) std::erase(row, index);
		}

		static void Trim(StereoRows& rows, const StereoLinks& links, unsigned outputs)
		{
			for (const auto& [left, balance] : links)
				if (left < rows.size() && outputs) std::erase(rows[left], outputs - 1);
			for (auto& row : rows) std::erase_if(row, [outputs](auto d) { return d >= outputs; });
		}
	};
}
