#pragma once

#include <chrono>
#include <map>
#include "SceneSelector.h"
#include "ArpControls.h"
#include "MuteMarquee.h"
#include "LinkedGain.h"
#include "QuantiserController.h"
#include "../io/IoInputSubsystem.h"
#include "../engine/HierarchySelection.h"
#include "../engine/SessionControl.h"
#include "VstRackControls.h"
#include "FxPanel.h"
#include "PointerInteraction.h"
#include "SceneSettingsControls.h"
#include "GuiHud.h"
#include "GuiFocusManager.h"
#include "GuiPopupManager.h"
#include "GuiStationControls.h"
#include "../engine/TakeRemovalRequest.h"
#include "NinjamTempoPrompt.h"
#include "RuntimeDialogs.h"
#include "../graphics/Compositor.h"
#include "../graphics/CtrlHandleOverlay.h"
#include "../engine/PerformanceGroupController.h"
#include "../midi/LoopGridEditor.h"

namespace gui
{
	// Window-owned composition. Locked phases synchronously borrow the caller's
	// station view; they never retain it or acquire the Scene lock themselves.
	class Workspace
	{
	public:
		Workspace(utils::Size2d size, std::uint64_t sceneIdentity, engine::Quantiser& quantiser,
			const std::vector<std::shared_ptr<engine::Station>>& stations);
		void Initialize(GuiHudParams hud, std::uint8_t channel, double offset,
			io::JamFile::GlobalMidiQuantState quantisation,
			std::function<void(const std::shared_ptr<base::GuiElement>&)> beforeHide,
			std::function<void(bool, engine::GroupCommand, std::size_t)> groupCommand);
		struct OverlayPresentation
		{
			bool RigSaveEnabled = false;
			std::uint8_t ForcedChannel = 0u;
			audio::AudioStreamParams Stream;
			std::vector<float> AudioPeaks, MidiPeaks;
			std::optional<graphics::Compositor::Tempo> Tempo;
		};
		struct WorldPresentation
		{
			bool HasSelection, QuantisationResetRequested;
		};
		struct AnimationPresentation
		{
			bool CtrlHeld, Quitting, RigSaveInProgress, StationChangePending, RigEditsEnabled, StationControlsAvailable;
			std::uint64_t RigRevision;
			std::string GroupFeedback;
            unsigned int MasterSampleRate=0u;
            const io::UserConfig* MasterConfig=nullptr;
		};
		bool AdvancePresentationLocked(const std::vector<std::shared_ptr<engine::Station>>& stations,
			const engine::PerformanceGroups& groups, const AnimationPresentation& presentation);
		void DrawOverlayLocked(base::DrawContext& ctx, const std::vector<std::shared_ptr<engine::Station>>& stations,
			const OverlayPresentation& presentation);
		void DrawWorldLocked(base::DrawContext& ctx, base::DrawPass pass,
			const std::vector<std::shared_ptr<engine::Station>>& stations,
			const engine::PerformanceGroups& groups, WorldPresentation presentation);
		graphics::Camera::Presentation ObserveCameraLocked(const std::vector<std::shared_ptr<engine::Station>>& stations, bool diagnosticDue);
		void DrawBackground(base::DrawContext& ctx);
		void InitResourcesLocked(resources::ResourceLib& resources, bool forceInit,
			const std::vector<std::shared_ptr<engine::Station>>& stations);
		void InitDynamicResourcesLocked(resources::ResourceLib& resources, const std::vector<std::shared_ptr<engine::Station>>& stations,
			bool ctrlHeld, bool controlsAvailable);
		void ReleaseResources();
		void ResizeLocked(utils::Size2d size,
			const std::vector<std::shared_ptr<engine::Station>>& stations);
		void UpdateViewProjectionLocked(const std::vector<std::shared_ptr<engine::Station>>& stations);
		void UpdateHudStationAnchorsLocked(const std::vector<std::shared_ptr<engine::Station>>& stations);
		void UpdateRackVisibilityLocked(const std::vector<std::shared_ptr<engine::Station>>& stations, bool editorEngaged);
		void CollapseRacksLocked(const std::vector<std::shared_ptr<engine::Station>>& stations);
		void AddChild(std::shared_ptr<base::GuiElement> child);
		gui::SceneSettingsControls& Settings() noexcept { return *_settingsControls; }
		const gui::SceneSettingsControls& Settings() const noexcept { return *_settingsControls; }
		const std::shared_ptr<gui::GuiMainPanel>& MainPanel() const noexcept { return _mainPanel; }
		const std::shared_ptr<gui::GuiMainPanel>& SelectionPanel() const noexcept { return _selectionPanel; }
		const std::shared_ptr<gui::GuiHud>& Hud() const noexcept { return _hudPanel; }
		gui::GuiPopupManager& Popups() noexcept { return _popupManager; }
		const gui::GuiPopupManager& Popups() const noexcept { return _popupManager; }
		gui::RuntimeDialogs& Notices() noexcept { return _runtimeDialogs; }
		const gui::RuntimeDialogs& Notices() const noexcept { return _runtimeDialogs; }
		void SetFeedback(std::string text) { _quantisationFeedback = std::move(text); }
		void SetSessionLoadStatus(std::string text)
		{ _sessionLoadStatus = std::move(text); _sessionLoadStatusUntil.reset(); }

		struct StationAccess
		{
			std::mutex& Mutex;
			const std::vector<std::shared_ptr<engine::Station>>& Stations;
			std::vector<std::shared_ptr<engine::Station>> Snapshot() const
			{ std::scoped_lock lock(Mutex); return Stations; }
		};
		struct InputPresentation
		{
			const io::UserConfig& Config;
			unsigned int SampleRate;
			bool Quitting, WriterHeld, RigSaveDialogOpen, QuantisationResetRequested;
            std::function<bool()> MasterChangeAllowedLocked;
            bool Verbose;
		};
		struct InputCommands
		{
			std::optional<GuiStationControls::Intent> StationControl;
			std::optional<bool> MuteAll;
			std::optional<MoveGesture::Request> Move;
			bool CancelTakeDitch = false, CancelStationRemoval = false;
		};
		void InitializeMuteGestures(engine::PerformanceGroupController& controller, engine::PerformanceGroupController::Publish publish)
		{ _muteController = &controller; _publishMute = std::move(publish); }
		void InitializeEditor(std::mutex& mutex, const std::vector<std::shared_ptr<engine::Station>>& stations, std::function<void()> onOpened);
		midi::LoopGridEditor& Editor() noexcept { return *_editor; }
		const midi::LoopGridEditor& Editor() const noexcept { return *_editor; }
		ArpControls& Arp() { return _arp; }
		bool TouchArp(const actions::TouchAction& action);
		actions::ActionUndoHistory& Undo() noexcept { return _undoHistory; }
		QuantisationInteractionContext InteractionContextLocked(unsigned int sampleRate) const;
		enum class KeyboardCommand { TapTempo, ObserveTriggerLearnKey, ApplyKey };
		using KeyboardHandler = std::function<std::optional<actions::ActionResult>(KeyboardCommand, const actions::KeyAction&, bool)>;
		actions::ActionResult OnKeyboard(actions::KeyAction action, StationAccess access, const InputPresentation& presentation,
			bool contextual, bool suppressedKey, bool freshLearnKey, const KeyboardHandler& handleKeyboard);
		void InitializeRacks(VstRackControls::Host host, audio::AudioHost* audio = nullptr, midi::PerformanceKnobs* knobs = nullptr);
		VstRackControls& Racks() noexcept { return *_racks; }
		struct TakeDitchTarget { std::vector<engine::TakeRemovalRequest> Requests; std::uint64_t Revision = 0u; bool Choosing = false; };
		TakeDitchTarget TakeDitchTargetLocked() { return std::exchange(_takeDitchTarget, {}); }
		void AttachStationLabel(const std::shared_ptr<engine::Station>& station, std::function<std::string(const std::string&, std::uint64_t)> submit);
		void OpenTakeDitch(TakeDitchTarget target, bool chooseMidi, const std::shared_ptr<base::ActionReceiver>& receiver);
		void OpenStationRemoval(const std::vector<std::string>& labels, size_t takes, const std::shared_ptr<base::ActionReceiver>& receiver);
		void CompleteMembershipPresentationLocked(const std::vector<std::shared_ptr<engine::Station>>& stations,
			const std::vector<std::shared_ptr<engine::Station>>& outgoing, const std::shared_ptr<engine::Station>& added, std::size_t affectedBindings);
		static utils::Position3d StationCentre(const std::vector<std::shared_ptr<engine::Station>>& stations);
		void AdvanceCamera(Time now, float deltaSeconds, const graphics::Camera::Presentation& presentation,
			const engine::CameraRecordingObservation& recordings, bool controlsAvailable, StationAccess access, const InputPresentation& input);
		bool PrepareKeyboard(actions::KeyAction& action, StationAccess access);
		void ResetKeyboardObservation();
		void OnFocusLostLocked(StationAccess access, const InputPresentation& presentation);
		void InitReceivers(const std::shared_ptr<base::ActionReceiver>& receiver);
		void ClearReceivers();
		bool SpaceHeld() const noexcept { return _spaceHeld; }
		bool CtrlHeld() const noexcept { return _ctrlHeld; }
		bool Touching() const noexcept { return _isSceneTouching; }
		void Init() { _selector->Init(); }
		bool PopupOpen() const noexcept { return _popupManager.IsOpen(); }
		bool IsEditingText() const noexcept { return _focusManager.IsEditingText(); }
		bool CameraDragging() const noexcept { return _camera.IsBackgroundDragging(); }
		base::PointerCursor CursorHint(bool altHeld) const;
		bool NeedsOverdubSourceReleasePick() const noexcept { return _overdubSourceDrag && !_overdubSourceDrag->Clear; }
		bool OverdubSourceDragActive() const noexcept { return _overdubSourceDrag.has_value(); }
		bool GestureOwnsKey(const actions::KeyAction& action) const
		{
			return MoveOwnsKey(action) || (action.KeyChar == 27u &&
				(_linkedGain || _overdubSourceDrag || _muteMarquee.Active() || _selector->OwnsBackgroundClick()));
		}
		bool MoveOwnsKey(const actions::KeyAction& action) const
		{
			const auto key = action.KeyChar;
			return (_move.Captured() && (key == 27u || key == 9u || key == 'E')) ||
				((_move.Busy() || _undoingMove) && key == 'Z' && (action.Modifiers & base::Action::MODIFIER_CTRL));
		}
		bool HasPointerCapture() const noexcept { return _pointer.HasCapture() || _move.Captured(); }
		bool QuantisationOwnsPointer() const noexcept { return _interaction.OwnsPointer(); }
		void CommitFocus() { _focusManager.ClearFocus(); }
		void CancelBackgroundClick(StationAccess access);
		base::SelectDepth PresentationMode() const { return _viewMode; }
		base::SelectDepth SelectionDepth() const { return _selector->CurrentSelectDepth(); }
		std::vector<unsigned char> CurrentHover() const { return _selector->CurrentHover(); }
		void FlushFxLocked() { if (_fx) _fx->FlushLocked(); }
		void SelectionFxLocked() { if (_fx) { _fx->Prefer({}); _fx->SelectLocked(SelectionDepth()); } }
		void SetSelectionDepthLocked(base::SelectDepth depth) { _selector->SetSelectDepth(depth); }
		void OnCameraTriggerActivity() { _camera.TriggerActivity(utils::Timer::GetTime()); }
		void OnHumanActivity() { _camera.HumanActivity(utils::Timer::GetTime()); }
		graphics::Camera::FrameTime BeginCameraPresentation(Time now) { return _camera.BeginPresentation(now); }
		void SetCameraInteractionEligibility(bool eligible, bool held, const engine::CameraRecordingObservation& recordings)
		{ _camera.SetInteractionEligibility(eligible, held, recordings, utils::Timer::GetTime()); }
		void RegisterStationLocked(std::size_t index, const std::shared_ptr<engine::Station>& station)
		{ _camera.RegisterStation(index, station, station->LoopTakeRevision()); }
		void UpdateEditorUi();
		void CloseTakeDitch() { _popupManager.Close(_takeDitchDialog); }
		void CloseStationRemoval() { _popupManager.Close(_stationDeleteDialog); }
		bool FreezeBusy() const { return _racks && _racks->FreezeBusy(); }
		void PumpNativeControls() { _racks->Pump(); if (_fx) _fx->Pump(); _runtimeDialogs.Pump(_popupManager, _size, _runtimeRendererReady); }
        void ResetSessionEditor() { _editor->ResetSession(); _undoHistory.Clear(); }
		void ResetRackControls(bool removeVsts = true) { if (_fx) _fx->Reset(removeVsts); _racks->Reset(); }
		void FinishRenderer() { _runtimeRendererReady = false; _runtimeDialogs.Pump(_popupManager, _size, false); }
		void InitNoticeResources(resources::ResourceLib& resources, bool forceInit)
		{ _runtimeRendererReady = _runtimeDialogs.InitResources(resources, forceInit); if (!_runtimeRendererReady) _runtimeDialogs.Pump(_popupManager, _size, false); }
		void SetViewMode(unsigned int mode, StationAccess access, const InputPresentation& presentation);
		auto TakeTempoDecision() { return _tempoPrompt.TakeDecision(_popupManager); }
		void SynchronizeTempoPrompt(const std::optional<ninjam::NinjamTempoProposal>& prompt) { _tempoPrompt.Synchronize(prompt, _popupManager, _size); }
		glm::mat4 ViewProjection() const noexcept { return _viewProj; }
		bool RequestFocus(const std::shared_ptr<base::GuiElement>& editor) { return _focusManager.RequestFocus(editor); }
		void OpenPopup(std::shared_ptr<base::GuiElement> popup) { _move.Cancel(); _muteMarquee.RequestCancel(); _CancelOverdubSourceDrag(); if (_hudPanel) _hudPanel->SetOverdubSourceFeedback({}); if (_editor) _editor->CancelInput(); _popupManager.Open(std::move(popup)); }
		void ClosePopups() { _popupManager.CloseAll(); }
		void CloseTopPopup() { _popupManager.Close(); }
		bool IsSelectionMutePressed() const { return _selector->IsMutePressed(); }
		bool IsPaintingMute() const { return _selector->IsPaintingMute(); }
		bool OwnsBackgroundClick() const { return _selector->OwnsBackgroundClick(); }
		const std::shared_ptr<GuiPopup>& StationRemovalConfirmation() const { return _stationDeleteDialog; }
		void ApplyControlPresentation(engine::SessionControl::Presentation presentation, const std::shared_ptr<base::ActionReceiver>& receiver);
		void CompleteMoveLocked(bool accepted, std::string reason = {}, bool obsolete = false);
		void LayoutStationsLocked(const MoveGesture::Stations& stations, bool reorder, const std::shared_ptr<engine::Station>& added = {});
		InputCommands TakeInputCommands() { return std::exchange(_inputCommands, {}); }
		actions::ActionResult OnTouch(actions::TouchAction action, StationAccess access, const InputPresentation& presentation);
		actions::ActionResult OnMove(actions::TouchMoveAction action, StationAccess access, const InputPresentation& presentation);
		std::shared_ptr<base::GuiElement> PeekTargetLocked(StationAccess access);
		void ClearPointerPick();
		void SetHover3d(std::vector<unsigned char> path, base::Action::Modifiers modifiers, std::optional<utils::Position2d> pointerPosition, StationAccess access, const InputPresentation& presentation);
		bool ApplyDeferredHoverUpdates(StationAccess access, const InputPresentation& presentation);

        void UseMaster(StationAccess access,const InputPresentation& presentation);
		void OnSettingsHidden(const std::shared_ptr<base::GuiElement>& subtree);

		void UpdateSelection(actions::ActionResultType res, StationAccess access, const InputPresentation& presentation);

		void EndBackgroundDrag();

		bool EditControlsSuppressed() const;

		void InvalidateHover2d();
		void InvalidateHierarchyPicksLocked(const std::vector<std::shared_ptr<engine::Station>>& stations);

		void ApplyHoverPath2d(const std::vector<std::weak_ptr<base::GuiElement>>& nextPath);

		void ReleaseQuantisationInput(StationAccess access, const InputPresentation& presentation);

		void ReleaseQuantisationInputLocked(StationAccess access, const InputPresentation& presentation);

		void OnLoopGridEditorOpened(StationAccess access, const InputPresentation& presentation);

		void ApplyCameraSelectDepthChange(graphics::Camera::SelectDepthChange change, StationAccess access, const InputPresentation& presentation);

		void CycleCameraView(StationAccess access, const InputPresentation& presentation);

		void UpdateSelectDepth(unsigned int depth, StationAccess access, const InputPresentation& presentation);

		void SetRelativePointerHost(std::function<bool(int, utils::Position2d)> begin, std::function<void(int)> end, std::function<float()> logicalPixelScale, StationAccess access, const InputPresentation& presentation);

	private:
		friend class WorkspaceTestAccess;
		GuiVstRack* _UpdateVstCtrlHoverLocked(const std::vector<std::shared_ptr<engine::Station>>& stations, bool enabled);
		void _VisitVstRacksLocked(const std::vector<std::shared_ptr<engine::Station>>& stations,
			const std::function<void(GuiVstRack&)>& visit);
		std::optional<actions::ActionResult> _RouteQuantisationMove(actions::TouchMoveAction action, StationAccess access, const InputPresentation& presentation);

		std::optional<actions::ActionResult> _RouteQuantisationTouch(actions::TouchAction action, StationAccess access, const InputPresentation& presentation);

		void _UpdateStationQuantisation(std::shared_ptr<base::GuiElement> candidate, base::SelectDepth depth, bool confirmCandidate, StationAccess access);

        struct MasterCandidate { std::shared_ptr<base::GuiElement> Target; unsigned int Depth=base::DEPTH_LOOPTAKE; std::string Name; };
        MasterCandidate _MasterCandidateLocked(const std::vector<std::shared_ptr<engine::Station>>& stations) const;
		bool _TrySetMasterFromHover(bool confirm, StationAccess access, const InputPresentation& presentation);

		actions::ActionResult _UpdateBackgroundDrag(actions::TouchMoveAction action);

		actions::ActionResult _BeginBackgroundDrag(actions::TouchAction action);

		void _ResolveHoverPath2d(std::vector<std::weak_ptr<base::GuiElement>>& outPath, StationAccess access);

		std::optional<SceneSelector::BackgroundCommand> _VisibleBackgroundCommand(bool suppressed) const;
		void _SelectAllLocalLocked(StationAccess access);

		std::optional<actions::ActionResult> _RouteSettingsTouch(actions::TouchAction action);

		actions::ActionResult _OnPointerMove(actions::TouchMoveAction action, StationAccess access, const InputPresentation& presentation);

		actions::ActionResult _OnPointerAction(actions::TouchAction action, StationAccess access, const InputPresentation& presentation);

		static std::shared_ptr<base::GuiElement> _ChildFromPathLocked(const std::vector<unsigned char>& path, StationAccess access);
		static std::shared_ptr<base::GuiElement> _ChildFromPath(const std::vector<unsigned char>& path, StationAccess access);
		bool _HasSelection(StationAccess access) const;
		QuantisationInteractionContext _InteractionContext(StationAccess access, unsigned int sampleRate) const;
		static bool _HasSelectionLocked(StationAccess access);

		ArpControls _arp;
		actions::ActionUndoHistory _undoHistory;
		void _CancelGainLocked(const LinkedGain::Stations& stations);
		template<class Pointer>
		actions::ActionResult _DispatchGain(Pointer action, StationAccess access, const InputPresentation& presentation);
		std::optional<LinkedGain> _linkedGain;
		std::weak_ptr<base::GuiElement> _mutePress;
		base::SelectDepth _muteDepth = base::DEPTH_STATION;
		InputCommands _inputCommands;
		TakeDitchTarget _takeDitchTarget;
		gui::PointerInteraction _pointer;
		std::optional<Time> _lastPanelAnimationTime;
		base::SelectDepth _viewMode = base::DEPTH_STATION;
		bool _isSceneTouching = false;
		bool _ctrlHeld = false;
		bool _vstCtrlHover = false;
		bool _spaceHeld = false;
		std::array<bool, 256u> _learnKeysDown{};
		utils::Position2d _cursorPos{};
		bool _cameraPointerPreservesIdle = false;
		std::weak_ptr<base::GuiElement> _hoverElement3d;
		std::vector<unsigned char> _hoverPath3d;
		// Ctrl freezes edit feedback, while Peek follows the current picker.
		std::weak_ptr<base::GuiElement> _peekElement;
		std::vector<unsigned char> _peekPath;
		bool _pickCovered = false;
		std::vector<unsigned char> _lastLoggedHoverPath;
		struct OverdubSourceDrag
		{
			GuiHud::OverdubOutput Output;
			std::weak_ptr<engine::Station> Station;
			std::weak_ptr<engine::LoopTake> Hover;
			bool Clear = false;
		};
		std::optional<OverdubSourceDrag> _overdubSourceDrag;
		std::optional<int> _overdubSourceRelease;
		std::map<std::vector<unsigned int>, bool> _OverdubSourcePreviewMembersLocked(const std::vector<std::shared_ptr<engine::Station>>& stations) const;
		void _CancelOverdubSourceDrag();
		bool _OverdubSourceDragCurrentLocked(const std::vector<std::shared_ptr<engine::Station>>& stations) const;
		std::optional<actions::ActionResult> _RouteOverdubSourceTouch(actions::TouchAction action, StationAccess access, const InputPresentation& presentation);
		class MoveUndo final : public base::ActionUndo
		{
		public:
			explicit MoveUndo(const MoveGesture::Request& move) : ActionUndo(std::weak_ptr<base::ActionSender>{}), Inverse(move.Inverse()) {}
			MoveGesture::Request Inverse;
		};
		std::shared_ptr<MoveUndo> _undoingMove;
		MoveGesture _move;
		struct MoveGripHit
		{
			std::shared_ptr<GuiMoveGrip> Grip;
			bool Trigger = false;
		};
		std::weak_ptr<GuiMoveGrip> _hoveredMoveGrip;
		bool _MoveGripPointerAvailable() const;
		bool _CtrlHandleAt(utils::Position2d point) const;
		MoveGripHit _HitMoveGrip(utils::Position2d point) const;
		void _SetHoveredMoveGrip(const std::shared_ptr<GuiMoveGrip>& grip);
		bool _TriggerMoveModifier() const;
		bool _MovingStationOrTake() const { return _move.Captured() && _move.List() != MoveGesture::Kind::Triggers; }
		bool _MoveBlocked(const InputPresentation& presentation) const;
		MuteMarquee _muteMarquee;
		MuteMarquee::Context _MarqueeContext(const MuteMarquee::Stations& stations) const;
		engine::PerformanceGroupController* _muteController = nullptr; // Scene lifetime; only borrowed under its mutex.
		engine::PerformanceGroupController::Publish _publishMute;
		base::Tweakable::TweakState _DesiredTweakStateLocked(const std::vector<unsigned char>& path, const std::vector<std::shared_ptr<engine::Station>>& stations) const;
		bool SettingsPanelAt(utils::Position2d position) const;
		bool PanelAt(utils::Position2d position) const;
		std::string _RoutingFeedback() const;
		std::chrono::steady_clock::time_point _rejectedRouteUntil{};
		std::string _quantisationFeedback;
		std::string _sessionLoadStatus;
		std::optional<std::chrono::steady_clock::time_point> _sessionLoadStatusUntil;
		std::shared_ptr<gui::GuiPopup> _stationDeleteDialog;
		std::shared_ptr<gui::GuiPopup> _takeDitchDialog;
		const std::uint64_t _sceneIdentity;
		utils::Size2d _size;
		glm::mat4 _viewProj{};
		graphics::Compositor _compositor;
		std::unique_ptr<gui::SceneSettingsControls> _settingsControls;
		std::unique_ptr<gui::SceneSelector> _selector;
		std::shared_ptr<gui::GuiMainPanel> _mainPanel;
		std::shared_ptr<gui::GuiMainPanel> _selectionPanel;
		std::shared_ptr<gui::GuiHud> _hudPanel;
		std::vector<std::shared_ptr<base::GuiElement>> _guiChildren;
		gui::GuiFocusManager _focusManager;
		gui::GuiPopupManager _popupManager;
		gui::RuntimeDialogs _runtimeDialogs;
		bool _runtimeRendererReady = false;
		gui::NinjamTempoPrompt _tempoPrompt;
		gui::GuiStationControls _stationControls;
		graphics::CtrlHandleOverlay _ctrlHandleOverlay;
		engine::Quantiser& _quantiser;
		QuantiserController _interaction;
		std::function<bool(int, utils::Position2d)> _beginRelativePointer;
		std::function<void(int)> _endRelativePointer;
		std::function<float()> _logicalPixelScale;
		graphics::Camera _camera;
		std::shared_ptr<FxPanel> _fx;
		std::weak_ptr<base::GuiElement> _paintReference;
		std::unique_ptr<VstRackControls> _racks;
		// Host references above and in Scene are released explicitly before Scene member destruction.
		std::unique_ptr<midi::LoopGridEditor> _editor;
	};
}
