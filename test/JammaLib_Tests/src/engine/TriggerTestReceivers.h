#pragma once

#include <memory>
#include <utility>
#include <vector>

#include "actions/TriggerAction.h"
#include "base/ActionReceiver.h"
#include "base/TriggerPunchTarget.h"

namespace test
{
	class SequenceTriggerReceiver :
		public base::ActionReceiver
	{
	public:
		SequenceTriggerReceiver() = default;
		SequenceTriggerReceiver(std::shared_ptr<base::TriggerPunchTarget> sourceTake,
			std::shared_ptr<base::TriggerPunchTarget> targetTake) :
			_sourceTake(std::move(sourceTake)),
			_targetTake(std::move(targetTake)) {}

		virtual actions::ActionResult OnAction(actions::TriggerAction action)
		{
			_actions.push_back(action);

			actions::ActionResult result{
				true,
				"source-loop-take",
				"target-loop-take",
				actions::ACTIONRESULT_DEFAULT,
				nullptr,
				std::weak_ptr<base::GuiElement>()
			};
			if (action.ActionType == actions::TriggerAction::TRIGGER_DITCH)
				result.DitchResult = actions::DitchDisposition::Removed;
			if (action.ActionType == actions::TriggerAction::TRIGGER_REC_START ||
				action.ActionType == actions::TriggerAction::TRIGGER_OVERDUB_START)
			{
				result.TriggerSourceTake = _sourceTake;
				result.TriggerTargetTake = _targetTake;
			}
			return result;
		}

		const std::vector<actions::TriggerAction>& Actions() const
		{
			return _actions;
		}

	private:
		std::vector<actions::TriggerAction> _actions;
		std::shared_ptr<base::TriggerPunchTarget> _sourceTake;
		std::shared_ptr<base::TriggerPunchTarget> _targetTake;
	};

	class TestTriggerPunchTarget : public base::TriggerPunchTarget
	{
	public:
		void SetTriggerSourceMutedAudio(bool muted) noexcept override
		{
			if (muted) ++MuteCount;
			else ++UnmuteCount;
		}
		void TriggerPunchInAudio() noexcept override { ++PunchInCount; }
		void TriggerPunchOutAudio() noexcept override { ++PunchOutCount; }

		unsigned int MuteCount = 0u;
		unsigned int UnmuteCount = 0u;
		unsigned int PunchInCount = 0u;
		unsigned int PunchOutCount = 0u;
	};
}
