#include "CableMonitorControls.h"

#include <algorithm>
#include "../actions/TouchMoveAction.h"
#include "../base/GuiElement.h"

using namespace gui;
using namespace utils;

CableMonitorControls::CableMonitorControls()
{
	for (size_t state = 0u; state < _icons.size(); ++state)
	{
		base::GuiElementParams icon;
		icon.Size = icon.MinSize = {_IconSize, _IconSize};
		icon.Texture = state >= static_cast<size_t>(State::On) ? "trigger_manual_toggled" : "trigger_manual";
		if (state == static_cast<size_t>(State::Unavailable)) icon.TextureOpacity = 0.4f;
		if (state == static_cast<size_t>(State::Limit))
		{
			icon.TextureShader = "texture_tinted";
			icon.TintColor = {1.0f, 0.58f, 0.25f};
		}
		_icons[state] = std::make_shared<base::GuiElement>(icon);
	}
}

void CableMonitorControls::InitResources(resources::ResourceLib& resourceLib, bool forceInit)
{
	for (const auto& icon : _icons) icon->InitResources(resourceLib, forceInit);
}

void CableMonitorControls::ReleaseResources()
{
	for (const auto& icon : _icons) icon->ReleaseResources();
}

void CableMonitorControls::SetRouting(const std::vector<io::RigFileRouting::TriggerResolution>& triggers)
{
	CancelPress();
	BeginLayout();
	_monitorByChannel.clear();
	for (const auto& trigger : triggers)
		for (const auto& source : trigger.Sources)
		{
			if (source.Kind != io::RigFileRouting::SourceKind::Adc) continue;
			auto& state = _monitorByChannel[source.AdcChannel];
			const auto binding = source.MonitorLimited ? State::Limit : source.Monitor ? State::On : State::Off;
			state = std::max(state, binding);
		}
}

void CableMonitorControls::Place(unsigned int channel, bool available, Position2d anchor, Rect2d clip)
{
	const int x = anchor.X + 4;
	const int y = anchor.Y - _IconSize / 2;
	const Rect2d bounds{x, y, x + _IconSize, y + _IconSize};
	if (clip.IsEmpty() || bounds.Left < clip.Left || bounds.Right > clip.Right ||
		bounds.Bottom < clip.Bottom || bounds.Top > clip.Top) return;
	const auto bound = _monitorByChannel.find(channel);
	const auto state = !available || bound == _monitorByChannel.end() ? State::Unavailable : bound->second;
	_controls.push_back({channel, state, bounds});
}

void CableMonitorControls::Draw(base::DrawContext& ctx)
{
	for (const auto& control : _controls)
	{
		const auto& icon = _icons[static_cast<size_t>(control.Status)];
		icon->SetPosition({control.Bounds.Left, control.Bounds.Bottom});
		icon->Draw(ctx);
	}
}

const CableMonitorControls::Control* CableMonitorControls::_Find(Position2d point) const noexcept
{
	const auto found = std::ranges::find_if(_controls, [point](const auto& control) { return control.Bounds.Contains(point); });
	return found == _controls.end() ? nullptr : &*found;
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
		if (hit && hit->Channel == request.Channel && canEdit()) return {true, request};
		return {true};
	}
	if (action.State != actions::TouchAction::TOUCH_DOWN ||
		(action.Touch != actions::TouchAction::TOUCH_FINGER && action.Index != 0)) return {};
	const auto hit = _Find(action.Position);
	if (!hit) return {};
	if (hit->Status != State::Unavailable && canEdit())
		_press = Press{{hit->Channel, hit->Status == State::Off}, action.Touch, action.Index};
	return {true};
}

bool CableMonitorControls::Move(const actions::TouchMoveAction& action) noexcept
{
	if (!_press) return false;
	if (action.Touch == actions::TouchAction::TOUCH_MOUSE && action.MouseButtonsDown == 0u) _press.reset();
	return true;
}
