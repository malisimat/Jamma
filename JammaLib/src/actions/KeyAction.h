#pragma once

#include "Action.h"

namespace actions
{
	class KeyAction :
		public base::Action
	{
	public:
		KeyAction() = default;

	public:
		enum KeyActionType
		{
			KEY_UP,
			KEY_DOWN
		};

	public:
		KeyActionType KeyActionType = KEY_DOWN;
		unsigned int KeyChar = 0u;
		bool IsSystem = false;
		bool IsSynthetic = false;
		Action::Modifiers Modifiers = base::Action::MODIFIER_NONE;
	};
}
