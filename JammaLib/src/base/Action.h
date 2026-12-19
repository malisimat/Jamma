#pragma once

#include <optional>
#include <memory>
#include <utility>
#include "../utils/CommonTypes.h"
#include "../utils/SteadyTime.h"
#include "../audio/AudioStreamParams.h"
#include "../io/UserConfig.h"

namespace base
{
	class ActionReceiver;

	class Action
	{
	public:
		enum Modifiers
		{
			MODIFIER_NONE = 0,
			MODIFIER_CTRL = 1,
			MODIFIER_ALT = 2,
			MODIFIER_SHIFT = 4
		};

	public:
		Time GetActionTime() const { return _actionTime; }
		void SetActionTime(Time time) { _actionTime = time; }

		std::optional<io::UserConfig> GetUserConfig() const { return _userConfig; }
		void SetUserConfig(io::UserConfig cfg) { _userConfig = std::move(cfg); }

		std::optional<audio::AudioStreamParams> GetAudioParams() const { return _audioStreamParams; }
		void SetAudioParams(audio::AudioStreamParams params) { _audioStreamParams = std::move(params); }

	protected:
		Time _actionTime = std::chrono::steady_clock::now();
		std::optional<io::UserConfig> _userConfig;
		std::optional<audio::AudioStreamParams> _audioStreamParams;
	};
}
