#pragma once

#include "Action.h"
#include "CommonTypes.h"

namespace actions
{
	class TouchAction :
		public base::Action
	{
	public:
		TouchAction() = default;

	public:
		enum TouchState
		{
			TOUCH_DOWN,
			TOUCH_UP
		};

		enum TouchType
		{
			TOUCH_MOUSE,
			TOUCH_FINGER
		};

	public:
		TouchState State = TOUCH_DOWN;
		TouchType Touch = TOUCH_MOUSE;
		int Index = 0;
		unsigned int MouseButtonsDown = 0u;
		int Value = 0;
		utils::Position2d Position{};
		Modifiers Modifiers = base::Action::MODIFIER_NONE;
	};
}
