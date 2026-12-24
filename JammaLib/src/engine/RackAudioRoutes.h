#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <span>
#include <vector>
#include "../audio/AudioMixer.h"
#include "../gui/GuiRack.h"

namespace engine
{
	class RackAudioRoutes
	{
		using MixerBank = std::span<const std::shared_ptr<audio::AudioMixer>>;

	public:
		// Restore both structural mixer banks and their presentation from the same validated map.
		static bool Restore(gui::GuiRack& rack, MixerBank active, MixerBank staged,
			const std::vector<std::vector<unsigned long>>& routes, unsigned int outputLimit)
		{
			const auto inputCount = (std::max)(active.size(), staged.size());
			if (routes.size() > inputCount) return false;

			std::vector<std::vector<unsigned int>> validated(inputCount);
			const auto currentOutputs = rack.NumOutputChannels();
			auto requiredOutputs = currentOutputs;
			for (std::size_t input = 0u; input < routes.size(); ++input)
			{
				auto& destinations = validated[input];
				for (const auto output : routes[input])
				{
					if (output >= outputLimit || std::find(destinations.begin(), destinations.end(), output) != destinations.end())
						return false;
					const auto channel = static_cast<unsigned int>(output);
					destinations.push_back(channel);
					requiredOutputs = (std::max)(requiredOutputs, channel + 1u);
				}
			}

			if (requiredOutputs > currentOutputs) rack.SetNumOutputChannels(requiredOutputs);
			rack.ClearRoutes();
			for (std::size_t input = 0u; input < validated.size(); ++input)
				for (const auto output : validated[input])
					rack.AddRoute(static_cast<unsigned int>(input), output);
			for (const auto mixers : {active, staged})
				for (std::size_t input = 0u; input < mixers.size(); ++input)
					mixers[input]->SetChannels(validated[input]);
			return true;
		}
	};
}
