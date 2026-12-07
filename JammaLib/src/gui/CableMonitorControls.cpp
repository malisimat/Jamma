#include "CableMonitorControls.h"

#include <algorithm>
#include "GuiLabel.h"
#include "GuiPanel.h"
#include "../actions/TouchMoveAction.h"

using namespace gui;
using namespace utils;

CableMonitorControls::CableMonitorControls()
{
	const std::array texts{"Monitor Off", "Monitor On", "Monitor Limit"};
	const std::array tints{GuiStyle::Graphite(), glm::vec3(0.17f, 0.44f, 0.34f), glm::vec3(0.52f, 0.32f, 0.17f)};
	for (size_t state = 0u; state < texts.size(); ++state)
	{
		auto label = GuiLabelParams::PanelScrollRow(texts[state], 0u);
		label.Size = label.MinSize = _LabelSize;
		label.FontSize = graphics::FontOptions::FONT_SMALL;
		label.CenterHorizontally = true;
		label.Texture = "rounded_but";
		label.TextureShader = "texture_tinted";
		label.TintColor = tints[state];
		_labels[state] = std::make_shared<GuiLabel>(label);
	}
}

void CableMonitorControls::InitResources(resources::ResourceLib& resourceLib, bool forceInit)
{
	for (const auto& label : _labels) label->InitResources(resourceLib, forceInit);
}

void CableMonitorControls::ReleaseResources()
{
	for (const auto& label : _labels) label->ReleaseResources();
}

std::optional<Rect2d> CableMonitorControls::_Bounds(const CableInteraction::Cable& cable,
	Size2d viewport, std::span<const Rect2d> occupied)
{
	const auto curve = CableInteraction::CurveControls(cable.Route.Kind, cable.Start.Position, cable.Finish.Position);
	const int width = static_cast<int>(_LabelSize.Width);
	const int height = static_cast<int>(_LabelSize.Height);
	// Try the trigger side first, then use free space farther along crossed cables.
	for (const float t : {0.68f, 0.53f, 0.82f, 0.38f, 0.91f, 0.23f, 0.12f})
	{
		const auto center = CableInteraction::EvaluateCurve(curve, t);
		const int x = static_cast<int>(center.x) - width / 2;
		const int y = static_cast<int>(center.y) - height / 2;
		const Rect2d bounds{x, y, x + width, y + height};
		if (bounds.Left < 0 || bounds.Bottom < 0 || bounds.Right > static_cast<int>(viewport.Width) ||
			bounds.Top > static_cast<int>(viewport.Height)) continue;
		if (std::ranges::none_of(occupied, [&bounds](const auto& taken) { return !taken.Intersected(bounds).IsEmpty(); }))
			return bounds;
	}
	return std::nullopt;
}

void CableMonitorControls::Layout(std::span<const CableInteraction::Cable> cables, const base::GuiElement& owner,
	std::span<const base::GuiElement* const> occluders, const std::function<bool(const CableInteraction::Cable&)>& visible)
{
	_controls.clear();
	if (cables.empty()) return;
	const auto origin = owner.GlobalPosition();
	const auto viewport = owner.GetSize();
	std::vector<Rect2d> occupied;
	for (const auto panel : occluders)
		if (panel && panel->IsVisible())
		{
			const auto pos = panel->GlobalPosition() - origin;
			const auto size = panel->GetSize();
			occupied.push_back({pos.X, pos.Y, pos.X + static_cast<int>(size.Width), pos.Y + static_cast<int>(size.Height)});
		}
	for (const auto& cable : cables)
	{
		if (cable.Start.Kind != CableInteraction::EndpointKind::AdcSource || !cable.Start.Source ||
			cable.Start.Continuation || cable.Finish.Continuation || !visible(cable)) continue;
		const auto bounds = _Bounds(cable, viewport, occupied);
		if (!bounds) continue;
		const auto& source = *cable.Start.Source;
		const auto state = source.MonitorLimited ? State::Limit : source.Monitor ? State::On : State::Off;
		occupied.push_back(*bounds);
		_controls.push_back({cable.Route.TriggerIndex, source.AdcChannel, state, *bounds});
	}
}

void CableMonitorControls::Draw(base::DrawContext& ctx)
{
	for (const auto& control : _controls)
	{
		const auto& label = _labels[static_cast<size_t>(control.Status)];
		label->SetPosition({control.Bounds.Left, control.Bounds.Bottom});
		label->Draw(ctx);
	}
}

const CableMonitorControls::Control* CableMonitorControls::_Find(Position2d point) const noexcept
{
	const auto found = std::ranges::find_if(_controls, [point](const auto& control) { return control.Bounds.Contains(point); });
	return found == _controls.end() ? nullptr : &*found;
}

bool CableMonitorControls::Contains(Position2d point) const noexcept
{
	return _Find(point) != nullptr;
}

CableMonitorControls::TouchResult CableMonitorControls::Touch(const actions::TouchAction& action, const std::function<bool()>& canEdit)
{
	if (_press)
	{
		if (action.State != actions::TouchAction::TOUCH_UP || action.Index != _press->Index || action.Touch != _press->Source)
			return {true};
		const auto request = _press->Request;
		_press.reset();
		const auto hit = _Find(action.Position);
		if (hit && hit->TriggerIndex == request.TriggerIndex && hit->Channel == request.Channel) return {true, request};
		return {true};
	}
	if (action.State != actions::TouchAction::TOUCH_DOWN ||
		(action.Touch != actions::TouchAction::TOUCH_FINGER && action.Index != 0)) return {};
	const auto hit = _Find(action.Position);
	if (!hit) return {};
	if (canEdit())
		_press = Press{{hit->TriggerIndex, hit->Channel, hit->Status == State::Off}, action.Touch, action.Index};
	return {true};
}

bool CableMonitorControls::Move(const actions::TouchMoveAction& action) noexcept
{
	if (!_press) return false;
	if (action.Touch == actions::TouchAction::TOUCH_MOUSE && action.MouseButtonsDown == 0u) _press.reset();
	return true;
}

void CableMonitorControls::Reset() noexcept
{
	_controls.clear();
	_press.reset();
}
