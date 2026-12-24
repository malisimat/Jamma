#pragma once

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <vector>

namespace midi
{
	inline constexpr std::initializer_list<int> AllMidiChannels{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
	inline constexpr std::uint16_t AllMidiChannelMask = (1u << AllMidiChannels.size()) - 1u;

	struct MidiChannelList
	{
		// Keep one-based channels in first-occurrence order.
		explicit MidiChannelList(const std::vector<int>& channels)
		{
			Channels.reserve((std::min)(channels.size(), AllMidiChannels.size()));
			for (const auto channel : channels)
			{
				if (channel < 1 || channel > static_cast<int>(AllMidiChannels.size())) continue;
				const auto bit = static_cast<std::uint16_t>(1u << (channel - 1));
				if ((Mask & bit) != 0u) continue;
				Mask |= bit;
				Channels.push_back(channel);
			}
		}

		std::vector<int> Channels;
		std::uint16_t Mask = 0u;
	};
}
