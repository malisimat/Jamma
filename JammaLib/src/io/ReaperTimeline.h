#pragma once

#include "ProjectExporter.h"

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
		double Interval = 0, Tempo = 0, Cycle = 0, End = 0;
		bool Approximate = false;
		std::vector<Item> Items;

		static ReaperTimeline Calculate(const ProjectSnapshot& project);
	};
}
