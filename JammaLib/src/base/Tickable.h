#pragma once

#include <optional>
#include "../utils/SteadyTime.h"
#include "../io/UserConfig.h"
#include "../audio/AudioStreamParams.h"

namespace base
{
	class Tickable
	{
	public:
		virtual void OnTick(Time curTime,
			unsigned int samps,
			const std::optional<io::UserConfig>& cfg,
			const std::optional<audio::AudioStreamParams>& params) = 0;
	};
}
