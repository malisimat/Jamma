#include "GuiStackPanel.h"

#include <algorithm>

using namespace base;
using namespace gui;
using namespace utils;
using namespace resources;

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

GuiStackPanel::GuiStackPanel(GuiStackPanelParams params)
    : GuiPanel(params)
    , _direction(params.Direction)
    , _spacing(params.Spacing)
    , _padding{ params.PaddingH, params.PaddingV }
    , _wrapContent(params.WrapContent)
    , _layoutDirty(true)
{}

// ---------------------------------------------------------------------------
// Configuration setters
// ---------------------------------------------------------------------------

void GuiStackPanel::SetDirection(StackDirection direction)
{
    _direction = direction;
    InvalidateLayout();
}

void GuiStackPanel::SetSpacing(unsigned int spacing)
{
    _spacing = spacing;
    InvalidateLayout();
}

void GuiStackPanel::SetPadding(unsigned int horizontal, unsigned int vertical)
{
    _padding = { horizontal, vertical };
    InvalidateLayout();
}

void GuiStackPanel::SetWrapContent(bool wrap)
{
    _wrapContent = wrap;
    InvalidateLayout();
}

// ---------------------------------------------------------------------------
// Child / size management
// ---------------------------------------------------------------------------

void GuiStackPanel::AddChild(std::shared_ptr<base::GuiElement> child)
{
    GuiElement::AddChild(child);
    _layoutDirty = true;
}

void GuiStackPanel::SetSize(utils::Size2d size)
{
    GuiElement::SetSize(size);
    InvalidateLayout();
}

void GuiStackPanel::Draw(base::DrawContext& ctx)
{
    ComputeLayout();
    GuiElement::Draw(ctx);
}

bool GuiStackPanel::RouteHitTest(utils::Position2d localPos)
{
	if (!IsVisible() || !IsEnabled())
		return false;

    ComputeLayout();

    if (GuiElement::RouteHitTest(localPos))
        return true;

    for (const auto& child : _children)
    {
        if (!child || !child->IsVisible() || !child->IsEnabled())
            continue;

        auto childLocal = child->ParentToLocal(localPos);
        if (child->RouteHitTest(childLocal))
            return true;
    }

    return false;
}

// ---------------------------------------------------------------------------
// Resource management
// ---------------------------------------------------------------------------

void GuiStackPanel::InitResources(ResourceLib& resourceLib, bool forceInit)
{
    GuiElement::InitResources(resourceLib, forceInit);
    _layoutDirty = true;
    ComputeLayout();
}

void GuiStackPanel::_InitResources(ResourceLib& resourceLib, bool forceInit)
{
    GuiPanel::_InitResources(resourceLib, forceInit);
}

// ---------------------------------------------------------------------------
// Layout invalidation
// ---------------------------------------------------------------------------

void GuiStackPanel::InvalidateLayout()
{
    _layoutDirty = true;
}

// ---------------------------------------------------------------------------
// Layout computation entry point
// ---------------------------------------------------------------------------

void GuiStackPanel::ComputeLayout()
{
    if (!_layoutDirty)
        return;

    _layoutDirty = false;

    if (_children.empty())
        return;

    if (_direction == StackDirection::Horizontal && _wrapContent)
        _ComputeHorizontalWrapped();
    else
        _ComputeLinear();
}

void GuiStackPanel::_ComputeLinear()
{
    const bool horizontal = _direction == StackDirection::Horizontal;
    const auto mainExtent = [horizontal](Size2d size) { return horizontal ? size.Width : size.Height; };
    const auto crossExtent = [horizontal](Size2d size) { return horizontal ? size.Height : size.Width; };
    const auto mainSizing = [horizontal](const GuiElement& child) {
        return horizontal ? child.GetHorizSizing() : child.GetVertSizing();
    };
    const auto crossSizing = [horizontal](const GuiElement& child) {
        return horizontal ? child.GetVertSizing() : child.GetHorizSizing();
    };
    const auto innerExtent = [](unsigned int extent, unsigned int padding) {
        return extent > 2u * padding ? extent - 2u * padding : 0u;
    };

    const auto size = GetSize();
    const auto mainPadding = mainExtent(_padding);
    const auto crossPadding = crossExtent(_padding);
    const auto mainSpace = innerExtent(mainExtent(size), mainPadding);
    const auto crossSpace = innerExtent(crossExtent(size), crossPadding);
    const auto gaps = _spacing * (static_cast<unsigned int>(_children.size()) - 1u);
    const auto available = mainSpace > gaps ? mainSpace - gaps : 0u;

    unsigned int fixed = 0u;
    unsigned int fillCount = 0u;
    for (const auto& child : _children)
    {
        const auto sizing = mainSizing(*child);
        if (sizing == LayoutSizing::Fill)
            ++fillCount;
        else
            fixed += mainExtent(sizing == LayoutSizing::Auto ? child->ContentSize() : child->GetSize());
    }

    unsigned int fillSize = 0u;
    unsigned int fillExtra = 0u;
    if (fillCount > 0u && available > fixed)
    {
        const auto remaining = available - fixed;
        fillSize = remaining / fillCount;
        fillExtra = remaining % fillCount;
    }

    auto position = static_cast<int>(mainPadding);
    if (!horizontal)
        position = static_cast<int>(size.Height) - position;

    for (const auto& child : _children)
    {
        const auto crossMode = crossSizing(*child);
        auto crossSize = crossSpace;
        if (crossMode == LayoutSizing::Auto)
            crossSize = (std::min)(crossExtent(child->ContentSize()), crossSpace);
        else if (crossMode != LayoutSizing::Fill)
            crossSize = crossExtent(child->GetSize());

        const auto mainMode = mainSizing(*child);
        unsigned int mainSize;
        if (mainMode == LayoutSizing::Fill)
        {
            mainSize = fillSize + (fillExtra > 0u ? 1u : 0u);
            if (fillExtra > 0u) --fillExtra;
        }
        else
            mainSize = mainExtent(mainMode == LayoutSizing::Auto ? child->ContentSize() : child->GetSize());

        if (horizontal)
        {
            child->SetPosition({position, static_cast<int>(crossPadding)});
            child->SetSize({mainSize, crossSize});
            position += static_cast<int>(mainSize) + static_cast<int>(_spacing);
        }
        else
        {
            child->SetSize({crossSize, mainSize});
            position -= static_cast<int>(mainSize);
            child->SetPosition({static_cast<int>(crossPadding), position});
            position -= static_cast<int>(_spacing);
        }
    }
}

// ---------------------------------------------------------------------------
// Horizontal stacking with row-wrapping (responsive narrow-width behaviour)
// ---------------------------------------------------------------------------

void GuiStackPanel::_ComputeHorizontalWrapped()
{
    const unsigned int panelW = GetSize().Width;
    const unsigned int panelH = GetSize().Height;
    const unsigned int padH   = _padding.Width;
    const unsigned int padV   = _padding.Height;
    const unsigned int innerW = (panelW > 2u * padH) ? panelW - 2u * padH : 0u;

    // Build rows: each row is a list of child indices.
    std::vector<std::vector<unsigned int>> rows;
    std::vector<unsigned int> currentRow;
    unsigned int rowWidth = 0u;

    for (unsigned int i = 0u; i < static_cast<unsigned int>(_children.size()); ++i)
    {
        const auto& child = _children[i];
        unsigned int childW = (child->GetHorizSizing() == LayoutSizing::Auto)
            ? child->ContentSize().Width
            : child->GetSize().Width;

        if (!currentRow.empty() && rowWidth + _spacing + childW > innerW)
        {
            rows.push_back(currentRow);
            currentRow.clear();
            rowWidth = 0u;
        }

        if (!currentRow.empty())
            rowWidth += _spacing;
        currentRow.push_back(i);
        rowWidth += childW;
    }
    if (!currentRow.empty())
        rows.push_back(currentRow);

    // Lay out each row from the top edge downward.
    int y = static_cast<int>(panelH) - static_cast<int>(padV);
    for (const auto& row : rows)
    {
        // Compute row height = max child height in this row.
        unsigned int rowH = 0u;
        for (unsigned int idx : row)
        {
            unsigned int childH = (_children[idx]->GetVertSizing() == LayoutSizing::Auto)
                ? _children[idx]->ContentSize().Height
                : _children[idx]->GetSize().Height;
            rowH = std::max(rowH, childH);
        }

        y -= static_cast<int>(rowH);

        int x = static_cast<int>(padH);
        for (unsigned int idx : row)
        {
            const auto& child = _children[idx];
            unsigned int childW = (child->GetHorizSizing() == LayoutSizing::Auto)
                ? child->ContentSize().Width
                : child->GetSize().Width;
            // Fill children get the full row height; other sizing modes are capped.
            unsigned int childH;
            if (child->GetVertSizing() == LayoutSizing::Fill)
            {
                childH = rowH;
            }
            else
            {
                unsigned int naturalH = (child->GetVertSizing() == LayoutSizing::Auto)
                    ? child->ContentSize().Height
                    : child->GetSize().Height;
                childH = std::min(naturalH, rowH);
            }

            child->SetPosition({ x, y });
            child->SetSize({ childW, childH });
            x += static_cast<int>(childW) + static_cast<int>(_spacing);
        }

        y -= static_cast<int>(_spacing);
        (void)panelH;  // available for future clip/scroll use
    }
}
