#pragma once

#include "Action.h"
#include "TouchAction.h"

namespace actions
{
	class TouchMoveAction :
		public base::Action
	{
	public:
		TouchMoveAction() = default;

	public:
		enum class Provenance { DeliveredPointer, PointerRefresh, CaptureCancellation };
		Provenance Origin = Provenance::DeliveredPointer;
		TouchAction::TouchType Touch = TouchAction::TOUCH_MOUSE;
		int Index = 0;
		unsigned int MouseButtonsDown = 0u;
		utils::Position2d Position{};
		// Device-relative movement; Y is positive upward, Position remains anchored.
		bool IsRelative = false;
		utils::Position2d RelativeDelta{};
		Modifiers Modifiers = base::Action::MODIFIER_NONE;
	};
}
