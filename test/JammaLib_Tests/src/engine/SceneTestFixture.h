#pragma once

#include <algorithm>
#include <memory>
#include <mutex>

#include "gtest/gtest.h"
#include "../gui/WorkspaceTestAccess.h"
#include "engine/HierarchySelection.h"
#include "engine/Scene.h"
#include "engine/Station.h"
#include "gui/GuiTextBox.h"

namespace test
{
	using actions::TouchAction;
	using actions::TouchMoveAction;
	using engine::GroupCommand;
	using engine::Loop;
	using engine::LoopTake;
	using engine::Scene;
	using engine::SceneParams;
	using engine::Station;
	using utils::Timer;

	inline constexpr unsigned int LeftMouseButtonMask = 1u << 0;
	inline constexpr unsigned int RightMouseButtonMask = 1u << 2;

	class TestScene :
		public Scene
	{
	public:
		TestScene() :
			TestScene(SceneParams{ base::DrawableParams(), base::MoveableParams(),
				base::SizeableParams({ 1400u, 900u }) }, {})
		{
		}

		TestScene(SceneParams params,
			io::UserConfig user) :
			Scene(params, user)
		{
		}

		utils::Position2d CanvasPointForTest(utils::Position2d offset = {}) const
		{
			// Picker-driven tests still need a press outside the actual GUI chrome.
			// The former (1,1) is inside the drawn status bar at these viewports.
			const auto point = utils::Position2d{560, 200} + offset;
			EXPECT_TRUE(utils::Size2d::RectTest(_sizeParams.Size, point));
			EXPECT_FALSE(_workspace->Hud()->CapturesPointer(_workspace->Hud()->GlobalToLocal(point)));
			EXPECT_FALSE(_workspace->SelectionPanel()->RouteHitTest(_workspace->SelectionPanel()->GlobalToLocal(point)));
			EXPECT_FALSE(_workspace->MainPanel()->RouteHitTest(_workspace->MainPanel()->GlobalToLocal(point)));
			return point;
		}

	    bool DesiredMuteForTest(const engine::GroupTargetId& target)
	    { std::scoped_lock lock(_sceneMutex); return _performanceGroups.DesiredMuted(target,_stations); }
	    bool ApplyMuteBoundaryForTest()
	    { _audioEngine->CloseCallbackAdmission(); return _audioEngine->ApplyPendingRigWhileQuiescent(); }

		void AddStationForTest(const std::shared_ptr<Station>& station)
		{
			_AddStation(station);
		}

		void RemoveStationForTest(const std::shared_ptr<Station>& station)
		{
			std::scoped_lock lock(_sceneMutex);
			std::erase(_stations, station);
		}

		bool IsSceneResetForTest() const
		{
			return _isSceneReset.load(std::memory_order_relaxed);
		}

		void PauseJobForTest()
		{
			// These isolated GUI/timing tests need a stable engine view. The derived
			// member releases before Scene destruction, so normal Shutdown keeps a
			// live producer for permanent-close acknowledgement and join.
			_jobPause = std::unique_lock<std::mutex>(_operation.LifecycleMutex());
		}

		void SeedTimingForTest()
		{
			engine::QuantisationTiming timing;
			timing.SeedSamps = 12000u;
			timing.MasterLoopSamps = 48000u;
			timing.SeedCount = 4u;
			timing.Bpm = 120.0f;
			timing.Bpi = 4u;
			_quantisation.ApplyTiming(timing, "B008 test");
		}

		bool HasTimingForTest() const
		{
			return _quantisation.CurrentTempoTiming(48000u).has_value();
		}

		void PumpEmptyLocalContentForTest()
		{
			// The worker was joined; exercise its timing edge without impersonating
			// the permanent trigger gate's original job producer.
			_HandleAudioLocalContentState(false);
		}

		void ObserveTimingAvailabilityForTest(bool available, std::uint64_t epoch)
		{
			ninjam::NinjamSessionTimingStatus status;
			status.IsAvailable = available;
			status.Changed = true;
			status.SessionEpoch = epoch;
			_ApplyNinjamTimingUpdate(_networkService->ObserveSessionStatus(status,
				_quantisation.CurrentTempoTiming(48000u)));
		}

		utils::Position3d CameraPositionForTest() const
		{
			return gui::WorkspaceTestAccess::Camera(*_workspace).ModelPosition();
		}

		graphics::Camera::View CameraViewForTest() const
		{
			return gui::WorkspaceTestAccess::Camera(*_workspace).CurrentView();
		}

		graphics::Camera::Pose CameraPoseForTest() const
		{
			return gui::WorkspaceTestAccess::Camera(*_workspace).CurrentPose();
		}

		float StationInteriorFieldOfViewForTest() const
		{
			return gui::WorkspaceTestAccess::Camera(*_workspace).StationInteriorFieldOfView();
		}

		glm::mat4 CameraProjectionForTest() const
		{
			return gui::WorkspaceTestAccess::Camera(*_workspace).Projection(1.0f, {});
		}

		utils::Position3d CameraFocusAtCursorForTest(utils::Position2d cursorPosition) const
		{
			return gui::WorkspaceTestAccess::Camera(*_workspace).FocusPointAtCursor(cursorPosition,
				_sizeParams.Size.Width,
				_sizeParams.Size.Height,
				{});
		}

		glm::vec2 ProjectWorldPositionForTest(utils::Position3d position) const
		{
			const auto width = static_cast<float>(_sizeParams.Size.Width);
			const auto height = static_cast<float>(_sizeParams.Size.Height);
			const auto aspectRatio = width / height;
			const auto clip = gui::WorkspaceTestAccess::Camera(*_workspace).Projection(aspectRatio, {}) * gui::WorkspaceTestAccess::Camera(*_workspace).ViewMatrix()
				* glm::vec4(position.X, position.Y, position.Z, 1.0f);
			const auto ndc = glm::vec3(clip) / clip.w;
			return { ((ndc.x + 1.0f) * width) / 2.0f, ((ndc.y + 1.0f) * height) / 2.0f };
		}

		ViewMode CameraSelectDepthForTest() const
		{
			return static_cast<ViewMode>(_workspace->PresentationMode());
		}

		void SetCameraSelectDepthForTest(unsigned int value)
		{
			actions::GuiAction action;
			action.ElementType = actions::GuiAction::ACTIONELEMENT_RADIO;
			action.Index = 100u;
			action.Data = actions::GuiAction::GuiInt(static_cast<int>(value));
			OnAction(action);
		}

		void SetSelectionDepthForTest(unsigned int value)
		{
			_workspace->UpdateSelectDepth(value, { _sceneMutex, _stations }, _WorkspaceInputPresentation());
		}

		std::shared_ptr<base::GuiElement> CurrentHoverElementForTest()
		{
			return _ChildFromPath(_workspace->CurrentHover());
		}

		midi::LoopGridEditor& EditorForTest() { return _workspace->Editor(); }
		actions::ActionUndoHistory& UndoForTest() { return _workspace->Undo(); }
		void RefreshEditorForTest() { _workspace->UpdateEditorUi(); }
		void SelectionGroupForTest(GroupCommand command)
		{
			std::scoped_lock lock(_sceneMutex); _ExecuteGroupCommandLocked(true, command, 1u);
		}
		void ReplayExclusiveSelectionForTest(const std::shared_ptr<base::GuiElement>& first,
			const std::shared_ptr<base::GuiElement>& second)
		{
			std::scoped_lock lock(_sceneMutex);
			const std::vector<unsigned char> hover;
			engine::HierarchySelection::EditBatch batch{true, base::DEPTH_LOOPTAKE, {}, 2u, {hover, false, false, false, false, false}};
			std::size_t index = 0u;
			for (const auto& target : {first, second})
			{
				std::vector<unsigned char> path;
				for (const auto segment : target->GlobalId()) path.push_back(static_cast<unsigned char>(segment));
				batch.Changes[index++] = {engine::HierarchySelection::Edit::Select, std::move(path)};
			}
			const auto outcome = engine::HierarchySelection::ApplyLocked(engine::HierarchySelection::BorrowLocked(_stations), batch);
			_workspace->Editor().SelectionCommittedLocked({outcome.NewlySelected.data(), outcome.NewlySelectedCount});
		}
		void PopupForEditorTest() { _workspace->OpenPopup(std::make_shared<gui::GuiPopup>()); _workspace->ClosePopups(); }
		void ReverseStationsForTest()
		{
			std::scoped_lock lock(_sceneMutex); std::reverse(_stations.begin(), _stations.end());
			for (std::size_t index = 0u; index < _stations.size(); ++index) _stations[index]->SetIndex(static_cast<unsigned int>(index));
		}
		bool FindLoopGridEditorCandidateForTest(std::shared_ptr<LoopTake>& take,
			std::shared_ptr<Loop>& audioLoop, std::shared_ptr<midi::MidiLoop>& midiLoop) const
		{
			return _workspace->Editor().FindCandidate(take, audioLoop, midiLoop);
		}

		bool IsCameraTransitioningForTest() const
		{
			return gui::WorkspaceTestAccess::Camera(*_workspace).IsTransitioning();
		}

		void UpdateCameraStationFollowForTest()
		{
			UpdateCamera();
		}

		void TickCameraForTest(unsigned int samps, unsigned int sampleRate)
		{
			gui::WorkspaceTestAccess::Camera(*_workspace).TickBackgroundDrag(static_cast<float>(samps) / static_cast<float>(sampleRate));
		}

		void SettleCameraForTest()
		{
			for (unsigned int tick = 0u; tick < 8u; ++tick)
				TickCameraForTest(2205u, 44100u);
		}

		void SettleLoopGridEditorForTest()
		{
			for (unsigned int tick = 0u; tick < 10u; ++tick)
			{
				gui::WorkspaceTestAccess::Camera(*_workspace).TickBackgroundDrag(0.05f);
				_workspace->Editor().Tick(0.05f);
			}
		}

		bool EditorOwnsPointerForTest() const { return _workspace->Editor().OwnsPointer(); }
		bool SpaceHeldForTest() const { return _workspace->SpaceHeld(); }
		bool CtrlOverlayActiveForTest() const { return gui::WorkspaceTestAccess::QuantisationEditModeActive(*_workspace); }
		float GridAlphaForTest() const { return _quantisation.OverlayAlpha(Timer::GetTime()); }
		void ClearGridForTest() { _quantisation.ClearOverlay(); }
		void FocusTextForTest()
		{
			_textFocusFixture = std::make_shared<gui::GuiTextBox>(gui::GuiTextBoxParams{});
			EXPECT_TRUE(_workspace->RequestFocus(_textFocusFixture));
		}
		std::shared_ptr<gui::GuiTextBox> _textFocusFixture;
		void ClearTextFocusForTest() { _workspace->CommitFocus(); }
		glm::vec3 EditorProbeEyeLocalForTest() const { return _workspace->Editor().ProbeEyeLocal(); }

		bool IsSceneTouchingForTest() const
		{
			return gui::WorkspaceTestAccess::Camera(*_workspace).IsBackgroundDragging();
		}

		bool HasTouchCaptureForTest() const
		{
			return _workspace->HasPointerCapture();
		}

		void OpenPopupForTest(const std::shared_ptr<base::GuiElement>& popup)
		{
			_workspace->OpenPopup(popup);
		}

		void ApplyHoverForTest()
		{
			ApplyDeferredHoverUpdates();
		}
	private:
		std::unique_lock<std::mutex> _jobPause;
	};

	inline TouchAction MakeSceneTouch(TouchAction::TouchState state,
		utils::Position2d pos,
		int index,
		unsigned int mouseButtonsDown)
	{
		TouchAction action;
		action.Touch = TouchAction::TOUCH_MOUSE;
		action.State = state;
		action.Index = index;
		action.Position = pos;
		action.MouseButtonsDown = mouseButtonsDown;
		return action;
	}

	inline TouchMoveAction MakeSceneTouchMove(utils::Position2d pos,
		unsigned int mouseButtonsDown)
	{
		TouchMoveAction action;
		action.Touch = TouchAction::TOUCH_MOUSE;
		action.Position = pos;
		action.MouseButtonsDown = mouseButtonsDown;
		return action;
	}
}
