#include "MoveGesture.h"
#include <limits>
#include "GuiHud.h"
#include "GuiStationControls.h"
#include "../engine/HierarchySelection.h"

using namespace gui;
using actions::TouchAction;
using actions::TouchMoveAction;

bool MoveGesture::Request::ChangedPermutation() const
{
	if (Order.size() != Items.size()) return false;
	std::vector<bool> seen(Order.size());
	bool changed = false;
	for (size_t i = 0; i < Order.size(); ++i)
	{
		const auto index = static_cast<size_t>(Order[i]);
		if (index >= seen.size() || seen[index]) return false;
		seen[index] = true;
		changed |= index != i;
	}
	return changed;
}

MoveGesture::Request MoveGesture::Request::Inverse() const
{
	auto inverse = *this;
	inverse.Undo = true;
	for (size_t i = 0; i < Order.size(); ++i)
	{
		inverse.Items[i] = Items[Order[i]];
		inverse.Order[Order[i]] = static_cast<int>(i);
	}
	return inverse;
}

bool MoveGesture::Request::Matches(const Stations& stations) const
{
	if (List == Kind::Takes)
	{
		const auto parent = Parent.lock();
		if (!parent || parent->IsRemote() || std::find(stations.begin(), stations.end(), parent) == stations.end() ||
			Membership != parent->LoopTakeRevision()) return false;
		const auto& takes = parent->GetLoopTakesInDisplayOrder();
		if (!Undo && DisplayRevision != parent->TakeDisplayRevision()) return false;
		if (takes.size() != Items.size()) return false;
		for (size_t i = 0; i < Items.size(); ++i)
			if (!takes[i] || takes[i]->IsCaptureCancelled() || takes[i] != Items[i].Owner.lock() ||
				takes[i]->Id() != Items[i].Id) return false;
		return Membership == parent->LoopTakeRevision();
	}
	if (List != Kind::Stations || Items.size() + Remote.size() != stations.size()) return false;
	for (size_t i = 0; i < Items.size(); ++i)
		if (!stations[i] || stations[i]->IsRemote() || stations[i] != Items[i].Owner.lock() ||
			stations[i]->Id() != Items[i].Id) return false;
	for (size_t i = 0; i < Remote.size(); ++i)
		if (Remote[i].expired() || Remote[i].lock() != stations[Items.size() + i]) return false;
	return true;
}

bool MoveGesture::Current(base::SelectDepth depth, const Stations& stations, const GuiHud& hud) const
{
	return depth == _depth && _request.RigRevision == hud.CurrentRigRevision() &&
		(List() == Kind::Triggers ? hud.MatchesTriggerMove(_request) : _request.Matches(stations));
}

bool MoveGesture::ConsumeRelease(const TouchAction& action)
{
	if (!_consumeRelease || action.Touch != _press.Touch || action.Index != _press.Index) return false;
	_consumeRelease = false;
	return action.State == TouchAction::TOUCH_UP;
}

bool MoveGesture::Press(const TouchAction& action, base::SelectDepth depth, const Stations& stations,
	const GuiStationControls& controls, GuiHud& hud, bool enabled, bool allowTrigger)
{
	if (Captured() || action.State != TouchAction::TOUCH_DOWN ||
		(action.Touch == TouchAction::TOUCH_MOUSE && action.Index != 0)) return false;
	// A grip from the last rendered frame still owns the click while an
	// earlier move is settling or awaiting acknowledgement.
	if (!enabled || Busy())
	{
		if (!(allowTrigger && hud.TriggerGripAt(action.Position)) && !controls.GripAt(action.Position)) return false;
		_press = action;
		_consumeRelease = true;
		return true;
	}
	_request = {};
	_columns.clear();
	_transfer = {};
	_horizontal = false;
	_request.RigRevision = hud.CurrentRigRevision();
	_grabbed = -1;
	std::shared_ptr<GuiMoveGrip> pressedGrip;
	if (allowTrigger && hud.CaptureTriggerMove(action.Position, _request, _grabbed))
	{
		if (_grabbed >= 0) pressedGrip = hud.TriggerGrip(_grabbed);
	}
	else
	{
		const auto hit = controls.GripAt(action.Position);
		if (!hit) return false;
		pressedGrip = hit->Button;
		const auto parent = hit->Station.lock();
		if (!parent) { _press = action; _consumeRelease = true; return true; }
		if (hit->IsTake != (depth != base::DEPTH_STATION)) return false;
		if (hit->IsTake)
		{
			_transfer.Grabbed = hit->Take;
			using Selection = engine::HierarchySelection;
			for (const auto& item : Selection::SelectedLocal(Selection::BorrowLocked(stations), depth))
				_transfer.Selection.push_back(item.Element());
			if (const auto origin = controls.StationX(*parent))
				for (const auto& station : stations)
					if (station && station != parent && !station->IsRemote() && station->IsVisible())
						if (const auto x = controls.StationX(*station); x && *x != *origin)
							_columns.push_back({station, *x - *origin});
			_request.List = Kind::Takes;
			_request.Parent = parent;
			_request.Membership = parent->LoopTakeRevision();
			_request.DisplayRevision = parent->TakeDisplayRevision();
		}
		for (const auto& grip : controls.Grips())
		{
			if (grip.IsTake != hit->IsTake) continue;
			const auto station = grip.Station.lock();
			if (!station || (hit->IsTake && station != parent)) continue;
			if (&grip == hit) _grabbed = static_cast<int>(_request.Items.size());
			const auto p = grip.Centre();
			// Selection is sampled once, only at the active level and in display order.
			if (!hit->IsTake)
				_request.Items.push_back({station->Id(), station, static_cast<float>(p.X),
					depth == base::DEPTH_STATION && station->IsSelected()});
			else if (const auto take = grip.Take.lock())
				_request.Items.push_back({take->Id(), take, static_cast<float>(p.Y), take->IsSelected()});
		}
		for (const auto& station : stations)
			if (station && station->IsRemote()) _request.Remote.push_back(station);
	}
	_press = action;
	_depth = depth;
	_consumeRelease = true;
	const auto& items = _request.Items;
	if (_grabbed < 0 || _grabbed >= static_cast<int>(items.size()) || (items.size() < 2 && _columns.empty()) ||
		!Current(depth, stations, hud)) return true;
	std::vector<float> centres;
	std::vector<int> moving;
	for (int i = 0; i < static_cast<int>(items.size()); ++i)
	{
		if (i == _grabbed || (items[_grabbed].Selected && items[i].Selected)) moving.push_back(i);
		if (!centres.empty() && items[i].Centre <= centres.back()) return true;
		centres.push_back(items[i].Centre);
	}
	_spacing = 0.f;
	if (List() == Kind::Takes && items.size() > 1)
	{
		const auto first = std::static_pointer_cast<engine::LoopTake>(items[0].Owner.lock());
		const auto second = std::static_pointer_cast<engine::LoopTake>(items[1].Owner.lock());
		if (!first || !second) return true;
		_spacing = second->ModelPosition().Y - first->ModelPosition().Y;
	}
	_slots.emplace(std::move(centres), std::move(moving), _grabbed);
	_pointer = _Axis(action.Position);
	_drawn.assign(items.size(), 0);
	_Target(false);
	_edgeTime = 0;
	_reversingEdge = 0;
	_state = State::Pressed;
	_pressedGrip = pressedGrip;
	if (pressedGrip) pressedGrip->SetGestureState(GuiMoveGrip::STATE_DOWN);
	return true;
}

int MoveGesture::_Axis(utils::Position2d p) const
{
	return List() == Kind::Stations ? p.X : List() == Kind::Takes ? p.Y : -p.Y;
}

void MoveGesture::_Target(bool restore)
{
	_from = _drawn;
	_elapsed = 0;
	_target.assign(_drawn.size(), 0);
	if (restore) return;
	const auto& order = _slots->Current();
	for (int i = 0; i < static_cast<int>(order.size()); ++i)
		_target[order[i]] = static_cast<float>(i - order[i]);
}

std::string MoveGesture::PreviewFeedback() const
{
	if (!_horizontal) return {};
	if (const auto destination = _transfer.Destination.lock())
		return "Release to move to " + destination->Name() + "   Esc cancels";
	return "No local Station in this direction";
}

void MoveGesture::_PreviewTransfer(int travel)
{
	// Use press-time projected columns, so orbit and zoom determine which
	// Station is to the left. Never change ownership during a preview.
	_horizontal = std::abs(travel) > _TransferThreshold;
	_transfer.Destination.reset();
	int best = (std::numeric_limits<int>::max)();
	if (_horizontal)
		for (const auto& column : _columns)
		{
			if ((column.Offset > 0) != (travel > 0)) continue;
			const auto distance = std::abs(travel - column.Offset);
			if (distance >= best) continue;
			best = distance;
			_transfer.Destination = column.Owner;
		}
	const auto parent = _request.Parent.lock();
	const auto target = _transfer.Destination.lock();
	float offset = 0.f;
	if (parent && target && parent->ModelScale() > 0)
		offset = (target->PresentationModelPosition().X - parent->PresentationModelPosition().X)
			/ static_cast<float>(parent->ModelScale());
	for (size_t i = 0; i < _request.Items.size(); ++i)
	{
		const auto& item = _request.Items[i];
		const bool moving = i == static_cast<size_t>(_grabbed) || (item.Selected && _request.Items[_grabbed].Selected);
		if (const auto take = std::static_pointer_cast<engine::LoopTake>(item.Owner.lock()))
			take->SetMovePreview(0.f, moving && _depth == base::DEPTH_LOOPTAKE ? offset : 0.f);
	}
}

void MoveGesture::Move(const TouchMoveAction& action, GuiHud& hud)
{
	if (action.Origin == TouchMoveAction::Provenance::CaptureCancellation) return Cancel();
	if (action.Touch != _press.Touch || (action.Touch == TouchAction::TOUCH_FINGER && action.Index != _press.Index)) return;
	if (action.Touch == TouchAction::TOUCH_MOUSE && !(action.MouseButtonsDown & 1u)) return Cancel();
	if (action.Origin != TouchMoveAction::Provenance::DeliveredPointer) return;
	const int next = _Axis(action.Position);
	if (List() == Kind::Takes)
	{
		const auto dx = action.Position.X - _press.Position.X;
		if (_horizontal || (!_columns.empty() && std::abs(dx) > _TransferThreshold))
		{
			_PreviewTransfer(dx);
			_state = State::Dragging;
			_edgeTime = 0.f;
			if (_horizontal) return;
		}
		if (_depth == base::DEPTH_LOOP) return;
	}
	if (_state == State::Pressed && std::abs(next - _pointer) < 3) return;
	_state = State::Dragging;
	int travel = next - _pointer;
	if (travel)
	{
		const int direction = travel > 0 ? 1 : -1;
		if (!_slots->CanStep(-direction)) _reversingEdge = -direction;
		else if (_reversingEdge == direction) _reversingEdge = 0;
	}
	if (List() == Kind::Triggers)
	{
		// Outside the rail only actual scrolling (then timed edge steps)
		// advances the ruler. A jump past the clip cannot skip hidden cards.
		const auto clip = hud.TriggerViewport();
		if (clip.IsEmpty()) return Cancel();
		// Once compressed, reverse immediately even if both samples
		// are outside the same edge. Still clip travel past the far edge.
		const auto axis = [&](int value) {
			if (_reversingEdge > 0) return (std::max)(value, -clip.Top);
			if (_reversingEdge < 0) return (std::min)(value, -clip.Bottom);
			return std::clamp(value, -clip.Top, -clip.Bottom);
		};
		travel = axis(next) - axis(_pointer);
	}
	if (_slots->Travel(static_cast<float>(travel))) _Target(false);
	_pointer = next;
	_drawn[_grabbed] = _slots->GrabbedPosition() - _grabbed;
	_Apply(hud, false);
}

std::optional<MoveGesture::Request> MoveGesture::Release(const TouchAction& action)
{
	if (action.Touch != _press.Touch || action.Index != _press.Index || action.State != TouchAction::TOUCH_UP) return {};
	_consumeRelease = false;
	if (_horizontal)
	{
		_PreviewTransfer(action.Position.X - _press.Position.X);
		if (_horizontal)
		{
			if (_transfer.Destination.expired()) { Cancel(); return {}; }
			_request.Drop = std::move(_transfer);
			_ClearGrip();
			_state = State::AwaitingAcceptance;
			return _request;
		}
	}
	_ClearGrip();
	if (!_slots->Delta()) { Cancel(); return {}; }
	_request.Order = _slots->Current();
	_state = State::AwaitingAcceptance;
	_Target(false);
	return _request;
}

void MoveGesture::Cancel()
{
	if (!Captured()) return;
	_ClearGrip();
	_state = State::Idle;
	_Target(true);
	if (_drawn == _target) _slots.reset();
}

void MoveGesture::_ClearGrip()
{
	if (_horizontal)
	{
		_PreviewTransfer(0);
		std::fill(_drawn.begin(), _drawn.end(), 0.f);
	}
	if (const auto grip = _pressedGrip.lock()) grip->SetGestureState(GuiMoveGrip::STATE_NORMAL);
	_pressedGrip.reset();
}

void MoveGesture::Complete(bool accepted, GuiHud& hud)
{
	if (!Pending()) return;
	_state = State::Idle;
	if (_request.Drop)
	{
		_slots.reset();
		return;
	}
	if (accepted && List() == Kind::Triggers)
	{
		// The rebuilt widgets are already indexed by the accepted order.
		auto previous = _drawn;
		for (size_t i = 0; i < previous.size(); ++i)
		{
			const auto source = _request.Order[i];
			_drawn[i] = previous[source] - _target[source];
		}
		_request = _request.Inverse();
		_request.RigRevision = hud.CurrentRigRevision();
		_Apply(hud, false);
		_Target(true);
		if (_drawn == _target) _slots.reset();
	}
	else if (accepted && List() == Kind::Takes)
	{
		// Layout has installed the final slots. Keep the residual distance
		// from each drawn centre so releasing mid-animation cannot snap.
		for (size_t i = 0; i < _drawn.size(); ++i) _drawn[i] -= _target[i];
		_Apply(hud, false);
		_Target(true);
		if (_drawn == _target) _slots.reset();
	}
	else if (accepted) { _Apply(hud, true); _slots.reset(); }
	else _Target(true);
}

void MoveGesture::_Apply(GuiHud& hud, bool reset)
{
	if (reset) std::fill(_drawn.begin(), _drawn.end(), 0.0f);
	if (List() == Kind::Triggers)
	{
		if (hud.MatchesTriggerMove(_request)) hud.PreviewTriggerMove(_drawn);
	}
	else if (List() == Kind::Takes)
	{
		for (size_t i = 0; i < _drawn.size(); ++i)
			if (const auto take = std::static_pointer_cast<engine::LoopTake>(_request.Items[i].Owner.lock()))
				take->SetMovePreview(_spacing * _drawn[i]);
	}
	else if (List() == Kind::Stations)
	{
		for (size_t i = 0; i < _drawn.size(); ++i)
			if (const auto station = std::static_pointer_cast<engine::Station>(_request.Items[i].Owner.lock()))
				station->SetMovePreview(600.0f * _drawn[i]);
	}
}

bool MoveGesture::Advance(float elapsed, utils::Size2d viewport, GuiHud& hud)
{
	if (!Busy() || _horizontal) return false;
	if (_state == State::Dragging)
	{
		const auto clip = hud.TriggerViewport();
		const int low = List() == Kind::Triggers ? -clip.Top : 0;
		const int high = List() == Kind::Triggers ? -clip.Bottom :
			static_cast<int>(List() == Kind::Stations ? viewport.Width : viewport.Height);
		const int direction = _pointer <= low + 20 ? -1 : _pointer >= high - 20 ? 1 : 0;
		if (!direction || direction == _reversingEdge ||
			(List() != Kind::Triggers && !_slots->CanStep(direction))) _edgeTime = 0;
		else if ((_edgeTime += direction * elapsed) * direction >= 0.14f)
		{
			_edgeTime = 0;
			const int scroll = List() == Kind::Triggers ? hud.ScrollTriggers(direction * 48) : 0;
			if (scroll ? _slots->Travel(static_cast<float>(scroll)) : _slots->Step(direction))
			{
				_Target(false);
				// Pan only on held-edge steps. The press ruler never uses the
				// moving camera or the current interpolated neighbour positions.
				if (List() == Kind::Stations)
				{
					const auto slot = static_cast<size_t>(_grabbed + static_cast<int>(_target[_grabbed]));
					if (auto station = std::static_pointer_cast<engine::Station>(_request.Items[slot].Owner.lock()))
						_reveal = station->ModelPosition();
				}
				else if (List() == Kind::Takes)
					if (const auto station = _request.Parent.lock())
					{
						_reveal = station->ModelPosition();
						_reveal->Y += (_grabbed + _target[_grabbed]) * _spacing * static_cast<float>(station->ModelScale());
					}
			}
		}
	}
	_elapsed += elapsed;
	const float remaining = std::max(0.0f, 1.0f - _elapsed / 0.1f);
	for (size_t i = 0; i < _drawn.size(); ++i)
		_drawn[i] = _target[i] + (_from[i] - _target[i]) * remaining * remaining;
	if (_state == State::Dragging) _drawn[_grabbed] = _slots->GrabbedPosition() - _grabbed;
	_Apply(hud, false);
	if (_state == State::Idle && remaining == 0) _slots.reset();
	return true;
}
