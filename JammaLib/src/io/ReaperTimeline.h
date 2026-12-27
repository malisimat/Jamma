#pragma once

#include "ProjectExporter.h"
#include <optional>
#include <ranges>

namespace io
{
	struct ReaperTimeline
	{
		struct Item
		{
			double Offset, Rate;
			unsigned int Ppq = 0;
			int Ticks = 0;
		};
		double Interval = 0, Tempo = 0, Transport = 0, End = 0;
		std::optional<double> Cycle;
		bool Approximate = false;
		std::vector<Item> Items;

		// Timeline item indices and RPP tracks must use the same source order.
		static auto Sources(const ProjectSnapshot::Take& take)
		{
			return take.Leaves | std::views::filter([](const auto& leaf) { return !leaf.Midi || !leaf.Events.empty(); });
		}

		static ReaperTimeline Calculate(const ProjectSnapshot& project);
	};
}
