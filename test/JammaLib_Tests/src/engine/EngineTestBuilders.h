#pragma once

#include <memory>
#include <string>

#include "engine/LoopTake.h"
#include "engine/Station.h"

namespace test
{
	inline std::shared_ptr<engine::Station> MakeTestStation(const std::string& name = "station")
	{
		engine::StationParams params;
		params.Name = name;
		params.Size = { 100, 100 };
		audio::MergeMixBehaviourParams merge;
		auto mixerParams = engine::Station::GetMixerParams(params.Size, merge);
		return std::make_shared<engine::Station>(params, mixerParams);
	}

	inline std::shared_ptr<engine::LoopTake> MakeLoopTake(const std::string& id = "take-0")
	{
		engine::LoopTakeParams params;
		params.Id = id;
		params.Size = { 100, 100 };
		audio::MergeMixBehaviourParams merge;
		auto mixerParams = engine::LoopTake::GetMixerParams(params.Size, merge);
		return std::make_shared<engine::LoopTake>(params, mixerParams);
	}
}
