#pragma once

#include <memory>
#include <vector>
#include <functional>
#include <optional>
#include "GuiElement.h"
#include "../actions/TouchAction.h"
#include "../actions/KeyAction.h"

namespace gui
{
	// Scene-level popup layer + input capture.
	//
	// Popups are already-initialised GuiElements positioned in global (scene
	// overlay) coordinates. The manager renders them after the normal GUI tree and
	// captures input while any popup is open:
	//   - input is routed to the topmost popup first;
	//   - a press outside the topmost popup dismisses it (outside-click dismiss);
	//   - Escape dismisses the topmost popup.
	// The manager does not own resource lifetime; the opening control initialises
	// and releases its own popup content.
	class GuiPopupManager
	{
	public:
		enum class Kind { Dialog, DropDown };

		// Push a popup onto the stack. `owner` is informational (the control
		// that opened it) and is held weakly.
		void Open(std::shared_ptr<base::GuiElement> element,
			std::shared_ptr<base::GuiElement> owner = nullptr,
			std::function<void()> onClosed = {},
			std::function<bool()> canDismiss = {}, Kind kind = Kind::Dialog);
		bool ConsumeDismissedRelease(actions::TouchAction action);

		// Close the topmost popup. No-op when empty.
		void Close();
		// Remove this popup wherever it is in the stack, preserving other entries.
		void Close(const std::shared_ptr<base::GuiElement>& element);
		void CloseAll();
		void CloseOwnedBy(const std::shared_ptr<base::GuiElement>& subtree);

		bool IsOpen() const;
		bool HasDialog() const;
		bool Contains(const std::shared_ptr<base::GuiElement>& element) const;
		std::shared_ptr<base::GuiElement> Top() const;
		std::shared_ptr<base::GuiElement> OwnerOfTop() const;

		void Draw(base::DrawContext& ctx);

		// While a popup is open these capture input. Returns an eaten result so
		// the scene does not fall through to controls beneath the popup.
		actions::ActionResult OnAction(actions::TouchAction action);
		actions::ActionResult OnAction(actions::TouchMoveAction action);
		actions::ActionResult OnAction(actions::KeyAction action);

	private:
		struct Popup
		{
			std::shared_ptr<base::GuiElement> Element;
			std::weak_ptr<base::GuiElement> Owner;
			std::function<void()> OnClosed;
			// Guards user dismissal only; owner teardown/accepted revisions always close.
			std::function<bool()> CanDismiss;
			Kind Type;
		};

		std::vector<Popup> _popups;
		std::optional<actions::TouchAction> _dismissedPress;
	};
}
