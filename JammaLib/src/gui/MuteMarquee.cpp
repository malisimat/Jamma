#include "MuteMarquee.h"

#include <algorithm>
#include <cmath>
#include <tuple>
#include <utility>
#include "GuiPopup.h"
#include "SceneSelector.h"
#include "../graphics/Camera.h"
#include "../engine/Station.h"

using namespace actions;
using namespace engine;
using namespace gui;
using namespace utils;

MuteMarquee::MuteMarquee()
{
	for (auto& edge : _outline)
	{
		edge = std::make_shared<GuiPanel>(GuiPopupParams::FlatRect(1u, 1u, { 0.30f, 0.75f, 1.0f }, 0.95f));
		edge->SetVisible(false);
	}
}

template<typename Visitor>
bool MuteMarquee::_VisitMembership(const Stations& stations, Visitor visit)
{
	for (const auto& station : stations)
	{
		if (!station) continue;
		if (!visit(station.get())) return false;
		for (const auto& take : station->GetLoopTakes())
		{
			if (!visit(take.get())) return false;
			for (const auto& loop : take->GetLoops())
				if (!visit(loop.get())) return false;
			for (const auto& loop : take->GetMidiLoops())
				if (const auto model = loop->Model(); model && !visit(model.get())) return false;
		}
	}
	return true;
}

bool MuteMarquee::_CurrentLocked(const Context& context) const
{
	if (!_gesture || _cancelRequested || !context.Controller || !context.Controller->MuteMarqueeActive() ||
		(context.RigRevision && _gesture->RigRevision != *context.RigRevision)) return false;

	const auto& membership = _gesture->Membership;
	std::size_t index = 0u;
	const bool same = _VisitMembership(context.Members, [&](const auto* member) {
		return index < membership.size() && membership[index++] == member;
	});
	return same && index == membership.size();
}

void MuteMarquee::BeginLocked(const Context& context)
{
	if (!context.Controller->BeginMuteMarquee(context.Members))
	{
		context.Selector.ClearBackgroundClick();
		_consumeRelease = true;
		return;
	}
	auto& gesture = _gesture.emplace();
	gesture.RigRevision = context.RigRevision.value_or(0u);
	_VisitMembership(context.Members, [&](const auto* member) {
		gesture.Membership.push_back(member);
		return true;
	});
}

void MuteMarquee::_Finish(SceneSelector& selector)
{
	selector.ClearBackgroundClick();
	_gesture.reset();
	for (const auto& edge : _outline) edge->SetVisible(false);
}

void MuteMarquee::CancelLocked(const Context& context)
{
	if (!HandlesInput()) return;
	_consumeRelease |= Active();
	_Finish(context.Selector);
	_cancelRequested = context.Controller && context.Controller->MuteMarqueeActive() &&
		!context.Controller->CancelMuteMarquee(context.Members, context.Publish);
}

bool MuteMarquee::ConsumePendingRelease(const TouchAction& action) noexcept
{
	if (action.Touch != TouchAction::TOUCH_MOUSE || action.Index != 1) return false;
	if (action.State == TouchAction::TOUCH_DOWN)
	{
		_consumeRelease = false;
		return false;
	}
	return std::exchange(_consumeRelease, false);
}

void MuteMarquee::MoveLocked(const TouchMoveAction& action, const Context& context, bool blocked)
{
	if (_cancelRequested || blocked || action.MouseButtonsDown != 2u || action.Modifiers != base::Action::MODIFIER_NONE)
		CancelLocked(context);
	// Presentation samples the current rectangle once per frame.
	else context.Selector.MoveBackgroundClick(action, true);
}

MuteMarquee::TouchResult MuteMarquee::TouchLocked(const TouchAction& action, const Context& context, bool blocked)
{
	const bool mouse = action.Touch == TouchAction::TOUCH_MOUSE;
	const bool down = action.State == TouchAction::TOUCH_DOWN;
	if (!_CurrentLocked(context) || blocked || (mouse && down && action.Index != 4))
	{
		CancelLocked(context);
		if (mouse && action.Index == 1)
		{
			_consumeRelease = false;
			if (!down) return TouchResult::Consumed;
		}
		return TouchResult::Ignored;
	}
	if (!mouse || down || action.Index != 1) return TouchResult::Consumed;

	const bool moved = action.Position != context.Selector.BackgroundPressPosition() ||
		context.Selector.MuteMarqueeRectangle().has_value();
	if (moved)
	{
		TouchMoveAction finalMove;
		finalMove.Touch = TouchAction::TOUCH_MOUSE;
		finalMove.Position = action.Position;
		finalMove.MouseButtonsDown = 2u;
		context.Selector.MoveBackgroundClick(finalMove, true);
		UpdateLocked(context);
	}
	_consumeRelease = false;
	if (!Active()) return TouchResult::Consumed;

	context.Controller->CommitMuteMarquee();
	_Finish(context.Selector);
	return moved ? TouchResult::Consumed : TouchResult::UnmuteAll;
}

void MuteMarquee::UpdateLocked(const Context& context)
{
	if (!_CurrentLocked(context))
	{
		CancelLocked(context);
		return;
	}
	const auto rectangle = context.Selector.MuteMarqueeRectangle();
	if (!rectangle) return;
	auto targets = TargetsLocked(context, *rectangle, context.Selector.CurrentSelectDepth());
	const auto key = [](const auto& id) { return std::tie(id.Kind, id.StationId, id.TakeId, id.EntityId); };
	std::ranges::sort(targets, {}, key);
	targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
	if (targets != _gesture->Targets)
	{
		if (!context.Controller->PreviewMuteMarquee(targets, context.Members, context.Publish))
		{
			CancelLocked(context);
			return;
		}
		_gesture->Targets = std::move(targets);
	}
	const auto width = static_cast<unsigned int>((std::max)(1, rectangle->Right - rectangle->Left));
	const auto height = static_cast<unsigned int>((std::max)(1, rectangle->Top - rectangle->Bottom));
	const auto bottomLeft = Position2d{ rectangle->Left, rectangle->Bottom };
	const std::array positions{ bottomLeft, Position2d{ rectangle->Left, rectangle->Top },
		bottomLeft, Position2d{ rectangle->Right, rectangle->Bottom } };
	for (std::size_t i = 0; i < _outline.size(); ++i)
	{
		_outline[i]->SetPosition(positions[i]);
		_outline[i]->SetSize(i < 2u ? Size2d{ width, 1u } : Size2d{ 1u, height });
		_outline[i]->SetVisible(true);
	}
}

std::optional<MuteMarquee::PreviewMembers> MuteMarquee::PreviewLocked(const Stations& stations, const SceneSelector& selector) const
{
	if (!Active() || !selector.MuteMarqueeRectangle()) return std::nullopt;
	PreviewMembers members;
	for (const auto& station : stations)
	{
		const auto stationHit = std::ranges::any_of(_gesture->Targets, [&](const auto& id) {
			return id.Kind == GroupTargetKind::Station && id.StationId == station->Id();
		});
		members[station->GlobalId()] = stationHit;
		for (const auto& take : station->GetLoopTakes())
		{
			const auto takeHit = stationHit || std::ranges::any_of(_gesture->Targets, [&](const auto& id) {
				return id.Kind == GroupTargetKind::Take && id.StationId == station->Id() && id.TakeId == take->Id();
			});
			members[take->GlobalId()] = takeHit;
			for (const auto& loop : take->GetLoops())
				if (const auto model = loop->Model()) members[model->GlobalId()] = takeHit;
			for (const auto& loop : take->GetMidiLoops())
				if (const auto model = loop->Model()) members[model->GlobalId()] = takeHit;
		}
	}
	return members;
}

std::vector<GroupTargetId> MuteMarquee::TargetsLocked(const Context& context, Rect2d rectangle, base::SelectDepth depth)
{
	std::vector<GroupTargetId> hits;
	if (!context.Viewport.Width || !context.Viewport.Height) return hits;
	const auto view = context.Camera.ViewMatrix();
	const glm::vec3 right{view[0][0],view[1][0],view[2][0]}, up{view[0][1],view[1][1],view[2][1]};
	const auto project = [&](glm::vec3 point) -> std::optional<Position2d>
	{
		const auto clip = context.ViewProjection * glm::vec4(point,1.0f);
		if (!(clip.w > 0.000001f) || clip.z < -clip.w || clip.z > clip.w) return {};
		const auto x = (clip.x / clip.w + 1.0f) * 0.5f * static_cast<float>(context.Viewport.Width);
		const auto y = (clip.y / clip.w + 1.0f) * 0.5f * static_cast<float>(context.Viewport.Height);
		if (!std::isfinite(x) || !std::isfinite(y)) return {};
		return Position2d{static_cast<int>(std::clamp(x,-1000000.0f,1000000.0f)),
			static_cast<int>(std::clamp(y,-1000000.0f,1000000.0f))};
	};
	struct Column { std::shared_ptr<Station> Owner; glm::vec3 Centre; Position2d Pixel; int HalfWidth; int HalfHeight; };
	std::vector<Column> columns;
	for (const auto& station : context.Members)
	{
		if (!station || !station->IsVisible() || station->MembershipRemoving()) continue;
		const auto position = station->PresentationModelPosition();
		const glm::vec3 centre{position.X,position.Y,position.Z};
		const auto pixel = project(centre);
		const auto edge = project(centre + right * (300.0f * std::abs(static_cast<float>(station->ModelScale()))));
		const auto top = project(centre + up * std::abs(station->TopCapModelPosition().Y - position.Y));
		if (!pixel || !edge || !top) continue;
		columns.push_back({station,centre,*pixel,(std::max)(1,std::abs(edge->X-pixel->X)),(std::max)(1,std::abs(top->Y-pixel->Y))});
	}
	std::sort(columns.begin(),columns.end(),[](const auto& a,const auto& b) { return a.Pixel.X < b.Pixel.X; });
	constexpr int gap = 4;
	const auto intersects = [&](utils::Rect2d bounds)
	{
		bounds.Left = (std::max)(bounds.Left,0); bounds.Right = (std::min)(bounds.Right,static_cast<int>(context.Viewport.Width));
		bounds.Bottom = (std::max)(bounds.Bottom,GuiStyle::StatusBarHeight); bounds.Top = (std::min)(bounds.Top,static_cast<int>(context.Viewport.Height));
		return bounds.Left <= bounds.Right && bounds.Bottom <= bounds.Top &&
			rectangle.Left <= bounds.Right && rectangle.Right >= bounds.Left && rectangle.Bottom <= bounds.Top && rectangle.Top >= bounds.Bottom;
	};
	for (std::size_t i = 0u; i < columns.size(); ++i)
	{
		const auto& column = columns[i];
		const auto leftHalf = i ? (column.Pixel.X-columns[i-1u].Pixel.X)/2 : columns.size()>1u ? (columns[1u].Pixel.X-column.Pixel.X)/2 : column.HalfWidth;
		const auto rightHalf = i+1u<columns.size() ? (columns[i+1u].Pixel.X-column.Pixel.X)/2 : i ? leftHalf : column.HalfWidth;
		const auto left = column.Pixel.X-(std::max)(1,leftHalf-gap), rightEdge = column.Pixel.X+(std::max)(1,rightHalf-gap);
		if (depth == base::DEPTH_STATION)
		{
			if (intersects({left,column.Pixel.Y-column.HalfHeight,rightEdge,column.Pixel.Y+column.HalfHeight}))
				hits.push_back({GroupTargetKind::Station,column.Owner->Id(),{},{}});
			continue;
		}
		const auto scale = static_cast<float>(column.Owner->ModelScale());
		for (const auto& take : column.Owner->GetLoopTakes())
		{
			if (!take || !take->IsVisible() || take->IsCaptureCancelled()) continue;
			const auto position = take->ModelPosition();
			const auto centre = column.Centre + glm::vec3{position.X,position.Y,position.Z} * scale;
			const auto pixel = project(centre);
			const auto top = project(centre + up * (static_cast<float>(take->GetSize().Height) * std::abs(scale * static_cast<float>(take->ModelScale())) * 0.5f));
			if (!pixel || !top) continue;
			const auto halfHeight = (std::max)(1,std::abs(top->Y-pixel->Y));
			// Loop depth deliberately shares the take band and whole-take mute fanout.
			if (intersects({left,pixel->Y-halfHeight,rightEdge,pixel->Y+halfHeight}))
				hits.push_back({GroupTargetKind::Take,column.Owner->Id(),take->Id(),{}});
		}
	}
	return hits;
}
