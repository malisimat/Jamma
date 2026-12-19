#include "QuantiserController.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <Windows.h>
#include "../base/GuiElement.h"
#include "../engine/HierarchySelection.h"
#include "../engine/Loop.h"
#include "../engine/LoopTake.h"
#include "../engine/Quantiser.h"
#include "../engine/Station.h"

using namespace actions;
using namespace base;
using namespace engine;
using namespace gui;
using namespace utils;

QuantiserController::QuantiserController(graphics::CtrlHandleOverlay& overlay,
	Quantiser& quantisation,
	const std::vector<std::shared_ptr<Station>>& stations) :
	_overlay(overlay),
	_quantisation(quantisation),
	_stations(stations),
	_ctrlHandleReleasedAt(utils::Timer::GetZero()),
	_fractionDragStartFraction(midi::MidiQuantisationFraction::Whole)
{
}

void QuantiserController::OnCtrlModifierChanged(bool held,
	Time now,
	const QuantisationInteractionContext& context,
	const ChildResolver& childResolver)
{
	if (held == _ctrlHandleHeld)
		return;
	_transitionStartAlpha = _CtrlHandleAlpha(now);
	_ctrlHandleReleasedAt = now;
	if (held && !OwnsPointer())
	{
		_ctrlOverlayContext.reset();
		_hasShiftClick = false;
		_capturedMidiTargets.clear();
		if (context.SelectDepth == base::SelectDepth::DEPTH_LOOP)
		{
			_capturedMidiTargets = context.SelectedMidiLoops;
			if (_capturedMidiTargets.empty() && context.HoveredMidiLoop) _capturedMidiTargets.push_back(context.HoveredMidiLoop);
		}
		_feedbackSampleRate = context.SampleRate;
		_CaptureContext(context, childResolver);
		_capturedPhaseTarget = _ResolveMidiPhaseDragTarget(context, childResolver);
		_capturedFractionTargets = _ResolveFractionDragTargets(context, childResolver);
		_capturedDivisionGlobal = _capturedMidiTargets.empty() && _IsDivisionGlobalTarget(context, childResolver);
	}
	_ctrlHandleHeld = held;
	RefreshOverlay(context, childResolver);
}

void QuantiserController::RefreshOverlay(const QuantisationInteractionContext& context,
	const ChildResolver& childResolver)
{
	if (_ctrlOverlayContext.has_value())
	{
		_overlay.SetVisibleButtonCount(_ctrlOverlayContext->VisibleButtonCount);
		_ApplyOverlayScopes(context, childResolver);
		_overlay.SetAnchor(_ctrlOverlayContext->Anchor, context.ViewportSize);
		return;
	}

	_overlay.SetVisibleButtonCount(_VisibleButtonCount(context));
	_ApplyOverlayScopes(context, childResolver);
	if (_ctrlHandleHeld)
		_overlay.SetAnchor(context.CursorPos, context.ViewportSize);
}

void QuantiserController::Tick(Time now)
{
	bool invalid = false;
	for (const auto& loop : _fractionMidiTargets) invalid = invalid || !_OwnerForMidiLoop(loop);
	for (const auto& loop : _midiPhaseDragTarget.MidiTargets) invalid = invalid || !_OwnerForMidiLoop(loop);
	for (const auto& loop : _midiPhaseDragTarget.AudioTargets) invalid = invalid || !_TakeForLoop(loop);
	for (const auto& take : _fractionDragTargets) invalid = invalid || !_StationForTake(take);
	for (const auto& take : _midiPhaseDragTarget.TakeTargets) invalid = invalid || !_StationForTake(take);
	for (const auto& station : _midiPhaseDragTarget.StationTargets)
		invalid = invalid || std::find(_stations.begin(), _stations.end(), station) == _stations.end();
	if (invalid) CancelInteraction();
	_ApplyCtrlHandleAlpha(_CtrlHandleAlpha(now));
}

std::optional<ActionResult> QuantiserController::TryHandleTouchAction(TouchAction action,
	unsigned int sampleRate,
	bool ctrlModifier,
	const QuantisationInteractionContext& context,
	const ChildResolver& childResolver)
{
	if (_isFractionDragging)
	{
		if (TouchAction::TouchState::TOUCH_UP == action.State)
			return _EndFractionDrag();

		ActionResult res;
		res.IsEaten = true;
		res.ResultType = ACTIONRESULT_DEFAULT;
		return res;
	}

	if (_isMidiPhaseDragging)
	{
		if (TouchAction::TouchState::TOUCH_UP == action.State)
			return _EndMidiPhaseDrag(action, sampleRate);

		ActionResult res;
		res.IsEaten = true;
		res.ResultType = ACTIONRESULT_DEFAULT;
		return res;
	}

	if ((TouchAction::TouchState::TOUCH_DOWN != action.State)
		|| (0 != action.Index)
		|| !ctrlModifier || !_ctrlHandleHeld)
		return std::nullopt;

	const int hitBtn = _overlay.HitTestButton(action.Position);
	if (0 == hitBtn)
		return _BeginMidiPhaseDrag(action, context, childResolver);
	if (1 == hitBtn)
		return _BeginFractionDrag(action, context, childResolver);

	ActionResult res;
	res.IsEaten = false;
	res.ResultType = ACTIONRESULT_DEFAULT;
	return res;
}

std::optional<ActionResult> QuantiserController::TryHandleTouchMove(TouchMoveAction action,
	unsigned int sampleRate)
{
	if (_isMidiPhaseDragging)
		return _UpdateMidiPhaseDrag(action, sampleRate);

	if (_isFractionDragging)
		return _UpdateFractionDrag(action);

	return std::nullopt;
}

void QuantiserController::_CaptureContext(const QuantisationInteractionContext& context,
	const ChildResolver& childResolver)
{
	CtrlOverlayContext captured;
	captured.Anchor = context.CursorPos;
	captured.VisibleButtonCount = context.SelectDepth == base::SelectDepth::DEPTH_LOOP && context.LoopDepthHasAudioTarget && _capturedMidiTargets.empty() ? 1 : _VisibleButtonCount(context);
	captured.SelectDepth = context.SelectDepth;

	std::vector<unsigned char> hoverPath = context.HoverPath;
	auto hovering = childResolver(hoverPath);
	if (!hovering && !context.HoverPath3d.empty())
	{
		hoverPath = context.HoverPath3d;
		hovering = childResolver(hoverPath);
	}
	if (!hovering)
		hoverPath.clear();

	captured.HoverPath = std::move(hoverPath);
	_ctrlOverlayContext = std::move(captured);
}

float QuantiserController::_CtrlHandleAlpha(Time now) const
{
	if (utils::Timer::IsZero(_ctrlHandleReleasedAt))
		return 0.0f;
	const auto elapsed = utils::Timer::GetElapsedSeconds(_ctrlHandleReleasedAt, now);
	const bool visible = _ctrlHandleHeld || OwnsPointer();
	const auto duration = visible ? 0.120 : 0.420;
	const auto progress = static_cast<float>(std::clamp(elapsed / duration, 0.0, 1.0));
	const auto eased = progress * progress * (3.0f - 2.0f * progress);
	return _transitionStartAlpha + ((visible ? 1.0f : 0.0f) - _transitionStartAlpha) * eased;
}

void QuantiserController::_ApplyCtrlHandleAlpha(float alpha)
{
	_overlay.SetAlpha(alpha);
	if ((alpha <= 0.001f) && !_ctrlHandleHeld && !OwnsPointer())
		_ctrlOverlayContext = std::nullopt;
}

int QuantiserController::_VisibleButtonCount(const QuantisationInteractionContext& context) const
{
	if (_ctrlOverlayContext.has_value())
		return _ctrlOverlayContext->VisibleButtonCount;

	switch (_SelectDepth(context))
	{
	case base::SelectDepth::DEPTH_LOOPTAKE:
	case base::SelectDepth::DEPTH_LOOP:
	case base::SelectDepth::DEPTH_STATION:
		return 2;
	default:
		return 1;
	}
}

SelectDepth QuantiserController::_SelectDepth(const QuantisationInteractionContext& context) const noexcept
{
	if (_ctrlOverlayContext.has_value())
		return _ctrlOverlayContext->SelectDepth;

	return context.SelectDepth;
}

std::shared_ptr<GuiElement> QuantiserController::_HoverElement(const QuantisationInteractionContext& context,
	const ChildResolver& childResolver) const
{
	if (_ctrlOverlayContext.has_value())
		return childResolver(_ctrlOverlayContext->HoverPath);

	auto hovering = childResolver(context.HoverPath);
	if (!hovering && !context.HoverPath3d.empty())
		hovering = childResolver(context.HoverPath3d);
	return hovering;
}

void QuantiserController::_ApplyOverlayScopes(const QuantisationInteractionContext& context,
	const ChildResolver& childResolver)
{
	const auto target = _ctrlOverlayContext ? _capturedPhaseTarget : _ResolveMidiPhaseDragTarget(context, childResolver);
	std::string scope = "Global";
	std::size_t count = 0;
	switch (target.Kind)
	{
	case MidiPhaseDragTargetKind::Station: scope = "Station"; count = target.StationTargets.size(); break;
	case MidiPhaseDragTargetKind::LoopTake: scope = "Take"; count = target.TakeTargets.size(); break;
	case MidiPhaseDragTargetKind::MidiLoop:
	case MidiPhaseDragTargetKind::AudioLoop:
		scope = "Loop"; count = target.AudioTargets.size() + target.MidiTargets.size(); break;
	default: break;
	}
	if (count > 0) scope += " (" + std::to_string(count) + ")";
	_overlay.SetScopeLabel(scope);
	_overlay.SetButtonScope(0,
		(_ctrlOverlayContext ? _capturedPhaseTarget.Kind == MidiPhaseDragTargetKind::Global : _IsPhaseGlobalTarget(context, childResolver))
			? graphics::CtrlHandleOverlay::ButtonScope::Global
			: graphics::CtrlHandleOverlay::ButtonScope::Local);
	_overlay.SetButtonScope(1,
		(_ctrlOverlayContext ? _capturedDivisionGlobal : _IsDivisionGlobalTarget(context, childResolver))
			? graphics::CtrlHandleOverlay::ButtonScope::Global
			: graphics::CtrlHandleOverlay::ButtonScope::Local);
}

std::shared_ptr<Station> QuantiserController::_StationFromElement(const std::shared_ptr<GuiElement>& element) const
{
	if (!element)
		return nullptr;

	auto station = std::dynamic_pointer_cast<Station>(element);
	if (station)
		return station;

	auto take = std::dynamic_pointer_cast<LoopTake>(element);
	if (take)
		return _StationForTake(take);

	return _StationForTake(_TakeForLoop(std::dynamic_pointer_cast<Loop>(element)));
}

std::vector<std::shared_ptr<Station>> QuantiserController::_SelectedStations() const
{
	std::vector<std::shared_ptr<Station>> selected;
	for (const auto& station : _stations)
	{
		if (!station || station->IsRemote() || !station->IsSelected())
			continue;
		selected.push_back(station);
	}
	return selected;
}

std::vector<std::shared_ptr<LoopTake>> QuantiserController::_SelectedLoopTakes(base::SelectDepth depth) const
{
	std::vector<std::shared_ptr<LoopTake>> selected;
	auto addTake = [&selected](const std::shared_ptr<LoopTake>& take) {
		if (!take)
			return;
		if (std::find(selected.begin(), selected.end(), take) == selected.end())
			selected.push_back(take);
	};

	_ForEachTake([depth, &addTake](const std::shared_ptr<Station>& station,
		const std::shared_ptr<LoopTake>& take) {
		if (!station || station->IsRemote())
			return;

		if ((depth == base::SelectDepth::DEPTH_LOOPTAKE) && take->IsSelected())
		{
			addTake(take);
			return;
		}

		if (depth == base::SelectDepth::DEPTH_LOOP)
		{
			for (const auto& loop : take->GetLoops())
			{
				if (loop && loop->IsSelected())
				{
					addTake(take);
					break;
				}
			}
		}
	});

	return selected;
}

std::vector<std::shared_ptr<LoopTake>> QuantiserController::_AllLocalLoopTakes() const
{
	std::vector<std::shared_ptr<LoopTake>> targets;
	_ForEachTake([&targets](const std::shared_ptr<Station>& station,
		const std::shared_ptr<LoopTake>& take) {
		if (!station || station->IsRemote())
			return;
		targets.push_back(take);
	});
	return targets;
}

std::vector<std::shared_ptr<LoopTake>> QuantiserController::_LoopTakesForStations(const std::vector<std::shared_ptr<Station>>& stations) const
{
	std::vector<std::shared_ptr<LoopTake>> targets;
	for (const auto& station : stations)
	{
		if (!station)
			continue;

		for (const auto& take : station->GetLoopTakes())
		{
			if (!take)
				continue;
			if (std::find(targets.begin(), targets.end(), take) == targets.end())
				targets.push_back(take);
		}
	}
	return targets;
}

bool QuantiserController::_IsPhaseGlobalTarget(const QuantisationInteractionContext& context,
	const ChildResolver& childResolver) const
{
	const auto depth = _SelectDepth(context);
	if (depth == base::SelectDepth::DEPTH_STATION)
	{
		if (!_SelectedStations().empty())
			return false;
		auto hoveredStation = _StationFromElement(_HoverElement(context, childResolver));
		return !hoveredStation || hoveredStation->IsRemote();
	}

	if ((depth == base::SelectDepth::DEPTH_LOOPTAKE) || (depth == base::SelectDepth::DEPTH_LOOP))
	{
		if (!_SelectedLoopTakes(depth).empty())
			return false;
		return _TakeFromElement(_HoverElement(context, childResolver)) == nullptr;
	}

	return true;
}

bool QuantiserController::_IsDivisionGlobalTarget(const QuantisationInteractionContext& context,
	const ChildResolver& childResolver) const
{
	const auto depth = _SelectDepth(context);
	if (depth == base::SelectDepth::DEPTH_STATION)
	{
		if (!_SelectedStations().empty())
			return false;
		auto hoveredStation = _StationFromElement(_HoverElement(context, childResolver));
		return !hoveredStation || hoveredStation->IsRemote();
	}

	if ((depth == base::SelectDepth::DEPTH_LOOPTAKE) || (depth == base::SelectDepth::DEPTH_LOOP))
	{
		if (!_SelectedLoopTakes(depth).empty())
			return false;
		return _TakeFromElement(_HoverElement(context, childResolver)) == nullptr;
	}

	return true;
}

ActionResult QuantiserController::_BeginMidiPhaseDrag(TouchAction action,
	const QuantisationInteractionContext& context,
	const ChildResolver& childResolver)
{
	const auto now = utils::Timer::IsZero(action.GetActionTime()) ? utils::Timer::GetTime() : action.GetActionTime();
	_transitionStartAlpha = _CtrlHandleAlpha(now);
	_ctrlHandleReleasedAt = now;
	_isMidiPhaseDragging = true;
	_overlay.SetActiveButton(0);
	_midiPhaseDragStartPosition = action.Position;
	_midiPhaseDragTarget = _ctrlOverlayContext ? _capturedPhaseTarget : _ResolveMidiPhaseDragTarget(context, childResolver);
	_midiPhaseDragStartOffsetSamps = _MidiPhaseOffsetForTarget(_midiPhaseDragTarget);
	const bool reset = action.Touch == TouchAction::TOUCH_MOUSE && _hasShiftClick &&
		now >= _lastShiftClick && now - _lastShiftClick <= std::chrono::milliseconds(GetDoubleClickTime()) &&
		std::abs(action.Position.X - _lastShiftClickPosition.X) <= GetSystemMetrics(SM_CXDOUBLECLK) / 2 &&
		std::abs(action.Position.Y - _lastShiftClickPosition.Y) <= GetSystemMetrics(SM_CYDOUBLECLK) / 2;
	_hasShiftClick = !reset;
	_lastShiftClick = now;
	_lastShiftClickPosition = action.Position;
	if (reset)
	{
		_midiPhaseDragStartOffsetSamps = 0;
		_SetMidiPhaseOffsetForTarget(_midiPhaseDragTarget, 0);
	}
	_quantisation.SetGestureOverlayHeld(true);
	_quantisation.ApplyOverlayAlpha(1.0f, _stations);
	_ShowPhaseFeedback(_feedbackSampleRate);

	ActionResult res;
	res.IsEaten = true;
	res.ResultType = ACTIONRESULT_DEFAULT;
	return res;
}

ActionResult QuantiserController::_UpdateMidiPhaseDrag(TouchMoveAction action,
	unsigned int sampleRate)
{
	const auto delta = action.Position - _midiPhaseDragStartPosition;
	if (delta.X != 0 || delta.Y != 0) _hasShiftClick = false;
	const auto offsetSamps = Quantiser::ResolvePhaseOffsetDrag(_midiPhaseDragStartOffsetSamps,
		delta.X,
		sampleRate);
	_SetMidiPhaseOffsetForTarget(_midiPhaseDragTarget, offsetSamps);
	_quantisation.ApplyOverlayAlpha(1.0f, _stations);
	_ShowPhaseFeedback(sampleRate);

	ActionResult res;
	res.IsEaten = true;
	res.ResultType = ACTIONRESULT_DEFAULT;
	return res;
}

ActionResult QuantiserController::_EndMidiPhaseDrag(TouchAction action,
	unsigned int sampleRate)
{
	if (_isMidiPhaseDragging)
	{
		const auto delta = action.Position - _midiPhaseDragStartPosition;
		if (delta.X != 0 || delta.Y != 0) _hasShiftClick = false;
		const auto offsetSamps = Quantiser::ResolvePhaseOffsetDrag(_midiPhaseDragStartOffsetSamps,
			delta.X,
			sampleRate);
		_SetMidiPhaseOffsetForTarget(_midiPhaseDragTarget, offsetSamps);
	}

	const auto now = utils::Timer::GetTime();
	_transitionStartAlpha = _CtrlHandleAlpha(now);
	_ctrlHandleReleasedAt = now;
	_isMidiPhaseDragging = false;
	_overlay.SetActiveButton(-1);
	if (_feedbackSink) _feedbackSink("");
	_midiPhaseDragTarget = MidiPhaseDragTarget{};
	_quantisation.SetGestureOverlayHeld(false);
	_quantisation.PulseOverlay();
	_quantisation.ApplyOverlayAlpha(_quantisation.OverlayAlpha(utils::Timer::GetTime()), _stations);

	return ActionResult::NoAction();
}

ActionResult QuantiserController::_BeginFractionDrag(TouchAction action,
	const QuantisationInteractionContext& context,
	const ChildResolver& childResolver)
{
	_fractionMidiTargets = _capturedMidiTargets;
	_fractionDragTargets = _ctrlOverlayContext ? _capturedFractionTargets : _ResolveFractionDragTargets(context, childResolver);
	if (_fractionDragTargets.empty() && _fractionMidiTargets.empty())
		return ActionResult::NoAction();

	_fractionDragStartY = action.Position.Y;
	_fractionDragMoved = false;
	if (!_fractionMidiTargets.empty())
	{
		const auto& loop = _fractionMidiTargets.front();
		const auto owner = _OwnerForMidiLoop(loop);
		if (!owner) return ActionResult::NoAction();
		_fractionDragStartFraction = owner->SnapshotMidiLoopQuantisation(loop).Fraction;
	}
	else
		_fractionDragStartFraction = _fractionDragTargets.front()->MidiQuantisation().Fraction;

	const auto now = utils::Timer::IsZero(action.GetActionTime()) ? utils::Timer::GetTime() : action.GetActionTime();
	_transitionStartAlpha = _CtrlHandleAlpha(now);
	_ctrlHandleReleasedAt = now;
	_isFractionDragging = true;
	_overlay.SetActiveButton(1);
	_quantisation.SetGestureOverlayHeld(true);
	_ShowFractionFeedback();

	ActionResult res;
	res.IsEaten = true;
	res.ResultType = ACTIONRESULT_DEFAULT;
	return res;
}

ActionResult QuantiserController::_UpdateFractionDrag(TouchMoveAction action)
{
	if (!_isFractionDragging)
		return ActionResult::NoAction();

	_fractionDragMoved = true;

	if (_fractionDragTargets.empty() && _fractionMidiTargets.empty())
		return ActionResult::NoAction();

	const auto deltaY = action.Position.Y - _fractionDragStartY;
	const auto fraction = midi::MidiQuantisation::ResolveDragFraction(_fractionDragStartFraction,
		deltaY);
	for (const auto& take : _fractionDragTargets)
	{
		if (!take)
			continue;

		auto settings = take->MidiQuantisation();
		settings.Enabled = true;
		settings.Fraction = fraction;
		take->SetMidiQuantisation(settings);
	}

	for (const auto& loop : _fractionMidiTargets)
	{
		if (const auto owner = _OwnerForMidiLoop(loop))
		{
			auto settings = loop->GetLoopQuantisationOverride();
			settings.Enabled = true;
			settings.Fraction = fraction;
			owner->SetMidiLoopQuantisationOverride(loop, settings);
		}
	}
	_ShowFractionFeedback();
	ActionResult res;
	res.IsEaten = true;
	res.ResultType = ACTIONRESULT_DEFAULT;
	return res;
}

ActionResult QuantiserController::_EndFractionDrag()
{
	auto targets = _fractionDragTargets;
	auto midiTargets = _fractionMidiTargets;
	_fractionMidiTargets.clear();
	const auto moved = _fractionDragMoved;
	const auto now = utils::Timer::GetTime();
	_transitionStartAlpha = _CtrlHandleAlpha(now);
	_ctrlHandleReleasedAt = now;
	_isFractionDragging = false;
	_fractionDragStartY = 0;
	_fractionDragTargets.clear();
	_fractionDragMoved = false;
	_overlay.SetActiveButton(-1);
	_quantisation.SetGestureOverlayHeld(false);
	if (_feedbackSink) _feedbackSink("");

	if (targets.empty() && midiTargets.empty())
		return ActionResult::NoAction();

	if (!moved)
	{
		for (const auto& loop : midiTargets)
		{
			if (const auto owner = _OwnerForMidiLoop(loop))
			{
				auto settings = loop->GetLoopQuantisationOverride();
				settings.Enabled = !owner->SnapshotMidiLoopQuantisation(loop).Enabled;
				owner->SetMidiLoopQuantisationOverride(loop, settings);
			}
		}
		for (const auto& target : targets)
		{
			if (!target)
				continue;

			auto settings = target->MidiQuantisation();
			settings.Enabled = !settings.Enabled;
			target->SetMidiQuantisation(settings);
		}
	}

	ActionResult res;
	res.IsEaten = true;
	res.ResultType = ACTIONRESULT_DEFAULT;
	return res;
}

void QuantiserController::_ForEachTake(const std::function<void(const std::shared_ptr<Station>& station,
	const std::shared_ptr<LoopTake>& take)>& visit) const
{
	for (const auto& station : _stations)
	{
		if (!station)
			continue;

		for (const auto& take : station->GetLoopTakes())
		{
			if (!take)
				continue;

			visit(station, take);
		}
	}
}

std::shared_ptr<Station> QuantiserController::_StationForTake(const std::shared_ptr<LoopTake>& take) const
{
	if (!take)
		return nullptr;

	std::shared_ptr<Station> resolved;
	_ForEachTake([&resolved, &take](const std::shared_ptr<Station>& station,
		const std::shared_ptr<LoopTake>& candidate) {
		if (!resolved && (candidate == take))
			resolved = station;
	});
	return resolved;
}

std::shared_ptr<LoopTake> QuantiserController::_TakeForLoop(const std::shared_ptr<Loop>& loop) const
{
	if (!loop)
		return nullptr;

	std::shared_ptr<LoopTake> resolved;
	_ForEachTake([&resolved, &loop](const std::shared_ptr<Station>&,
		const std::shared_ptr<LoopTake>& candidateTake) {
		if (resolved)
			return;
		const auto& loops = candidateTake->GetLoops();
		if (std::find(loops.begin(), loops.end(), loop) != loops.end())
			resolved = candidateTake;
	});
	return resolved;
}

std::shared_ptr<LoopTake> QuantiserController::_TakeFromElement(const std::shared_ptr<GuiElement>& element) const
{
	if (!element)
		return nullptr;

	auto take = std::dynamic_pointer_cast<LoopTake>(element);
	if (take)
		return take;

	return _TakeForLoop(std::dynamic_pointer_cast<Loop>(element));
}

std::vector<std::shared_ptr<LoopTake>> QuantiserController::_ResolveFractionDragTargets(const QuantisationInteractionContext& context,
	const ChildResolver& childResolver) const
{
	const auto depth = _SelectDepth(context);
	if (depth == base::SelectDepth::DEPTH_LOOP && (!_capturedMidiTargets.empty() || context.LoopDepthHasAudioTarget)) return {};
	if (depth == base::SelectDepth::DEPTH_STATION)
	{
		auto selectedStations = _SelectedStations();
		if (!selectedStations.empty())
			return _LoopTakesForStations(selectedStations);

		auto hoveredStation = _StationFromElement(_HoverElement(context, childResolver));
		if (hoveredStation && !hoveredStation->IsRemote())
			return _LoopTakesForStations({ hoveredStation });

		return _AllLocalLoopTakes();
	}

	if ((depth == base::SelectDepth::DEPTH_LOOPTAKE) || (depth == base::SelectDepth::DEPTH_LOOP))
	{
		auto selected = _SelectedLoopTakes(depth);
		if (!selected.empty())
			return selected;

		auto hoveredTake = _TakeFromElement(_HoverElement(context, childResolver));
		if (hoveredTake)
			return { hoveredTake };

		return _AllLocalLoopTakes();
	}

	return {};
}

QuantiserController::MidiPhaseDragTarget QuantiserController::_ResolveMidiPhaseDragTarget(
	const QuantisationInteractionContext& context,
	const ChildResolver& childResolver) const
{
	MidiPhaseDragTarget target;

	const auto depth = _SelectDepth(context);
	if (depth == base::SelectDepth::DEPTH_LOOP && !_capturedMidiTargets.empty())
	{
		target.Kind = MidiPhaseDragTargetKind::MidiLoop;
		target.MidiTargets = _capturedMidiTargets;
		target.AudioTargets = context.SelectedAudioLoops;
		return target;
	}
	if (depth == base::SelectDepth::DEPTH_LOOP && context.LoopDepthHasAudioTarget)
	{
		target.Kind = MidiPhaseDragTargetKind::AudioLoop;
		target.AudioTargets = context.SelectedAudioLoops;
		if (target.AudioTargets.empty() && context.HoveredAudioLoop) target.AudioTargets.push_back(context.HoveredAudioLoop);
		return target;
	}

	if (depth == base::SelectDepth::DEPTH_STATION)
	{
		auto selectedStations = _SelectedStations();
		if (!selectedStations.empty())
		{
			target.Kind = MidiPhaseDragTargetKind::Station;
			target.StationTargets = std::move(selectedStations);
			target.StationRef = target.StationTargets.front();
			return target;
		}

		auto hoveredStation = _StationFromElement(_HoverElement(context, childResolver));
		if (hoveredStation && !hoveredStation->IsRemote())
		{
			target.Kind = MidiPhaseDragTargetKind::Station;
			target.StationRef = hoveredStation;
			target.StationTargets.push_back(hoveredStation);
		}
		return target;
	}

	if ((depth != base::SelectDepth::DEPTH_LOOPTAKE) && (depth != base::SelectDepth::DEPTH_LOOP))
		return target;

	auto selectedTakes = _SelectedLoopTakes(depth);
	if (!selectedTakes.empty())
	{
		target.Kind = MidiPhaseDragTargetKind::LoopTake;
		target.TakeTargets = std::move(selectedTakes);
		target.TakeRef = target.TakeTargets.front();
		return target;
	}

	auto hoveredTake = _TakeFromElement(_HoverElement(context, childResolver));
	if (hoveredTake)
	{
		target.Kind = MidiPhaseDragTargetKind::LoopTake;
		target.TakeRef = hoveredTake;
		target.TakeTargets.push_back(hoveredTake);
	}

	return target;
}

std::int32_t QuantiserController::_MidiPhaseOffsetForTarget(const MidiPhaseDragTarget& target) const noexcept
{
	switch (target.Kind)
	{
	case MidiPhaseDragTargetKind::AudioLoop:
		return target.AudioTargets.empty() ? 0 : target.AudioTargets.front()->PlaybackOffsetSamps();
	case MidiPhaseDragTargetKind::MidiLoop:
		return target.MidiTargets.empty() ? 0 : target.MidiTargets.front()->GetLoopQuantisationOverride().PhaseOffsetSamps.value_or(0);
	case MidiPhaseDragTargetKind::Station:
		return target.StationRef ? target.StationRef->StationPhaseOffsetSamps() : 0;
	case MidiPhaseDragTargetKind::LoopTake:
		return target.TakeRef ? target.TakeRef->MidiQuantisation().PhaseOffsetSamps : 0;
	case MidiPhaseDragTargetKind::Global:
	default:
		return _quantisation.GlobalPhaseOffsetSamps();
	}
}

void QuantiserController::_SetMidiPhaseOffsetForTarget(const MidiPhaseDragTarget& target,
	std::int32_t offsetSamps) noexcept
{
	switch (target.Kind)
	{
	case MidiPhaseDragTargetKind::AudioLoop:
		for (const auto& loop : target.AudioTargets) if (loop) loop->SetPlaybackOffsetSamps(offsetSamps);
		_quantisation.UpdateStationHints(nullptr, base::DEPTH_LOOP, false, _stations);
		break;
	case MidiPhaseDragTargetKind::MidiLoop:
		for (const auto& loop : target.AudioTargets) if (loop) loop->SetPlaybackOffsetSamps(offsetSamps);
		if (!target.AudioTargets.empty()) _quantisation.UpdateStationHints(nullptr, base::DEPTH_LOOP, false, _stations);
		for (const auto& loop : target.MidiTargets)
		{
			if (const auto owner = _OwnerForMidiLoop(loop))
			{
				auto settings = loop->GetLoopQuantisationOverride();
				settings.PhaseOffsetSamps = offsetSamps;
				owner->SetMidiLoopQuantisationOverride(loop, settings);
			}
		}
		break;
	case MidiPhaseDragTargetKind::Station:
		for (const auto& station : target.StationTargets)
		{
			if (station)
				station->SetStationPhaseOffsetSamps(offsetSamps);
		}
		break;
	case MidiPhaseDragTargetKind::LoopTake:
		for (const auto& take : target.TakeTargets)
		{
			if (!take)
				continue;

			auto settings = take->MidiQuantisation();
			settings.PhaseOffsetSamps = offsetSamps;
			take->SetMidiQuantisation(settings);
		}
		_quantisation.UpdateStationHints(nullptr, base::DEPTH_LOOPTAKE, false, _stations);
		break;
	case MidiPhaseDragTargetKind::Global:
	default:
		_quantisation.SetGlobalPhaseOffsetSamps(offsetSamps, _stations);
		break;
	}
}
void QuantiserController::CancelInteraction(bool resetModifier)
{
	const auto now = utils::Timer::GetTime();
	_transitionStartAlpha = _CtrlHandleAlpha(now);
	_ctrlHandleReleasedAt = now;
	_isMidiPhaseDragging = false;
	_isFractionDragging = false;
	_fractionDragTargets.clear();
	_fractionMidiTargets.clear();
	_midiPhaseDragTarget = MidiPhaseDragTarget{};
	if (resetModifier)
	{
		_capturedMidiTargets.clear();
		_ctrlOverlayContext.reset();
		_capturedFractionTargets.clear();
		_capturedPhaseTarget = MidiPhaseDragTarget{};
		_ctrlHandleHeld = false;
	}
	_overlay.SetActiveButton(-1);
	_quantisation.SetGestureOverlayHeld(false);
	if (_feedbackSink) _feedbackSink("");
}

void QuantiserController::_ShowPhaseFeedback(unsigned int sampleRate)
{
	if (!_feedbackSink) return;
	const auto offset = _MidiPhaseOffsetForTarget(_midiPhaseDragTarget);
	const char* scope = _midiPhaseDragTarget.Kind == MidiPhaseDragTargetKind::Global ? "Global" :
		(_midiPhaseDragTarget.Kind == MidiPhaseDragTargetKind::Station ? "Station" : ((_midiPhaseDragTarget.Kind == MidiPhaseDragTargetKind::MidiLoop || _midiPhaseDragTarget.Kind == MidiPhaseDragTargetKind::AudioLoop) ? "Loop" : "Take"));
	std::ostringstream text;
	text << scope << " SHFT " << std::showpos;
	if (sampleRate > 0u) text << std::fixed << std::setprecision(2) << 1000.0 * offset / sampleRate << " ms (" << offset << " samples)";
	else text << offset << " samples";
	std::int32_t minimum = offset, maximum = offset;
	std::size_t count = 1u;
	auto include = [&](std::int32_t value) { minimum = (std::min)(minimum, value); maximum = (std::max)(maximum, value); };
	if (_midiPhaseDragTarget.Kind == MidiPhaseDragTargetKind::Station)
	{
		count = _midiPhaseDragTarget.StationTargets.size();
		for (const auto& station : _midiPhaseDragTarget.StationTargets) if (station) include(station->StationPhaseOffsetSamps());
	}
	else if (_midiPhaseDragTarget.Kind == MidiPhaseDragTargetKind::LoopTake)
	{
		count = _midiPhaseDragTarget.TakeTargets.size();
		for (const auto& take : _midiPhaseDragTarget.TakeTargets) if (take) include(take->MidiQuantisation().PhaseOffsetSamps);
	}
	else if (_midiPhaseDragTarget.Kind == MidiPhaseDragTargetKind::AudioLoop)
	{
		count = _midiPhaseDragTarget.AudioTargets.size();
		for (const auto& loop : _midiPhaseDragTarget.AudioTargets) if (loop) include(loop->PlaybackOffsetSamps());
	}
	else if (_midiPhaseDragTarget.Kind == MidiPhaseDragTargetKind::MidiLoop)
	{
		count = _midiPhaseDragTarget.MidiTargets.size() + _midiPhaseDragTarget.AudioTargets.size();
		for (const auto& loop : _midiPhaseDragTarget.AudioTargets) if (loop) include(loop->PlaybackOffsetSamps());
		for (const auto& loop : _midiPhaseDragTarget.MidiTargets) if (loop) include(loop->GetLoopQuantisationOverride().PhaseOffsetSamps.value_or(0));
	}
	if (minimum != maximum) text << " mixed [" << minimum << ", " << maximum << "] samples";
	if (count > 1u) text << " / " << std::noshowpos << count << " targets";
	_feedbackSink(text.str());
}

void QuantiserController::_ShowFractionFeedback()
{
	if (!_feedbackSink || (_fractionDragTargets.empty() && _fractionMidiTargets.empty())) return;
	midi::MidiQuantisationSettings settings;
	if (!_fractionMidiTargets.empty())
	{
		const auto& loop = _fractionMidiTargets.front();
		const auto owner = _OwnerForMidiLoop(loop);
		if (!owner) return;
		settings = owner->SnapshotMidiLoopQuantisation(loop);
	}
	else
		settings = _fractionDragTargets.front()->MidiQuantisation();
	const auto mixedTakes = std::any_of(_fractionDragTargets.begin(), _fractionDragTargets.end(), [&settings](const auto& take) {
		return take && (take->MidiQuantisation().Fraction != settings.Fraction || take->MidiQuantisation().Enabled != settings.Enabled);
	});
	std::ostringstream text;
	text << (!_fractionMidiTargets.empty() ? "Loop" : (_capturedDivisionGlobal ? "Global" : "Selection")) << " DIV " << midi::MidiQuantisation::FractionLabel(settings.Fraction)
		<< " (" << midi::MidiQuantisation::Divisor(settings.Fraction) << " divisions)";
	const auto mixedLoops = std::any_of(_fractionMidiTargets.begin(), _fractionMidiTargets.end(), [this, &settings](const auto& loop) {
		if (!loop) return false;
		const auto owner = _OwnerForMidiLoop(loop);
		if (!owner) return false;
		const auto loopSettings = owner->SnapshotMidiLoopQuantisation(loop);
		return loopSettings.Fraction != settings.Fraction || loopSettings.Enabled != settings.Enabled;
	});
	if (mixedTakes || mixedLoops) text << " mixed";
	if (!_fractionMidiTargets.empty()) text << " / " << _fractionMidiTargets.size() << " loops";
	if (_fractionDragTargets.size() > 1u) text << " / " << _fractionDragTargets.size() << " takes";
	_feedbackSink(text.str());
}

std::shared_ptr<engine::LoopTake> QuantiserController::_OwnerForMidiLoop(const std::shared_ptr<midi::MidiLoop>& loop) const
{
	std::shared_ptr<LoopTake> owner;
	_ForEachTake([&](const auto& station, const auto& take) {
		if (!owner && !station->IsRemote())
		{
			const auto loops = take->GetMidiLoopSnapshot();
			if (std::find(loops.begin(), loops.end(), loop) != loops.end()) owner = take;
		}
	});
	return owner;
}

QuantisationInteractionContext QuantiserController::InteractionContextLocked(utils::Position2d cursor, utils::Size2d viewport,
	base::SelectDepth depth, std::vector<unsigned char> hover, std::vector<unsigned char> hover3d, unsigned int sampleRate) const
{
	QuantisationInteractionContext context;
	context.CursorPos = cursor;
	context.ViewportSize = viewport;
	context.SelectDepth = depth;
	context.HoverPath = std::move(hover);
	context.HoverPath3d = std::move(hover3d);
	context.SampleRate = sampleRate;
	if (context.SelectDepth == base::DEPTH_LOOP)
	{
		bool anySelected = false;
		auto hovered = HierarchySelection::Resolve(HierarchySelection::BorrowLocked(_stations), context.HoverPath);
		if (!hovered) hovered = HierarchySelection::Resolve(HierarchySelection::BorrowLocked(_stations), context.HoverPath3d);
		for (const auto& station : _stations)
			if (station && !station->IsRemote())
				for (const auto& take : station->GetLoopTakes())
				{
					for (const auto& loop : take->GetLoops())
						if (loop)
						{
							anySelected |= loop->IsSelected();
							if (loop->IsSelected()) context.SelectedAudioLoops.push_back(loop);
							if (loop == hovered) context.HoveredAudioLoop = loop;
						}
					for (const auto& loop : take->GetMidiLoops())
						if (auto model = loop->Model())
						{
							if (model->IsSelected()) { context.SelectedMidiLoops.push_back(loop); anySelected = true; }
							if (model == hovered) context.HoveredMidiLoop = loop;
						}
				}
		if (anySelected) { context.HoveredMidiLoop.reset(); context.HoveredAudioLoop.reset(); }
		context.LoopDepthHasAudioTarget = !context.SelectedAudioLoops.empty() || static_cast<bool>(context.HoveredAudioLoop);
	}
	return context;
}
