#pragma once

#include "ProjectExporter.h"
#include <optional>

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

		static ReaperTimeline Calculate(const ProjectSnapshot& project);
	};
}
