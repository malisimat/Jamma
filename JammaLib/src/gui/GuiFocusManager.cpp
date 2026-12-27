#include "GuiFocusManager.h"

using namespace gui;
using base::GuiElement;

bool GuiFocusManager::RequestFocus(const std::shared_ptr<GuiElement>& element)
{
	auto current = CurrentFocus();
	if (current && current == element)
		return true;

	if (current)
		current->FinalizeEdits();

	if (!element)
	{
		_focus.reset();
		return false;
	}

	if (!element->RequestFocus())
	{
		_focus.reset();
		return false;
	}

	_focus = element;
	return true;
}

void GuiFocusManager::ClearFocus()
{
	if (auto current = CurrentFocus())
		current->FinalizeEdits();

	_focus.reset();
}

bool GuiFocusManager::HasFocus(const std::shared_ptr<GuiElement>& element) const
{
	return element && CurrentFocus() == element;
}

std::shared_ptr<GuiElement> GuiFocusManager::CurrentFocus() const
{
	// A control can give up focus itself, for example when Enter commits a number.
	auto current = _focus.lock();
	return current && current->HasFocus() ? current : nullptr;
}

bool GuiFocusManager::IsEditingText() const
{
	auto current = CurrentFocus();
	return current && current->IsTextEditing();
}
