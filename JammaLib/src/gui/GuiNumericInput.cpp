#include "GuiNumericInput.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

using namespace gui;
using namespace actions;
using namespace utils;

GuiNumericInputParams GuiNumericInput::_WithInitialText(GuiNumericInputParams params)
{
	// Seed the text field with the formatted initial value.
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%.*f", std::max(0, params.Decimals), params.InitValue);
	params.Text = buf;
	return params;
}

GuiNumericInput::GuiNumericInput(GuiNumericInputParams params) :
	GuiTextBox(_WithInitialText(params)),
	_integerOnly(params.IntegerOnly), _rejectOutOfRange(params.RejectOutOfRange),
	_onInvalidValue(std::move(params.OnInvalidValue)),
	_min(params.Min),
	_max(params.Max),
	_step(params.Step),
	_pixelsPerStep(std::max(1, params.PixelsPerStep)),
	_decimals(std::max(0, params.Decimals)),
	_value(0.0),
	_dragging(false),
	_dragMoved(false),
	_selectingText(false),
	_dragStart{ 0, 0 },
	_dragStartValue(0.0)
{
	_value = _Clamp(params.InitValue);
}

double GuiNumericInput::Value() const
{
	return _value;
}

void GuiNumericInput::SetValue(double value, bool notify)
{
	_ApplyValue(value, notify);
}

double GuiNumericInput::_Clamp(double v) const
{
	return std::isfinite(v) ? std::clamp(v, _min, _max) : _value;
}

std::string GuiNumericInput::_Format(double v) const
{
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%.*f", _decimals, v);
	return buf;
}

void GuiNumericInput::_ApplyValue(double v, bool notify)
{
	_value = _Clamp(v);
	SetText(_Format(_value), notify);
}

bool GuiNumericInput::_AcceptChar(char c) const
{
	return c >= '0' && c <= '9';
}

void GuiNumericInput::_OnCommit()
{
	try
	{
		size_t consumed = 0;
		const double parsed = std::stod(_text, &consumed);
		const bool valid = consumed == _text.size() && std::isfinite(parsed) &&
			(!_integerOnly || std::trunc(parsed) == parsed) &&
			(!_rejectOutOfRange || (parsed >= _min && parsed <= _max));
		if (valid) _ApplyValue(parsed, false);
		else { SetText(_Format(_value), false); if (_onInvalidValue) _onInvalidValue(); }
	}
	catch (...)
	{
		// Parse failure: revert to the last valid value.
		SetText(_Format(_value), false);
		if (_onInvalidValue) _onInvalidValue();
	}

	GuiTextBox::_OnCommit();
	ClearFocus();
}

ActionResult GuiNumericInput::OnAction(TouchAction action)
{
	if (action.Touch == TouchAction::TOUCH_MOUSE && action.Index == 4)
		return ActionResult::NoAction();
	if (!IsVisible() || !IsEnabled()) return ActionResult::NoAction();
	if (TouchAction::TouchState::TOUCH_DOWN == action.State && HitTest(action.Position))
	{
		_dragging = (action.Modifiers & base::Action::MODIFIER_ALT) != 0;
		_selectingText = !_dragging;
		_dragMoved = false;
		_dragStart = action.Position;
		_dragStartValue = _value;
	}
	else if (TouchAction::TouchState::TOUCH_UP == action.State)
	{
		_dragging = false;
		_selectingText = false;
	}

	return GuiTextBox::OnAction(action);
}

ActionResult GuiNumericInput::OnAction(TouchMoveAction action)
{
	if (!IsVisible() || !IsEnabled()) return ActionResult::NoAction();
	if (TouchMoveAction::Provenance::CaptureCancellation == action.Origin)
	{
		_dragging = false;
		_dragMoved = false;
		_selectingText = false;
		return ActionResult::NoAction();
	}
	if (_dragging)
	{
		const int dy = action.Position.Y - _dragStart.Y;
		if (std::abs(dy) >= _pixelsPerStep)
			_dragMoved = true;

		if (_dragMoved)
		{
			const int steps = dy / _pixelsPerStep;
			const double next = _Clamp(_dragStartValue + static_cast<double>(steps) * _step);
			if (_value != next) _ApplyValue(next, true);
			return { true, std::to_string(_index), "", ACTIONRESULT_DEFAULT, nullptr, std::weak_ptr<base::GuiElement>() };
		}
	}
	else if (_selectingText)
	{
		_SetCaret(_CaretFromLocalX(action.Position.X), true);
		return { true, std::to_string(_index), "", ACTIONRESULT_DEFAULT, nullptr, std::weak_ptr<base::GuiElement>() };
	}

	return GuiTextBox::OnAction(action);
}

void GuiNumericInput::SynchronizeValueFromOwner(double value)
{
	if (HasFocus()) _value = _Clamp(value);
	else SetValue(value, false);
}

void GuiNumericInput::ClearPointerState()
{
	GuiTextBox::ClearPointerState();
	_dragging = false;
	_dragMoved = false;
	_selectingText = false;
}
