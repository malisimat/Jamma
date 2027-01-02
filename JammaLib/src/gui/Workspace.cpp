#include "Workspace.h"
#include "../midi/MidiLoopEditUndo.h"
#include "../engine/Quantiser.h"
#include "../utils/Timer.h"
#include <iostream>
#include "../graphics/GlDrawContext.h"
#include "../gui/GuiRack.h"
#include "glm/ext.hpp"

using namespace gui;
using namespace engine;
using namespace base;
using namespace actions;
using namespace graphics;
using namespace midi;
using namespace resources;
using namespace utils;

Workspace::Workspace(utils::Size2d size, std::uint64_t sceneIdentity, Quantiser& quantiser,
	const std::vector<std::shared_ptr<Station>>& stations) :
	_sceneIdentity(sceneIdentity), _size(size),
	_quantiser(quantiser), _interaction(_ctrlHandleOverlay, quantiser, stations),
	_camera(CameraParams(MoveableParams({0, 0}, {0, 0, 420}, 1.0), 0))
{
	_interaction.SetFeedbackSink([this](const std::string& text) { _quantisationFeedback = text; });
}

base::PointerCursor Workspace::CursorHint(bool altHeld) const
{
	using Cursor = base::PointerCursor;
	if (!_editor) return Cursor::Arrow;
	if (_move.Captured()) return Cursor::Move;
	const auto button = _interaction.OwnsPointer() ? _ctrlHandleOverlay.ActiveButton()
		: _ctrlHeld && _interaction.EditModeActive() && !_editor->IsEngaged() && !PopupOpen() ? _ctrlHandleOverlay.HitTestButton(_cursorPos) : -1;
	if (button >= 0) return button == 0 ? Cursor::Horizontal : Cursor::Vertical;
	const auto captured = _pointer.Captured();
	const auto control = captured ? captured
		: _pointer.HoverPath2d().empty() ? nullptr : _pointer.HoverPath2d().back().lock();
	if (control && control->IsEnabled() && std::dynamic_pointer_cast<GuiNumericInput>(control))
		return altHeld ? Cursor::Vertical : Cursor::Text;
	if (PopupOpen() || captured) return Cursor::Arrow;
	if (_editor->NumericCursorAt(_cursorPos)) return altHeld ? Cursor::Vertical : Cursor::Text;
	switch (_editor->EditHandle())
	{
	case LoopGridGeometry::EditHandle::Move: return Cursor::Move;
	case LoopGridGeometry::EditHandle::Left:
	case LoopGridGeometry::EditHandle::Right:
	case LoopGridGeometry::EditHandle::Both: return Cursor::Horizontal;
	default: return Cursor::Arrow;
	}
}

void Workspace::InitializeRacks(VstRackControls::Host host, audio::AudioHost* audio, midi::PerformanceKnobs* knobs)
{
	// Hover is presentation only. Pointer picking may reapply it every frame.
	host.HoverStatus = [this](std::string text) {
		if (_editor) _editor->SetRackFeedback(std::move(text));
	};
	host.Feedback = [show = host.HoverStatus](std::string text) {
		std::clog << "[VST][rack] " << text << std::endl;
		show(std::move(text));
	};
	host.Popups = &_popupManager;
	if (audio && knobs) _fx = std::make_shared<FxPanel>(host, *audio, *knobs);
	_racks = std::make_unique<VstRackControls>(std::move(host));
	AddChild(_racks->StationViews());
}

void Workspace::Initialize(GuiHudParams hud, std::uint8_t channel, double offset,
	io::JamFile::GlobalMidiQuantState quantisation,
	std::function<void(const std::shared_ptr<base::GuiElement>&)> beforeHide,
	std::function<void(bool, engine::GroupCommand, std::size_t)> groupCommand)
{
	hud.Size = hud.MinSize = _size;
	hud.PopupManager = &_popupManager;
	hud.FocusEditor = [this](const auto& editor, bool acquire) {
		if (acquire) _focusManager.RequestFocus(editor);
		else if (_focusManager.CurrentFocus() == editor) _focusManager.ClearFocus();
	};
	for (const auto& edge : _muteMarquee.Outline()) AddChild(edge);
	_hudPanel = std::make_shared<GuiHud>(hud);
	AddChild(_hudPanel);
	GuiSelectorParams selector;
	selector.Position = {10, 2};
	selector.Size = _size;
	_selector = std::make_unique<SceneSelector>(selector);
	_selector->SetSelectDepth(base::DEPTH_STATION);
	_settingsControls = std::make_unique<SceneSettingsControls>(channel, offset, quantisation);
	GuiMainPanelParams panel;
	panel.Size = _size;
	panel.PopupManager = &_popupManager;
	panel.BeforeHide = std::move(beforeHide);
	panel.Settings = _settingsControls->SettingsEntries();
	_mainPanel = std::make_shared<GuiMainPanel>(panel);
	AddChild(_mainPanel);
	panel.SelectionOnly = true;
	panel.Settings = _settingsControls->SelectionEntries();
	_selectionPanel = std::make_shared<GuiMainPanel>(panel);
	AddChild(_selectionPanel);
	_selectionPanel->SetPerformanceGroupHandler(std::move(groupCommand));
	// Its narrow layout can overlap the side panels, so FX is the topmost panel.
	if (_fx) AddChild(_fx);
}

bool Workspace::SettingsPanelAt(Position2d position) const
{
	return (_fx && _fx->RouteHitTest(_fx->GlobalToLocal(position))) ||
		(_mainPanel && _mainPanel->RouteHitTest(_mainPanel->GlobalToLocal(position))) ||
		(_selectionPanel && _selectionPanel->RouteHitTest(_selectionPanel->GlobalToLocal(position)));
}

bool Workspace::PanelAt(Position2d position) const
{
	return SettingsPanelAt(position) || (_hudPanel && _hudPanel->CapturesPointer(_hudPanel->GlobalToLocal(position)));
}

bool Workspace::TouchArp(const actions::TouchAction& action)
{
	// A panel owns new presses over a shortcut. Preserve an existing drag or release.
	if (action.State == TouchAction::TOUCH_DOWN && (_linkedGain || _vstCtrlHover ||
		!_MoveGripPointerAvailable() || _HitMoveGrip(action.Position).Grip || _CtrlHandleAt(action.Position)
		|| (_arp.ShortcutAt(action.Position) && (PanelAt(action.Position) || (!_arp.Active() && _stationControls.ControlAt(action.Position))))))
		return false;
	return _arp.Touch(action, _beginRelativePointer);
}

std::string Workspace::_RoutingFeedback() const
{
	if (_popupManager.IsOpen()) return {};
	if (auto preview = _move.PreviewFeedback(); !preview.empty()) return preview;
	if (!_arp.ShortcutAt(_cursorPos) || !PanelAt(_cursorPos))
		if (auto hint = _arp.Feedback(_cursorPos); !hint.empty()) return hint;
	const auto capture = _pointer.Captured();
	const auto& path = _pointer.HoverPath2d();
	auto target = capture ? capture : path.empty() ? nullptr : path.back().lock();
	constexpr auto rejected = "Use a free or matching L/R pair";
	if (const auto router = std::dynamic_pointer_cast<GuiRouter>(capture))
		return router->InvalidDrop() ? rejected : "";
	if (_hudPanel && _hudPanel->IsVisible() && (!capture || capture == _hudPanel))
	{
		auto hint = _hudPanel->StereoFeedback(_cursorPos);
		if (!hint.empty()) return hint;
	}
	for (auto node = target; node; node = node->Parent())
		if (const auto rack = std::dynamic_pointer_cast<GuiRack>(node))
		{
			auto reason = rack->LinkFeedback(target.get());
			if (!reason.empty()) return reason;
			break;
		}
	if (!capture && std::chrono::steady_clock::now() < _rejectedRouteUntil) return rejected;
	return _fx && !_editor->IsEngaged() ? _fx->Feedback(target.get()) : "";
}

void Workspace::DrawOverlayLocked(DrawContext& ctx, const std::vector<std::shared_ptr<Station>>& stations,
	const OverlayPresentation& presentation)
{
	const bool loopEditorEngaged = _editor->IsEngaged();
	_mainPanel->SetRigSaveEnabled(presentation.RigSaveEnabled);
	UpdateRackVisibilityLocked(stations, loopEditorEngaged);
	if (_hudPanel)
	{
		_hudPanel->SetLoopEditorMode(loopEditorEngaged);
		_hudPanel->PrepareOverdubSourcesLocked(_overdubSourceDrag ? _overdubSourceDrag->Output.Trigger.lock() : nullptr);
		_hudPanel->SetQuantisationFeedback(_quantisationFeedback);
		_hudPanel->SetEditModeAlpha(_interaction.PanelAlpha());
	}

	auto& glCtx = dynamic_cast<GlDrawContext&>(ctx);
	_compositor.BeginOverlay(glCtx);
	if (_hudPanel) _hudPanel->DrawStationSockets(ctx);

	_settingsControls->RefreshChannelPresentation(presentation.ForcedChannel);

	if (_hudPanel)
	{
		const auto samples = std::max(1u, presentation.Stream.BufSize);
		for (auto channel = 0u; channel < presentation.AudioPeaks.size(); ++channel)
			_hudPanel->SetAudioInputPeak(channel, presentation.AudioPeaks[channel], samples);
		for (auto channel = 0u; channel < presentation.MidiPeaks.size(); ++channel)
			_hudPanel->SetMidiInputPeak(channel, presentation.MidiPeaks[channel], samples);
	}

	_arp.TransferUndo(_undoHistory);
	int top = static_cast<int>(_size.Height);
	for (const auto& bounds : {_selectionPanel->TopPanelLayout().PresentedBounds,
		_hudPanel ? _hudPanel->OccupiedTopStripBounds() : Rect2d{}})
		if (!bounds.IsEmpty()) top = std::min(top, bounds.Bottom);
	if (!_popupManager.IsOpen())
		_arp.LayoutPresentation(_size, _editor->TargetMidiLoop(), top, _selector->CurrentSelectDepth(),
			_viewProj, EditControlsSuppressed() || (!loopEditorEngaged && _interaction.PanelAlpha() >= 1.f));
	const auto drawShortcuts = [&] {
		if (!_popupManager.IsOpen()) _arp.DrawShortcuts(ctx, _cursorPos);
	};
	if (!loopEditorEngaged)
	{
		auto opacity = ctx.WithOpacity(1.0f - _interaction.PanelAlpha());
		for (auto& station : stations)
			station->Draw(ctx);
		if (!_arp.Active()) drawShortcuts();
	}
	if (!loopEditorEngaged && _arp.Active()) drawShortcuts();

	if (!loopEditorEngaged)
	{
		for (const auto& station : stations)
			if (auto label = station->GetGuiRack()->StationLabel())
			{
				const bool caption = _selector->CurrentSelectDepth() != base::DEPTH_STATION ||
					!station->GetGuiRack()->MasterControlsVisible();
				if (station->IsVisible())
					label->DrawOverlay(ctx, caption);
			}
		if (!_arp.Active() && !_vstCtrlHover) _stationControls.Draw(ctx, _move.PreviewDestination());
	}
	_selector->Draw(ctx);
	{
		auto opacity = ctx.WithOpacity(1.0f - _interaction.PanelAlpha());
		for (auto& child : _guiChildren)
			if (child && child != _mainPanel && child != _selectionPanel && child != _hudPanel && child != _fx)
				child->Draw(ctx);
	}
	if (_hudPanel) _hudPanel->Draw(ctx, _move.DraggedTrigger());
	// Ctrl handles win overlapping hit tests, including above the move rail.
	if (!loopEditorEngaged && !_vstCtrlHover && !_arp.Active())
		_ctrlHandleOverlay.Draw(ctx);
	_compositor.DrawStatus(ctx, _size, presentation.Tempo);
	const bool hasDialog = _popupManager.HasDialog();
	if (hasDialog) _sessionLoadStatusUntil.reset();
	else if (!_sessionLoadStatus.empty())
	{
		const auto now = std::chrono::steady_clock::now();
		if (!_sessionLoadStatusUntil) _sessionLoadStatusUntil = now + std::chrono::seconds(8);
		if (now >= *_sessionLoadStatusUntil) _sessionLoadStatus.clear();
	}
	const bool showLoadStatus = !hasDialog && !_sessionLoadStatus.empty();
	if (!showLoadStatus) _editor->DrawFeedback(ctx, _RoutingFeedback());
	if (!hasDialog) _editor->Draw(ctx);
	if (loopEditorEngaged) drawShortcuts();
	{
		auto opacity = ctx.WithOpacity(1.0f - _interaction.PanelAlpha());
		_mainPanel->Draw(ctx);
		_selectionPanel->Draw(ctx);
		if (_fx && !loopEditorEngaged) _fx->Draw(ctx);
	}
	if (!_popupManager.IsOpen())
		_arp.DrawOverlay(ctx, _size, _cursorPos);
	if (showLoadStatus) _editor->DrawFeedback(ctx, _sessionLoadStatus);
	_popupManager.Draw(ctx);

	_compositor.EndOverlay(glCtx);
}

void Workspace::DrawWorldLocked(DrawContext& ctx, DrawPass pass, const std::vector<std::shared_ptr<Station>>& stations,
	const PerformanceGroups& groups, WorldPresentation presentation)
{
	// Quantisation ticking can change suppression partway through this draw.
	const bool editControlsSuppressed = EditControlsSuppressed();
	const auto backgroundCommand = _VisibleBackgroundCommand(editControlsSuppressed || presentation.QuantisationResetRequested);

	if (_muteMarquee.HandlesInput() &&
		(_popupManager.IsOpen() || _editor->IsEngaged() || !_muteController || !_muteController->MuteMarqueeActive()))
		_muteMarquee.CancelLocked(_MarqueeContext(stations));
	if (_overdubSourceDrag && (_popupManager.IsOpen() || _editor->IsEngaged() || !_OverdubSourceDragCurrentLocked(stations)))
		_CancelOverdubSourceDrag();
	auto& glCtx = dynamic_cast<GlDrawContext&>(ctx);
	_viewProj = _compositor.BeginWorld(glCtx, _camera, _size, StationCentre(stations), pass);
	UpdateHudStationAnchorsLocked(stations);
	if (PASS_PICKER == pass && _editor->IsEngaged())
	{
		_compositor.EndProjection(glCtx);
		return;
	}

	if (PASS_SCENE == pass)
	{
		const auto now = Timer::GetTime();
		_interaction.Tick(now);
	}

	const bool probeBound = _compositor.SetWorldPresentation(glCtx,
		{ PASS_SCENE == pass && presentation.HasSelection, _editor->SurroundingDim(),
			PASS_SCENE == pass && _editor->IsEngaged(),
			PASS_SCENE == pass && _editor->IsEngaged() ? _editor->ProbeEyeLocal() : glm::vec3{} });
	_editor->ApplyToModels();
	if (_selectionPanel && (!_selectionPanel->IsVisible() || !_selectionPanel->IsEnabled()
		|| _popupManager.IsOpen() || _editor->IsEngaged() || editControlsSuppressed))
		_selectionPanel->ClearPerformanceGroupPointerState();
	const bool sourcePreview = PASS_SCENE == pass && _overdubSourceDrag && !_overdubSourceDrag->Clear;
	auto marqueePreview = PASS_SCENE == pass ? _muteMarquee.PreviewLocked(stations, *_selector) : std::nullopt;
	const auto hoveredGroup = PASS_SCENE == pass && _selectionPanel && !_popupManager.IsOpen()
		&& !_editor->IsEngaged() && !editControlsSuppressed
		? _selectionPanel->HoveredPerformanceGroup() : std::nullopt;
	const auto mutePreview = hoveredGroup && !hoveredGroup->first ? groups.Mute.Get(hoveredGroup->second) : nullptr;
	const auto selectionPreview = hoveredGroup && hoveredGroup->first ? groups.Selection.Get(hoveredGroup->second) : nullptr;
	const bool backgroundPreview = PASS_SCENE == pass && backgroundCommand.has_value() && !marqueePreview;
	std::vector<GroupTargetId> livePreviewTargets;
	if (mutePreview || selectionPreview)
		for (const auto& station : stations)
		{
			if (station->IsRemote()) continue;
			livePreviewTargets.push_back({ GroupTargetKind::Station, station->Id(), {}, {} });
			for (const auto& take : station->GetLoopTakesInDisplayOrder())
			{
				livePreviewTargets.push_back({ GroupTargetKind::Take, station->Id(), take->Id(), {} });
				for (const auto& loop : take->GetLoops())
					livePreviewTargets.push_back({ GroupTargetKind::AudioLoop, station->Id(), take->Id(), loop->Id() });
				for (const auto& loop : take->GetMidiLoops())
					livePreviewTargets.push_back({ GroupTargetKind::MidiLoop, station->Id(), take->Id(), loop->Id() });
			}
		}
	const auto member = [&](const GroupTargetId& target) {
		return mutePreview ? PerformanceGroupPreview::ContainsLive(*mutePreview, target, livePreviewTargets)
			: selectionPreview && PerformanceGroupPreview::ContainsLive(*selectionPreview, target, livePreviewTargets);
	};
	std::map<std::vector<unsigned int>, bool> previewMembers;
	if (backgroundPreview || mutePreview || selectionPreview)
		for (const auto& station : stations)
		{
			if (station->IsRemote()) continue;
			previewMembers[station->GlobalId()] = backgroundPreview || member({ GroupTargetKind::Station, station->Id(), {}, {} });
			for (const auto& take : station->GetLoopTakesInDisplayOrder())
			{
				for (const auto& loop : take->GetLoops())
					if (const auto model = loop->Model())
						previewMembers[model->GlobalId()] = backgroundPreview || member({ GroupTargetKind::AudioLoop, station->Id(), take->Id(), loop->Id() });
				for (const auto& loop : take->GetMidiLoops())
					if (const auto model = loop->Model())
						// MIDI playback mute belongs to the take; mute snapshots
						// intentionally store no separate MIDI-loop mute flag.
						previewMembers[model->GlobalId()] = backgroundPreview || (mutePreview
							? PerformanceGroupPreview::AudibleTake(*mutePreview, { GroupTargetKind::Take, station->Id(), take->Id(), {} })
							: member({ GroupTargetKind::MidiLoop, station->Id(), take->Id(), loop->Id() }));
			}
		}
	if (marqueePreview) previewMembers = std::move(*marqueePreview);
	if (sourcePreview) previewMembers = _OverdubSourcePreviewMembersLocked(stations);

	const bool selectionTint = backgroundPreview
		? backgroundCommand == SceneSelector::BackgroundCommand::SelectAll : selectionPreview != nullptr;
	glCtx.SetGroupPreview(sourcePreview || marqueePreview.has_value() || backgroundPreview || mutePreview || selectionPreview,
		selectionTint ? glm::vec3(1.0f, 0.875f, 0.208f) : glm::vec3(0.259f, 0.588f, 1.0f), std::move(previewMembers), sourcePreview || !backgroundPreview);
	for (auto& station : stations)
	{
		station->Draw3d(ctx, 1, pass);
	}
	_compositor.EndWorld(glCtx, probeBound);
}

void Workspace::ResizeLocked(utils::Size2d size, const std::vector<std::shared_ptr<Station>>& stations)
{
	_muteMarquee.CancelLocked(_MarqueeContext(stations));
	_CancelOverdubSourceDrag();
	_size = size;
	_editor->SetSize(_size);
	_tempoPrompt.FitToViewport(_size);
	_runtimeDialogs.FitToViewport(_size);
	if (_mainPanel) _mainPanel->SetViewportSize(_size);
	if (_selectionPanel) _selectionPanel->SetViewportSize(_size);
	auto ar = _size.Height > 0 ?
		(float)_size.Width / (float)_size.Height :
		1.0f;
	auto projection = _camera.Projection(ar, StationCentre(stations));
	_viewProj = projection * _camera.ViewMatrix();
	_compositor.Resize(_size);

	if (_hudPanel)
	{
		if (_selectionPanel) _hudPanel->SetTopPanelLayout(_selectionPanel->TopPanelLayout());
		_hudPanel->SetSize(_size);
		if (_mainPanel) _mainPanel->SetOccupiedTopBounds(
			_selectionPanel ? _selectionPanel->TopPanelLayout().PresentedBounds : Rect2d{}, _hudPanel->OccupiedTopStripBounds());
	}

	UpdateHudStationAnchorsLocked(stations);
	_pointer.InvalidateHover();
}

void Workspace::UpdateHudStationAnchorsLocked(const std::vector<std::shared_ptr<Station>>& stations)
{
	if (!_hudPanel || (_size.Width == 0) || (_size.Height == 0))
		return;

	std::vector<gui::GuiHud::StationAnchor> anchors;
	anchors.reserve(stations.size());

	for (size_t stationIndex = 0u; stationIndex < stations.size(); ++stationIndex)
	{
		const auto& station = stations[stationIndex];
		if (!station->GetGuiRack()->MasterControlsVisible()) continue;
		const auto modelPos = station->TopCapModelPosition();
		auto clip = _viewProj * glm::vec4(modelPos.X, modelPos.Y, 0.0f, 1.0f);
		anchors.push_back({ stationIndex, station->Name(),
			gui::CableInteraction::ProjectAnchor(clip, _size), glm::vec4(0.85f, 0.90f, 0.95f, 0.45f) });
	}

	_hudPanel->SetStationAnchors(std::move(anchors));
}

void Workspace::UpdateViewProjectionLocked(const std::vector<std::shared_ptr<Station>>& stations)
{
	const float aspect = _size.Height > 0
		? static_cast<float>(_size.Width) / static_cast<float>(_size.Height) : 1.0f;
	_viewProj = _camera.Projection(aspect, StationCentre(stations)) * _camera.ViewMatrix();
}

void Workspace::UpdateRackVisibilityLocked(const std::vector<std::shared_ptr<Station>>& stations, bool editorEngaged)
{
	const auto depth = _selector->CurrentSelectDepth();
	if (depth == base::DEPTH_LOOPTAKE || depth == base::DEPTH_LOOP)
		for (const auto& station : stations)
			if (station->LayoutTakeRacks(_viewProj, _size)) _pointer.InvalidateHover();

	// Presentation stays on the UI thread under the existing scene lock.
	const auto forEachRack = [this, &stations, editorEngaged](auto&& visit) {
		for (const auto& station : stations)
		{
			const auto position = station->PresentationModelPosition();
			const auto clip = _viewProj * glm::vec4(position.X, position.Y, position.Z, 1.0f);
			const bool stationInView = station->IsVisible() && !editorEngaged &&
				clip.w > 0.0f && clip.z >= -clip.w && clip.z <= clip.w;
			visit(nullptr, station->GetGuiRack(), stationInView);
			for (const auto& take : station->GetLoopTakesInDisplayOrder())
				visit(station.get(), take->GetGuiRack(), stationInView && take->IsVisible());
		}
	};

	const auto expanded = depth == base::DEPTH_STATION ? nullptr : _racks->ExpandedStation();
	const GuiRack* exclusiveRack = expanded ? expanded->GetGuiRack().get() : nullptr;
	forEachRack([&](const Station* takeOwner, const std::shared_ptr<GuiRack>& rack, bool ownerInView) {
		if (!rack) return;
		const auto state = rack->GetRackState();
		const auto vst = rack->VstRack();
		const bool gridOpen = rack->IsVisible() && vst && !vst->ChannelsCollapsed();
		if (state == GuiRackParams::RACK_MASTER && !gridOpen) return;
		if (_arp.Active() || !ownerInView || !rack->IsInView(_size) || (exclusiveRack && exclusiveRack != rack.get()))
		{
			if (state != GuiRackParams::RACK_MASTER) rack->SetRackState(GuiRackParams::RACK_MASTER, true);
			if (gridOpen) vst->SetChannelsCollapsed(true);
			_pointer.InvalidateHover();
		}
		else
			exclusiveRack = rack.get();
	});
	forEachRack([&](const Station* takeOwner, const std::shared_ptr<GuiRack>& rack, bool ownerInView) {
		if (!rack) return;
		const bool visible = ownerInView && !_arp.Active() && (!exclusiveRack || rack.get() == exclusiveRack);
		// A later take may have opened its MIDI grid while this row had its faders out.
		if (!visible && rack->GetRackState() != GuiRackParams::RACK_MASTER)
			rack->SetRackState(GuiRackParams::RACK_MASTER, true);
		if (rack->MasterControlsVisible() != visible)
		{
			if (!visible)
			{
				if (const auto slider = std::dynamic_pointer_cast<GuiSlider>(_pointer.Captured()))
				{
					for (auto parent = slider->Parent(); parent; parent = parent->Parent())
					{
						if (parent != rack) continue;
						if (_linkedGain && _linkedGain->Leader() == slider)
						{
							slider->AbandonDrag();
							if (_linkedGain->Current(stations)) _undoHistory.Add(_linkedGain->Finish());
							_linkedGain.reset();
							_quantisationFeedback = "Gain interrupted. Published values kept.";
						}
						else _undoHistory.Add(slider->InterruptDrag().Undo);
						break;
					}
				}
				_pointer.OnSubtreeHidden(rack, _focusManager);
			}
			else _pointer.InvalidateHover();
			rack->SetMasterControlsVisible(visible);
		}
	});
}

void Workspace::CollapseRacksLocked(const std::vector<std::shared_ptr<Station>>& stations)
{
	_pointer.OnSubtreeHidden(_racks->StationViews(), _focusManager);
	const auto collapse = [this](const std::shared_ptr<GuiRack>& rack) {
		if (!rack) return;
		if (const auto vst = rack->VstRack())
		{
			// Channel clicks and cable/slot gestures can capture the rack itself;
			// footer controls instead capture descendants of the hidden grid.
			if (_pointer.Captured() == vst)
			{
				vst->ClearPointerState();
				_pointer.ReleaseCapture();
				_pointer.ConsumeNextRelease();
			}
			_pointer.OnSubtreeHidden(vst->ChannelsPanel(), _focusManager);
			vst->SetChannelsCollapsed(true);
		}
		rack->SetRackState(GuiRackParams::RACK_MASTER, true);
		rack->SetMasterControlsVisible(true);
	};
	for (const auto& station : stations)
	{
		collapse(station->GetGuiRack());
		for (const auto& take : station->GetLoopTakesInDisplayOrder()) collapse(take->GetGuiRack());
	}
	_pointer.InvalidateHover();
}

void Workspace::DrawBackground(DrawContext& ctx)
{
	_compositor.DrawBackground(dynamic_cast<GlDrawContext&>(ctx), _camera, _size);
}

void Workspace::InitResourcesLocked(ResourceLib& resourceLib, bool forceInit,
	const std::vector<std::shared_ptr<Station>>& stations)
{

	_compositor.InitResources(resourceLib, forceInit);
	_arp.Init(resourceLib, forceInit);
	_editor->InitResources(resourceLib, forceInit);
	_selector->InitResources(resourceLib, forceInit);
	for (auto& child : _guiChildren)
		if (child)
			child->InitResources(resourceLib, forceInit);
	_tempoPrompt.InitResources(resourceLib, forceInit);
	_ctrlHandleOverlay.InitResources(resourceLib, forceInit);

	for (auto& station : stations)
		station->InitResources(resourceLib, forceInit);

	ResizeLocked(_size, stations);

}

void Workspace::ReleaseResources()
{
	_runtimeRendererReady = false;
	_runtimeDialogs.ReleaseResources();
	_arp.Release();
	_compositor.ReleaseResources();
	_editor->ReleaseResources();
	_selector->ReleaseResources();
	for (auto& child : _guiChildren)
		if (child)
			child->ReleaseResources();
	_tempoPrompt.ReleaseResources();
	_ctrlHandleOverlay.ReleaseResources();
	_stationControls.ReleaseResources();
	if (_stationDeleteDialog) _stationDeleteDialog->ReleaseResources();
	if (_takeDitchDialog) _takeDitchDialog->ReleaseResources();
}

void Workspace::AddChild(std::shared_ptr<base::GuiElement> child)
{
	if (!child)
		return;

	auto it = std::find(_guiChildren.begin(), _guiChildren.end(), child);
	if (it == _guiChildren.end())
	{
		_guiChildren.push_back(child);
		child->Init();
		_pointer.InvalidateHover();
	}
}

Position3d Workspace::StationCentre(const std::vector<std::shared_ptr<Station>>& stations)
{
	Position3d stationCentre{};
	if (!stations.empty())
	{
		for (const auto& station : stations)
			stationCentre += station->ModelPosition();
		const auto inverseCount = 1.0f / static_cast<float>(stations.size());
		stationCentre.X *= inverseCount;
		stationCentre.Y *= inverseCount;
		stationCentre.Z *= inverseCount;
	}
	return stationCentre;
}

Camera::Presentation Workspace::ObserveCameraLocked(const std::vector<std::shared_ptr<Station>>& stations, bool diagnosticDue)
{
	Camera::Presentation presentation;
	size_t visibleContentTakeCount = 0u;
	size_t allContentTakeCount = 0u;
	for (size_t index = 0u; index < stations.size(); ++index)
	{
		const auto& station = stations[index];
		if (station->MembershipRemoving()) continue;
		_camera.ObserveStation(index, station, station->LoopTakeRevision(), station->PresentationModelPosition());
		const auto& takes = station->GetLoopTakesInDisplayOrder();
		const bool visible = station->IsVisible();
		graphics::CameraBounds stationBounds = visible ? station->CameraDeckBoundsInWorld() : graphics::CameraBounds{};
		const auto stationPosition = station->PresentationModelPosition();
		const auto stationScale = static_cast<float>(station->ModelScale());
		for (const auto& take : takes)
		{
			if (take->IsCaptureCancelled()) continue;
			presentation.LiveTakes.push_back(take);
			const bool hasCameraContent = diagnosticDue && take->HasCameraContent();
			if (hasCameraContent) ++allContentTakeCount;
			if (!visible || !take->IsVisible()) continue;
			auto bounds = take->CameraBoundsInParent(station->CameraTakeVisualScale())
				.Transformed(stationPosition, stationScale);
			const auto centre = stationPosition + take->ModelPosition() * Position3d{ stationScale, stationScale, stationScale };
			// Empty takes still have a meaningful transformed origin for overview framing.
			bounds.Include(centre);
			stationBounds.Include(bounds);
			if (hasCameraContent) ++visibleContentTakeCount;
			presentation.Takes.push_back({ take, bounds, centre });
		}
		presentation.VisibleBounds.Include(stationBounds);
		if (visible)
		{
			presentation.OverviewBounds.Include(stationBounds);
			presentation.Stations.push_back({ station, stationBounds, stationPosition });
		}
	}
	_camera.CompleteStationObservation(stations.size(), stations.empty()
		? std::optional<Position3d>{}
		: std::optional<Position3d>{ stations.front()->ModelPosition() });
	return presentation;
}


void Workspace::InitDynamicResourcesLocked(ResourceLib& resourceLib, const std::vector<std::shared_ptr<Station>>& stations,
	bool ctrlHeld, bool controlsAvailable)
{
	// Motion and camera updates precede this one control layout/init pass.
	UpdateViewProjectionLocked(stations);
	const auto depth = _selector->CurrentSelectDepth();
	const bool stationDitchVisible = depth == base::DEPTH_STATION;
	const bool takeDitchVisible = depth == base::DEPTH_LOOPTAKE;
	_stationControls.Update(stations, _viewProj, _size, ctrlHeld || _MovingStationOrTake(), stationDitchVisible, takeDitchVisible,
		controlsAvailable, depth == base::DEPTH_LOOP, _MovingStationOrTake());
	_stationControls.InitResources(resourceLib);
	// Confirmation dialogs are created in response to input, after the initial
	// resource pass. Initialise them on the render thread before drawing.
	if (_takeDitchDialog) _takeDitchDialog->InitResources(resourceLib, false);
	if (_stationDeleteDialog) _stationDeleteDialog->InitResources(resourceLib, false);
	if (_hudPanel)
		_hudPanel->InitResources(resourceLib, false);
	_racks->StationViews()->InitResources(resourceLib, false);
	if (_fx) _fx->InitResources(resourceLib, false);
}


bool Workspace::AdvancePresentationLocked(const std::vector<std::shared_ptr<Station>>& stations,
	const PerformanceGroups& groups, const AnimationPresentation& presentation)
{
	if (_linkedGain && (!_linkedGain->Current(stations) || _linkedGain->Leader() != _pointer.Captured() ||
		!_linkedGain->Leader()->Dragging() || _popupManager.IsOpen() || _editor->IsEngaged() || presentation.Quitting))
		_CancelGainLocked(stations);
	if (_overdubSourceDrag && (_popupManager.IsOpen() || _editor->IsEngaged() || presentation.Quitting ||
		presentation.RigSaveInProgress || !_OverdubSourceDragCurrentLocked(stations))) _CancelOverdubSourceDrag();
    if (_hudPanel && (_popupManager.IsOpen() || presentation.Quitting || presentation.RigSaveInProgress))
        _hudPanel->SetOverdubSourceFeedback({});

	// Window calls once per UI frame before deferred hover and drawing.
	// This clock is independent of the transport/audio callback.
	const auto now = Timer::GetTime();
	const float elapsed = _lastPanelAnimationTime
		? static_cast<float>(Timer::GetElapsedSeconds(*_lastPanelAnimationTime, now)) : 0.0f;
	_lastPanelAnimationTime = now;
	const bool mainChanged = _mainPanel && _mainPanel->AdvanceAnimation(elapsed);
	const bool selectionChanged = _selectionPanel && _selectionPanel->AdvanceAnimation(elapsed);
	if (mainChanged || selectionChanged) _pointer.InvalidateHover();
	// A slider's press anchors are in rack-local coordinates. Keep them
	// stable until release, including VST drags and inline renames.
	if (!_move.Busy() && !_linkedGain && !_pointer.Captured() && !_focusManager.IsEditingText() && !_interaction.OwnsPointer()
		&& _arp.ApplyRackRows(stations)) _pointer.InvalidateHover();
	if (_move.Captured() && (_arp.Active() || presentation.Quitting || presentation.RigSaveInProgress || presentation.StationChangePending ||
		PopupOpen() || IsEditingText() || _editor->IsEngaged() || !_move.Current(_selector->CurrentSelectDepth(), stations, *_hudPanel)))
	{
		_move.Cancel();
		_pointer.InvalidateHover();
	}
	const bool moving = _move.Advance(elapsed, _size, *_hudPanel);
	if (auto reveal = _move.TakeReveal())
		_camera.RevealPosition(*reveal, _size, StationCentre(stations), 80);
	_hudPanel->ShowMoveGrips((_TriggerMoveModifier() && presentation.StationControlsAvailable && !_move.Busy()) ||
		(_move.Busy() && _move.List() == MoveGesture::Kind::Triggers));
	bool stationsMoved = moving;
	for (const auto& station : stations) stationsMoved |= station->AdvancePresentationMove(elapsed);
	const auto previousViewProjection = _viewProj;
	UpdateViewProjectionLocked(stations);
	const bool cameraMoved = previousViewProjection != _viewProj;
	const auto depth = _selector->CurrentSelectDepth();
	const bool stationDitchVisible = depth == base::DEPTH_STATION;
	const bool takeDitchVisible = depth == base::DEPTH_LOOPTAKE;
	if (_hudPanel && (_popupManager.IsOpen() || _editor->IsEngaged() || presentation.Quitting))
		_hudPanel->CancelTriggerRenames();
	for (const auto& station : stations)
		if (auto label = station->GetGuiRack()->StationLabel())
		{
			if (depth == base::DEPTH_STATION) _arp.LayoutStationLabel(station);
			else
			{
				// Keep the label's real bounds aligned with its text scissor.
				int top = 0;
				for (const auto& take : station->GetLoopTakesInDisplayOrder())
					if (take->IsVisible())
					{
						const auto rack = take->GetGuiRack();
						top = std::max(top, take->Position().Y + rack->Position().Y +
							static_cast<int>(rack->GetSize().Height) + rack->SendRowHeight());
					}
				label->SetPosition({-static_cast<int>(GuiStationLabel::LabelWidth / 2), top + 6});
			}
			if (_popupManager.IsOpen() || _editor->IsEngaged() || presentation.Quitting) label->Cancel();
			label->Update(station->Name(), presentation.RigRevision, presentation.CtrlHeld,
				!station->IsRemote() && !_popupManager.IsOpen() && !_editor->IsEngaged() && !presentation.StationChangePending && !presentation.RigSaveInProgress,
				!presentation.RigEditsEnabled);
		}
	UpdateRackVisibilityLocked(stations, _editor->IsEngaged());
	UpdateHudStationAnchorsLocked(stations);
	_stationControls.Update(stations, _viewProj, _size, presentation.CtrlHeld || _MovingStationOrTake(), stationDitchVisible, takeDitchVisible,
		presentation.StationControlsAvailable, depth == base::DEPTH_LOOP, _MovingStationOrTake());
	if (stationsMoved || cameraMoved)
	{
		_pointer.InvalidateHover();
	}
	const bool hideRackControls = _arp.Active() || _popupManager.HasDialog() || _editor->IsEngaged() || _focusManager.IsEditingText()
		|| presentation.Quitting || presentation.RigSaveInProgress;
	if (_fx)
	{
		const int left = _mainPanel->PresentedFrameBounds().Right + 8;
		const int right = _hudPanel->TriggerRailLeft() - 8;
		_fx->UpdateLocked(static_cast<base::SelectDepth>(depth), _size, !hideRackControls,
			_selector->IsPaintingSelection(), left, right);
		if (hideRackControls) _pointer.OnSubtreeHidden(_fx, _focusManager);
	}
	if (_racks->UpdateLocked(static_cast<base::SelectDepth>(depth), _viewProj, _size, !hideRackControls)) _pointer.InvalidateHover();
	if (hideRackControls)
		_pointer.OnSubtreeHidden(_racks->StationViews(), _focusManager);
	const bool rackCtrlBlocked = hideRackControls || _popupManager.IsOpen();
	if (rackCtrlBlocked) _vstCtrlHover = false;
	_VisitVstRacksLocked(stations, [this, rackCtrlBlocked](GuiVstRack& rack) {
		rack.SetViewport(_size);
		if (rackCtrlBlocked) { rack.ClearPointerState(); rack.SetRevealHeld(false); }
	});

	// The timing page retains its labels while hidden; refresh when it is presented.
	if (_mainPanel && _mainPanel->IsExpanded() && _mainPanel->Page() == SettingsPage::Timing)
	{
		_quantiser.RefreshMasterLabels(stations);
		auto masterCandidate = _MasterCandidateLocked(stations);
		if (masterCandidate.Target && presentation.MasterConfig)
			masterCandidate.Name = _quantiser.DescribeMasterTarget(masterCandidate.Target, masterCandidate.Depth,
				stations, presentation.MasterSampleRate, *presentation.MasterConfig);
		_settingsControls->RefreshMasterPresentation(masterCandidate.Name, _quantiser.MasterStatus(),
			_quantiser.CurrentMasterDescription());
	}
	if (_selectionPanel) _selectionPanel->RefreshPerformanceGroups(groups);
	if (_hudPanel)
	{
		if (_selectionPanel) _hudPanel->SetTopPanelLayout(_selectionPanel->TopPanelLayout());
		_hudPanel->SetPerformanceGroupFeedback(presentation.GroupFeedback);
		if (_mainPanel) _mainPanel->SetOccupiedTopBounds(
			_selectionPanel ? _selectionPanel->TopPanelLayout().PresentedBounds : Rect2d{}, _hudPanel->OccupiedTopStripBounds());
	}
	if (_muteMarquee.HandlesInput())
	{
		const auto context = _MarqueeContext(stations);
		if (_popupManager.IsOpen() || _editor->IsEngaged() || presentation.Quitting || presentation.RigSaveInProgress)
			_muteMarquee.CancelLocked(context);
		else
			_muteMarquee.UpdateLocked(context);
	}
	std::shared_ptr<GuiMoveGrip> hoveredGrip;
	if (presentation.StationControlsAvailable && !_move.Busy() && !_undoingMove &&
		!presentation.Quitting && !presentation.RigSaveInProgress && !PopupOpen() &&
		!IsEditingText() && !_editor->IsEngaged() && _MoveGripPointerAvailable())
	{
		const auto hit = _HitMoveGrip(_cursorPos);
		if (hit.Trigger ? _TriggerMoveModifier() : _ctrlHeld) hoveredGrip = hit.Grip;
	}
	_SetHoveredMoveGrip(hoveredGrip);
	return stationsMoved || cameraMoved;
}

void Workspace::CancelBackgroundClick(StationAccess access)
{
	if (_muteMarquee.HandlesInput())
	{
		std::scoped_lock lock(access.Mutex);
		_muteMarquee.CancelLocked(_MarqueeContext(access.Stations));
	}
	else _selector->ClearBackgroundClick();
}

MuteMarquee::Context Workspace::_MarqueeContext(const MuteMarquee::Stations& stations) const
{
	return { stations, *_selector, _muteController, _publishMute,
		_hudPanel ? std::optional{ _hudPanel->CurrentRigRevision() } : std::nullopt, _camera, _viewProj, _size };
}

std::map<std::vector<unsigned int>, bool> Workspace::_OverdubSourcePreviewMembersLocked(const std::vector<std::shared_ptr<Station>>& stations) const
{
	std::map<std::vector<unsigned int>, bool> members;
	if (!_overdubSourceDrag || _overdubSourceDrag->Clear) return members;
	const auto eligible = _overdubSourceDrag->Hover.lock();
	for (const auto& station : stations)
		for (const auto& take : station->GetLoopTakesInDisplayOrder())
		{
			members[take->GlobalId()] = take == eligible;
			for (const auto& loop : take->GetLoops()) if (const auto model = loop->Model()) members[model->GlobalId()] = take == eligible;
			for (const auto& loop : take->GetMidiLoops()) if (const auto model = loop->Model()) members[model->GlobalId()] = take == eligible;
		}
	return members;
}

void Workspace::_CancelOverdubSourceDrag()
{
	if (!_overdubSourceDrag) return;
	_overdubSourceRelease = _overdubSourceDrag->Clear ? 2 : 0;
	_overdubSourceDrag.reset();
	_pointer.ReleaseCapture();
	_pointer.InvalidateHover();
	if (_hudPanel) _hudPanel->SetOverdubSourceFeedback({});
}

bool Workspace::_OverdubSourceDragCurrentLocked(const std::vector<std::shared_ptr<Station>>& stations) const
{
	if (!_overdubSourceDrag || !_hudPanel || !_hudPanel->IsCurrentOverdubOutput(_overdubSourceDrag->Output)) return false;
	const auto trigger = _overdubSourceDrag->Output.Trigger.lock();
	if (_overdubSourceDrag->Clear) return trigger != nullptr; // Invalid/unwired tombstones must remain clearable.
	const auto station = _overdubSourceDrag->Station.lock();
	return trigger && station && !station->IsRemote() && !station->MembershipRemoving() &&
		std::find(stations.begin(), stations.end(), station) != stations.end() && trigger->RoutesToStation(station);
}

std::optional<ActionResult> Workspace::_RouteOverdubSourceTouch(TouchAction action, StationAccess access, const InputPresentation& presentation)
{
	const bool mouse = action.Touch == TouchAction::TOUCH_MOUSE;
	const bool down = action.State == TouchAction::TOUCH_DOWN;
	if (mouse && down && _overdubSourceRelease == action.Index) _overdubSourceRelease.reset();
	if (mouse && !down && _overdubSourceRelease == action.Index)
	{ _overdubSourceRelease.reset(); return ActionResult{true}; }
	const bool blocked = presentation.Quitting || presentation.WriterHeld || presentation.RigSaveDialogOpen || presentation.QuantisationResetRequested ||
		_popupManager.IsOpen() || EditControlsSuppressed() || _editor->IsEngaged();
	if (_overdubSourceDrag && blocked) _CancelOverdubSourceDrag();
	if (_overdubSourceDrag && mouse && down && action.Index == (_overdubSourceDrag->Clear ? 2 : 0))
	{ _CancelOverdubSourceDrag(); _overdubSourceRelease.reset(); }
	if (mouse && !down && _overdubSourceRelease == action.Index)
	{ _overdubSourceRelease.reset(); return ActionResult{true}; }
	if (_overdubSourceDrag)
	{
		const auto button = _overdubSourceDrag->Clear ? 2 : 0;
		if (!mouse || down || action.Index != button) return ActionResult{true};
		std::scoped_lock lock(access.Mutex);
		if (_OverdubSourceDragCurrentLocked(access.Stations))
		{
			const auto trigger = _overdubSourceDrag->Output.Trigger.lock();
			const auto station = _overdubSourceDrag->Station.lock();
			if (_overdubSourceDrag->Clear)
			{
				const auto hit = _hudPanel->OverdubOutputAt(_hudPanel->GlobalToLocal(action.Position));
				if (hit && hit->Trigger.lock() == trigger && hit->Revision == _overdubSourceDrag->Output.Revision)
					trigger->ClearNextOverdubSource();
			}
			else if (const auto take = _overdubSourceDrag->Hover.lock(); take && station->OverdubSourceRejection(take).empty())
				trigger->BindNextOverdubSource(station, take);
		}
		_CancelOverdubSourceDrag(); _overdubSourceRelease.reset();
		_hudPanel->PrepareOverdubSourcesLocked({});
		return ActionResult{true};
	}
	if (blocked || !mouse || !down || SettingsPanelAt(action.Position) || (action.Index != 0 && action.Index != 2) ||
		!(action.Modifiers & Action::MODIFIER_SHIFT) || (action.Modifiers & (Action::MODIFIER_CTRL | Action::MODIFIER_ALT)) ||
		_pointer.Captured() || _camera.IsBackgroundDragging() || _isSceneTouching || _interaction.OwnsPointer() ||
		!_hudPanel || _hudPanel->HasCableDrag()) return std::nullopt;
	std::scoped_lock lock(access.Mutex);
	const auto output = _hudPanel->OverdubOutputAt(_hudPanel->GlobalToLocal(action.Position));
	if (!output) return std::nullopt;
	std::shared_ptr<Station> station;
	// Resolve the accepted rig's current index once, then retain weak identity.
	// RoutesToStation checks the actual audio-accepted route before admission.
	if (output->StationIndex && *output->StationIndex < access.Stations.size()) station = access.Stations[*output->StationIndex];
	_overdubSourceDrag = OverdubSourceDrag{*output, station, {}, action.Index == 2};
	_pointer.Capture(_hudPanel, PointerInteraction::Owner::Hud);
	_selector->ClearBackgroundClick();
	if (!_OverdubSourceDragCurrentLocked(access.Stations)) _CancelOverdubSourceDrag();
	_hudPanel->PrepareOverdubSourcesLocked(output->Trigger.lock());
	_hudPanel->SetOverdubSourceFeedback(action.Index == 2 ? "Release on this output to use latest take" :
		"Choose a completed take in this trigger's station; Escape cancels");
	return ActionResult{true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, _hudPanel};
}

void Workspace::_CancelGainLocked(const LinkedGain::Stations& stations)
{
	if (!_linkedGain) return;
	const bool stale = !_linkedGain->Current(stations);
	_linkedGain->Cancel(stations);
	_linkedGain.reset();
	_quantisationFeedback = stale ? "Gain interrupted. Targets changed." : "";
	_pointer.ReleaseCapture();
	_pointer.ConsumeNextRelease();
}

template<class Pointer>
actions::ActionResult Workspace::_DispatchGain(Pointer action, StationAccess access, const InputPresentation& presentation)
{
	std::scoped_lock lock(access.Mutex);
	_cursorPos = action.Position;
	_camera.HumanActivity(Timer::GetTime());
	const auto slider = _linkedGain->Leader();
	if (!slider || !slider->Dragging() || _pointer.Captured() != slider || !_linkedGain->Current(access.Stations) ||
		presentation.Quitting || presentation.WriterHeld || presentation.RigSaveDialogOpen || _popupManager.IsOpen())
	{
		_CancelGainLocked(access.Stations);
		if constexpr (std::is_same_v<Pointer, TouchAction>)
			if (action.State == TouchAction::TOUCH_UP) _pointer.ClearConsumedRelease();
		return {true};
	}

	action.SetActionTime(Timer::GetTime());
	action.SetUserConfig(presentation.Config);
	if constexpr (std::is_same_v<Pointer, TouchAction>)
		_pointer.DispatchCapture(action, PointerInteraction::Release::Explicit, false);
	else
		_pointer.DispatchCapture(action, PointerInteraction::CaptureLoss::MouseZeroButtons, false);

	switch (slider->LastGesture())
	{
	case GuiSlider::Gesture::Move:
		_quantisationFeedback = _linkedGain->Apply(access.Stations, false);
		break;
	case GuiSlider::Gesture::Cancel:
		_CancelGainLocked(access.Stations);
		break;
	case GuiSlider::Gesture::Interrupted:
		slider->AbandonDrag();
		// An ancestor can hide the rack mid-drag. Keep the published edit
		// undoable as long as the captured owners are still current.
		if (_linkedGain->Current(access.Stations)) _undoHistory.Add(_linkedGain->Finish());
		if constexpr (std::is_same_v<Pointer, TouchMoveAction>) _pointer.ConsumeNextRelease();
		_quantisationFeedback = "Gain interrupted. Published values kept.";
		_linkedGain.reset();
		_pointer.ReleaseCapture();
		break;
	case GuiSlider::Gesture::Reset:
		_linkedGain->Apply(access.Stations, true);
		[[fallthrough]];
	case GuiSlider::Gesture::Commit:
		_undoHistory.Add(_linkedGain->Finish());
		_linkedGain.reset();
		_pointer.ReleaseCapture();
		_quantisationFeedback.clear();
		break;
	default: break;
	}
	return {true};
}

bool Workspace::_TriggerMoveModifier() const
{
	return !_ctrlHeld && (_learnKeysDown[VK_MENU] || _learnKeysDown[VK_LMENU] || _learnKeysDown[VK_RMENU]);
}

bool Workspace::_MoveBlocked(const InputPresentation& presentation) const
{
	return presentation.Quitting || presentation.WriterHeld || presentation.RigSaveDialogOpen ||
		presentation.QuantisationResetRequested || PopupOpen() || IsEditingText() || _editor->IsEngaged();
}

bool Workspace::_MoveGripPointerAvailable() const
{
	return !_move.Captured() && !_pointer.HasCapture() && !_muteMarquee.HandlesInput() &&
		!_overdubSourceDrag && !_interaction.OwnsPointer() && !CameraDragging() &&
		!_isSceneTouching && !_selector->OwnsBackgroundClick() && !_stationControls.HasPress() &&
		_hudPanel && !_hudPanel->HasCableDrag() && !_hudPanel->HasLabelPress();
}

bool Workspace::_CtrlHandleAt(utils::Position2d point) const
{
	return !_arp.Active() && _ctrlHeld && !_vstCtrlHover && _interaction.EditModeActive() &&
		_ctrlHandleOverlay.HitTestButton(point) >= 0;
}

Workspace::MoveGripHit Workspace::_HitMoveGrip(utils::Position2d point) const
{
	if (!EditControlsSuppressed())
	{
		// Settings panels are painted above the HUD and both are above projected grips.
		if (SettingsPanelAt(point)) return {};
		if (const auto trigger = _hudPanel->TriggerGripAt(point))
			return { _hudPanel->TriggerGrip(*trigger), true };
		if (_hudPanel->CapturesPointer(_hudPanel->GlobalToLocal(point))) return {};
	}
	if (!_arp.Active() && !_vstCtrlHover && !_CtrlHandleAt(point))
		if (const auto grip = _stationControls.GripAt(point)) return { grip->Button, false };
	return {};
}

void Workspace::_SetHoveredMoveGrip(const std::shared_ptr<GuiMoveGrip>& grip)
{
	const auto previous = _hoveredMoveGrip.lock();
	if (previous == grip) return;
	if (previous) previous->SetGestureState(GuiMoveGrip::STATE_NORMAL);
	_hoveredMoveGrip = grip;
	if (grip) grip->SetGestureState(GuiMoveGrip::STATE_OVER);
}

actions::ActionResult Workspace::OnTouch(actions::TouchAction action, StationAccess access, const InputPresentation& presentation)
{
	if (_linkedGain) return _DispatchGain(action, access, presentation);
	if (PointerInteraction::IsPress(action) && !_pointer.HasCapture()) _pointer.ClearConsumedRelease();
	if (_move.Captured())
	{
		std::scoped_lock lock(access.Mutex);
		_cursorPos = action.Position;
		if (_MoveBlocked(presentation) || !_move.Current(_selector->CurrentSelectDepth(), access.Stations, *_hudPanel))
		{
			_move.Cancel();
			_move.ConsumeRelease(action);
		}
		else _inputCommands.Move = _move.Release(action);
		if (!_move.Captured()) _pointer.InvalidateHover();
		return {true};
	}
	if (_move.ConsumeRelease(action)) return {true};
	if (!_MoveBlocked(presentation) && _MoveGripPointerAvailable())
	{
		if (_CtrlHandleAt(action.Position))
		{
			action.SetActionTime(Timer::GetTime());
			action.SetUserConfig(presentation.Config);
			_cursorPos = action.Position;
			InvalidateHover2d();
			if (auto result = _RouteQuantisationTouch(action, access, presentation)) return *result;
		}
		std::scoped_lock lock(access.Mutex);
		if (const auto hit = _HitMoveGrip(action.Position); hit.Grip)
		{
			_SetHoveredMoveGrip({});
			if (_move.Press(action, _selector->CurrentSelectDepth(), access.Stations, _stationControls, *_hudPanel,
				!_undoingMove && (hit.Trigger ? _TriggerMoveModifier() : _ctrlHeld), hit.Trigger))
			{
				_cursorPos = action.Position;
				_pointer.InvalidateHover();
				_camera.HumanActivity(Timer::GetTime());
				return {true};
			}
		}
	}
	if (_muteMarquee.HandlesInput())
	{
		std::scoped_lock lock(access.Mutex);
		const bool blocked = presentation.Quitting || presentation.WriterHeld || presentation.RigSaveDialogOpen ||
			presentation.QuantisationResetRequested || _popupManager.IsOpen() || _editor->IsEngaged() || EditControlsSuppressed();
		const auto result = _muteMarquee.TouchLocked(action, _MarqueeContext(access.Stations), blocked);
		if (result == MuteMarquee::TouchResult::UnmuteAll) _inputCommands.MuteAll = false;
		if (result != MuteMarquee::TouchResult::Ignored) return {true};
	}
	if (_muteMarquee.ConsumePendingRelease(action)) return {true};
	if (auto result = _RouteOverdubSourceTouch(action, access, presentation)) return *result;
	if (presentation.Quitting || presentation.WriterHeld || presentation.RigSaveDialogOpen || _popupManager.IsOpen() || EditControlsSuppressed())
		_editor->CancelInput();
	if (_popupManager.ConsumeDismissedRelease(action))
	{
		_pointer.ReleaseCapture(); _pointer.ClearConsumedRelease();
		return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
	}
	if (action.State == TouchAction::TOUCH_DOWN) _cameraPointerPreservesIdle = false;
	const bool press = action.State == TouchAction::TOUCH_DOWN && !_pointer.HasCapture();
	const auto result = _OnPointerAction(action, access, presentation);
	if (press)
	{
		if (auto slider = std::dynamic_pointer_cast<GuiSlider>(_pointer.Captured()); slider && slider->Dragging())
		{
			std::scoped_lock lock(access.Mutex);
			_linkedGain = LinkedGain::Capture(access.Stations, SelectionDepth(), slider);
		}
	}
	if (std::dynamic_pointer_cast<gui::GuiPerformanceGroupButton>(_pointer.Captured()))
		_cameraPointerPreservesIdle = true;
	if (!_cameraPointerPreservesIdle) _camera.HumanActivity(Timer::GetTime());
	return result;
}

actions::ActionResult Workspace::OnMove(actions::TouchMoveAction action, StationAccess access, const InputPresentation& presentation)
{
	if (_linkedGain) return _DispatchGain(action, access, presentation);
	if (_move.Captured())
	{
		std::scoped_lock lock(access.Mutex);
		_cursorPos = action.Position;
		if (_MoveBlocked(presentation) || !_move.Current(_selector->CurrentSelectDepth(), access.Stations, *_hudPanel))
			_move.Cancel();
		else _move.Move(action, *_hudPanel);
		_pointer.InvalidateHover();
		return {true};
	}
	{
		std::scoped_lock lock(access.Mutex);
		if (_arp.Move(action)) { _cursorPos = action.Position; return {true}; }
	}
	if (_muteMarquee.HandlesInput())
	{
		if (action.Touch != TouchAction::TOUCH_MOUSE) return {true};
		std::scoped_lock lock(access.Mutex); _cursorPos = action.Position;
		const bool blocked = presentation.Quitting || presentation.WriterHeld || presentation.RigSaveDialogOpen ||
			presentation.QuantisationResetRequested || _popupManager.IsOpen() || _editor->IsEngaged() || EditControlsSuppressed();
		_muteMarquee.MoveLocked(action, _MarqueeContext(access.Stations), blocked);
		return {true};
	}
    if (!_overdubSourceDrag && _hudPanel)
    {
        std::scoped_lock lock(access.Mutex);
        const auto point=_hudPanel->GlobalToLocal(action.Position);
        if (!_hudPanel->CapturesPointer(point) && !_hudPanel->OverdubOutputAt(point))
            _hudPanel->SetOverdubSourceFeedback({});
    }
	if (_overdubSourceDrag)
	{
		if (action.Touch != TouchAction::TOUCH_MOUSE) return {true};
		_cursorPos = action.Position;
		std::scoped_lock lock(access.Mutex);
		const auto button = _overdubSourceDrag->Clear ? 2 : 0;
		if (presentation.Quitting || presentation.WriterHeld || presentation.RigSaveDialogOpen || presentation.QuantisationResetRequested ||
			_popupManager.IsOpen() || EditControlsSuppressed() || _editor->IsEngaged() ||
			!_OverdubSourceDragCurrentLocked(access.Stations) ||
			(action.Touch == TouchAction::TOUCH_MOUSE && !(action.MouseButtonsDown & (1u << button))))
			_CancelOverdubSourceDrag();
		return {true};
	}
	if (presentation.Quitting || presentation.WriterHeld || presentation.RigSaveDialogOpen || _popupManager.IsOpen() || EditControlsSuppressed())
		_editor->CancelInput();
	const auto result = _OnPointerMove(action, access, presentation);
	if (action.Origin == TouchMoveAction::Provenance::DeliveredPointer
		&& (!_cameraPointerPreservesIdle || action.MouseButtonsDown == 0u)) _camera.HumanActivity(Timer::GetTime());
	return result;
}

actions::ActionResult Workspace::_OnPointerAction(actions::TouchAction action, StationAccess access, const InputPresentation& presentation)
{
	if (presentation.Quitting) return ActionResult::NoAction();
	if (presentation.WriterHeld)
	{
		// File controls remain reachable; their owner performs operation admission.
		if (!_popupManager.IsOpen() && !presentation.RigSaveDialogOpen)
			if (auto result = _RouteSettingsTouch(action)) return *result;
		return ActionResult::NoAction();
	}
	ActionResult res;
	// Wheel events are encoded as DOWN/index 4 and have no matching UP. They
	// must not become pointer captures or replace keyboard focus.
	const bool pointerPress = PointerInteraction::IsPress(action);
	action.SetActionTime(Timer::GetTime());
	action.SetUserConfig(presentation.Config);
	_cursorPos = action.Position;
	InvalidateHover2d();
	if (presentation.RigSaveDialogOpen) { _editor->CancelInput(); return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} }; }
	if (const auto rack = std::dynamic_pointer_cast<gui::GuiVstRack>(_pointer.Captured()))
	{
		if (_popupManager.IsOpen() || _editor->IsEngaged() || (EditControlsSuppressed() && !rack->StreamPressActive() && !_vstCtrlHover))
		{ rack->ClearPointerState(); _pointer.ReleaseCapture(); }
		else
		{
			return _pointer.DispatchCapture(action, PointerInteraction::Release::LeftUp, false);
		}
	}
	if (_selector->OwnsBackgroundClick() && (_popupManager.IsOpen() || EditControlsSuppressed() || _editor->IsEngaged() ||
		presentation.QuantisationResetRequested))
		_selector->ClearBackgroundClick();
	if (_selector->OwnsBackgroundClick())
	{
		if (const auto command = _selector->ReleaseBackgroundClick(action))
		{
			{
				std::scoped_lock lock(access.Mutex);
				if (*command == SceneSelector::BackgroundCommand::SelectAll) _SelectAllLocalLocked(access);
				else
				{
					_inputCommands.MuteAll = *command == SceneSelector::BackgroundCommand::MuteAll;
				}
			}
			if (*command == SceneSelector::BackgroundCommand::SelectAll)
			{
				InvalidateHover2d();
				UpdateSelection(ACTIONRESULT_DEFAULT, access, presentation);
			}
		}
		return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
	}
	if (_popupManager.IsOpen())
	{
		_editor->CancelInput();
		auto popupRes = _popupManager.OnAction(action);

		if (_takeDitchDialog && !_popupManager.IsOpen()) _inputCommands.CancelTakeDitch = true;
		if (_stationDeleteDialog && !_popupManager.IsOpen())
		_inputCommands.CancelStationRemoval = true;
		if (TouchAction::TOUCH_UP == action.State)
		{
			_pointer.ReleaseCapture();
			_pointer.ClearConsumedRelease();
		}
		return popupRes;
	}
	if (_hudPanel && _hudPanel->RouteRenameTouch(_hudPanel->GlobalToLocal(action)))
	{
		if (action.State == TouchAction::TOUCH_UP && _pointer.IsCapturedBy(PointerInteraction::Owner::Hud) && !_hudPanel->HasLabelPress())
		{ _pointer.ReleaseCapture(); }
		return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
	}
	if (!_editor->IsEngaged())
	{
		const auto stations = access.Snapshot();
		for (const auto& station : stations)
			if (auto label = station->GetGuiRack()->StationLabel(); label && label->OwnsPointer())
			{
				if (label->Touch(label->GlobalToLocal(action))) return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
			}
	}
	// Existing captures and drafts keep their gesture. Fresh panel/HUD hits
	// precede projected station overlays, which may lie behind these controls.
	if (!EditControlsSuppressed() && !_interaction.OwnsPointer())
		if (auto settingsResult = _RouteSettingsTouch(action)) return *settingsResult;
	if (_pointer.IsCapturedBy(PointerInteraction::Owner::Hud))
	{
		std::scoped_lock lock(access.Mutex);
		return _pointer.DispatchCapture(action, PointerInteraction::Release::AnyUp, true);
	}
	if (!EditControlsSuppressed() && !_pointer.Captured() && !_camera.IsBackgroundDragging() && !_isSceneTouching &&
		!_editor->OwnsPointer() && !_editor->IsOrbitDragging() && !_interaction.OwnsPointer() && _hudPanel &&
		(_hudPanel->CapturesPointer(_hudPanel->GlobalToLocal(action.Position)) || _hudPanel->HasCableDrag()))
	{
		// Routing callbacks require scene serialization; focus follows after unlock.
		auto result = ActionResult::NoAction();
		{ std::scoped_lock lock(access.Mutex); result = _hudPanel->OnAction(_hudPanel->GlobalToLocal(action)); }
		if (result.IsEaten)
		{
			if (pointerPress)
			{
				auto active = result.ActiveElement.lock();
				if (!active) active = _hudPanel;
				_pointer.Capture(active, PointerInteraction::Owner::Hud);
				PointerInteraction::FocusPress(active, _focusManager);
			}
			return result;
		}
	}
	if (_ctrlHeld && !_editor->IsEngaged() && !_pointer.Captured() && !_interaction.OwnsPointer()
		&& !_camera.IsBackgroundDragging() && !_isSceneTouching && !_focusManager.IsEditingText())
	{
		std::scoped_lock lock(access.Mutex);
		if (auto rack = _UpdateVstCtrlHoverLocked(access.Stations, true); rack && _vstCtrlHover)
		{
			_interaction.OnCtrlModifierChanged(false, action.GetActionTime(),
				InteractionContextLocked(presentation.SampleRate), [this, &access](const auto& path) { return _ChildFromPathLocked(path, access); });
			_stationControls.CancelBinPress();
			auto result = rack->OnAction(rack->GlobalToLocal(action));
			if (pointerPress)
				if (auto active = result.ActiveElement.lock())
					_pointer.Capture(std::move(active), PointerInteraction::Owner::General);
			result.IsEaten = true;
			return result;
		}
	}
	if (!_editor->IsEngaged() && !_interaction.OwnsPointer())
	{
		const auto stations = access.Snapshot();
		for (const auto& station : stations)
			if (auto label = station->GetGuiRack()->StationLabel(); label && station->GetGuiRack()->IsInView(_size))
				if (label->Touch(label->GlobalToLocal(action))) return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
	}
	if (!_arp.Active() && !_editor->IsEngaged() && !_interaction.OwnsPointer() &&
		_stationControls.Touch(action, [this](auto intent) { _inputCommands.StationControl = std::move(intent); },
			[this] { SetFeedback("Keep at least one local Station"); }))
		return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
	if (_interaction.OwnsPointer() || (EditControlsSuppressed() && !_editor->IsEngaged()))
	{
		if (auto overlay = _RouteQuantisationTouch(action, access, presentation))
			return *overlay;
		return ActionResult::NoAction();
	}
	if (!EditControlsSuppressed() && _editor->IsEngaged() && !_editor->OwnsPointer() && !_editor->IsOrbitDragging() && _hudPanel)
	{
		std::scoped_lock lock(access.Mutex);
		auto hudResult = _hudPanel->OnAction(_hudPanel->GlobalToLocal(action));
		if (hudResult.IsEaten) return hudResult;
	}
	if (auto editorRes = _editor->OnAction(action))
		return *editorRes;
	if (TouchAction::TouchState::TOUCH_DOWN == action.State)
	{
		// Clear the old hover now so only the capture target appears pressed.
		std::vector<std::weak_ptr<GuiElement>> none;
		ApplyHoverPath2d(none);
		_pointer.ClearHoverPath();
	}

	if ((TouchAction::TouchState::TOUCH_DOWN == action.State)
		&& (0 == action.Index)
		&& (Action::MODIFIER_SHIFT & action.Modifiers)
		&& !(Action::MODIFIER_CTRL & action.Modifiers)
		&& _TrySetMasterFromHover(true, access, presentation))
	{
		res.IsEaten = true;
		res.ResultType = ACTIONRESULT_DEFAULT;
		return res;
	}

	if (auto overlayRes = _RouteQuantisationTouch(action, access, presentation);
		overlayRes.has_value())
	{
		return overlayRes.value();
	}

	if (TouchAction::TouchState::TOUCH_UP == action.State)
	{
		auto activeElement = _pointer.Captured();

		if (activeElement)
		{
			if (_pointer.IsCapturedBy(PointerInteraction::Owner::Hud))
			{
				std::scoped_lock lock(access.Mutex);
				res = _pointer.DispatchCapture(action, PointerInteraction::Release::Explicit, false);
			}
			else res = _pointer.DispatchCapture(action, PointerInteraction::Release::Explicit, false);
			if (const auto router = std::dynamic_pointer_cast<GuiRouter>(activeElement))
				_rejectedRouteUntil = router->InvalidDrop() ? std::chrono::steady_clock::now() +
					std::chrono::seconds(2) : std::chrono::steady_clock::time_point{};

			if (res.IsEaten)
			{
				if (nullptr != res.Undo)
					_undoHistory.Add(res.Undo);
			}
		}
		else if (_camera.IsBackgroundDragging())
		{
			auto wasDragged = _camera.BackgroundDragWasDragged();
			_camera.HandleBackgroundDrag(action);
			EndBackgroundDrag();

			// Clear selection after an unhandled background drag.
			if (!wasDragged && !_camera.IsBackgroundDragging())
				UpdateSelection(ACTIONRESULT_CLEARSELECT, access, presentation);
		}

		// Update selector and then react to result (selecting, deselecting, muting, unmuting)
		const bool painted = !action.Index && _selector->IsPaintingSelection();
		res = _selector->OnAction(_selector->ParentToLocal(action));
		if (_fx && painted && res.IsEaten)
		{
			std::scoped_lock lock(access.Mutex);
			_fx->Prefer(_paintReference.lock());
			_paintReference.reset();
		}

		UpdateSelection(res.ResultType, access, presentation);

		_pointer.ReleaseCapture();

		return ActionResult::NoAction();
	}

	for (auto it = _guiChildren.rbegin(); it != _guiChildren.rend(); ++it)
	{
		if (!*it)
			continue;

		const auto& child = *it;
		const auto isHudChild = (child == _hudPanel);
		if (isHudChild)
		{
			std::scoped_lock lock(access.Mutex);
			res = child->OnAction(child->ParentToLocal(action));
		}
		else
			res = child->OnAction(child->ParentToLocal(action));
		if (_pointer.CompleteDispatch(action, res,
			isHudChild ? PointerInteraction::Owner::Hud : PointerInteraction::Owner::General, &_focusManager, _undoHistory)) return res;
	}

	for (auto& station : access.Snapshot())
	{
		res = static_cast<std::shared_ptr<base::GuiElement>>(station)->OnAction(station->ParentToLocal(action));

		if (_pointer.CompleteDispatch(action, res, PointerInteraction::Owner::General, nullptr, _undoHistory)) return res;
	}

	res = _selector->OnAction(_selector->ParentToLocal(action));

	UpdateSelection(res.ResultType, access, presentation);

	if (res.IsEaten)
	{
		_cameraPointerPreservesIdle = true;
		if (nullptr != res.Undo)
			_undoHistory.Add(res.Undo);

		return res;
	}

	if ((TouchAction::TouchState::TOUCH_DOWN == action.State) && (4 == action.Index))
		return _camera.HandleWheel(action.Value,
			action.Position,
			_size.Width,
			_size.Height,
			StationCentre(access.Snapshot()));

	// Pressing empty background clears keyboard focus.
	if (TouchAction::TouchState::TOUCH_DOWN == action.State)
		_focusManager.ClearFocus();

	if (pointerPress && action.Touch == TouchAction::TOUCH_MOUSE && !_camera.IsBackgroundPointerHeld() && !_isSceneTouching)
	{
		// Resolve actual targets: the pass-through HUD spans the viewport but
		// must not claim its empty space as a control.
		_ResolveHoverPath2d(_pointer.HoverScratch(), access); // Includes station racks and controls.
		// Chords retain camera/selection meaning; only a single-button empty hit starts a click.
		if (_pointer.HoverScratch().empty() && _selector->CurrentHover().empty() && _hoverPath3d.empty() && _selector->BeginBackgroundClick(action))
		{
			if (_selector->OwnsPlainMiddleBackground() && _muteController)
			{
				std::scoped_lock lock(access.Mutex);
				_muteMarquee.BeginLocked(_MarqueeContext(access.Stations));
			}
			_camera.CancelBackgroundCoast();
			_cameraPointerPreservesIdle = true;
			return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
		}
	}

	return _BeginBackgroundDrag(action);
}

actions::ActionResult Workspace::_OnPointerMove(actions::TouchMoveAction action, StationAccess access, const InputPresentation& presentation)
{
	if (presentation.Quitting || presentation.WriterHeld) return ActionResult::NoAction();
	action.SetActionTime(Timer::GetTime());
	action.SetUserConfig(presentation.Config);
	_cursorPos = action.Position;
	InvalidateHover2d();
	if (_selector->OwnsBackgroundClick())
	{
		_selector->MoveBackgroundClick(action, !_popupManager.IsOpen() && !EditControlsSuppressed() && !_editor->IsEngaged()
			&& !presentation.QuantisationResetRequested);
		return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
	}
	if (!_popupManager.IsOpen() && _pointer.IsCapturedBy(PointerInteraction::Owner::Hud))
	{
		std::scoped_lock lock(access.Mutex);
		return _pointer.DispatchCapture(action, PointerInteraction::CaptureLoss::MouseZeroButtons, true);
	}
	if (!_popupManager.IsOpen() && !EditControlsSuppressed() && !_pointer.Captured() && !SettingsPanelAt(action.Position) &&
        !_camera.IsBackgroundDragging() && !_isSceneTouching && !_editor->OwnsPointer() && !_editor->IsOrbitDragging() &&
        !_interaction.OwnsPointer() && _hudPanel)
    {
        std::scoped_lock lock(access.Mutex);
        const auto point=_hudPanel->GlobalToLocal(action.Position);
        if (_hudPanel->CapturesPointer(point) || _hudPanel->OverdubOutputAt(point))
        {
            _hudPanel->OnAction(_hudPanel->GlobalToLocal(action));
            return {true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {}};
        }
    }
	if (const auto rack = std::dynamic_pointer_cast<GuiVstRack>(_pointer.Captured()); rack && rack->StreamPressActive())
	{
		if (_popupManager.IsOpen() || _editor->IsEngaged() || presentation.RigSaveDialogOpen)
		{
			rack->ClearPointerState();
			_pointer.ReleaseCapture();
		}
		else
		{
			rack->UpdateStreamHover(rack->GlobalToLocal(action.Position), _ctrlHeld);
			return _pointer.DispatchCapture(action, PointerInteraction::CaptureLoss::MouseZeroButtons, false);
		}
	}
	if (_ctrlHeld || _vstCtrlHover)
	{
		std::scoped_lock lock(access.Mutex);
		const bool enabled = _ctrlHeld && !_popupManager.IsOpen() && !_editor->IsEngaged()
			&& !presentation.RigSaveDialogOpen && !_focusManager.IsEditingText() && !_pointer.Captured()
			&& !_interaction.OwnsPointer() && !_camera.IsBackgroundDragging() && !_isSceneTouching;
		const bool stripVisible = _UpdateVstCtrlHoverLocked(access.Stations, enabled) != nullptr;
		if (stripVisible || (enabled && !_interaction.EditModeActive()))
			_interaction.OnCtrlModifierChanged(!stripVisible, action.GetActionTime(),
				InteractionContextLocked(presentation.SampleRate), [this, &access](const auto& path) { return _ChildFromPathLocked(path, access); });
		if (_vstCtrlHover)
		{
			_stationControls.CancelBinPress();
			return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
		}
	}
	if (!_popupManager.IsOpen() && !_editor->IsEngaged() && !_interaction.OwnsPointer())
	{
		for (const auto& station : access.Snapshot())
		{
			if (auto label = station->GetGuiRack()->StationLabel())
				label->Move(label->GlobalToLocal(action));
		}
		std::scoped_lock lock(access.Mutex);
		_VisitVstRacksLocked(access.Stations, [&action](GuiVstRack& rack) {
			rack.MovePointer(rack.GlobalToLocal(action));
		});
	}
	if (!_popupManager.IsOpen() && !_editor->IsEngaged() && !_interaction.OwnsPointer() && !_arp.Active() && _stationControls.Move(action))
		return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
	if (_interaction.OwnsPointer())
	{
		if (action.MouseButtonsDown == 0u)
			_interaction.CancelInteraction();
		else if (auto overlay = _RouteQuantisationMove(action, access, presentation))
			return *overlay;
		return ActionResult::NoAction();
	}
	if (EditControlsSuppressed() && !_editor->IsEngaged())
		return ActionResult::NoAction();
	if (_popupManager.IsOpen())
	{
		_editor->CancelInput();
		return _popupManager.OnAction(action);
	}
	const std::array<std::shared_ptr<GuiElement>, 3> panels{ _fx, _selectionPanel, _mainPanel };
	if (auto panelResult = _pointer.RoutePanels(action, panels,
		EditControlsSuppressed() || _camera.IsBackgroundDragging() || _isSceneTouching
			|| _editor->OwnsPointer() || _editor->IsOrbitDragging() || _interaction.OwnsPointer()))
		return *panelResult;
	if (!EditControlsSuppressed() && _editor->IsEngaged() && !_editor->OwnsPointer() && !_editor->IsOrbitDragging() && _hudPanel)
	{
		std::scoped_lock lock(access.Mutex);
		auto hudResult = _hudPanel->OnAction(_hudPanel->GlobalToLocal(action));
		if (hudResult.IsEaten) return hudResult;
	}
	if (auto editorRes = _editor->OnAction(action))
		return *editorRes;

	if (auto overlayRes = _RouteQuantisationMove(action, access, presentation);
		overlayRes.has_value())
	{
		return overlayRes.value();
	}

	if (_camera.IsBackgroundDragging() && (0u != action.MouseButtonsDown))
		return _UpdateBackgroundDrag(action);

	if (auto active = _pointer.Captured())
	{
		if (_pointer.IsCapturedBy(PointerInteraction::Owner::Hud))
		{
			std::scoped_lock lock(access.Mutex);
			return _pointer.DispatchCapture(action, PointerInteraction::CaptureLoss::MouseZeroButtons, false);
		}
		return _pointer.DispatchCapture(action, PointerInteraction::CaptureLoss::MouseZeroButtons, false);
	}

	if (_isSceneTouching)
		return _UpdateBackgroundDrag(action);
	{
		auto selectionMove = _selector->OnAction(_selector->ParentToLocal(action));
		if (selectionMove.IsEaten)
		{
			UpdateSelection(selectionMove.ResultType, access, presentation);
			return selectionMove;
		}
	}
	if (_hudPanel)
	{
		// Lock the HUD tree while the job thread rebuilds it.
		std::scoped_lock lock(access.Mutex);
		return _hudPanel->OnAction(_hudPanel->GlobalToLocal(action));
	}

	return ActionResult::NoAction();
}

void Workspace::OnSettingsHidden(const std::shared_ptr<base::GuiElement>& subtree)
{
	_pointer.OnSubtreeHidden(subtree, _focusManager);
}

std::optional<actions::ActionResult> Workspace::_RouteSettingsTouch(actions::TouchAction action)
{
	const std::array<std::shared_ptr<GuiElement>, 3> panels{ _fx, _selectionPanel, _mainPanel };
	return _pointer.RoutePanels(action, panels, _focusManager,
		_camera.IsBackgroundDragging() || _isSceneTouching || _editor->OwnsPointer()
			|| _editor->IsOrbitDragging() || _interaction.OwnsPointer());
}

std::optional<SceneSelector::BackgroundCommand> Workspace::_VisibleBackgroundCommand(bool suppressed) const
{
	const auto command = _selector->BackgroundPreview();
	return command && !suppressed && !_popupManager.IsOpen() && !_editor->IsEngaged()
		? command : std::nullopt;
}

void Workspace::_SelectAllLocalLocked(StationAccess access)
{
	CollapseRacksLocked(access.Stations);
	_editor->SelectionCommittedLocked({}); // Prune before aggregate selection can reselect old identities.
	HierarchySelection::SelectAllLocal(HierarchySelection::BorrowLocked(access.Stations), _selector->CurrentSelectDepth());
	SelectionFxLocked();
}

std::shared_ptr<GuiElement> Workspace::PeekTargetLocked(StationAccess access)
{
	// The selector accounts for overlays. Re-truncate the original pick when depth
	// changes, and never let a recycled child index substitute a different object.
	if (_move.Captured() || _vstCtrlHover || _arp.Covers(_cursorPos) || PopupOpen() || _editor->IsEngaged()
		|| _pickCovered || _peekPath.size() <= SelectionDepth() || _stationControls.ControlAt(_cursorPos)
		|| _CtrlHandleAt(_cursorPos) || _HitMoveGrip(_cursorPos).Grip) return {};
	auto picked = _peekElement.lock();
	if (!picked || picked != _ChildFromPathLocked(_peekPath, access)) return {};
	return _ChildFromPathLocked(SceneSelector::PathAtDepth(_peekPath, SelectionDepth() + 1u), access);
}

void Workspace::ClearPointerPick()
{
	_peekPath.clear();
	_peekElement.reset();
	_hoverPath3d.clear();
	_hoverElement3d.reset();
	_selector->UpdateCurrentHover({}, Action::MODIFIER_NONE, false, Tweakable::TWEAKSTATE_NONE);
	InvalidateHover2d();
}

void Workspace::SetHover3d(std::vector<unsigned char> path, base::Action::Modifiers modifiers, std::optional<utils::Position2d> pointerPosition, StationAccess access, const InputPresentation& presentation)
{
	if (_move.Captured() || _editor->IsEngaged() || _selector->OwnsBackgroundClick())
		return;
	if (pointerPosition)
	{
		_cursorPos = *pointerPosition;
		InvalidateHover2d();
	}
	// Resolve GUI ownership before taking the scene lock: station snapshots also lock it.
	std::vector<std::weak_ptr<base::GuiElement>> guiPath;
	_ResolveHoverPath2d(guiPath, access);
	std::unique_lock lock(access.Mutex);
	bool isSelected = false;
	auto tweakState = base::Tweakable::TweakState::TWEAKSTATE_NONE;
	std::vector<unsigned char> fullElementPath;
	std::vector<unsigned char> elementPath;

	for (auto segment : path)
	{
		// Picker path uses 0xFF as the terminator for missing path segments.
		if ((0xFF == segment) || (0 == segment))
			break;

		fullElementPath.push_back(segment - 1);
	}

	if (_overdubSourceDrag)
	{
		_overdubSourceDrag->Hover.reset();
		if (!_OverdubSourceDragCurrentLocked(access.Stations)) { _CancelOverdubSourceDrag(); return; }
		if (_overdubSourceDrag->Clear) return;
		const bool covered = std::any_of(guiPath.begin(), guiPath.end(), [this](const auto& weak) {
			const auto element = weak.lock();
			return element == _mainPanel || element == _selectionPanel || element == _hudPanel || std::dynamic_pointer_cast<GuiRack>(element);
		});
		auto element = covered ? nullptr : _ChildFromPathLocked(fullElementPath, access);
		for (; element; element = element->Parent())
			if (const auto take = std::dynamic_pointer_cast<engine::LoopTake>(element))
			{
				const auto station = _overdubSourceDrag->Station.lock();
				if (station && station->OverdubSourceRejection(take).empty()) _overdubSourceDrag->Hover = take;
				break;
			}
		_hudPanel->SetOverdubSourceFeedback(_overdubSourceDrag->Hover.expired()
			? "Choose a completed take in this trigger's station; Escape cancels"
			: "Release to arm this take for the next overdub; Escape cancels");
		return;
	}
	_peekPath = fullElementPath;
	_peekElement = _ChildFromPathLocked(fullElementPath, access);
	// Panels and rack controls own the pointer even when the 3D picker sees a model behind them.
	_pickCovered = std::any_of(guiPath.begin(), guiPath.end(), [this](const auto& element) {
		const auto shared = element.lock();
		return nullptr != std::dynamic_pointer_cast<GuiRack>(shared) ||
			shared == _fx || shared == _mainPanel || shared == _selectionPanel || shared == _racks->StationViews();
	});
	if (_ctrlHeld) return;
	_hoverPath3d = fullElementPath;
	_hoverElement3d = _peekElement;
	if (!_pickCovered)
		elementPath = SceneSelector::PathAtDepth(fullElementPath, _selector->CurrentSelectDepth() + 1);

	if (elementPath != _lastLoggedHoverPath)
	{
		if (presentation.Verbose)
		{
			std::string pathString = "[";
			for (size_t i = 0; i < elementPath.size(); ++i)
			{
				pathString += std::to_string(static_cast<unsigned int>(elementPath[i]));
				if ((i + 1) < elementPath.size())
					pathString += ",";
			}
			pathString += "]";
			std::cout << "Hover3d resolved: " << pathString << std::endl;
		}

		_lastLoggedHoverPath = elementPath;
	}

	auto hovering = _ChildFromPathLocked(elementPath, access);
	if (nullptr != hovering)
	{
		isSelected = hovering->IsSelected();

		tweakState = _DesiredTweakStateLocked(elementPath, access.Stations);
	}

	_selector->UpdateCurrentHover(elementPath,
		modifiers,
		isSelected,
		tweakState);
	_interaction.RefreshOverlay(InteractionContextLocked(presentation.SampleRate),
		[this, &access](const std::vector<unsigned char>& path) { return _ChildFromPathLocked(path, access); });

	lock.unlock();
	UpdateSelection(ACTIONRESULT_DEFAULT, access, presentation);

	auto candidate = (Action::MODIFIER_SHIFT & modifiers) ? _ChildFromPath(elementPath, access) : nullptr;
	_UpdateStationQuantisation(candidate, _selector->CurrentSelectDepth(), false, access);
}

bool Workspace::ApplyDeferredHoverUpdates(StationAccess access, const InputPresentation& presentation)
{
	// Ctrl edits the captured targets, so pointer motion must not change their feedback.
	if (_ctrlHeld || _move.Captured())
		return false;
	// Keep active hover in sync with both deferred 2D hit-testing and latest 3D picker result.
	if (!_pointer.HoverDirty())
		return false;

	if (_popupManager.IsOpen())
	{
		if (!_pointer.HoverPath2d().empty())
		{
			std::vector<std::weak_ptr<base::GuiElement>> none;
			ApplyHoverPath2d(none);
			_pointer.ClearHoverPath();
		}

		_pointer.HoverResolved();
		return true;
	}

	if (_pointer.Captured() || _isSceneTouching || _selector->OwnsBackgroundClick())
		return false;

	_pointer.HoverScratch().clear();
	_ResolveHoverPath2d(_pointer.HoverScratch(), access);
	auto& nextPath = _pointer.HoverScratch();
	ApplyHoverPath2d(nextPath);

	bool stationHoverPromotedFrom2d = false;
	const bool guiOwnsHover = std::any_of(nextPath.begin(), nextPath.end(), [this](const auto& element) {
		const auto shared = element.lock();
		return nullptr != std::dynamic_pointer_cast<GuiRack>(shared) ||
			shared == _fx || shared == _mainPanel || shared == _selectionPanel;
	});

	if (guiOwnsHover) _pickCovered = true;
	if (!nextPath.empty() && !guiOwnsHover)
	{
		const auto& nextShared = _pointer.HoverElements();
		auto stationIt = std::find_if(nextShared.begin(), nextShared.end(), [](const std::shared_ptr<base::GuiElement>& element) {
			return nullptr != std::dynamic_pointer_cast<Station>(element);
		});

		if (stationIt != nextShared.end())
		{
			auto stationGlobalId = (*stationIt)->GlobalId();
			std::vector<unsigned char> stationPathRaw;
			stationPathRaw.reserve(stationGlobalId.size());
			for (auto part : stationGlobalId)
				stationPathRaw.push_back(static_cast<unsigned char>(part & 0xFFu));

			auto stationPath = SceneSelector::PathAtDepth(stationPathRaw, _selector->CurrentSelectDepth() + 1u);
			bool isSelected = false;
			auto tweakState = base::Tweakable::TweakState::TWEAKSTATE_NONE;
			auto hovering = _ChildFromPath(stationPath, access);
			if (hovering)
			{
				isSelected = hovering->IsSelected();
				{ std::scoped_lock lock(access.Mutex); tweakState = _DesiredTweakStateLocked(stationPath, access.Stations); }
			}

			_selector->UpdateCurrentHover(stationPath,
				Action::MODIFIER_NONE,
				isSelected,
				tweakState);
			UpdateSelection(ACTIONRESULT_DEFAULT, access, presentation);
			stationHoverPromotedFrom2d = true;
		}
	}

	if (!stationHoverPromotedFrom2d && (guiOwnsHover || _hoverPath3d.empty()) && !_selector->CurrentHover().empty())
	{
		_selector->UpdateCurrentHover({ },
			Action::MODIFIER_NONE,
			false,
			base::Tweakable::TweakState::TWEAKSTATE_NONE);
		UpdateSelection(ACTIONRESULT_DEFAULT, access, presentation);
	}
	else if (!stationHoverPromotedFrom2d && !guiOwnsHover && !_hoverPath3d.empty())
	{
		// The picker may keep the same model ID while the pointer leaves a control.
		auto pickPath = _hoverPath3d;
		for (auto& segment : pickPath)
			++segment;
		SetHover3d(std::move(pickPath), Action::MODIFIER_NONE, std::nullopt, access, presentation);
	}

	_pointer.CommitHover(std::move(nextPath));
	return true;
}

void Workspace::InvalidateHierarchyPicksLocked(const std::vector<std::shared_ptr<Station>>& stations)
{
	// Never replay an old index path after a sibling takes its slot.
	_pointer.ReleaseCapture();
	ApplyHoverPath2d({});
	_pointer.ClearHoverPath();
	_hoverElement3d.reset();
	_peekPath.clear();
	_peekElement.reset();
	_hoverPath3d.clear();
	_mutePress.reset();
	_selector->ClearPointerState();
	_selector->UpdateCurrentHover({}, Action::MODIFIER_NONE, false, Tweakable::TWEAKSTATE_NONE);
	for (const auto& station : stations) station->SetPicking3d(false);
	_editor->SelectionCommittedLocked({});
	_interaction.CancelInteraction(true);
	_stationControls.Cancel();
	_pointer.InvalidateHover();
}

void Workspace::InvalidateHover2d()
{
	_pointer.InvalidateHover();
}

void Workspace::_ResolveHoverPath2d(std::vector<std::weak_ptr<base::GuiElement>>& outPath, StationAccess access)
{
	if (EditControlsSuppressed() && !_editor->IsEngaged()) { outPath.clear(); return; }
	if (PointerInteraction::ResolveHoverPath(_guiChildren, true, _cursorPos, outPath)) return;
	std::vector<std::shared_ptr<GuiElement>> stationRoots;
	for (const auto& station : access.Snapshot()) stationRoots.push_back(station);
	PointerInteraction::ResolveHoverPath(stationRoots, false, _cursorPos, outPath);
}

void Workspace::ApplyHoverPath2d(const std::vector<std::weak_ptr<base::GuiElement>>& nextPath)
{
	_pointer.ApplyHover(nextPath, _cursorPos);
}

base::Tweakable::TweakState Workspace::_DesiredTweakStateLocked(const std::vector<unsigned char>& path, const std::vector<std::shared_ptr<Station>>& stations) const
{
    const auto view = HierarchySelection::BorrowLocked(stations);
    if (_muteController)
        if (const auto target = HierarchySelection::MuteTarget(view,path))
            return _muteController->DesiredMuted(*target,stations) ? Tweakable::TWEAKSTATE_MUTED : Tweakable::TWEAKSTATE_NONE;
    return HierarchySelection::TweakState(view,HierarchySelection::Resolve(view,path));
}

void Workspace::UpdateSelection(actions::ActionResultType res, StationAccess access, const InputPresentation& presentation)
{
	std::scoped_lock lock(access.Mutex);
	const auto view = HierarchySelection::BorrowLocked(access.Stations);
	auto update = _selector->SelectionChanges(res);
	if (res == ACTIONRESULT_INITSELECT && _selector->IsPaintingMute() && update.ChangeCount)
	{
		const auto first = HierarchySelection::Resolve(view, update.Changes[0].Path);
		if (!first || first != _mutePress.lock() || _muteDepth != SelectionDepth())
		{
			_selector->ClearPointerState();
			update = _selector->SelectionChanges(ACTIONRESULT_DEFAULT);
		}
	}
	if (res == ACTIONRESULT_INITSELECT && update.MutePressed)
	{
		_mutePress = HierarchySelection::Resolve(view, update.HoverPath);
		_muteDepth = SelectionDepth();
	}
	HierarchySelection::EditBatch batch{ update.ClearSelection, _selector->CurrentSelectDepth(), {}, 0u,
		{ update.HoverPath, update.ClearPicking, update.HighlightHover, update.HighlightMidiSiblings, update.ClickPressed, update.MutePressed } };
	for (std::size_t index = 0u; index < update.ChangeCount; ++index)
	{
		const auto& change = update.Changes[index];
		using Edit = SceneSelector::HierarchyEdit;
		const auto operation = change.Edit == Edit::Select ? HierarchySelection::Edit::Select :
			change.Edit == Edit::Deselect ? HierarchySelection::Edit::Deselect :
			change.Edit == Edit::Mute ? HierarchySelection::Edit::Mute : HierarchySelection::Edit::Unmute;
		if (_muteController && (operation == HierarchySelection::Edit::Mute || operation == HierarchySelection::Edit::Unmute))
		{
			const auto target = HierarchySelection::MuteTarget(view, change.Path);
			if (!target) continue;
			std::vector<GroupTargetId> targets;
			// Only a completed click can expand. Painting retains its original
			// direction, first hit and individual destinations.
			if (res == ACTIONRESULT_MUTE || res == ACTIONRESULT_UNMUTE)
			{
				const auto grabbed = HierarchySelection::Resolve(view, change.Path);
				if (!grabbed || grabbed != _mutePress.lock() || _muteDepth != SelectionDepth()) continue;
				if (_muteDepth != DEPTH_LOOP || target->Kind == GroupTargetKind::AudioLoop)
					for (const auto& item : HierarchySelection::SelectedFor(view, _muteDepth, grabbed))
						if (!item.Midi) targets.push_back(item.Id);
				// Without a move event the original single-item click still
				// commits its press target. Never expand a distant release.
				if (targets.size() > 1 && _selector->PastDragThreshold(_selector->ParentToLocal(_cursorPos))) continue;
			}
			if (targets.empty()) targets.push_back(*target);
			_muteController->SetTargetsMuted(targets, operation == HierarchySelection::Edit::Mute, access.Stations, _publishMute);
		}
		else batch.Changes[batch.ChangeCount++] = { operation, change.Path };
	}
	const auto outcome = HierarchySelection::ApplyLocked(view, batch);
	const bool painting = _selector->IsPaintingSelection();
	if (res == ACTIONRESULT_INITSELECT) _paintReference.reset();
	if (outcome.CollapseRacks)
	{
		const auto reference = outcome.NewlySelectedCount ? outcome.NewlySelected[outcome.NewlySelectedCount - 1] : nullptr;
		if (painting)
		{
			if (reference) _paintReference = reference;
		}
		else if (_fx) _fx->Prefer(reference);
		_editor->SelectionCommittedLocked({outcome.NewlySelected.data(), outcome.NewlySelectedCount});
		CollapseRacksLocked(access.Stations);
	}
	if (_fx && !painting) _fx->SelectLocked(SelectionDepth());

	if (auto hovered = _ChildFromPathLocked(_selector->CurrentHover(), access))
	{
		const auto tweakState = _DesiredTweakStateLocked(_selector->CurrentHover(), access.Stations);
		_selector->UpdateCurrentHover(_selector->CurrentHover(),
			Action::MODIFIER_NONE, hovered->IsSelected(), tweakState);
	}

	_interaction.RefreshOverlay(InteractionContextLocked(presentation.SampleRate),
		[this, &access](const std::vector<unsigned char>& path) { return _ChildFromPathLocked(path, access); });
}

actions::ActionResult Workspace::_BeginBackgroundDrag(actions::TouchAction action)
{
	// A background click only deselects. Activity begins when it actually pans.
	_cameraPointerPreservesIdle = true;
	auto res = _camera.HandleBackgroundDrag(action);
	_isSceneTouching = _camera.IsBackgroundDragging();
	return res;
}

actions::ActionResult Workspace::_UpdateBackgroundDrag(actions::TouchMoveAction action)
{
	auto res = _camera.UpdateBackgroundDrag(action);
	if (_camera.BackgroundDragWasDragged()) _cameraPointerPreservesIdle = false;
	if (!_camera.IsBackgroundDragging())
		EndBackgroundDrag();

	return res;
}

void Workspace::EndBackgroundDrag()
{
	_isSceneTouching = false;
}

bool Workspace::_TrySetMasterFromHover(bool confirm, StationAccess access, const InputPresentation& presentation)
{
    std::scoped_lock lock(access.Mutex);
    const auto target=_ChildFromPathLocked(_selector->CurrentHover(),access);
    if (!target) return false;
    const bool allowed=!presentation.MasterChangeAllowedLocked || presentation.MasterChangeAllowedLocked();
    _quantiser.SetMasterFromTarget(target,_selector->CurrentSelectDepth(),access.Stations,presentation.SampleRate,presentation.Config,confirm,
        std::chrono::steady_clock::now(),allowed);
    return true;
}

Workspace::MasterCandidate Workspace::_MasterCandidateLocked(const std::vector<std::shared_ptr<Station>>& stations) const
{
    const auto candidate=[&](std::shared_ptr<GuiElement> target)->MasterCandidate {
        if(!target) return {};
        auto take=std::dynamic_pointer_cast<LoopTake>(target); auto loop=std::dynamic_pointer_cast<Loop>(target);
        if(!take && !loop) loop=std::dynamic_pointer_cast<Loop>(target->Parent());
        if(!take && loop) take=std::dynamic_pointer_cast<LoopTake>(loop->Parent());
        if(!take && std::dynamic_pointer_cast<graphics::MidiModel>(target)) take=std::dynamic_pointer_cast<LoopTake>(target->Parent());
        if(!take) return {};
        const bool leaf=loop && _selector->CurrentSelectDepth()==base::DEPTH_LOOP;
        target=leaf ? std::static_pointer_cast<GuiElement>(loop) : std::static_pointer_cast<GuiElement>(take);
        const auto depth=leaf ? base::DEPTH_LOOP : base::DEPTH_LOOPTAKE;
        if(!_quantiser.CanUseMasterTarget(target,depth,stations)) return {};
        for(const auto& station:stations) if(station)
        {
            const auto& takes=station->GetLoopTakesInDisplayOrder(); const auto found=std::find(takes.begin(),takes.end(),take);
            if(found!=takes.end()) return {target,static_cast<unsigned int>(depth),station->Name()+" / take "+std::to_string(std::distance(takes.begin(),found)+1)+
                (leaf ? " / audio "+std::to_string(loop->LoopChannel()+1u) : "")};
        }
        return {};
    };
    const bool gui = PanelAt(_cursorPos);
    if(!gui) if(auto hovered=candidate(_hoverElement3d.lock());hovered.Target) return hovered;
    const auto history=_editor->CommittedSelectionHistoryLocked();
    for(auto entry=history.rbegin();entry!=history.rend();++entry)
        if(const auto selected=entry->lock();selected && selected->IsSelected())
            if(auto recent=candidate(selected);recent.Target) return recent;
    MasterCandidate fallback; unsigned int count=0u;
    for(const auto& station:stations) if(station)
        for(const auto& take:station->GetLoopTakesInDisplayOrder()) if(take && take->IsSelected())
        {
            if(_selector->CurrentSelectDepth()!=base::DEPTH_LOOP)
            { if(auto current=candidate(take);current.Target) {fallback=std::move(current);++count;} }
            else
            {
                bool midi=false;
                for(const auto& stream:take->GetMidiLoops()) midi|=stream && stream->Model() && stream->Model()->IsSelected();
                if(midi) { if(auto current=candidate(take);current.Target) {fallback=std::move(current);++count;} }
                for(const auto& loop:take->GetLoops()) if(loop && loop->IsSelected())
                    if(auto current=candidate(loop);current.Target) {fallback=std::move(current);++count;}
            }
        }
    return count==1u ? fallback : MasterCandidate{};
}

void Workspace::UseMaster(StationAccess access,const InputPresentation& presentation)
{
    std::scoped_lock lock(access.Mutex);
    const bool allowed=(!presentation.MasterChangeAllowedLocked || presentation.MasterChangeAllowedLocked()) &&
        !_popupManager.IsOpen() && !_editor->IsEngaged();
    const auto candidate=_MasterCandidateLocked(access.Stations);
    if(!candidate.Target) { _quantiser.SetMasterFailure("Choose a completed local take or loop"); return; }
    _quantiser.SetMasterFromTarget(candidate.Target,candidate.Depth,access.Stations,presentation.SampleRate,presentation.Config,true,
        std::chrono::steady_clock::now(),allowed);
}

void Workspace::_UpdateStationQuantisation(std::shared_ptr<base::GuiElement> candidate, base::SelectDepth depth, bool confirmCandidate, StationAccess access)
{
	std::scoped_lock lock(access.Mutex);
	_quantiser.UpdateStationHints(candidate, depth, confirmCandidate, access.Stations);
}

bool Workspace::EditControlsSuppressed() const
{
	return _interaction.EditModeActive() || _interaction.PanelAlpha() > 0.001f;
}

std::optional<actions::ActionResult> Workspace::_RouteQuantisationTouch(actions::TouchAction action, StationAccess access, const InputPresentation& presentation)
{
	std::scoped_lock lock(access.Mutex);
	if (_arp.Active() && !_interaction.OwnsPointer()) return {};
	return _interaction.TryHandleTouchAction(action, presentation.SampleRate,
		_ctrlHeld, InteractionContextLocked(presentation.SampleRate), [this, &access](const auto& path) { return _ChildFromPathLocked(path, access); });
}

std::optional<actions::ActionResult> Workspace::_RouteQuantisationMove(actions::TouchMoveAction action, StationAccess access, const InputPresentation& presentation)
{
	std::scoped_lock lock(access.Mutex);
	return _interaction.TryHandleTouchMove(action, presentation.SampleRate);
}

std::shared_ptr<GuiElement> Workspace::_ChildFromPathLocked(const std::vector<unsigned char>& path, StationAccess access)
{
	return HierarchySelection::Resolve(HierarchySelection::BorrowLocked(access.Stations), path);
}

std::shared_ptr<GuiElement> Workspace::_ChildFromPath(const std::vector<unsigned char>& path, StationAccess access)
{
	std::scoped_lock lock(access.Mutex);
	return _ChildFromPathLocked(path, access);
}

bool Workspace::_HasSelectionLocked(StationAccess access)
{
	return HierarchySelection::HasSelection(HierarchySelection::BorrowLocked(access.Stations));
}


void Workspace::UpdateEditorUi()
{
	_editor->UpdateUi(_viewProj);
}

void Workspace::InitializeEditor(std::mutex& mutex, const std::vector<std::shared_ptr<Station>>& stations, std::function<void()> onOpened)
{
	_arp.BindUndoMutex(mutex);
	_editor = std::make_unique<LoopGridEditor>(LoopGridEditor::Host{
		_camera, _undoHistory, mutex, stations,
		[this] { return _hoverElement3d.lock(); },
		[this, &stations](float aspect) { return _camera.Projection(aspect, StationCentre(stations)) * _camera.ViewMatrix(); },
		std::move(onOpened),
		[this](int button, Position2d anchor) { return _beginRelativePointer && _beginRelativePointer(button, anchor); },
		[this](int button) { if (_endRelativePointer) _endRelativePointer(button); },
		[this] { const auto clock = _quantiser.Clock(); return clock ? clock->SeedSourceLength() : 0ul; },
		[this] { return _selector ? _selector->CurrentSelectDepth() : base::DEPTH_LOOP; },
		[this] { return _logicalPixelScale ? _logicalPixelScale() : 1.0f; } }, _size);
}


QuantisationInteractionContext Workspace::InteractionContextLocked(unsigned int sampleRate) const
{
	return _interaction.InteractionContextLocked(_cursorPos, _size, _selector->CurrentSelectDepth(),
		_selector->CurrentHover(), _hoverPath3d, sampleRate);
}

actions::ActionResult Workspace::OnKeyboard(KeyAction action, StationAccess access, const InputPresentation& presentation,
	bool contextual, bool suppressedKey, bool freshLearnKey, const KeyboardHandler& handleKeyboard)
{
	if (_linkedGain && action.KeyActionType == KeyAction::KEY_DOWN && (action.KeyChar == 27u || action.KeyChar == 17u))
	{
		std::scoped_lock lock(access.Mutex);
		_CancelGainLocked(access.Stations);
		if (action.KeyChar == 27u) return {true};
	}
	if (MoveOwnsKey(action))
	{
		if (action.KeyChar == 27u) { _move.Cancel(); InvalidateHover2d(); }
		return {true};
	}
	if (_racks->ConsumeTemplateRelease(action)) return {true};
	if (_overdubSourceDrag)
	{
		if (action.KeyChar == 27u && action.KeyActionType == KeyAction::KEY_DOWN)
		{ _CancelOverdubSourceDrag(); return {true}; }
		if ((action.KeyChar == 17u || action.KeyChar == 18u) && action.KeyActionType == KeyAction::KEY_DOWN)
			_CancelOverdubSourceDrag();
		return {true}; // Modifier release never leaks into master/cable/editor/trigger actions.
	}
	if (_muteMarquee.Active() && action.KeyActionType == KeyAction::KEY_DOWN &&
		(action.KeyChar == 27u || action.KeyChar == 16u || action.KeyChar == 17u || action.KeyChar == 18u ||
		 action.KeyChar == 8u || (action.KeyChar >= 112u && action.KeyChar <= 120u)))
	{
		{ std::scoped_lock lock(access.Mutex); _muteMarquee.CancelLocked(_MarqueeContext(access.Stations)); }
		if (action.KeyChar == 27u) return {true};
	}
	// Physical modifier transitions must survive contextual editor consumption.
	if (17u == action.KeyChar)
	{
		const bool wasCtrlHeld = _ctrlHeld;
		// HUD pedals and name presses own their matching mouse release.
		const bool hudCapture = _pointer.IsCapturedBy(PointerInteraction::Owner::Hud);
		_ctrlHeld = actions::KeyAction::KEY_DOWN == action.KeyActionType;
		// The loop grid keeps its existing Ctrl/Space overlay gestures; only its
		// text editor (and true modal/text capture) suppresses those shortcuts.
		const bool contextualText = presentation.RigSaveDialogOpen || presentation.WriterHeld ||
			_popupManager.IsOpen() || _focusManager.IsEditingText() || (*_editor).IsEditingText();
		{
			std::scoped_lock lock(access.Mutex);
			const bool rackCtrl = !_move.Captured() && _ctrlHeld && !contextualText && !_editor->IsEngaged() &&
				!_interaction.OwnsPointer() && !_pointer.Captured() && !_camera.IsBackgroundDragging() && !_isSceneTouching;
			const bool stripVisible = _UpdateVstCtrlHoverLocked(access.Stations, rackCtrl) != nullptr;
			_interaction.OnCtrlModifierChanged(_ctrlHeld && !contextualText && !stripVisible && !hudCapture, action.GetActionTime(),
				InteractionContextLocked(presentation.SampleRate), [this, &access](const auto& path) { return _ChildFromPathLocked(path, access); });
		}
		if (_ctrlHeld && !wasCtrlHeld && !contextualText && !(*_editor).IsEngaged() && !_vstCtrlHover && !hudCapture)
		{
			_focusManager.ClearFocus();
			if (auto active = _pointer.Captured()) active->ClearPointerState();
			_pointer.ReleaseCapture();
			if (!wasCtrlHeld && _HasSelection(access))
			{
				// Targets were captured above; hide hover when editing the selection.
				ApplyHoverPath2d({});
				_pointer.ClearHoverPath();
				{
					std::scoped_lock lock(access.Mutex);
					_hoverPath3d.clear();
					_hoverElement3d.reset();
					_selector->UpdateCurrentHover({}, Action::MODIFIER_NONE, false,
						Tweakable::TWEAKSTATE_NONE);
					for (const auto& station : access.Stations)
						station->SetPicking3d(false);
				}
			}
		}
		if (wasCtrlHeld && !_ctrlHeld) { _stationControls.CancelBinPress(); InvalidateHover2d(); }
	}
	if (32u == action.KeyChar)
	{
		if (actions::KeyAction::KEY_UP == action.KeyActionType)
		{
			_spaceHeld = false;
			_quantiser.SetOverlayHeld(false);
		}
		else if (!_spaceHeld)
		{
			_spaceHeld = true;
			if (!_popupManager.IsOpen() && !_focusManager.IsEditingText() && !(*_editor).IsEditingText())
			{
				_quantiser.SetOverlayHeld(true);
				handleKeyboard(KeyboardCommand::TapTempo, action, false);
			}
		}
		// A text consumer still receives Space, but the physical release above
		// always unwinds a previous hold, even after focus changes.
		if (!_popupManager.IsOpen() && !_focusManager.IsEditingText() && !(*_editor).IsEditingText())
			return ActionResult::NoAction();
	}
	if (presentation.WriterHeld) return ActionResult::NoAction();
	if (suppressedKey && !contextual) return ActionResult::NoAction();
	if (27u == action.KeyChar && _selector->IsPaintingSelection())
	{
		_selector->ClearPointerState();
		_paintReference.reset();
	}
	if (27u == action.KeyChar && _interaction.OwnsPointer())
	{
		_interaction.CancelInteraction();
		return ActionResult::NoAction();
	}

	if (_popupManager.Top() == _takeDitchDialog && _takeDitchDialog &&
		action.KeyChar == 13u && action.KeyActionType == KeyAction::KEY_UP)
	{
		_popupManager.Close();
		_inputCommands.CancelTakeDitch = true;
		return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
	}
	if (_popupManager.Top() == _stationDeleteDialog && _stationDeleteDialog &&
		action.KeyChar == 13u && action.KeyActionType == KeyAction::KEY_UP)
	{
		_popupManager.Close();
		_inputCommands.CancelStationRemoval = true;
		return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
	}
	if (_popupManager.IsOpen())
	{
		bool learnKeyAdmitted = false;
		{
			std::scoped_lock lock(access.Mutex);
			learnKeyAdmitted = _hudPanel && _hudPanel->TriggerLearnKeyboard(action, freshLearnKey);
		}
		// Observe before the popup handles this key; it may close the learn session.
		if (learnKeyAdmitted)
			handleKeyboard(KeyboardCommand::ObserveTriggerLearnKey, action, false);
		(*_editor).CancelInput();
		auto popupRes = _popupManager.OnAction(action);

		if (_takeDitchDialog && !_popupManager.IsOpen()) _inputCommands.CancelTakeDitch = true;
		if (_stationDeleteDialog && !_popupManager.IsOpen())
		_inputCommands.CancelStationRemoval = true;
		if ((*_editor).IsEngaged())
			popupRes.IsEaten = true;
		if (popupRes.IsEaten)
			return popupRes;
	}

	// Text entry owns shortcuts, including channel overrides and cable reveal.
	if (auto focus = _focusManager.CurrentFocus())
	{
		const bool editingText = _focusManager.IsEditingText();
		auto focusRes = focus->OnAction(action);
		if (focusRes.IsEaten) return focusRes;
		if (editingText) return ActionResult::NoAction();
	}

	if ((192u == action.KeyChar) || (96u == action.KeyChar))
	{
		if (_hudPanel)
		{
			std::scoped_lock lock(access.Mutex);
			_hudPanel->SetCableRevealHeld(actions::KeyAction::KEY_DOWN == action.KeyActionType);
			_VisitVstRacksLocked(access.Stations, [&action](GuiVstRack& rack) {
				rack.SetRevealHeld(actions::KeyAction::KEY_DOWN == action.KeyActionType);
			});
		}
		return ActionResult::NoAction();
	}
	if (_hudPanel)
	{
		std::scoped_lock lock(access.Mutex);
		auto rackResult = _fx && action.KeyChar == VK_ESCAPE ? _fx->OnAction(action) : ActionResult::NoAction();
		_VisitVstRacksLocked(access.Stations, [&action, &rackResult](GuiVstRack& rack) {
			if (!rackResult.IsEaten) rackResult = rack.OnAction(action);
		});
		if (rackResult.IsEaten) return rackResult;
		if (_hudPanel->HasCableDrag())
		{
			auto hudResult = _hudPanel->OnAction(action);
			if (hudResult.IsEaten)
				return hudResult;
		}
	}

	// Either keyboard consumer can undo before the next presentation pass.
	{ std::scoped_lock lock(access.Mutex); _arp.TransferUndo(_undoHistory); }
	if (auto editorRes = (*_editor).OnAction(action))
		return *editorRes;

	if (auto editorRes = (*_editor).TryOpenFromKey(action))
		return *editorRes;
	if ((9u == action.KeyChar)
		&& (actions::KeyAction::KEY_UP == action.KeyActionType)
		&& (Action::MODIFIER_NONE == action.Modifiers))
	{
		CycleCameraView(access, presentation);
		ActionResult result;
		result.IsEaten = true;
		return result;
	}

	if ((90 == action.KeyChar) && (actions::KeyAction::KEY_UP == action.KeyActionType) && (Action::MODIFIER_CTRL & action.Modifiers))
	{
		if (auto move = std::dynamic_pointer_cast<MoveUndo>(_undoHistory.NextUndo()))
		{
			std::scoped_lock lock(access.Mutex);
			_undoingMove = std::move(move);
			_inputCommands.Move = _undoingMove->Inverse;
			_inputCommands.Move->RigRevision = _hudPanel->CurrentRigRevision();
			// Removing one leaf advances membership without changing take order.
			// Matches still requires every original take, ID and post-move position.
			if (const auto parent = _inputCommands.Move->Parent.lock())
				_inputCommands.Move->Membership = parent->LoopTakeRevision();
			return {true};
		}
		std::shared_ptr<base::ActionUndo> stale;
		const bool restored = _undoHistory.Undo([&](const auto& entry) {
			const auto group = std::dynamic_pointer_cast<LinkedGainUndo>(entry);
			if (!group)
			{
				if (entry->Undo()) return true;
				std::scoped_lock lock(access.Mutex);
				if (const auto edit = std::dynamic_pointer_cast<MidiLoopEditUndo>(entry); edit && edit->TargetRemoved())
				{
					stale = entry;
					_quantisationFeedback = "Skipped MIDI undo. Stream removed.";
				}
				else if (ArpControls::IsStaleUndo(entry))
				{
					stale = entry;
					_quantisationFeedback = "Skipped ARP undo. Stream removed.";
				}
				else if (GuiSlider::IsStaleUndo(entry))
				{
					stale = entry;
					_quantisationFeedback = "Skipped slider undo. Target changed.";
				}
				return false;
			}
			std::scoped_lock lock(access.Mutex);
			const auto result = group->Edit.Restore(access.Stations);
			if (result == LinkedGain::RestoreResult::Restored) return true;
			if (result == LinkedGain::RestoreResult::Stale)
			{
				stale = entry;
				_quantisationFeedback = "Skipped gain undo. Targets changed.";
			}
			else _quantisationFeedback = "Gain undo blocked. Targets are busy or stereo balance changed.";
			return false;
		});
		if (stale) _undoHistory.Remove(stale);
		return { restored || static_cast<bool>(stale) };
	}

	if (!contextual && _racks->HandleTemplateShortcut(action)) return {true};

	if (auto result = _racks->OnKeyboard(action, _selector->CurrentSelectDepth(),
		_ChildFromPath(_selector->CurrentHover(), access), access.Snapshot())) return *result;

	if (const auto result = handleKeyboard(KeyboardCommand::ApplyKey, action,
		!_popupManager.IsOpen() && !_focusManager.IsEditingText() && !_editor->IsEngaged())) return *result;

	auto res = _selector->OnAction(action);

	if (res.IsEaten)
	{
		UpdateSelection(res.ResultType, access, presentation);
		return res;
	}

	return ActionResult::NoAction();

}

GuiVstRack* Workspace::_UpdateVstCtrlHoverLocked(
	const std::vector<std::shared_ptr<engine::Station>>& stations, bool enabled)
{
	if (enabled && !EditControlsSuppressed() && SettingsPanelAt(_cursorPos)) enabled = false;
	GuiVstRack* hovered = nullptr;
	GuiVstRack* retained = nullptr;
	_VisitVstRacksLocked(stations, [&](GuiVstRack& rack) {
		if (rack.UpdateStreamHover(rack.GlobalToLocal(_cursorPos), enabled && !hovered)) hovered = &rack;
		else if (rack.StreamControlsVisible()) retained = &rack;
	});
	if (hovered && retained) retained->UpdateStreamHover({}, false);
	// A retained strip suppresses the quantiser fade. Only a hit owns the
	// pointer and hides the Station controls.
	_vstCtrlHover = hovered != nullptr;
	return hovered ? hovered : retained;
}

void Workspace::_VisitVstRacksLocked(const std::vector<std::shared_ptr<Station>>& stations,
	const std::function<void(GuiVstRack&)>& visit)
{
	if (_racks) _racks->VisitStationViews(visit);
	for (const auto& station : stations)
	{
		if (const auto rack = station->GetGuiRack()->VstRack()) visit(*rack);
		// Loop depth presents the selected audio Loop through its take's rack view.
		for (const auto& take : station->GetLoopTakesInDisplayOrder())
			if (const auto rack = take->GetGuiRack()->VstRack()) visit(*rack);
	}
}

bool Workspace::_HasSelection(StationAccess access) const
{
	std::scoped_lock lock(access.Mutex);
	return _HasSelectionLocked(access);
}

void Workspace::ReleaseQuantisationInput(StationAccess access, const InputPresentation& presentation)
{
	std::scoped_lock lock(access.Mutex);
	ReleaseQuantisationInputLocked(access, presentation);
}

void Workspace::ReleaseQuantisationInputLocked(StationAccess access, const InputPresentation& presentation)
{
	_CancelGainLocked(access.Stations);
	_move.Cancel();
	_SetHoveredMoveGrip({});
    if (_hudPanel) _hudPanel->SetOverdubSourceFeedback({});
	_muteMarquee.CancelLocked(_MarqueeContext(access.Stations));
	_CancelOverdubSourceDrag();
	_selector->ClearBackgroundClick();
	_spaceHeld = _ctrlHeld = false;
	_stationControls.CancelBinPress();
	_UpdateVstCtrlHoverLocked(access.Stations, false);
	_quantiser.SetOverlayHeld(false);
	_interaction.CancelInteraction(true);
	_interaction.OnCtrlModifierChanged(false, Timer::GetTime(),
		InteractionContextLocked(presentation.SampleRate), [this, &access](const auto& path) { return _ChildFromPathLocked(path, access); });
}

void Workspace::OnLoopGridEditorOpened(StationAccess access, const InputPresentation& presentation)
{
	_selector->ClearBackgroundClick();
	ReleaseQuantisationInput(access, presentation);
	if (_hudPanel)
	{
		std::scoped_lock lock(access.Mutex);
		_hudPanel->SetLoopEditorMode((*_editor).IsEngaged());
	}
	_focusManager.ClearFocus();
	_pointer.ReleaseCapture();
	_pointer.ClearConsumedRelease();
	EndBackgroundDrag();
	_interaction.OnCtrlModifierChanged(false, Timer::GetTime(),
		_InteractionContext(access, presentation.SampleRate), [this, &access](const std::vector<unsigned char>& path) { return _ChildFromPath(path, access); });
}

void Workspace::ApplyCameraSelectDepthChange(graphics::Camera::SelectDepthChange change, StationAccess access, const InputPresentation& presentation)
{
	if (graphics::Camera::SelectDepthChange::None == change)
		return;
	const auto depth = (graphics::Camera::SelectDepthChange::Station == change) ? base::DEPTH_STATION : base::DEPTH_LOOPTAKE;
	_viewMode = depth;
	_settingsControls->Mode()->SetCurrentValue(static_cast<unsigned int>(depth), true);
	UpdateSelectDepth(static_cast<unsigned int>(depth), access, presentation);
}

void Workspace::CycleCameraView(StationAccess access, const InputPresentation& presentation)
{
	const auto stations = access.Snapshot();
	std::optional<Position3d> hoveredStation;
	std::shared_ptr<Station> hoveredIdentity;
	const auto hoverPath = _selector->CurrentHover();
	if (!hoverPath.empty() && (hoverPath.front() < stations.size()))
	{
		hoveredStation = stations[hoverPath.front()]->ModelPosition();
		hoveredIdentity = stations[hoverPath.front()];
	}
	const auto firstStation = stations.empty()
		? std::optional<Position3d>{}
		: std::optional<Position3d>{ stations.front()->ModelPosition() };
	ApplyCameraSelectDepthChange(_camera.CycleView(StationCentre(stations), hoveredStation,
		firstStation, hoveredIdentity, stations.empty() ? nullptr : stations.front(),
		base::DEPTH_STATION == _viewMode), access, presentation);
}

void Workspace::UpdateSelectDepth(unsigned int depth, StationAccess access, const InputPresentation& presentation)
{
	if (depth > (unsigned int)DEPTH_LOOP)
		depth = (unsigned int)DEPTH_LOOP;

	auto selectDepth = (SelectDepth)depth;
	const bool changed = selectDepth != SelectionDepth();
	if (changed) _move.Cancel();
	_selector->SetSelectDepth(selectDepth);

	for (auto& station : access.Snapshot())
		station->SetSelectDepth(selectDepth);
	if (changed) { std::scoped_lock lock(access.Mutex); SelectionFxLocked(); }

	UpdateSelection(ACTIONRESULT_DEFAULT, access, presentation);
}

void Workspace::SetRelativePointerHost(std::function<bool(int, utils::Position2d)> begin, std::function<void(int)> end, std::function<float()> logicalPixelScale, StationAccess access, const InputPresentation& presentation)
{
	ReleaseQuantisationInput(access, presentation);
	(*_editor).CancelInput();
	_beginRelativePointer = std::move(begin);
	_endRelativePointer = std::move(end);
	_logicalPixelScale = std::move(logicalPixelScale);
}

QuantisationInteractionContext Workspace::_InteractionContext(StationAccess access, unsigned int sampleRate) const
{
	std::scoped_lock lock(access.Mutex);
	return InteractionContextLocked(sampleRate);
}

void Workspace::AttachStationLabel(const std::shared_ptr<Station>& station,
	std::function<std::string(const std::string&, std::uint64_t)> submit)
{
	if (auto label = station->GetGuiRack()->StationLabel())
	{
		label->Focus = [this, weakLabel = std::weak_ptr(label)](const auto& editor) {
			if (editor) _focusManager.RequestFocus(editor);
			else if (auto owner = weakLabel.lock(); owner && owner->OwnsFocus(_focusManager.CurrentFocus())) _focusManager.ClearFocus();
		};
		label->Submit = std::move(submit);
	}
}

void Workspace::OpenTakeDitch(TakeDitchTarget target, bool chooseMidi,
	const std::shared_ptr<base::ActionReceiver>& receiver)
{
	_takeDitchTarget = std::move(target);
	_takeDitchTarget.Choosing = chooseMidi;
	const auto& request = _takeDitchTarget.Requests.front();
	if (_takeDitchDialog) _takeDitchDialog->Retire();
	auto params = GuiPopupParams::PanelDefault();
	const auto& requests = _takeDitchTarget.Requests;
	const bool multiple = requests.size() > 1 || request.LoopCount() > 1;
	if (chooseMidi || multiple) params.Size = {640, 384};
	_takeDitchDialog = std::make_shared<GuiPopup>(params);
	_takeDitchDialog->FitToViewport(_size);
	if (chooseMidi)
	{
		_takeDitchDialog->SetTitle("Choose MIDI stream");
		std::vector<GuiPopupRow> rows;
		for (const auto& child : request.Children)
			if (child.Midi) rows.push_back({child.Label, "Choose", false, false, true, false});
		_takeDitchDialog->ConfigureButtons({{{"Cancel", GuiStationControls::CancelTakeDitchControlIndex}}});
		_takeDitchDialog->SetRows(rows, [this](size_t index) {
			const auto& request = _takeDitchTarget.Requests.front();
			for (const auto& child : request.Children)
				if (child.Midi && index-- == 0)
				{
					_inputCommands.StationControl = GuiStationControls::Intent{false, {}, request.Owner, request.Take, {}, child.Midi};
					_popupManager.Close();
					return;
				}
		}, {});
		_takeDitchDialog->SetRowText(request.Label + " / " + request.Owner->Name(), "Choose a stream to review deletion");
	}
	else if (multiple)
	{
		const bool loops = request.LoopCount() != 0;
		std::vector<GuiPopupRow> rows;
		size_t exhausted = 0;
		for (const auto& item : requests)
		{
			if (!loops) rows.push_back({item.Label + " / " + item.Owner->Name(), {}, false, false, false, false});
			else
			{
				if (item.Whole()) ++exhausted;
				for (const auto& child : item.Children)
					if (item.Includes(child))
						rows.push_back({(item.Whole() ? "Ditch take | " : "") + item.Label + " / " + child.Label + " / " + item.Owner->Name(),
							{}, false, false, false, false});
			}
		}
		const auto count = std::to_string(rows.size()) + (loops ? " Loops" : " takes");
		auto detail = loops ? (exhausted ? std::to_string(exhausted) + " take(s) also removed with their racks" :
			"Unlisted Loops and their takes will be kept") : "Includes all their Loops and rack settings";
		_takeDitchDialog->SetTitle("Delete " + count + "?");
		_takeDitchDialog->ConfigureButtons({{{"Cancel", GuiStationControls::CancelTakeDitchControlIndex},
			{"Delete " + count, GuiStationControls::ConfirmTakeDitchControlIndex}}, true});
		_takeDitchDialog->SetRows(rows, {}, {});
		_takeDitchDialog->SetRowText(detail, "Active recordings in deleted takes will be cancelled. Cannot undo.");
	}
	else
	{
		const bool leaf = request.LoopCount() != 0;
		auto label = request.Label;
		for (const auto& child : request.Children)
			if (request.Includes(child)) label += " / " + child.Label;
		_takeDitchDialog->SetTitle(leaf ? "Delete this Loop?" : "Ditch this take?");
		_takeDitchDialog->SetBodyLines({label + " / " + request.Owner->Name(), !leaf ? "All Loops and rack settings will be lost." :
			request.Whole() ? "Last Loop. Its take and rack will also be removed." : "Other Loops in the take will be kept.",
			request.Whole() ? "Recording cancelled. Cannot undo." : "This cannot be undone."});
		_takeDitchDialog->ConfigureButtons({{{"Cancel", GuiStationControls::CancelTakeDitchControlIndex},
			{leaf ? "Delete Loop" : "Ditch take", GuiStationControls::ConfirmTakeDitchControlIndex}}, true});
	}
	_takeDitchDialog->SetButtonReceiver(receiver);
	_takeDitchDialog->FitToViewport(_size);
	_popupManager.Open(_takeDitchDialog);
}

void Workspace::OpenStationRemoval(const std::vector<std::string>& labels, size_t takes, const std::shared_ptr<base::ActionReceiver>& receiver)
{
	if (_stationDeleteDialog) _stationDeleteDialog->Retire();
	auto params = GuiPopupParams::PanelDefault();
	params.Size = {640, 384};
	_stationDeleteDialog = std::make_shared<GuiPopup>(params);
	_stationDeleteDialog->FitToViewport(_size);
	const auto count = std::to_string(labels.size()) + (labels.size() == 1 ? " Station" : " Stations");
	_stationDeleteDialog->SetTitle("Delete " + count + " and " + std::to_string(takes) + (takes == 1 ? " take?" : " takes?"));
	_stationDeleteDialog->ConfigureButtons({{{"Cancel", GuiStationControls::CancelRemovalControlIndex},
		{"Delete " + count, GuiStationControls::DeleteRemovalControlIndex}}, true});
	std::vector<GuiPopupRow> rows;
	for (const auto& label : labels) rows.push_back({label, {}, false, false, false, false});
	_stationDeleteDialog->SetRows(rows, {}, {});
	_stationDeleteDialog->SetRowText("All listed takes and Station settings will be lost.",
		"Active recordings will be cancelled. This cannot be undone.");
	_stationDeleteDialog->SetButtonReceiver(receiver);
	_stationDeleteDialog->FitToViewport(_size);
	_popupManager.Open(_stationDeleteDialog);
}

void Workspace::CompleteMoveLocked(bool accepted, std::string reason, bool obsolete)
{
	if (_undoingMove)
	{
		if (accepted || obsolete) _undoHistory.Remove(_undoingMove);
		_undoingMove.reset();
	}
	else if (accepted && _move.Pending() && !_move.Submitted().Drop)
		_undoHistory.Add(std::make_shared<MoveUndo>(_move.Submitted()));
	_move.Complete(accepted, *_hudPanel);
	ApplyHoverPath2d({});
	_hoverElement3d.reset();
	_peekPath.clear();
	_peekElement.reset();
	_hoverPath3d.clear();
	_selector->UpdateCurrentHover({}, Action::MODIFIER_NONE, false, Tweakable::TWEAKSTATE_NONE);
	_pointer.ClearHoverPath();
	_pointer.InvalidateHover();
	if (!reason.empty()) SetFeedback(std::move(reason));
}

void Workspace::LayoutStationsLocked(const MoveGesture::Stations& stations, bool reorder, const std::shared_ptr<Station>& added)
{
	for (size_t i = 0u; i < stations.size(); ++i)
	{
		const auto& station = stations[i];
		if (reorder && station->IsRemote()) continue;
		const float startX = station == added
			? (-50.0f + static_cast<float>(i) * 600.0f + (i == 0u ? -600.0f : 600.0f))
			: station->PresentationModelPosition().X;
		station->SetPosition({20 + static_cast<int>(i) * 600, 20});
		station->SetModelPosition({-50.0f + static_cast<float>(i) * 600.0f, -20.0f, 0.0f});
		station->BeginPresentationMove(startX);
		_camera.RegisterStation(i, station, station->LoopTakeRevision());
	}
}

void Workspace::CompleteMembershipPresentationLocked(const std::vector<std::shared_ptr<Station>>& stations,
	const std::vector<std::shared_ptr<engine::Station>>& outgoing, const std::shared_ptr<Station>& added, std::size_t affectedBindings)
{
	_move.Cancel();
	_muteMarquee.CancelLocked(_MarqueeContext(stations));
	_CancelOverdubSourceDrag();
	_selector->ClearBackgroundClick();
	for (const auto& removed : outgoing)
	{
		_camera.ForgetStation(removed);
		_popupManager.CloseOwnedBy(removed);
	}
	if (!outgoing.empty())
	{
		_arp.Reset(true);
		_undoHistory.Clear();
	}
	LayoutStationsLocked(stations, false, added);
	InvalidateHierarchyPicksLocked(stations);
	if (added) _camera.RevealPosition(added->ModelPosition(), _size, StationCentre(stations), 80);
	_quantisationFeedback = outgoing.empty() ? "Station added." : std::to_string(outgoing.size()) +
		(outgoing.size() == 1 ? " Station deleted. " : " Stations deleted. ") + std::to_string(affectedBindings) + " binding(s) unbound.";
	_pointer.InvalidateHover();
}

void Workspace::AdvanceCamera(Time now, float deltaSeconds, const Camera::Presentation& presentation,
	const CameraRecordingObservation& recordings, bool controlsAvailable, StationAccess access, const InputPresentation& input)
{
	// Release scene/membership locks before policy and physics. These are copied
	// presentation values, and focus identities must still belong to this scene.
	_camera.AdvancePresentation(now, deltaSeconds, presentation, recordings,
		controlsAvailable && _size.Width > 0u && _size.Height > 0u && !(*_editor).IsEngaged()
			&& !_popupManager.IsOpen(), _size);
	(*_editor).Tick(deltaSeconds);
	if (!(*_editor).IsEngaged())
		ApplyCameraSelectDepthChange(_camera.PendingSelectDepthChange(), access, input);
	if (_isSceneTouching && !_camera.IsBackgroundDragging())
		EndBackgroundDrag();
}

bool Workspace::PrepareKeyboard(KeyAction& action, StationAccess access)
{
	const bool keyDown = action.KeyActionType == KeyAction::KEY_DOWN;
	const bool freshLearnKey = action.KeyChar < _learnKeysDown.size() && keyDown && !_learnKeysDown[action.KeyChar] &&
		!_learnKeysDown[VK_LWIN] && !_learnKeysDown[VK_RWIN];
	if (action.KeyChar < _learnKeysDown.size()) _learnKeysDown[action.KeyChar] = keyDown;
	action.SetActionTime(Timer::GetTime());
	if ((action.KeyChar == VK_MENU || action.KeyChar == VK_LMENU || action.KeyChar == VK_RMENU) && _hudPanel)
	{
		std::scoped_lock lock(access.Mutex);
		_hudPanel->SetAltLearnHeld(keyDown && !_popupManager.IsOpen() && !_focusManager.IsEditingText() && !_editor->IsEngaged());
	}
	return freshLearnKey;
}

void Workspace::ResetKeyboardObservation()
{
	const bool leftWindowsHeld = _learnKeysDown[VK_LWIN], rightWindowsHeld = _learnKeysDown[VK_RWIN];
	_learnKeysDown.fill(false);
	// Windows modifiers have no Action flag. Require their observed release,
	// including after focus loss, before admitting a plain learned key.
	_learnKeysDown[VK_LWIN] = leftWindowsHeld; _learnKeysDown[VK_RWIN] = rightWindowsHeld;
}

void Workspace::OnFocusLostLocked(StationAccess access, const InputPresentation& presentation)
{
	if (_racks) _racks->ResetTemplateKeys();
	_muteMarquee.CancelLocked(_MarqueeContext(access.Stations));
	_CancelOverdubSourceDrag();
	if (auto popup = _popupManager.Top()) popup->ClearPointerState();
	_stationControls.Cancel();
	ReleaseQuantisationInputLocked(access, presentation);
	if (_hudPanel)
	{
		_hudPanel->SetAltLearnHeld(false);
		_hudPanel->ClearPointerState();
	}
	_pointer.ReleaseCapture();
	_pointer.ClearConsumedRelease();
	(*_editor).CancelInput();
	ApplyHoverPath2d({});
	InvalidateHover2d();
}

void Workspace::InitReceivers(const std::shared_ptr<base::ActionReceiver>& receiver)
{
	_selector->SetReceiver(receiver);
	_mainPanel->SetCommandOwner(receiver);
	_selectionPanel->SetCommandOwner(receiver);

}

void Workspace::ClearReceivers()
{
	_CancelOverdubSourceDrag();
	if (_racks)
	{
		_racks->Reset();
		_racks->StationViews()->DetachGuiOwnershipForRetirement();
		if (_fx) _fx->DetachGuiOwnershipForRetirement();
	}
	_selector->SetReceiver({});
	if (_stationDeleteDialog) _stationDeleteDialog->Retire();
	if (_takeDitchDialog) _takeDitchDialog->Retire();
	_takeDitchTarget = {};
}

void Workspace::SetViewMode(unsigned int mode, StationAccess access, const InputPresentation& presentation)
{
	if (_camera.SelectDepthChanged(base::DEPTH_STATION == mode))
	{
		mode = base::DEPTH_LOOPTAKE;
		_settingsControls->Mode()->SetCurrentValue(mode, true);
	}
	_viewMode = static_cast<base::SelectDepth>(mode);
	UpdateSelectDepth(mode, access, presentation);
}

void Workspace::ApplyControlPresentation(SessionControl::Presentation presentation, const std::shared_ptr<base::ActionReceiver>& receiver)
{
	if (presentation.SceneId != _sceneIdentity) return;
	if (presentation.PagesChanged && presentation.Midi) _mainPanel->FinalizePageSettings(SettingsPage::Audio);
	if (presentation.AudioAccepted) _settingsControls->AcceptAudioDraft(std::move(presentation.AudioAccepted->Value), presentation.AudioAccepted->Revision);
	if (presentation.MidiAccepted) _settingsControls->AcceptMidiDraft(std::move(presentation.MidiAccepted->Value), presentation.MidiAccepted->Revision);
	_settingsControls->SetSessionEnabled(presentation.SessionEnabled, presentation.DefaultEnabled);
	_settingsControls->RefreshAudioPause(presentation.AudioPaused, presentation.AudioPauseEnabled);
	_settingsControls->RefreshOutputRecording(presentation.RecordingCanStop,
		presentation.RecordingEnabled, presentation.RecordingModeEditable, presentation.RecordingMode,
		presentation.RecordingAdcChannels, presentation.RecordingDacChannels, presentation.RecordingStatus);
	_settingsControls->SetDeviceStatus(presentation.DeviceStatus);
	_settingsControls->SetActiveAudioStatus(presentation.ActiveAudioStatus);
	_settingsControls->SetActiveAudio(std::move(presentation.ActiveAudio));
	_settingsControls->SetFileStatus(presentation.FileStatus);
	if (presentation.PagesChanged && presentation.Midi)
	{
		const auto pages = _settingsControls->BuildDevicePages(presentation.Inventory, _settingsControls->AudioDraft(),
			presentation.AcceptedBufferSizes, presentation.Midi->Connection, _settingsControls->MidiDraft(), _popupManager, receiver);
		_mainPanel->ReplacePageSettings(SettingsPage::Audio, pages.Audio);
		_mainPanel->ReplacePageSettings(SettingsPage::Midi, pages.Midi);
	}
	for (auto& notice : presentation.Notices) _runtimeDialogs.Notify(std::move(notice.Title), std::move(notice.Message));
}
