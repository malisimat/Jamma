#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <span>
#include <vector>
#include "../audio/RackMix.h"
#include "../gui/GuiRack.h"
#include "../gui/GuiSlider.h"

namespace engine
{
	class RackAudioRoutes
	{
		using MixerBank = std::span<const std::shared_ptr<audio::AudioMixer>>;

		static bool Linkable(double level) noexcept
		{
			return level >= 0.0 && level <= 10.0;
		}

	public:
		static bool Propose(audio::StereoLinks& links, unsigned left, const std::vector<double>& gains)
		{
			if (left >= gains.size() || gains.size() - left < 2) return false;
			const auto l = gains[left], r = gains[left + 1];
			const auto gain = (std::max)(l, r);
			if (!Linkable(l) || !Linkable(r)) return false;
			links.push_back({left, gain ? static_cast<float>((r - l) / gain) : 0.f});
			std::ranges::sort(links, {}, &audio::StereoLink::Left);
			return audio::StereoLayout::Valid(links, gains.size());
		}

		static bool Adjust(gui::GuiRack& rack, audio::StereoLinks& links, MixerBank bank, unsigned channel, double value)
		{
			if (channel >= bank.size() || !std::isfinite(value)) return false;
			for (auto& [left, balance] : links)
			{
				if (channel != left && channel != left + 1) continue;
				if (left + 1 >= bank.size()) return false;
				double gain = value;
				if (channel == left + 1)
				{
					if (std::abs(value) > 1.0) return false;
					balance = static_cast<float>(value);
					gain = (std::max)(bank[left]->UnmutedLevel(), bank[left + 1]->UnmutedLevel());
				}
				else if (!Linkable(gain)) return false;
				const auto [l, r] = audio::StereoLayout::Gains(gain, balance);
				bank[left]->SetUnmutedLevel(l);
				bank[left + 1]->SetUnmutedLevel(r);
				if (const auto slider = rack.GetChannelSlider(channel))
					slider->SynchronizeValueFromOwner(channel == left ? gain : balance);
				return true;
			}
			// Only crossing the supported gain range can change link eligibility.
			const bool wasLinkable = Linkable(bank[channel]->UnmutedLevel());
			bank[channel]->SetUnmutedLevel(value);
			if (const auto slider = rack.GetChannelSlider(channel))
				slider->SynchronizeValueFromOwner(value);
			if (wasLinkable != Linkable(value)) rack.RefreshStereoAvailability();
			return true;
		}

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
