#include "GuiDropDown.h"
#include "glm/glm.hpp"
#include "glm/ext.hpp"
#include "../actions/GuiAction.h"
#include <algorithm>

using namespace gui;
using namespace base;
using namespace actions;
using namespace utils;
using graphics::GlDrawContext;
using resources::ResourceLib;

GuiElementParams GuiDropDownList::_MakeQuadParams(const std::string& texture)
{
	GuiElementParams p(0,
		DrawableParams{ "" },
		MoveableParams(Position2d{ 0, 0 }, Position3d{ 0, 0, 0 }, 1.0),
		SizeableParams{ 1, 1 },
		"", "", "", {});
	p.Texture = texture;
	p.GuiPassThrough = true;
	return p;
}

std::shared_ptr<GuiLabel> GuiDropDownList::_MakeRowLabel(const std::string& text,
	int y,
	unsigned int width,
	unsigned int rowHeight,
	unsigned int padding,
	std::optional<graphics::FontOptions::FontSize> fontSize)
{
	GuiLabelParams lp;
	lp.String = text;
	lp.FontSize = fontSize;
	lp.VerticalAlign = GuiTextVerticalAlign::Center;
	lp.ClipText = true;
	const GuiTextFrame frame = GuiLabelParams::ResolveTextFrame(
		width,
		rowHeight,
		padding,
		GuiStyle::TextPadding,
		true);
	lp.Position = { (int)frame.PaddingX, y + frame.OffsetY };
	lp.Size = { frame.ContentWidth, frame.TextHeight };
	lp.MinSize = { 1u, frame.TextHeight };
	return std::make_shared<GuiLabel>(lp);
}

// ===========================================================================
// GuiDropDownList
// ===========================================================================

GuiDropDownList::GuiDropDownList(GuiElementParams params,
	std::vector<std::string> items,
	unsigned int rowHeight,
	unsigned int padding,
	std::optional<graphics::FontOptions::FontSize> fontSize,
	const std::string& highlightTexture) :
	GuiElement(params),
	_items(std::move(items)),
	_rowHeight(rowHeight),
	_padding(padding),
	_highlight(-1),
	_highlightQuad(_MakeQuadParams(highlightTexture)),
	_onSelect()
{
	int y = 0;
	for (const auto& item : _items)
	{
		_rowLabels.push_back(_MakeRowLabel(item, y, params.Size.Width, _rowHeight, padding, fontSize));
		y += (int)_rowHeight;
	}
}

void GuiDropDownList::SetSize(Size2d size)
{
	GuiElement::SetSize(size);
	const auto frame = GuiLabelParams::ResolveTextFrame(size.Width, _rowHeight, _padding, GuiStyle::TextPadding, true);
	auto y = frame.OffsetY;
	for (const auto& label : _rowLabels)
	{
		label->SetPosition({static_cast<int>(frame.PaddingX), y});
		label->SetSize({frame.ContentWidth, frame.TextHeight});
		y += static_cast<int>(_rowHeight);
	}
}

void GuiDropDownList::SetOnSelect(std::function<void(int)> onSelect)
{
	_onSelect = std::move(onSelect);
}

void GuiDropDownList::SetHighlight(int index)
{
	if (_items.empty())
	{
		_highlight = -1;
		return;
	}
	_highlight = std::clamp(index, 0, (int)_items.size() - 1);
}

int GuiDropDownList::Highlight() const { return _highlight; }

int GuiDropDownList::_RowFromLocalY(int localY) const
{
	if (_rowHeight == 0u || _items.empty())
		return -1;

	const int row = localY / (int)_rowHeight;
	if (row < 0 || row >= (int)_items.size())
		return -1;

	return row;
}

void GuiDropDownList::_InitResources(ResourceLib& resourceLib, bool forceInit)
{
	GuiElement::_InitResources(resourceLib, forceInit);
	_highlightQuad.InitResources(resourceLib, forceInit);
	for (auto& label : _rowLabels)
	{
		label->SetParent(shared_from_this());
		label->InitResources(resourceLib, forceInit);
	}
}

void GuiDropDownList::_ReleaseResources()
{
	GuiElement::_ReleaseResources();
	_highlightQuad.ReleaseResources();
	for (auto& label : _rowLabels)
	{
		label->ReleaseResources();
		label->SetParent(nullptr);
	}
}

void GuiDropDownList::Draw(base::DrawContext& ctx)
{
	if (!_isVisible)
		return;

	GuiElement::Draw(ctx); // background

	auto& glCtx = dynamic_cast<GlDrawContext&>(ctx);
	auto pos = Position();
	glCtx.PushMvp(glm::translate(glm::mat4(1.0), glm::vec3((float)pos.X, (float)pos.Y, 0.f)));

	if (_highlight >= 0 && _highlight < (int)_items.size())
	{
		_highlightQuad.SetSize({ GetSize().Width, _rowHeight });
		_highlightQuad.SetPosition({ 0, _highlight * (int)_rowHeight });
		_highlightQuad.Draw(ctx);
	}

	for (auto& label : _rowLabels)
		label->Draw(ctx);

	glCtx.PopMvp();
}

ActionResult GuiDropDownList::OnAction(TouchAction action)
{
	if (!_isEnabled || !_isVisible)
		return ActionResult::NoAction();

	const int row = _RowFromLocalY(action.Position.Y);

	if (TouchAction::TouchState::TOUCH_DOWN == action.State)
	{
		if (row >= 0)
			_highlight = row;
		return { true, "", "", ACTIONRESULT_DEFAULT, nullptr, std::weak_ptr<GuiElement>() };
	}

	if (TouchAction::TouchState::TOUCH_UP == action.State)
	{
		if (row >= 0 && _onSelect)
			_onSelect(row);
		return { true, "", "", ACTIONRESULT_DEFAULT, nullptr, std::weak_ptr<GuiElement>() };
	}

	return ActionResult::NoAction();
}

ActionResult GuiDropDownList::OnAction(TouchMoveAction action)
{
	const int row = _RowFromLocalY(action.Position.Y);
	if (row >= 0)
		_highlight = row;

	return { true, "", "", ACTIONRESULT_DEFAULT, nullptr, std::weak_ptr<GuiElement>() };
}

ActionResult GuiDropDownList::OnAction(KeyAction action)
{
	if (KeyAction::KEY_DOWN != action.KeyActionType)
		return { true, "", "", ACTIONRESULT_DEFAULT, nullptr, std::weak_ptr<GuiElement>() };

	switch (action.KeyChar)
	{
	case 0x28: SetHighlight(_highlight + 1); break;  // VK_DOWN
	case 0x26: SetHighlight(_highlight - 1); break;  // VK_UP
	case 0x0D:                                        // VK_RETURN
		if (_highlight >= 0 && _onSelect)
			_onSelect(_highlight);
		break;
	default:
		break;
	}

	return { true, "", "", ACTIONRESULT_DEFAULT, nullptr, std::weak_ptr<GuiElement>() };
}

// ===========================================================================
// GuiDropDown
// ===========================================================================

std::shared_ptr<GuiLabel> GuiDropDown::_MakeClosedLabel(const GuiDropDownParams& params)
{
	GuiLabelParams lp;
	lp.String = (params.InitIndex < params.Items.size()) ? params.Items[params.InitIndex] : std::string();
	lp.FontSize = params.FontSize;
	lp.VerticalAlign = GuiTextVerticalAlign::Center;
	lp.ClipText = true;
	const GuiTextFrame frame = GuiLabelParams::ResolveTextFrame(
		params.Size.Width,
		params.Size.Height,
		params.Padding,
		GuiStyle::TextPadding,
		true);
	lp.Position = { (int)frame.PaddingX, frame.OffsetY };
	lp.Size = { frame.ContentWidth, frame.TextHeight };
	lp.MinSize = { 1u, frame.TextHeight };
	return std::make_shared<GuiLabel>(lp);
}

std::shared_ptr<GuiDropDownList> GuiDropDown::_MakeList(const GuiDropDownParams& params)
{
	GuiElementParams lp(0,
		DrawableParams{ "" },
		MoveableParams(Position2d{ 0, 0 }, Position3d{ 0, 0, 0 }, 1.0),
		SizeableParams{ params.Size.Width, std::max(1u, params.RowHeight * (unsigned int)params.Items.size()) },
		"", "", "", {});
	lp.TextureShader = "colour";
	lp.TextureOpacity = params.ListOpacity;
	lp.TintColor = params.ListTintColor;
	lp.GuiPassThrough = false;
	return std::make_shared<GuiDropDownList>(lp,
		params.Items,
		params.RowHeight,
		params.Padding,
		params.FontSize,
		params.HighlightTexture);
}

GuiDropDown::GuiDropDown(GuiDropDownParams params) :
	GuiElement(params),
	_items(params.Items),
	_selectedIndex(params.Items.empty() ? -1 : (int)std::min((size_t)params.InitIndex, params.Items.size() - 1)),
	_rowHeight(params.RowHeight),
	_padding(params.Padding),
	_label(_MakeClosedLabel(params)),
	_list(_MakeList(params)),
	_popupManager(nullptr),
	_receiver(params.Receiver)
{
	_list->SetOnSelect([this](int index) { _Select(index, true); });
	if (params.ShowIndicator)
	{
		GuiElementParams indicator;
		indicator.Texture = "arrow";
		indicator.GuiPassThrough = true;
		_indicator = std::make_shared<GuiElement>(indicator);
	}
	SetSize(params.Size);
}

void GuiDropDown::SetPopupManager(GuiPopupManager* manager) { _popupManager = manager; }
int GuiDropDown::SelectedIndex() const { return _selectedIndex; }

std::string GuiDropDown::SelectedText() const
{
	return (_selectedIndex >= 0 && _selectedIndex < (int)_items.size()) ? _items[_selectedIndex] : std::string();
}

bool GuiDropDown::IsOpen() const { return _popupManager && _popupManager->Contains(_list); }
bool GuiDropDown::WantsFocusOnPress() const { return true; }

void GuiDropDown::SetSelectedIndex(int index, bool notify)
{
	if (_items.empty())
		return;
	_Select(std::clamp(index, 0, (int)_items.size() - 1), notify);
}

void GuiDropDown::_SyncLabel()
{
	_label->SetString(SelectedText());
}

void GuiDropDown::_Select(int index, bool notify)
{
	_selectedIndex = std::clamp(index, 0, (int)_items.size() - 1);
	_SyncLabel();
	Close();

	if (notify)
	{
		if (auto receiver = GetReceiver() ? GetReceiver() : _receiver.lock())
		{
			GuiAction action;
			action.Index = _index;
			action.ElementType = GuiAction::ACTIONELEMENT_RADIO;
			action.Data = GuiAction::GuiInt{ _selectedIndex };
			receiver->OnAction(action);
		}
	}
}

void GuiDropDown::Open()
{
	if (IsOpen() || _items.empty() || nullptr == _popupManager)
		return;

	// Position the list directly beneath the closed control in global coords.
	auto global = GlobalPosition();
	_list->SetPosition({ global.X, global.Y + (int)GetSize().Height });
	_list->SetHighlight(_selectedIndex < 0 ? 0 : _selectedIndex);
	_popupManager->Open(_list, shared_from_this(), {}, {}, GuiPopupManager::Kind::DropDown);
}

void GuiDropDown::Close()
{
	if (_popupManager) _popupManager->Close(_list);
}

void GuiDropDown::SetSize(Size2d size)
{
	GuiElement::SetSize(size);
	unsigned int indicatorSpace = 0u;
	if (_indicator)
	{
		// Match the inner edge of the rounded_but border on all three sides.
		constexpr unsigned int border = 8u;
		constexpr unsigned int textGap = 4u;
		const auto rightInset = std::min(border, size.Width / 2u);
		const auto innerHeight = size.Height - 2u * std::min(border, size.Height / 2u);
		const auto arrowHeight = std::min(innerHeight, size.Width / 2u * 5u / 6u);
		const auto arrowWidth = arrowHeight * 6u / 5u;
		_indicator->SetVisible(arrowHeight != 0u);
		_indicator->SetSize({arrowWidth, arrowHeight});
		_indicator->SetPosition({static_cast<int>(size.Width - rightInset - arrowWidth),
			static_cast<int>((size.Height - arrowHeight) / 2u)});
		indicatorSpace = std::min(size.Width, arrowWidth + textGap + rightInset - std::min(_padding, rightInset));
	}
	const GuiTextFrame frame = GuiLabelParams::ResolveTextFrame(
		size.Width - indicatorSpace,
		size.Height,
		_padding,
		GuiStyle::TextPadding,
		true);
	_label->SetPosition({ (int)frame.PaddingX, frame.OffsetY });
	_label->SetSize({ frame.ContentWidth, frame.TextHeight });
	_list->SetSize({size.Width, _list->GetSize().Height});
}

void GuiDropDown::_InitResources(ResourceLib& resourceLib, bool forceInit)
{
	GuiElement::_InitResources(resourceLib, forceInit);
	_label->SetParent(shared_from_this());
	_label->InitResources(resourceLib, forceInit);
	if (_indicator) _indicator->InitResources(resourceLib, forceInit);
	_list->InitResources(resourceLib, forceInit);
}

void GuiDropDown::_ReleaseResources()
{
	GuiElement::_ReleaseResources();
	_label->ReleaseResources();
	_label->SetParent(nullptr);
	if (_indicator) _indicator->ReleaseResources();
	_list->ReleaseResources();
}

void GuiDropDown::Draw(base::DrawContext& ctx)
{
	if (!_isVisible)
		return;

	GuiElement::Draw(ctx); // background

	auto& glCtx = dynamic_cast<GlDrawContext&>(ctx);
	auto pos = Position();
	glCtx.PushMvp(glm::translate(glm::mat4(1.0), glm::vec3((float)pos.X, (float)pos.Y, 0.f)));
	_label->Draw(ctx);
	if (_indicator) _indicator->Draw(ctx);
	glCtx.PopMvp();
}

ActionResult GuiDropDown::OnAction(TouchAction action)
{
	if (!_isEnabled || !_isVisible)
		return ActionResult::NoAction();

	if ((TouchAction::TouchState::TOUCH_DOWN == action.State) && HitTest(action.Position))
	{
		_state = STATE_DOWN;
		return {
			true, std::to_string(_index), "", ACTIONRESULT_DEFAULT, nullptr,
			std::static_pointer_cast<base::GuiElement>(shared_from_this())
		};
	}

	if ((TouchAction::TouchState::TOUCH_UP == action.State) && HitTest(action.Position))
	{
		_state = STATE_NORMAL;
		IsOpen() ? Close() : Open();
		return {
			true, std::to_string(_index), "", ACTIONRESULT_DEFAULT, nullptr,
			std::static_pointer_cast<base::GuiElement>(shared_from_this())
		};
	}

	return ActionResult::NoAction();
}

ActionResult GuiDropDown::OnAction(KeyAction action)
{
	if (!_isEnabled || !_isVisible || !_hasFocus)
		return ActionResult::NoAction();

	if ((KeyAction::KEY_UP == action.KeyActionType) && !IsOpen()
		&& ((13 == action.KeyChar) || (32 == action.KeyChar) || (0x28 == action.KeyChar)))
	{
		Open();
		return { true, std::to_string(_index), "", ACTIONRESULT_DEFAULT, nullptr, std::weak_ptr<base::GuiElement>() };
	}

	return ActionResult::NoAction();
}
