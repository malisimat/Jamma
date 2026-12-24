#pragma once

#include <string>
#include <utility>
#include <variant>
#include <vector>
#include "Action.h"
#include "../base/ActionSender.h"
#include "../base/ActionUndo.h"
#include "CommonTypes.h"

namespace actions
{
	class GuiAction :
		public base::Action
	{
	public:
		enum ActionElementType
		{
			ACTIONELEMENT_TOGGLE,
			ACTIONELEMENT_SLIDER,
			ACTIONELEMENT_RADIO,
			ACTIONELEMENT_ROUTER,
			ACTIONELEMENT_RACK,
			ACTIONELEMENT_MIDIQUANTISATION,
			ACTIONELEMENT_BUTTON
		};

		struct GuiInt {
			int Value;
		};

		struct GuiDouble {
			double Value;
		};

		struct GuiString {
			std::string Value;
		};

		struct GuiIntArray {
			std::vector<int> Values;
		};

		struct GuiConnections {
			std::vector<std::pair<unsigned int, unsigned int>> Connections;
		};

	public:
		using GuiData = std::variant<GuiInt, GuiDouble, GuiString, GuiIntArray, GuiConnections>;

		GuiAction() = default;

	public:
		base::Action::Modifiers InputModifiers = base::Action::MODIFIER_NONE;
		unsigned int Index = ~0u;
		ActionElementType ElementType = ACTIONELEMENT_BUTTON;
		GuiData Data{GuiInt{}};
	};


	class GuiActionUndo :
		public base::ActionUndo
	{
	public:
		GuiActionUndo(double value, std::weak_ptr<base::ActionSender> sender)
			: base::ActionUndo(std::move(sender)), _value(value) {}

	public:
		virtual base::UndoType UndoType() const override
		{
			return base::UNDO_DOUBLE;
		}

		double Value() const { return _value; }

	public:
		double _value;
	};
}
