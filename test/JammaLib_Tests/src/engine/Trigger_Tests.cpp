#include "../gui/WorkspaceTestAccess.h"
#include "../gui/LoopGridEditorTestAccess.h"

#include "gtest/gtest.h"
#include <sstream>
#include <stdexcept>
#include "resources/ResourceLib.h"
#include "midi/MidiEvent.h"
#include "engine/LoopTake.h"
#include "engine/Scene.h"
#include "engine/Station.h"
#include "engine/HierarchySelection.h"
#include "engine/Trigger.h"
#include "gui/GuiButton.h"
#include "gui/GuiTextBox.h"
#include "io/UserConfig.h"
#include "io/Json.h"
#include "io/RigFile.h"

namespace engine
{
    class TriggerSourceLossTestAccess
    {
    public:
		static void SeedHistoricalDelayedBorrowers(Trigger& trigger, base::ActionReceiver* removed,
			base::TriggerPunchTarget* removedTarget, base::TriggerPunchTarget* survivorTarget)
		{
			trigger._loopTakeHistorySize = 1u;
			trigger._loopTakeHistory[0].Receiver = removed;
			trigger._loopTakeHistory[0].Token = 17u;
			trigger._delayedPunchActions[0] = {removedTarget, 64u, true, 17u};
			trigger._delayedPunchActions[1] = {survivorTarget, 64u, true, 18u};
			trigger._delayedPunchActionCount = 2u;
			trigger._pendingDitchDelayedPunchActions[0] = {removedTarget, 64u, true, 17u};
			trigger._pendingDitchDelayedPunchActionCount = 1u;
			trigger._delayedActions[0] = {64u, 0.0, 17u, nullptr};
			trigger._delayedActionCount = 1u;
			trigger._pendingDitchDelayedActions[0] = {64u, 0.0, 17u, nullptr};
			trigger._pendingDitchDelayedActionCount = 1u;
		}
		static bool HasRemovedDelayedBorrowers(const Trigger& trigger)
		{
			return trigger._delayedActionCount != 0u || trigger._pendingDitchDelayedActionCount != 0u ||
				trigger._pendingDitchDelayedPunchActionCount != 0u;
		}
        static std::size_t CaptureSessionCount(const Trigger& trigger)
        {
            return trigger._captureSessionCount;
        }

        static unsigned int SaturateStructuralQueue(Trigger& trigger)
        {
            Trigger::StructuralCommand command;
            command.ActionType = actions::TriggerAction::TRIGGER_PUNCHIN_END;
            command.Sequence = 10000u;
            unsigned int count = 0u;
            while (trigger._structuralCommands.Push(command)) ++count;
            return count;
        }
    };
}

using base::ActionSender;
using base::ActionReceiver;
using engine::Loop;
using engine::GroupCommand;
using engine::LoopTake;
using engine::LoopTakeParams;
using engine::Scene;
using engine::SceneParams;
using engine::Station;
using engine::StationParams;
using engine::Trigger;
using engine::TriggerParams;
using utils::Timer;
using actions::TriggerAction;
using actions::KeyAction;
using actions::TouchAction;
using actions::TouchMoveAction;
using audio::MergeMixBehaviourParams;

const unsigned int ActivateChar = 49;
const unsigned int DitchChar = 50;
const unsigned int LeftMouseButtonMask = 1u << 0;
const unsigned int RightMouseButtonMask = 1u << 2;

Time GetTime()
{
	return std::chrono::steady_clock::now();
}

Time OffsetTime(const Time t, unsigned int ms)
{
	return t + std::chrono::milliseconds(ms);
}

template <typename TriggerPointer>
static void CompleteQueuedStructuralAction(const TriggerPointer& trigger,
	const std::optional<io::UserConfig>& cfg = std::nullopt,
	std::uint64_t revision = 0u)
{
	trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
	trigger->OnTick(GetTime(), 0u, cfg, std::nullopt, revision);
}

template <typename TriggerPointer>
static void TickAndComplete(const TriggerPointer& trigger,
	unsigned int samps = 0u,
	const std::optional<io::UserConfig>& cfg = std::nullopt,
	std::uint64_t revision = 0u)
{
	trigger->OnTick(GetTime(), samps, cfg, std::nullopt, revision);
	CompleteQueuedStructuralAction(trigger, cfg, revision);
}

static void SendMidiEvent(const std::shared_ptr<Trigger>& trigger, const midi::MidiEvent& event, Time t)
{
	base::Action midiAction;
	midiAction.SetActionTime(t);
	const auto eventMicros = std::chrono::duration_cast<std::chrono::microseconds>(
		t.time_since_epoch()).count();
	trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		event, midiAction, eventMicros, "TriggerPad");
	TickAndComplete(trigger);
}

class MockedTriggerReceiver :
	public ActionReceiver
{
public:
	MockedTriggerReceiver() :
		ActionReceiver(),
		_expected(TriggerAction::TRIGGER_REC_START),
		_lastMatched(false),
		_numTimesCalled(0) {}
	MockedTriggerReceiver(TriggerAction::TriggerActionType expected) :
		ActionReceiver(),
		_expected(expected),
		_lastMatched(false),
		_numTimesCalled(0) {}
public:
	virtual actions::ActionResult OnAction(actions::TriggerAction action)
	{
		_numTimesCalled++;
		_lastMatched = action.ActionType == _expected;

		return { _lastMatched, "", "", actions::ACTIONRESULT_DEFAULT, nullptr, std::weak_ptr<base::GuiElement>() };
	};
	void SetExpected(TriggerAction::TriggerActionType expected) { _expected = expected; }
	bool GetLastMatched() const { return _lastMatched; }
	int GetNumTimesCalled() const { return _numTimesCalled; }

private:
	TriggerAction::TriggerActionType _expected;
	bool _lastMatched;
	int _numTimesCalled;
};

class SequenceTriggerReceiver :
	public ActionReceiver
{
public:
	SequenceTriggerReceiver() = default;
	SequenceTriggerReceiver(std::shared_ptr<base::TriggerPunchTarget> sourceTake,
		std::shared_ptr<base::TriggerPunchTarget> targetTake) :
		_sourceTake(std::move(sourceTake)),
		_targetTake(std::move(targetTake)) {}

	virtual actions::ActionResult OnAction(actions::TriggerAction action)
	{
		_actions.push_back(action);

		actions::ActionResult result{
			true,
			"source-loop-take",
			"target-loop-take",
			actions::ACTIONRESULT_DEFAULT,
			nullptr,
			std::weak_ptr<base::GuiElement>()
		};
		if (action.ActionType == TriggerAction::TRIGGER_DITCH)
			result.DitchResult = actions::DitchDisposition::Removed;
		if (action.ActionType == TriggerAction::TRIGGER_REC_START ||
			action.ActionType == TriggerAction::TRIGGER_OVERDUB_START)
		{
			result.TriggerSourceTake = _sourceTake;
			result.TriggerTargetTake = _targetTake;
		}
		return result;
	}

	const std::vector<TriggerAction>& Actions() const
	{
		return _actions;
	}

private:
	std::vector<TriggerAction> _actions;
	std::shared_ptr<base::TriggerPunchTarget> _sourceTake;
	std::shared_ptr<base::TriggerPunchTarget> _targetTake;
};

class TestTriggerPunchTarget : public base::TriggerPunchTarget
{
public:
	void SetTriggerSourceMutedAudio(bool muted) noexcept override
	{
		if (muted) ++MuteCount;
		else ++UnmuteCount;
	}
	void TriggerPunchInAudio() noexcept override { ++PunchInCount; }
	void TriggerPunchOutAudio() noexcept override { ++PunchOutCount; }

	unsigned int MuteCount = 0u;
	unsigned int UnmuteCount = 0u;
	unsigned int PunchInCount = 0u;
	unsigned int PunchOutCount = 0u;
};

class BounceLevelSink : public base::MultiAudioSink
{
public:
	void OnBlockWriteChannel(unsigned int, const base::AudioWriteRequest& request, int) override
	{
		LastBounceLevel = request.fadeNew;
	}

	float LastBounceLevel = -1.0f;
};

class RoutingHistoryReceiver : public ActionReceiver
{
public:
	explicit RoutingHistoryReceiver(std::string name) : _name(std::move(name)) {}

	actions::ActionResult OnAction(actions::TriggerAction action) override
	{
		_actions.push_back(action);
		const auto id = action.ActionType == TriggerAction::TRIGGER_REC_START ?
			_name + "-" + std::to_string(++_nextTake) : std::string();
		actions::ActionResult result{ true, "", id, actions::ACTIONRESULT_DEFAULT, nullptr,
			std::weak_ptr<base::GuiElement>() };
		if (action.ActionType == TriggerAction::TRIGGER_DITCH)
			result.DitchResult = actions::DitchDisposition::Removed;
		return result;
	}

	const std::vector<TriggerAction>& Actions() const noexcept { return _actions; }

private:
	std::string _name;
	unsigned int _nextTake = 0u;
	std::vector<TriggerAction> _actions;
};

class ConfigurableTriggerReceiver :
	public ActionReceiver
{
public:
	explicit ConfigurableTriggerReceiver(bool eat = true,
		actions::DitchDisposition ditchResult = actions::DitchDisposition::Removed) :
		_eat(eat),
		_ditchResult(ditchResult)
	{
	}

	virtual actions::ActionResult OnAction(actions::TriggerAction action)
	{
		_actions.push_back(action);
		actions::ActionResult result{
			_eat,
			"source-loop-take",
			"target-loop-take",
			actions::ACTIONRESULT_DEFAULT,
			nullptr,
			std::weak_ptr<base::GuiElement>()
		};
		if (_eat && action.ActionType == TriggerAction::TRIGGER_DITCH)
			result.DitchResult = _ditchResult;
		return result;
	}

	const std::vector<TriggerAction>& Actions() const
	{
		return _actions;
	}

private:
	bool _eat;
	actions::DitchDisposition _ditchResult;
	std::vector<TriggerAction> _actions;
};

class TriggerTestTake :
	public LoopTake
{
public:
	TriggerTestTake(LoopTakeParams params,
		audio::AudioMixerParams mixerParams) :
		LoopTake(params, mixerParams)
	{
	}

	std::size_t MidiLoopEventCount(std::size_t index = 0u) const
	{
		if (index >= _midiLoops.size() || !_midiLoops[index])
			return 0u;

		return _midiLoops[index]->EventCount();
	}
};

class TestScene :
	public Scene
{
public:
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

TouchAction MakeSceneTouch(TouchAction::TouchState state,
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

TouchAction MakeSceneWheel(int value, utils::Position2d pos = { 700, 450 })
{
	TouchAction action;
	action.Touch = TouchAction::TOUCH_MOUSE;
	action.State = TouchAction::TOUCH_DOWN;
	action.Index = 4;
	action.Value = value;
	action.Position = pos;
	return action;
}

TouchMoveAction MakeSceneTouchMove(utils::Position2d pos,
	unsigned int mouseButtonsDown)
{
	TouchMoveAction action;
	action.Touch = TouchAction::TOUCH_MOUSE;
	action.Position = pos;
	action.MouseButtonsDown = mouseButtonsDown;
	return action;
}

gui::GuiButtonParams MakeSceneButtonParams(utils::Position2d position,
	utils::Size2d size)
{
	gui::GuiButtonParams params;
	params.Position = position;
	params.Size = size;
	params.MinSize = size;
	return params;
}

std::shared_ptr<Station> MakeTestStation(const std::string& name = "station")
{
	StationParams params;
	params.Name = name;
	params.Size = { 100, 100 };
	MergeMixBehaviourParams merge;
	auto mixerParams = Station::GetMixerParams(params.Size, merge);
	return std::make_shared<Station>(params, mixerParams);
}

std::shared_ptr<TriggerTestTake> MakeTestLoopTake(const std::string& id = "take-0")
{
	LoopTakeParams params;
	params.Id = id;
	params.Size = { 100, 100 };
	MergeMixBehaviourParams merge;
	auto mixerParams = LoopTake::GetMixerParams(params.Size, merge);
	return std::make_shared<TriggerTestTake>(params, mixerParams);
}

std::unique_ptr<Trigger> MakeDefaultTrigger(std::shared_ptr<ActionReceiver> receiver,
	unsigned int debounceMs)
{
	auto activateBind = engine::DualBinding();
	activateBind.SetDown(engine::TriggerBinding(engine::TRIGGER_KEY, ActivateChar, 1), true);

	auto ditchBind = engine::DualBinding();
	ditchBind.SetRelease(engine::TriggerBinding(engine::TRIGGER_KEY, DitchChar, 0), true);

	TriggerParams trigParams;
	trigParams.Activate = { activateBind };
	TriggerParams ditchParams;
	trigParams.Ditch = { ditchBind };
	trigParams.DebounceMs = debounceMs;
	auto trigger = std::make_unique<Trigger>(trigParams);
	trigger->SetReceiver(receiver);

	return std::move(trigger);
}

std::shared_ptr<Trigger> MakeSharedDefaultTrigger(unsigned int debounceMs = 0u)
{
	auto activateBind = engine::DualBinding();
	activateBind.SetDown(engine::TriggerBinding(engine::TRIGGER_KEY, ActivateChar, 1), true);

	auto ditchBind = engine::DualBinding();
	ditchBind.SetRelease(engine::TriggerBinding(engine::TRIGGER_KEY, DitchChar, 0), true);

	TriggerParams trigParams;
	trigParams.Activate = { activateBind };
	trigParams.Ditch = { ditchBind };
	trigParams.DebounceMs = debounceMs;
	return std::make_shared<Trigger>(trigParams);
}

static io::RigFile::Trigger MakeMidiRigTrigger(const std::string& name,
	unsigned int activateState = 1u,
	io::RigFile::MidiTriggerEvent ditchKind = io::RigFile::CC,
	unsigned int ditchCode = 64u,
	unsigned int ditchState = 1u)
{
	io::RigFile::Trigger definition;
	definition.Id = "test-trigger";
	definition.Name = name;
	definition.ControlBindings.Activate.push_back({
		io::RigFile::BindingSource::Midi, "TriggerPad",
		{60u, activateState, io::RigFile::NOTE, 0u},
		{60u, 1u - activateState, io::RigFile::NOTE, 0u}
	});
	definition.ControlBindings.Ditch.push_back({
		io::RigFile::BindingSource::Midi, "TriggerPad",
		{ditchCode, ditchState, ditchKind, 0u},
		{ditchCode, 1u - ditchState, ditchKind, 0u}
	});
	return definition;
}

std::shared_ptr<Trigger> MakeTriggerFromRigDefinition(const io::RigFile::Trigger& definition,
	unsigned int debounceMs = 0u)
{
	TriggerParams trigParams;
	trigParams.DebounceMs = debounceMs;
	auto trigger = Trigger::FromFile(trigParams, definition);
	EXPECT_TRUE(trigger.has_value());
	return trigger.has_value() ? trigger.value() : nullptr;
}

TEST(Trigger, DitchesLoop) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	auto action = KeyAction();;
	actions::ActionResult actionRes;

	receiver->SetExpected(TriggerAction::TRIGGER_REC_START);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());

	receiver->SetExpected(TriggerAction::TRIGGER_DITCH);
	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
}

TEST(Trigger, ExternalControlActionsDriveTheExistingStateMachine) {
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	base::Action action;
	ASSERT_TRUE(trigger->CanEditRouting());

	auto activateDown = trigger->QueueExternalControlAction(true, true, action);
	ASSERT_TRUE(activateDown.IsEaten);
	ASSERT_FALSE(trigger->CanEditRouting());
	ASSERT_EQ(actions::ACTIONRESULT_DEFAULT, activateDown.ResultType);
	ASSERT_TRUE(receiver->Actions().empty());
	TickAndComplete(trigger);
	ASSERT_EQ(TriggerAction::TRIGGER_REC_START, receiver->Actions()[0].ActionType);
	ASSERT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
	ASSERT_TRUE(trigger->IsActivateInputDown());
	ASSERT_TRUE(trigger->QueueExternalControlAction(true, false, action).IsEaten);
	TickAndComplete(trigger);
	ASSERT_FALSE(trigger->IsActivateInputDown());

	auto ditchDown = trigger->QueueExternalControlAction(false, true, action);
	ASSERT_TRUE(ditchDown.IsEaten);
	TickAndComplete(trigger);
	ASSERT_TRUE(trigger->IsDitchDown());
	ASSERT_TRUE(trigger->IsDitchInputDown());

	auto ditchUp = trigger->QueueExternalControlAction(false, false, action);
	ASSERT_TRUE(ditchUp.IsEaten);
	ASSERT_EQ(actions::ACTIONRESULT_DEFAULT, ditchUp.ResultType);
	TickAndComplete(trigger);
	ASSERT_EQ(TriggerAction::TRIGGER_DITCH, receiver->Actions()[1].ActionType);
	ASSERT_EQ(TriggerAction::TRIGGER_DITCH_UNMUTE, receiver->Actions()[2].ActionType);
	ASSERT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
	ASSERT_FALSE(trigger->IsActivateInputDown());
	ASSERT_FALSE(trigger->IsDitchInputDown());
	ASSERT_FALSE(trigger->IsDitchDown());
	ASSERT_TRUE(trigger->CanEditRouting());
}

TEST(Trigger, CaptureEditsAndStationMovesKeepDitchHistoryInRecordingOrder)
{
	auto firstStation = std::make_shared<RoutingHistoryReceiver>("first");
	auto secondStation = std::make_shared<RoutingHistoryReceiver>("second");
	auto trigger = MakeDefaultTrigger(firstStation, 0);
	base::Action action;

	auto applyRoute = [&](std::shared_ptr<base::ActionReceiver> receiver,
		std::vector<unsigned int> channels)
	{
		std::vector<std::string> midiDevices;
		auto mixer = std::make_shared<audio::AudioMixer>(Trigger::GetOverdubMixerParams(channels));
		auto writer = Trigger::CreateBounceWriter(mixer);
		trigger->ApplyCaptureRouting(receiver, channels, midiDevices, mixer, writer);
	};
	auto press = [&](bool activate, bool down)
	{
		ASSERT_TRUE(trigger->QueueExternalControlAction(activate, down, action).IsEaten);
		TickAndComplete(trigger);
	};
	auto record = [&]()
	{
		press(true, true);
		press(true, false);
		trigger->OnTick(GetTime(), 64u, std::nullopt, std::nullopt);
		press(true, true);
		press(true, false);
	};
	auto ditch = [&]() { press(false, true); press(false, false); };

	applyRoute(firstStation, { 0u });
	record();
	applyRoute(firstStation, { 0u, 1u });
	record();
	applyRoute(secondStation, { 0u, 1u });
	record();

	ASSERT_EQ(4u, firstStation->Actions().size());
	EXPECT_EQ((std::vector<unsigned int>{ 0u }), firstStation->Actions()[0].InputChannels);
	EXPECT_EQ((std::vector<unsigned int>{ 0u, 1u }), firstStation->Actions()[2].InputChannels);
	ASSERT_EQ(2u, secondStation->Actions().size());
	EXPECT_EQ((std::vector<unsigned int>{ 0u, 1u }), secondStation->Actions()[0].InputChannels);

	ditch();
	ASSERT_EQ(4u, secondStation->Actions().size());
	EXPECT_EQ("second-1", secondStation->Actions()[2].TargetId);
	ditch();
	ASSERT_EQ(6u, firstStation->Actions().size());
	EXPECT_EQ("first-2", firstStation->Actions()[4].TargetId);
	ditch();
	ASSERT_EQ(8u, firstStation->Actions().size());
	EXPECT_EQ("first-1", firstStation->Actions()[6].TargetId);
	EXPECT_TRUE(trigger->GetTakes().empty());
}

TEST(Trigger, RejectedStartDoesNotEndAnOlderHistoryEntry)
{
	auto acceptedReceiver = std::make_shared<ConfigurableTriggerReceiver>(true);
	auto rejectedReceiver = std::make_shared<ConfigurableTriggerReceiver>(false);
	auto trigger = MakeDefaultTrigger(acceptedReceiver, 0u);
	base::Action action;
	auto press = [&](bool down)
	{
		ASSERT_TRUE(trigger->QueueExternalControlAction(true, down, action).IsEaten);
		TickAndComplete(trigger, down ? 64u : 0u);
	};
	press(true); press(false); press(true); press(false);
	ASSERT_EQ(1u, trigger->GetTakes().size());
	ASSERT_EQ(2u, acceptedReceiver->Actions().size());

	std::shared_ptr<base::ActionReceiver> route = rejectedReceiver;
	std::vector<unsigned int> channels{ 0u };
	std::vector<std::string> midiDevices;
	auto mixer = std::make_shared<audio::AudioMixer>(Trigger::GetOverdubMixerParams(channels));
	auto writer = Trigger::CreateBounceWriter(mixer);
	trigger->ApplyCaptureRouting(route, channels, midiDevices, mixer, writer);
	press(true); press(false); press(true); press(false);

	EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
	EXPECT_EQ(1u, trigger->GetTakes().size());
	EXPECT_EQ(2u, acceptedReceiver->Actions().size());
	ASSERT_EQ(2u, rejectedReceiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, rejectedReceiver->Actions()[0].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, rejectedReceiver->Actions()[1].ActionType);
}

TEST(Trigger, DitchPopsOnlyRemovedOrAlreadyAbsentHistory)
{
	for (const auto disposition : { actions::DitchDisposition::Removed,
		actions::DitchDisposition::AlreadyAbsent,
		actions::DitchDisposition::Failed })
	{
		auto receiver = std::make_shared<ConfigurableTriggerReceiver>(true, disposition);
		auto trigger = MakeDefaultTrigger(receiver, 0u);
		base::Action action;
		auto press = [&](bool activate, bool down)
		{
			ASSERT_TRUE(trigger->QueueExternalControlAction(activate, down, action).IsEaten);
			TickAndComplete(trigger, down ? 64u : 0u);
		};
		press(true, true); press(true, false); press(true, true); press(true, false);
		ASSERT_EQ(1u, trigger->GetTakes().size());
		press(false, true); press(false, false);
		if (disposition == actions::DitchDisposition::Failed)
			EXPECT_EQ(1u, trigger->GetTakes().size());
		else
			EXPECT_TRUE(trigger->GetTakes().empty());
	}
}

TEST(Trigger, OrphanedRestoredHistorySettlesAndReclaimsSession)
{
    auto trigger = MakeSharedDefaultTrigger();
    trigger->RestoreTakes({ { engine::TriggerTake::SOURCE_ADC, "missing-source", "missing-target" } },
        { { nullptr, nullptr } });
    ASSERT_TRUE(trigger->HasPendingSourceLoss());
    ASSERT_EQ(1u, engine::TriggerSourceLossTestAccess::CaptureSessionCount(*trigger));
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger);
    EXPECT_FALSE(trigger->HasPendingSourceLoss());
    EXPECT_TRUE(trigger->GetTakes().empty());
    EXPECT_EQ(0u, engine::TriggerSourceLossTestAccess::CaptureSessionCount(*trigger));
    TickAndComplete(trigger);
    EXPECT_FALSE(trigger->HasPendingSourceLoss());
    EXPECT_TRUE(trigger->GetTakes().empty());
}

TEST(Trigger, RestoredHistoryDitchesItsMostRecentTake) {
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	auto trigger = MakeSharedDefaultTrigger();
	trigger->SetReceiver(receiver);
	trigger->RestoreTakes({
		{ engine::TriggerTake::SOURCE_ADC, "source-take", "older-take", receiver },
		{ engine::TriggerTake::SOURCE_LOOPTAKE, "older-take", "latest-take", receiver }
	});

	base::Action action;
	ASSERT_TRUE(trigger->QueueExternalControlAction(false, true, action).IsEaten);
	TickAndComplete(trigger);
	ASSERT_TRUE(trigger->QueueExternalControlAction(false, false, action).IsEaten);
	TickAndComplete(trigger);

	ASSERT_EQ(2u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH, receiver->Actions()[0].ActionType);
	EXPECT_EQ("latest-take", receiver->Actions()[0].TargetId);
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH_UNMUTE, receiver->Actions()[1].ActionType);
	EXPECT_EQ("older-take", receiver->Actions()[1].TargetId);
	ASSERT_EQ(1u, trigger->GetTakes().size());
	EXPECT_EQ("older-take", trigger->GetTakes()[0].TargetTakeId);
}

TEST(Trigger, RestoredHistoryDitchesOriginalStationAfterCaptureTargetChanges)
{
	auto original = std::make_shared<SequenceTriggerReceiver>();
	auto replacement = std::make_shared<SequenceTriggerReceiver>();
	auto trigger = MakeSharedDefaultTrigger();
	trigger->RestoreTakes({
		{engine::TriggerTake::SOURCE_ADC, "recorded-source", "recorded-target", original}
	});
	trigger->SetReceiver(replacement);
	base::Action action;
	ASSERT_TRUE(trigger->QueueExternalControlAction(false, true, action).IsEaten);
	TickAndComplete(trigger);
	ASSERT_TRUE(trigger->QueueExternalControlAction(false, false, action).IsEaten);
	TickAndComplete(trigger);
	ASSERT_EQ(2u, original->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH, original->Actions()[0].ActionType);
	EXPECT_EQ("recorded-target", original->Actions()[0].TargetId);
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH_UNMUTE, original->Actions()[1].ActionType);
	EXPECT_EQ("recorded-source", original->Actions()[1].TargetId);
	EXPECT_TRUE(replacement->Actions().empty());
	EXPECT_TRUE(trigger->GetTakes().empty());
}

TEST(Trigger, ResetClearsPublishedDitchState) {
	auto trigger = MakeSharedDefaultTrigger();
	base::Action action;

	ASSERT_TRUE(trigger->QueueExternalControlAction(false, true, action).IsEaten);
	trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt);
	ASSERT_TRUE(trigger->IsDitchDown());

	trigger->Reset();

	ASSERT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
	ASSERT_FALSE(trigger->IsActivateInputDown());
	ASSERT_FALSE(trigger->IsDitchInputDown());
	ASSERT_FALSE(trigger->IsDitchDown());
}

TEST(Trigger, RecordsTwoLoops) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	auto action = KeyAction();
	actions::ActionResult actionRes;

	receiver->SetExpected(TriggerAction::TRIGGER_REC_START);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	receiver->SetExpected(TriggerAction::TRIGGER_REC_END);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
	ASSERT_EQ(2, receiver->GetNumTimesCalled());

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(2, receiver->GetNumTimesCalled());
}

TEST(Trigger, SerialBindingFromRigOnlyMatchesSerialSource) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	engine::TriggerParams trigParams;
	auto rigTrigger = io::RigFile::Trigger();
	rigTrigger.Name = "serial";
	rigTrigger.Id = "serial-trigger";
	rigTrigger.ControlBindings.Activate.push_back({
		io::RigFile::BindingSource::Serial, "pedal-a",
		{0u, 1u}, {0u, 0u}
	});
	rigTrigger.ControlBindings.Ditch.push_back({
		io::RigFile::BindingSource::Serial, "pedal-a",
		{1u, 1u}, {1u, 0u}
	});

	auto triggerOpt = Trigger::FromFile(trigParams, rigTrigger);
	ASSERT_TRUE(triggerOpt.has_value());
	auto trigger = triggerOpt.value();
	trigger->SetReceiver(receiver);

	base::Action action;
	action.SetActionTime(GetTime());

	receiver->SetExpected(TriggerAction::TRIGGER_REC_START);
	auto keyboardRes = trigger->OnEvent(engine::TRIGGER_KEY, 0u, 1u, action);
	EXPECT_FALSE(keyboardRes.IsEaten);
	EXPECT_EQ(0, receiver->GetNumTimesCalled());

	auto wrongDeviceRes = trigger->OnEvent(engine::TRIGGER_SERIAL, 0u, 1u, action, "pedal-b");
	EXPECT_FALSE(wrongDeviceRes.IsEaten);
	EXPECT_EQ(0, receiver->GetNumTimesCalled());

	auto serialRes = trigger->OnEvent(engine::TRIGGER_SERIAL, 0u, 1u, action, "pedal-a");
	EXPECT_TRUE(serialRes.IsEaten);
	EXPECT_TRUE(receiver->GetLastMatched());
	EXPECT_EQ(1, receiver->GetNumTimesCalled());
	EXPECT_EQ(actions::ACTIONRESULT_ACTIVATE, serialRes.ResultType);
}

TEST(Trigger, IndependentReleaseEventKeepsItsConfiguredPressPair)
{
	io::RigFile::Trigger definition;
	definition.Id = "paired-key"; definition.Name = "paired-key";
	definition.ControlBindings.Activate.push_back({io::RigFile::BindingSource::Keyboard, "keyboard",
		{70u, 1u}, {71u, 0u}});
	TriggerParams params; params.DebounceMs = 0u;
	const auto created = Trigger::FromFile(params, definition);
	ASSERT_TRUE(created);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	const auto trigger = *created; trigger->SetReceiver(receiver);
	base::Action action;
	EXPECT_TRUE(trigger->OnEvent(engine::TRIGGER_KEY, 70u, 1u, action).IsEaten);
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_TRUE(trigger->IsActivateInputDown());
	EXPECT_FALSE(trigger->OnEvent(engine::TRIGGER_KEY, 70u, 0u, action).IsEaten);
	EXPECT_TRUE(trigger->IsActivateInputDown());
	EXPECT_FALSE(trigger->OnEvent(engine::TRIGGER_KEY, 70u, 1u, action).IsEaten);
	EXPECT_EQ(1u, receiver->Actions().size());
	EXPECT_TRUE(trigger->OnEvent(engine::TRIGGER_KEY, 71u, 0u, action).IsEaten);
	EXPECT_FALSE(trigger->IsActivateInputDown());
	EXPECT_TRUE(trigger->OnEvent(engine::TRIGGER_KEY, 70u, 1u, action).IsEaten);
	ASSERT_EQ(2u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, receiver->Actions()[0].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_REC_END, receiver->Actions()[1].ActionType);
}

TEST(Trigger, NoReleaseSkipsAction) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	auto action = KeyAction();
	actions::ActionResult actionRes;

	receiver->SetExpected(TriggerAction::TRIGGER_REC_START);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
	ASSERT_EQ(1, receiver->GetNumTimesCalled());
}

TEST(Trigger, OverDubReleasingActivateFirst) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	auto action = KeyAction();
	actions::ActionResult actionRes;

	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(0, receiver->GetNumTimesCalled());

	receiver->SetExpected(TriggerAction::TRIGGER_OVERDUB_START);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	receiver->SetExpected(TriggerAction::TRIGGER_PUNCHIN_START);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
	ASSERT_EQ(2, receiver->GetNumTimesCalled());

	receiver->SetExpected(TriggerAction::TRIGGER_PUNCHIN_END);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
	ASSERT_EQ(3, receiver->GetNumTimesCalled());

	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(3, receiver->GetNumTimesCalled());

	receiver->SetExpected(TriggerAction::TRIGGER_OVERDUB_END);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
	ASSERT_EQ(4, receiver->GetNumTimesCalled());

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(4, receiver->GetNumTimesCalled());

	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(4, receiver->GetNumTimesCalled());
}

TEST(Trigger, OverDubReleasingDitchFirst) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	auto action = KeyAction();
	actions::ActionResult actionRes;

	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(0, receiver->GetNumTimesCalled());

	receiver->SetExpected(TriggerAction::TRIGGER_OVERDUB_START);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	receiver->SetExpected(TriggerAction::TRIGGER_OVERDUB_END);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
	ASSERT_EQ(2, receiver->GetNumTimesCalled());

	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(2, receiver->GetNumTimesCalled());

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(2, receiver->GetNumTimesCalled());
}

TEST(Trigger, OverDubNotReleasingActivateBeforeDub) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	auto action = KeyAction();
	actions::ActionResult actionRes;

	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(0, receiver->GetNumTimesCalled());

	receiver->SetExpected(TriggerAction::TRIGGER_OVERDUB_START);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	receiver->SetExpected(TriggerAction::TRIGGER_OVERDUB_END);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
	ASSERT_EQ(2, receiver->GetNumTimesCalled());

	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_UP;
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(2, receiver->GetNumTimesCalled());
}


TEST(Trigger, DebounceSimpleTest) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	auto debounceMs = 100;
	auto trigger = MakeDefaultTrigger(receiver, debounceMs);
	auto action = KeyAction();
	actions::ActionResult actionRes;
	auto curTime = GetTime();

	receiver->SetExpected(TriggerAction::TRIGGER_REC_START);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	action.SetActionTime(curTime);
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	curTime = OffsetTime(curTime, debounceMs/2);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	action.SetActionTime(curTime);
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	curTime = OffsetTime(curTime, debounceMs/2);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	action.SetActionTime(curTime);
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	curTime = OffsetTime(curTime, debounceMs/2);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	action.SetActionTime(curTime);
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(1, receiver->GetNumTimesCalled());

	curTime = OffsetTime(curTime, debounceMs*2);
	receiver->SetExpected(TriggerAction::TRIGGER_REC_END);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	action.SetActionTime(curTime);
	actionRes = trigger->OnAction(action);
	ASSERT_TRUE(receiver->GetLastMatched());
	ASSERT_EQ(2, receiver->GetNumTimesCalled());

	curTime = OffsetTime(curTime, debounceMs/2);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	action.SetActionTime(curTime);
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(2, receiver->GetNumTimesCalled());

	curTime = OffsetTime(curTime, debounceMs/2);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	action.SetActionTime(curTime);
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(2, receiver->GetNumTimesCalled());

	curTime = OffsetTime(curTime, debounceMs/2);
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	action.SetActionTime(curTime);
	actionRes = trigger->OnAction(action);
	ASSERT_EQ(2, receiver->GetNumTimesCalled());
}

TEST(Trigger, BounceWriterFollowsDelayedPunchMixerChanges) {
	auto receiver = std::make_shared<SequenceTriggerReceiver>(
		std::make_shared<TestTriggerPunchTarget>(),
		std::make_shared<TestTriggerPunchTarget>());
	auto trigger = MakeDefaultTrigger(receiver, 0);
	io::UserConfig cfg;
	cfg.Audio = { "", 48000, 256, 256, 0, 2, 2, 2 };
	cfg.Loop = { 0 };
	cfg.Trigger = { 64, 0 };
	auto action = KeyAction();
	action.SetUserConfig(cfg);
	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);
	action.KeyChar = ActivateChar;
	trigger->OnAction(action);

	ASSERT_FALSE(receiver->Actions().empty());
	auto writer = receiver->Actions().front().OverdubWriter;
	ASSERT_NE(nullptr, writer);
	auto sink = std::make_shared<BounceLevelSink>();
	float samples[64]{};
	writer->WriteBlock(sink, samples, 64u, 0u);
	EXPECT_FLOAT_EQ(1.0f, sink->LastBounceLevel);

	action.KeyActionType = KeyAction::KEY_UP;
	trigger->OnAction(action);
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);
	ASSERT_GE(receiver->Actions().size(), 2u);
	EXPECT_EQ(TriggerAction::TRIGGER_PUNCHIN_START, receiver->Actions()[1].ActionType);
	EXPECT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
	const auto punchDelay = cfg.TriggerLoopAlignmentSamps();
	trigger->OnTick(GetTime(), punchDelay - 1u, cfg, std::nullopt);
	writer->WriteBlock(sink, samples, 64u, 0u);
	EXPECT_FLOAT_EQ(1.0f, sink->LastBounceLevel);
	trigger->OnTick(GetTime(), 1u, cfg, std::nullopt);
	for (int i = 0; i < 200; ++i)
	{
		writer->BeginCaptureBlock(64u);
		writer->WriteBlock(sink, samples, 64u, 0u);
		writer->EndCaptureBlock(64u);
	}
	EXPECT_LT(sink->LastBounceLevel, 0.1f);

	action.KeyActionType = KeyAction::KEY_UP;
	trigger->OnAction(action);
	ASSERT_GE(receiver->Actions().size(), 3u);
	EXPECT_EQ(TriggerAction::TRIGGER_PUNCHIN_END, receiver->Actions()[2].ActionType);
	trigger->OnTick(GetTime(), punchDelay, cfg, std::nullopt);
	for (int i = 0; i < 200; ++i)
	{
		writer->BeginCaptureBlock(64u);
		writer->WriteBlock(sink, samples, 64u, 0u);
		writer->EndCaptureBlock(64u);
	}
	EXPECT_GT(sink->LastBounceLevel, 0.9f);
}

TEST(Trigger, EndOverdubPreservesDelayedPunchActions) {
	auto sourceTake = std::make_shared<TestTriggerPunchTarget>();
	auto targetTake = std::make_shared<TestTriggerPunchTarget>();
	auto receiver = std::make_shared<SequenceTriggerReceiver>(sourceTake, targetTake);
	auto trigger = MakeDefaultTrigger(receiver, 0);

	io::UserConfig cfg;
	cfg.Audio = {
		"",
		48000,
		256,
		1000000,
		0,
		2,
		2,
		2
	};
	cfg.Loop = { 0 };
	cfg.Trigger = { 64, 0 };

	auto action = KeyAction();
	action.SetUserConfig(cfg);

	// Start overdub (ditch down + activate down).
	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);

	// Punch in and out: source mute/unmute happens immediately, target-state changes are delayed.
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	trigger->OnAction(action);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	trigger->OnAction(action);

	// End overdub (Ditch down + Activate down simultaneously ends overdub).
	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);

	auto actionsBeforeTick = receiver->Actions();
	ASSERT_EQ(4u, actionsBeforeTick.size());
	EXPECT_EQ(TriggerAction::TRIGGER_OVERDUB_START, actionsBeforeTick[0].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_PUNCHIN_START, actionsBeforeTick[1].ActionType);
	EXPECT_FALSE(actionsBeforeTick[1].ApplyToTargetTake);
	EXPECT_FALSE(actionsBeforeTick[1].ApplyToSourceTake);
	EXPECT_EQ(TriggerAction::TRIGGER_PUNCHIN_END, actionsBeforeTick[2].ActionType);
	EXPECT_FALSE(actionsBeforeTick[2].ApplyToTargetTake);
	EXPECT_FALSE(actionsBeforeTick[2].ApplyToSourceTake);
	EXPECT_EQ(TriggerAction::TRIGGER_OVERDUB_END, actionsBeforeTick[3].ActionType);
	EXPECT_EQ(1u, sourceTake->MuteCount);
	EXPECT_EQ(1u, sourceTake->UnmuteCount);
	EXPECT_EQ(0u, targetTake->PunchInCount);
	EXPECT_EQ(0u, targetTake->PunchOutCount);

	// Flush delayed audio work; it remains valid after the job-side overdub end.
	trigger->OnTick(GetTime(), cfg.TriggerLoopAlignmentSamps(), cfg, std::nullopt);
	trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);

	auto actionsAfterTick = receiver->Actions();
	ASSERT_EQ(4u, actionsAfterTick.size());
	EXPECT_EQ(1u, targetTake->PunchInCount);
	EXPECT_EQ(1u, targetTake->PunchOutCount);
}

TEST(Trigger, MixedAudioMidiPunchDelaysAudioTargetButNotMidiTarget) {
	auto sourceTake = std::make_shared<TestTriggerPunchTarget>();
	auto targetTake = std::make_shared<TestTriggerPunchTarget>();
	auto receiver = std::make_shared<SequenceTriggerReceiver>(sourceTake, targetTake);
	auto trigger = MakeDefaultTrigger(receiver, 0);
	trigger->AddInputChannel(0u);
	trigger->AddMidiInputDevice("Keys");

	io::UserConfig cfg;
	cfg.Audio = {
		"",
		48000,
		256,
		1000000,
		0,
		2,
		2,
		2
	};
	cfg.Loop = { 0 };
	cfg.Trigger = { 64, 0 };

	auto action = KeyAction();
	action.SetUserConfig(cfg);

	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	trigger->OnAction(action);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	trigger->OnAction(action);

	auto actionsBeforeTick = receiver->Actions();
	ASSERT_EQ(3u, actionsBeforeTick.size());
	EXPECT_EQ(TriggerAction::TRIGGER_OVERDUB_START, actionsBeforeTick[0].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_PUNCHIN_START, actionsBeforeTick[1].ActionType);
	EXPECT_TRUE(actionsBeforeTick[1].ApplyToTargetTake);
	EXPECT_FALSE(actionsBeforeTick[1].ApplyToSourceTake);
	EXPECT_FALSE(actionsBeforeTick[1].ApplyToTargetAudio);
	EXPECT_TRUE(actionsBeforeTick[1].ApplyToTargetMidi);
	EXPECT_EQ(TriggerAction::TRIGGER_PUNCHIN_END, actionsBeforeTick[2].ActionType);
	EXPECT_TRUE(actionsBeforeTick[2].ApplyToTargetTake);
	EXPECT_FALSE(actionsBeforeTick[2].ApplyToSourceTake);
	EXPECT_FALSE(actionsBeforeTick[2].ApplyToTargetAudio);
	EXPECT_TRUE(actionsBeforeTick[2].ApplyToTargetMidi);
	EXPECT_EQ(1u, sourceTake->MuteCount);
	EXPECT_EQ(1u, sourceTake->UnmuteCount);
	EXPECT_EQ(0u, targetTake->PunchInCount);
	EXPECT_EQ(0u, targetTake->PunchOutCount);

	trigger->OnTick(GetTime(), cfg.TriggerLoopAlignmentSamps(), cfg, std::nullopt);
	trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);

	auto actionsAfterTick = receiver->Actions();
	ASSERT_EQ(3u, actionsAfterTick.size());
	EXPECT_EQ(1u, targetTake->PunchInCount);
	EXPECT_EQ(1u, targetTake->PunchOutCount);
}

TEST(Trigger, MidiBindingsDriveRecordAndDitchActions) {
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	auto trigStruct = MakeMidiRigTrigger("TrigMidi");

	TriggerParams trigParams;
	trigParams.DebounceMs = 0u;
	auto trigger = Trigger::FromFile(trigParams, trigStruct);
	ASSERT_TRUE(trigger.has_value());
	trigger.value()->SetReceiver(receiver);

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, receiver->Actions()[0].ActionType);

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOff(0u, 0u, 60u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());

	midi::MidiEvent ccDown{ 0u, 0xB0u, 64u, 127u, 0u };
	midi::MidiEvent ccUp{ 0u, 0xB0u, 64u, 0u, 0u };
	SendMidiEvent(trigger.value(), ccDown, GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());

	SendMidiEvent(trigger.value(), ccUp, GetTime());
	ASSERT_EQ(3u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH, receiver->Actions()[1].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH_UNMUTE, receiver->Actions()[2].ActionType);
}

TEST(Trigger, QueuedMidiDebounceUsesDriverEventTimeInsteadOfPumpActionTime)
{
	auto trigger = MakeTriggerFromRigDefinition(MakeMidiRigTrigger("TimedMidi"), 20u);
	ASSERT_NE(nullptr, trigger);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	trigger->SetReceiver(receiver);

	const auto start = GetTime();
	const auto eventMicros = std::chrono::duration_cast<std::chrono::microseconds>(
		start.time_since_epoch()).count();
	base::Action action;
	action.SetActionTime(start);
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), action, eventMicros, "TriggerPad").IsEaten);
	trigger->OnTick(OffsetTime(start, 1u), 0u, std::nullopt, std::nullopt);
	EXPECT_TRUE(trigger->IsActivateInputDown());
	CompleteQueuedStructuralAction(trigger);
	ASSERT_EQ(1u, receiver->Actions().size());

	// Pump delay exceeds debounce, but the driver's note-off is only 5 ms later.
	action.SetActionTime(OffsetTime(start, 100u));
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOff(0u, 0u, 60u), action, eventMicros + 5000, "TriggerPad").IsEaten);
	trigger->OnTick(OffsetTime(start, 6u), 0u, std::nullopt, std::nullopt);

	// A second press still falls within 20 ms of the driver-timed release.
	action.SetActionTime(OffsetTime(start, 200u));
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), action, eventMicros + 10000, "TriggerPad").IsEaten);
	trigger->OnTick(OffsetTime(start, 11u), 0u, std::nullopt, std::nullopt);
	trigger->ProcessStructuralActionsOnJob(std::nullopt, std::nullopt);
	EXPECT_EQ(1u, receiver->Actions().size());
}

TEST(Trigger, QueuedMidiPressSampleReachesRecordStartAndEnd)
{
	auto trigger = MakeTriggerFromRigDefinition(MakeMidiRigTrigger("TimedMidi"), 0u);
	ASSERT_NE(nullptr, trigger);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	trigger->SetReceiver(receiver);
	base::Action action;
	const auto eventMicros = std::chrono::duration_cast<std::chrono::microseconds>(
		GetTime().time_since_epoch()).count();
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOn(1000u, 0u, 60u, 100u), action, eventMicros, "TriggerPad").IsEaten);
	TickAndComplete(trigger);
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(1000u, receiver->Actions()[0].MidiSample);

	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOff(1100u, 0u, 60u), action, eventMicros + 1000, "TriggerPad").IsEaten);
	TickAndComplete(trigger);
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOn(4000u, 0u, 60u, 100u), action, eventMicros + 2000, "TriggerPad").IsEaten);
	TickAndComplete(trigger);
	ASSERT_EQ(2u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_END, receiver->Actions()[1].ActionType);
	EXPECT_EQ(4000u, receiver->Actions()[1].MidiSample);
}

TEST(Trigger, NoteOffMidiActivateBindingStartsAndEndsRecordingOnRelease) {
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	auto trigStruct = MakeMidiRigTrigger("TrigMidi", 0u);

	TriggerParams trigParams;
	trigParams.DebounceMs = 0u;
	auto trigger = Trigger::FromFile(trigParams, trigStruct);
	ASSERT_TRUE(trigger.has_value());
	trigger.value()->SetReceiver(receiver);

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), GetTime());
	EXPECT_TRUE(receiver->Actions().empty());

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOff(0u, 0u, 60u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, receiver->Actions()[0].ActionType);

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOff(0u, 0u, 60u), GetTime());
	ASSERT_EQ(2u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_END, receiver->Actions()[1].ActionType);
}

TEST(Trigger, NoteOffMidiDitchBindingCompletesOnNextNoteOn) {
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	auto trigStruct = MakeMidiRigTrigger("TrigMidi", 1u, io::RigFile::NOTE, 61u, 0u);

	TriggerParams trigParams;
	trigParams.DebounceMs = 0u;
	auto trigger = Trigger::FromFile(trigParams, trigStruct);
	ASSERT_TRUE(trigger.has_value());
	trigger.value()->SetReceiver(receiver);

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, receiver->Actions()[0].ActionType);

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOn(0u, 0u, 61u, 100u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOff(0u, 0u, 61u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOn(0u, 0u, 61u, 100u), GetTime());
	ASSERT_EQ(3u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH, receiver->Actions()[1].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH_UNMUTE, receiver->Actions()[2].ActionType);
}


TEST(Trigger, GroupShortcutWithoutPublishedRigDoesNotUseStationTriggerFallback) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams() };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	auto firstStation = MakeTestStation("station-a");
	scene.AddStationForTest(firstStation);

	auto secondStation = MakeTestStation("station-b");
	scene.AddStationForTest(secondStation);

	KeyAction action;
	action.KeyActionType = KeyAction::KEY_DOWN;
	action.KeyChar = 112u; // F1
	action.SetActionTime(GetTime());

	auto res = scene.OnAction(action);

	// Function-key shortcuts have group priority even without a published trigger rig.
	EXPECT_TRUE(res.IsEaten);
	EXPECT_EQ(0u, firstStation->NumTakes());
	EXPECT_EQ(0u, secondStation->NumTakes());
}

TEST(Trigger, FullUiQueueKeepsDroppedActivateReleaseWhenDitchStateArrivesLater)
{
	auto trigger = MakeSharedDefaultTrigger();
	base::Action action;
	const auto start = GetTime();
	for (std::size_t index = 0u; index < 63u; ++index)
	{
		action.SetActionTime(OffsetTime(start, static_cast<unsigned int>(index)));
		ASSERT_TRUE(trigger->QueueExternalControlAction(true, (index % 2u) == 0u, action).IsEaten);
	}
	action.SetActionTime(OffsetTime(start, 64u));
	EXPECT_TRUE(trigger->QueueExternalControlAction(true, false, action).IsEaten);
	action.SetActionTime(OffsetTime(start, 65u));
	EXPECT_TRUE(trigger->QueueExternalControlAction(false, true, action).IsEaten);
	action.SetActionTime(OffsetTime(start, 66u));
	EXPECT_TRUE(trigger->QueueExternalControlAction(false, false, action).IsEaten);
	EXPECT_EQ(3u, trigger->UiInputDropCount());
	trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt);
	EXPECT_FALSE(trigger->IsActivateInputDown());
	EXPECT_FALSE(trigger->IsDitchInputDown());
}

TEST(Trigger, FullUiQueueKeepsLatestStateForEachActivateBinding)
{
	auto first = engine::DualBinding(
		engine::TriggerBinding(engine::TRIGGER_KEY, 70u, 1u),
		engine::TriggerBinding(engine::TRIGGER_KEY, 70u, 0u));
	auto second = engine::DualBinding(
		engine::TriggerBinding(engine::TRIGGER_KEY, 71u, 1u),
		engine::TriggerBinding(engine::TRIGGER_KEY, 71u, 0u));
	TriggerParams params;
	params.Activate = { first, second };
	auto trigger = std::make_shared<Trigger>(params);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	trigger->SetReceiver(receiver);

	base::Action action;
	const auto start = GetTime();
	for (std::size_t index = 0u; index < 62u; ++index)
	{
		action.SetActionTime(OffsetTime(start, static_cast<unsigned int>(index)));
		ASSERT_TRUE(trigger->QueueExternalControlAction(true, false, action, 1u).IsEaten);
	}
	action.SetActionTime(OffsetTime(start, 62u));
	ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, 2u,
		engine::TRIGGER_KEY, 70u, 1u, action).IsEaten);
	action.SetActionTime(OffsetTime(start, 63u));
	ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, 2u,
		engine::TRIGGER_KEY, 70u, 0u, action).IsEaten);
	action.SetActionTime(OffsetTime(start, 64u));
	ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, 2u,
		engine::TRIGGER_KEY, 71u, 1u, action).IsEaten);
	ASSERT_EQ(2u, trigger->UiInputDropCount());

	trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 2u);
	CompleteQueuedStructuralAction(trigger, std::nullopt, 2u);
	CompleteQueuedStructuralAction(trigger, std::nullopt, 2u);
	ASSERT_EQ(2u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, receiver->Actions()[0].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_REC_END, receiver->Actions()[1].ActionType);
}

TEST(Trigger, RejectsBindingsBeyondFixedIngressCapacity)
{
	TriggerParams oversized;
	oversized.Activate.resize(Trigger::MaxBindingCount + 1u);
	oversized.Ditch.resize(Trigger::MaxBindingCount + 1u);
	EXPECT_THROW({ Trigger trigger(oversized); }, std::invalid_argument);

	io::RigFile::Trigger fileTrigger;
	fileTrigger.Name = "oversized";
	EXPECT_FALSE(Trigger::FromFile(oversized, fileTrigger).has_value());
}

TEST(Trigger, AddBindingReportsFixedIngressCapacity)
{
	TriggerParams params;
	params.Activate.resize(Trigger::MaxBindingCount);
	params.Ditch.resize(Trigger::MaxBindingCount);
	Trigger trigger(params);
	EXPECT_FALSE(trigger.AddBinding(engine::DualBinding(), engine::DualBinding()));
}

TEST(Scene, PopupTouchUpClearsAnEarlierTouchCapture) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	auto capturedControl = std::make_shared<gui::GuiButton>(
		MakeSceneButtonParams({ 800, 500 }, { 20u, 20u }));
	scene.AddChild(capturedControl);

	ASSERT_TRUE(scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN,
		{ 810, 510 }, 0, LeftMouseButtonMask)).IsEaten);
	ASSERT_TRUE(scene.HasTouchCaptureForTest());

	auto popup = std::make_shared<gui::GuiButton>(
		MakeSceneButtonParams({ 800, 500 }, { 20u, 20u }));
	scene.OpenPopupForTest(popup);

	EXPECT_TRUE(scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP,
		{ 810, 510 }, 0, 0u)).IsEaten);
	EXPECT_FALSE(scene.HasTouchCaptureForTest());
}

TEST(Scene, HoverTargetsOnlyTheTopmostOverlappingGuiElement) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	base::GuiElementParams containerParams;
	containerParams.Position = { 800, 500 };
	containerParams.Size = { 100u, 60u };
	containerParams.MinSize = containerParams.Size;
	containerParams.GuiPassThrough = true;
	auto container = std::make_shared<base::GuiElement>(containerParams);
	auto underneath = std::make_shared<gui::GuiButton>(
		MakeSceneButtonParams({ 0, 0 }, { 80u, 40u }));
	auto topmost = std::make_shared<gui::GuiButton>(
		MakeSceneButtonParams({ 60, 0 }, { 40u, 40u }));
	container->AddChild(underneath);
	container->AddChild(topmost);
	scene.AddChild(container);

	scene.OnAction(MakeSceneTouchMove({ 870, 510 }, 0u));
	scene.ApplyHoverForTest();
	EXPECT_EQ(base::GuiElement::STATE_NORMAL, container->GetState());
	EXPECT_EQ(base::GuiElement::STATE_NORMAL, underneath->GetState());
	EXPECT_EQ(base::GuiElement::STATE_OVER, topmost->GetState());

	scene.OnAction(MakeSceneTouchMove({ 820, 510 }, 0u));
	scene.ApplyHoverForTest();
	EXPECT_EQ(base::GuiElement::STATE_OVER, underneath->GetState());
	EXPECT_EQ(base::GuiElement::STATE_NORMAL, topmost->GetState());
}

TEST(Scene, RackHoverSuppressesModelHoverAndRestoresItOnExit) {
	SceneParams sceneParams{ base::DrawableParams(), base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	TestScene scene(sceneParams, {});
	auto station = MakeTestStation();
	scene.AddStationForTest(station);

	gui::GuiRackParams rackParams;
	rackParams.Position = { 800, 500 };
	rackParams.Size = { 200u, 300u };
	rackParams.NumInputChannels = 1;
	auto rack = std::make_shared<gui::GuiRack>(rackParams);
	station->AddChild(rack);
	std::vector<unsigned char> pickPath;
	for (auto index : station->GlobalId())
		pickPath.push_back(static_cast<unsigned char>(index + 1u));

	scene.OnAction(MakeSceneTouchMove({ -100, -100 }, 0u));
	scene.SetHover3d(pickPath, base::Action::MODIFIER_NONE);
	ASSERT_EQ(station, scene.CurrentHoverElementForTest());

	// Background, thumb and expander all belong to the rack, not the model.
	const auto slider = rack->GetMasterSlider();
	int thumbY = 0;
	for (; thumbY < static_cast<int>(slider->GetSize().Height); ++thumbY)
	{
		std::static_pointer_cast<base::GuiElement>(slider)->ApplyHoverPoint({ 10, thumbY });
		if (slider->DragHandleIsOverForTest())
			break;
	}
	ASSERT_LT(thumbY, static_cast<int>(slider->GetSize().Height));
	slider->ClearPointerState();
	for (const auto point : { slider->GlobalPosition() + utils::Position2d{ 10, 10 },
		slider->GlobalPosition() + utils::Position2d{ 10, thumbY },
		rack->GlobalPosition() + utils::Position2d{ 180, 150 } })
	{
		scene.OnAction(MakeSceneTouchMove(point, 0u));
		scene.ApplyHoverForTest();
		EXPECT_EQ(nullptr, scene.CurrentHoverElementForTest());
		// A fresh picker result must not reintroduce hover behind the control.
		scene.SetHover3d(pickPath, base::Action::MODIFIER_NONE);
		EXPECT_EQ(nullptr, scene.CurrentHoverElementForTest());
	}
	rack->SetRackState(gui::GuiRackParams::RACK_CHANNELS, true);
	const auto channel = rack->GetChannelSlider(0);
	scene.OnAction(MakeSceneTouchMove(channel->GlobalPosition() + utils::Position2d{ 10, thumbY }, 0u));
	scene.ApplyHoverForTest();
	EXPECT_EQ(base::GuiElement::STATE_OVER, channel->GetState());
	EXPECT_TRUE(channel->DragHandleIsOverForTest());
	EXPECT_EQ(nullptr, scene.CurrentHoverElementForTest());

	scene.OnAction(MakeSceneTouchMove({ -100, -100 }, 0u));
	scene.ApplyHoverForTest();
	EXPECT_EQ(station, scene.CurrentHoverElementForTest());
	EXPECT_EQ(base::GuiElement::STATE_NORMAL, slider->GetState());
	EXPECT_FALSE(slider->DragHandleIsOverForTest());
	EXPECT_EQ(base::GuiElement::STATE_NORMAL, channel->GetState());
	EXPECT_FALSE(channel->DragHandleIsOverForTest());
}

TEST(SceneDrag, LeftDragPansCameraDirectly) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	auto downRes = scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, { 800, 500 }, 0, LeftMouseButtonMask));
	ASSERT_TRUE(downRes.IsEaten);
	scene.OnAction(MakeSceneTouchMove({ 810, 490 }, LeftMouseButtonMask));

	auto cameraPos = scene.CameraPositionForTest();
	EXPECT_FLOAT_EQ(-10.0f, cameraPos.X);
	EXPECT_FLOAT_EQ(10.0f, cameraPos.Y);
	EXPECT_FLOAT_EQ(420.0f, cameraPos.Z);
}

TEST(SceneDrag, RightDragUsesDampedMotion) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	auto downRes = scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, { 800, 500 }, 2, RightMouseButtonMask));
	ASSERT_TRUE(downRes.IsEaten);
	scene.OnAction(MakeSceneTouchMove({ 820, 500 }, RightMouseButtonMask));

	auto cameraPos = scene.CameraPositionForTest();
	EXPECT_LT(cameraPos.X, 0.0f);
	EXPECT_GT(cameraPos.X, -10.0f);
	EXPECT_FLOAT_EQ(0.0f, cameraPos.Y);
	EXPECT_FLOAT_EQ(420.0f, cameraPos.Z);
}

TEST(SceneDrag, InertialDragCoastsAfterMouseStops) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, { 800, 500 }, 2, RightMouseButtonMask));
	scene.OnAction(MakeSceneTouchMove({ 840, 500 }, RightMouseButtonMask));
	auto cameraAfterMove = scene.CameraPositionForTest();

	scene.TickCameraForTest(256u, 44100u);
	auto cameraAfterCoast = scene.CameraPositionForTest();

	EXPECT_LT(cameraAfterCoast.X, cameraAfterMove.X);

	for (int i = 0; i < 360; ++i)
		scene.TickCameraForTest(256u, 44100u);

	auto cameraAfterSettle = scene.CameraPositionForTest();
	scene.TickCameraForTest(256u, 44100u);
	auto cameraAfterFinalTick = scene.CameraPositionForTest();

	EXPECT_NEAR(cameraAfterSettle.X, cameraAfterFinalTick.X, 0.1f);
	EXPECT_NEAR(cameraAfterSettle.Y, cameraAfterFinalTick.Y, 0.1f);
}

TEST(SceneDrag, RightOverrideAndReleaseStayContinuous) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, { 800, 500 }, 0, LeftMouseButtonMask));
	scene.OnAction(MakeSceneTouchMove({ 810, 500 }, LeftMouseButtonMask));
	auto leftCameraPos = scene.CameraPositionForTest();
	EXPECT_FLOAT_EQ(-10.0f, leftCameraPos.X);

	auto rightDownRes = scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, { 810, 500 }, 2, LeftMouseButtonMask | RightMouseButtonMask));
	ASSERT_TRUE(rightDownRes.IsEaten);
	auto cameraAfterRightDown = scene.CameraPositionForTest();
	EXPECT_FLOAT_EQ(leftCameraPos.X, cameraAfterRightDown.X);

	scene.OnAction(MakeSceneTouchMove({ 830, 500 }, LeftMouseButtonMask | RightMouseButtonMask));
	auto inertialCameraPos = scene.CameraPositionForTest();
	EXPECT_LT(inertialCameraPos.X, cameraAfterRightDown.X);

	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, { 830, 500 }, 2, LeftMouseButtonMask));
	auto cameraAfterRightUp = scene.CameraPositionForTest();
	EXPECT_NEAR(inertialCameraPos.X, cameraAfterRightUp.X, 0.001f);

	scene.OnAction(MakeSceneTouchMove({ 840, 500 }, LeftMouseButtonMask));
	auto blendedCameraPos = scene.CameraPositionForTest();
	EXPECT_LT(blendedCameraPos.X, cameraAfterRightUp.X);
	EXPECT_GT(blendedCameraPos.X, cameraAfterRightUp.X - 10.0f);
}

TEST(SceneDrag, FinalReleaseEndsBackgroundDrag) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, { 800, 500 }, 0, LeftMouseButtonMask));
	ASSERT_TRUE(scene.IsSceneTouchingForTest());

	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, { 800, 500 }, 0, 0u));
	EXPECT_FALSE(scene.IsSceneTouchingForTest());
}

TEST(CameraView, WheelZoomAtViewportCentreUsesNotches) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	auto wheelRes = scene.OnAction(MakeSceneWheel(1));
	ASSERT_TRUE(wheelRes.IsEaten);
	ASSERT_TRUE(scene.IsCameraTransitioningForTest());
	scene.SettleCameraForTest();

	auto cameraPos = scene.CameraPositionForTest();
	const auto expectedFrontZoomStep = 150.0f
		+ (350.0f * (420.0f - 80.0f) / (1350.0f - 80.0f));
	EXPECT_NEAR(420.0f - expectedFrontZoomStep, cameraPos.Z, 0.001f);
	EXPECT_FLOAT_EQ(0.0f, cameraPos.X);
	EXPECT_FLOAT_EQ(0.0f, cameraPos.Y);
}

TEST(CameraView, FrontWheelZoomKeepsCursorFocusUnderPointer) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);
	const utils::Position2d cursor{ 1050, 260 };
	const auto focus = scene.CameraFocusAtCursorForTest(cursor);
	EXPECT_LT(focus.Y, 0.0f);

	scene.OnAction(MakeSceneWheel(1, cursor));
	scene.TickCameraForTest(4410u, 44100u);
	const auto midTransitionFocus = scene.ProjectWorldPositionForTest(focus);
	EXPECT_NEAR(static_cast<float>(cursor.X), midTransitionFocus.x, 0.01f);
	EXPECT_NEAR(static_cast<float>(cursor.Y), midTransitionFocus.y, 0.01f);
	scene.SettleCameraForTest();
	const auto projectedFocus = scene.ProjectWorldPositionForTest(focus);
	EXPECT_NEAR(static_cast<float>(cursor.X), projectedFocus.x, 0.01f);
	EXPECT_NEAR(static_cast<float>(cursor.Y), projectedFocus.y, 0.01f);
}

TEST(CameraView, WheelZoomPreservesFrontPanPosition) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, { 800, 500 }, 0, LeftMouseButtonMask));
	scene.OnAction(MakeSceneTouchMove({ 810, 490 }, LeftMouseButtonMask));
	scene.OnAction(MakeSceneWheel(1));
	scene.SettleCameraForTest();

	auto cameraPos = scene.CameraPositionForTest();
	EXPECT_FLOAT_EQ(-10.0f, cameraPos.X);
	EXPECT_FLOAT_EQ(10.0f, cameraPos.Y);
	const auto expectedFrontZoomStep = 150.0f
		+ (350.0f * (420.0f - 80.0f) / (1350.0f - 80.0f));
	EXPECT_NEAR(420.0f - expectedFrontZoomStep, cameraPos.Z, 0.001f);
}

TEST(CameraView, TopDownWheelZoomKeepsOrthographicProjection) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	KeyAction tab;
	tab.KeyChar = 9u;
	tab.KeyActionType = KeyAction::KEY_UP;
	scene.OnAction(tab);
	scene.SettleCameraForTest();
	scene.OnAction(tab);
	scene.SettleCameraForTest();
	ASSERT_EQ(graphics::Camera::View::TopDown, scene.CameraViewForTest());
	ASSERT_FLOAT_EQ(1.0f, scene.CameraProjectionForTest()[3][3]);

	scene.OnAction(MakeSceneWheel(1));
	EXPECT_FLOAT_EQ(1.0f, scene.CameraProjectionForTest()[3][3]);
	scene.SettleCameraForTest();
	EXPECT_EQ(graphics::Camera::View::TopDown, scene.CameraViewForTest());
	EXPECT_FLOAT_EQ(-1.0f, scene.CameraPoseForTest().Forward.Y);
	const auto expectedTopDownZoomStep = 150.0f
		+ (350.0f * (800.0f - 280.0f) / (3200.0f - 280.0f));
	EXPECT_NEAR(800.0f - expectedTopDownZoomStep, scene.CameraPositionForTest().Y, 0.001f);
}

TEST(CameraView, TopDownWheelZoomKeepsCursorFocusUnderPointer) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	KeyAction tab;
	tab.KeyChar = 9u;
	tab.KeyActionType = KeyAction::KEY_UP;
	scene.OnAction(tab);
	scene.SettleCameraForTest();
	scene.OnAction(tab);
	scene.SettleCameraForTest();
	const utils::Position2d cursor{ 1020, 300 };
	const auto focus = scene.CameraFocusAtCursorForTest(cursor);
	EXPECT_GT(focus.Z, 0.0f);

	scene.OnAction(MakeSceneWheel(1, cursor));
	scene.TickCameraForTest(4410u, 44100u);
	const auto midTransitionFocus = scene.ProjectWorldPositionForTest(focus);
	EXPECT_NEAR(static_cast<float>(cursor.X), midTransitionFocus.x, 0.01f);
	EXPECT_NEAR(static_cast<float>(cursor.Y), midTransitionFocus.y, 0.01f);
	scene.SettleCameraForTest();
	const auto projectedFocus = scene.ProjectWorldPositionForTest(focus);
	EXPECT_NEAR(static_cast<float>(cursor.X), projectedFocus.x, 0.01f);
	EXPECT_NEAR(static_cast<float>(cursor.Y), projectedFocus.y, 0.01f);
}

TEST(CameraView, StationInteriorWheelChangesAndRemembersFieldOfView) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	KeyAction tab;
	tab.KeyChar = 9u;
	tab.KeyActionType = KeyAction::KEY_UP;
	scene.OnAction(tab);
	scene.SettleCameraForTest();
	ASSERT_EQ(graphics::Camera::View::StationInterior, scene.CameraViewForTest());
	const auto positionBeforeWheel = scene.CameraPositionForTest();

	const auto wheelResult = scene.OnAction(MakeSceneWheel(1));
	ASSERT_TRUE(wheelResult.IsEaten);
	EXPECT_FLOAT_EQ(72.0f, scene.StationInteriorFieldOfViewForTest());
	EXPECT_FLOAT_EQ(positionBeforeWheel.X, scene.CameraPositionForTest().X);
	EXPECT_FLOAT_EQ(positionBeforeWheel.Y, scene.CameraPositionForTest().Y);
	EXPECT_FLOAT_EQ(positionBeforeWheel.Z, scene.CameraPositionForTest().Z);
	EXPECT_FLOAT_EQ(0.0f, scene.CameraProjectionForTest()[3][3]);

	scene.OnAction(tab);
	scene.SettleCameraForTest();
	scene.OnAction(tab);
	scene.SettleCameraForTest();
	scene.OnAction(tab);
	scene.SettleCameraForTest();
	EXPECT_EQ(graphics::Camera::View::StationInterior, scene.CameraViewForTest());
	EXPECT_FLOAT_EQ(72.0f, scene.StationInteriorFieldOfViewForTest());
}

TEST(CameraView, TabCyclesFrontInteriorAndTopDown) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	KeyAction tab;
	tab.KeyChar = 9u;
	tab.KeyActionType = KeyAction::KEY_UP;
	ASSERT_TRUE(scene.OnAction(tab).IsEaten);
	scene.SettleCameraForTest();
	EXPECT_EQ(graphics::Camera::View::StationInterior, scene.CameraViewForTest());
	EXPECT_FLOAT_EQ(1.0f, scene.CameraPoseForTest().Forward.Z);

	ASSERT_TRUE(scene.OnAction(tab).IsEaten);
	scene.SettleCameraForTest();
	EXPECT_EQ(graphics::Camera::View::TopDown, scene.CameraViewForTest());
	EXPECT_FLOAT_EQ(-1.0f, scene.CameraPoseForTest().Forward.Y);

	ASSERT_TRUE(scene.OnAction(tab).IsEaten);
	EXPECT_EQ(graphics::Camera::View::Front, scene.CameraViewForTest());
}

TEST(CameraView, RapidTabCyclesSettleAtTheLatestViewTarget) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	KeyAction tab;
	tab.KeyChar = 9u;
	tab.KeyActionType = KeyAction::KEY_UP;
	for (unsigned int press = 0u; press < 6u; ++press)
	{
		ASSERT_TRUE(scene.OnAction(tab).IsEaten);
		scene.TickCameraForTest(4410u, 44100u);
	}

	scene.SettleCameraForTest();
	const auto pose = scene.CameraPoseForTest();
	EXPECT_EQ(graphics::Camera::View::Front, scene.CameraViewForTest());
	EXPECT_FLOAT_EQ(420.0f, pose.Eye.Z);
	EXPECT_FLOAT_EQ(-1.0f, pose.Forward.Z);
	EXPECT_FLOAT_EQ(1.0f, pose.Up.Y);
}

TEST(CameraView, StationInteriorTemporarilyForcesLoopTakeSelectDepth) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	KeyAction tab;
	tab.KeyChar = 9u;
	tab.KeyActionType = KeyAction::KEY_UP;
	scene.OnAction(tab);
	EXPECT_EQ(Scene::VIEW_LOOPTAKE, scene.CameraSelectDepthForTest());

	scene.OnAction(tab);
	scene.SettleCameraForTest();
	scene.UpdateCamera();
	EXPECT_EQ(Scene::VIEW_STATION, scene.CameraSelectDepthForTest());
}

TEST(CameraView, StationInteriorKeepsUserSelectedLoopDepth) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	KeyAction tab;
	tab.KeyChar = 9u;
	tab.KeyActionType = KeyAction::KEY_UP;
	scene.OnAction(tab);
	scene.SetCameraSelectDepthForTest(Scene::VIEW_LOOP);
	scene.OnAction(tab);

	EXPECT_EQ(Scene::VIEW_LOOP, scene.CameraSelectDepthForTest());
}

TEST(CameraView, TopDownVerticalDragMovesPositiveWorldZ) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	KeyAction tab;
	tab.KeyChar = 9u;
	tab.KeyActionType = KeyAction::KEY_UP;
	scene.OnAction(tab);
	scene.SettleCameraForTest();
	scene.OnAction(tab);
	scene.SettleCameraForTest();

	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, { 800, 500 }, 0, LeftMouseButtonMask));
	scene.OnAction(MakeSceneTouchMove({ 800, 510 }, LeftMouseButtonMask));
	EXPECT_FLOAT_EQ(10.0f, scene.CameraPositionForTest().Z);
}

TEST(CameraView, StationInteriorFollowsLoopTakeAddition) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	auto firstStation = MakeTestStation("station-a");
	firstStation->SetModelPosition({ -200.0f, 0.0f, 0.0f });
	scene.AddStationForTest(firstStation);
	auto secondStation = MakeTestStation("station-b");
	secondStation->SetModelPosition({ 300.0f, 0.0f, 0.0f });
	scene.AddStationForTest(secondStation);

	KeyAction tab;
	tab.KeyChar = 9u;
	tab.KeyActionType = KeyAction::KEY_UP;
	scene.OnAction(tab);
	secondStation->AddTake();
	scene.UpdateCameraStationFollowForTest();
	scene.SettleCameraForTest();

	EXPECT_EQ(graphics::Camera::View::StationInterior, scene.CameraViewForTest());
	EXPECT_FLOAT_EQ(300.0f, scene.CameraPositionForTest().X);
	EXPECT_FLOAT_EQ(0.0f, scene.CameraPositionForTest().Z);
}

TEST(CameraView, StationInteriorClearsFocusWhenTrackedStationIsRemoved) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	auto firstStation = MakeTestStation("station-a");
	firstStation->SetModelPosition({ -200.0f, 0.0f, 0.0f });
	scene.AddStationForTest(firstStation);
	auto removedStation = MakeTestStation("station-b");
	removedStation->SetModelPosition({ 300.0f, 0.0f, 0.0f });
	scene.AddStationForTest(removedStation);
	auto shiftedStation = MakeTestStation("station-c");
	shiftedStation->SetModelPosition({ 600.0f, 0.0f, 0.0f });
	scene.AddStationForTest(shiftedStation);

	KeyAction tab;
	tab.KeyChar = 9u;
	tab.KeyActionType = KeyAction::KEY_UP;
	scene.OnAction(tab);
	removedStation->AddTake();
	scene.UpdateCameraStationFollowForTest();
	scene.SettleCameraForTest();
	ASSERT_FLOAT_EQ(300.0f, scene.CameraPositionForTest().X);

	scene.RemoveStationForTest(removedStation);
	scene.UpdateCameraStationFollowForTest();
	scene.SettleCameraForTest();
	EXPECT_FLOAT_EQ(-200.0f, scene.CameraPositionForTest().X);

	shiftedStation->AddTake();
	scene.UpdateCameraStationFollowForTest();
	scene.SettleCameraForTest();
	EXPECT_FLOAT_EQ(600.0f, scene.CameraPositionForTest().X);
}

TEST(CameraView, StationInteriorKeepsFocusWhenEarlierStationIsRemoved) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	auto removedStation = MakeTestStation("station-a");
	scene.AddStationForTest(removedStation);
	auto trackedStation = MakeTestStation("station-b");
	trackedStation->SetModelPosition({ 300.0f, 0.0f, 0.0f });
	scene.AddStationForTest(trackedStation);

	KeyAction tab;
	tab.KeyChar = 9u;
	tab.KeyActionType = KeyAction::KEY_UP;
	scene.OnAction(tab);
	trackedStation->AddTake();
	scene.UpdateCameraStationFollowForTest();
	scene.SettleCameraForTest();
	ASSERT_FLOAT_EQ(300.0f, scene.CameraPositionForTest().X);

	scene.RemoveStationForTest(removedStation);
	scene.UpdateCameraStationFollowForTest();
	scene.SettleCameraForTest();
	EXPECT_FLOAT_EQ(300.0f, scene.CameraPositionForTest().X);
}

TEST(CameraView, StationInteriorClearsHoveredFocusWhenStationIsRemoved) {
	graphics::Camera camera(graphics::CameraParams(base::MoveableParams(), 0u));
	const auto firstIdentity = std::make_shared<int>(1);
	const auto hoveredIdentity = std::make_shared<int>(2);
	const utils::Position3d firstPosition{ -200.0f, 0.0f, 0.0f };
	const utils::Position3d hoveredPosition{ 300.0f, 0.0f, 0.0f };
	camera.RegisterStation(0u, firstIdentity, 0u);
	camera.RegisterStation(1u, hoveredIdentity, 0u);
	camera.CycleView({}, hoveredPosition, firstPosition, hoveredIdentity, firstIdentity, true);

	camera.CompleteStationObservation(1u, firstPosition);
	for (unsigned int tick = 0u; tick < 8u; ++tick)
		camera.TickBackgroundDrag(0.05f);
	EXPECT_FLOAT_EQ(-200.0f, camera.CurrentPose().Eye.X);
}

TEST(CameraView, EditorReturnRestoresInterruptedEntryPoseAndRememberedViews) {
	graphics::Camera camera(graphics::CameraParams(base::MoveableParams(), 0u));
	camera.CycleView({}, {}, {}, {}, {}, false);
	camera.TickBackgroundDrag(0.05f);
	const auto entryPose = camera.CurrentPose();
	const auto entryView = camera.CurrentView();
	const auto hadTopDown = camera.HasRememberedPose(graphics::Camera::View::TopDown);
	const auto saved = camera.CaptureEditorReturnState();
	camera.SetEditorPerspective(true);
	graphics::Camera::Pose editorPose;
	editorPose.Eye = { 40.0f, 340.0f, 80.0f };
	editorPose.Forward = { -40.0f, -340.0f, -80.0f };
	editorPose.Up = { 0.0f, 0.0f, -1.0f };
	camera.SetViewTarget(graphics::Camera::View::TopDown, editorPose);
	for (unsigned int i = 0u; i < 8u; ++i)
		camera.TickBackgroundDrag(0.05f);
	EXPECT_FLOAT_EQ(0.0f, camera.Projection(1.0f, {})[3][3]);
	camera.RestoreEditorReturnState(saved);
	for (unsigned int i = 0u; i < 8u; ++i)
		camera.TickBackgroundDrag(0.05f);
	camera.SetEditorPerspective(false);
	EXPECT_EQ(entryView, camera.CurrentView());
	EXPECT_NEAR(entryPose.Eye.Z, camera.CurrentPose().Eye.Z, 0.001f);
	EXPECT_NEAR(entryPose.Forward.Z, camera.CurrentPose().Forward.Z, 0.001f);
	EXPECT_EQ(hadTopDown, camera.HasRememberedPose(graphics::Camera::View::TopDown));
}

TEST(CameraView, EditorReturnSuppressesDeferredSelectionDepthChange) {
	graphics::Camera camera(graphics::CameraParams(base::MoveableParams(), 0u));
	camera.CycleView({}, {}, {}, {}, {}, true);
	for (unsigned int i = 0u; i < 8u; ++i)
		camera.TickBackgroundDrag(0.05f);
	camera.CycleView({}, {}, {}, {}, {}, false);
	const auto saved = camera.CaptureEditorReturnState();
	graphics::Camera::Pose editorPose;
	editorPose.Eye = { 0.0f, 340.0f, 80.0f };
	editorPose.Forward = { 0.0f, -340.0f, -80.0f };
	editorPose.Up = { 0.0f, 0.0f, -1.0f };
	camera.SetViewTarget(graphics::Camera::View::TopDown, editorPose);
	camera.RestoreEditorReturnState(saved);
	for (unsigned int i = 0u; i < 8u; ++i)
		camera.TickBackgroundDrag(0.05f);
	EXPECT_EQ(graphics::Camera::SelectDepthChange::None, camera.PendingSelectDepthChange());
}

TEST(Scene, LoopGridEditorTracksOneMidiLoopAndClosesWhenItIsReplaced) {
	SceneParams sceneParams{ base::DrawableParams(), base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	TestScene scene(sceneParams, {});
	auto station = MakeTestStation("editor-midi");
	scene.AddStationForTest(station);
	auto take = station->AddTake();
	LoopTake::MidiExportState state;
	state.LoopLengthSamps = 400u;
	for (unsigned int channel = 0u; channel < 2u; ++channel)
	{
		LoopTake::MidiStreamExport stream;
		stream.Channel = channel;
		stream.Loop.LoopLengthSamps = 400u;
		stream.Loop.EventCount = 2u;
		stream.Loop.Events[0] = midi::MidiEvent::MakeNoteOn(20u, channel, 60u, 100u);
		stream.Loop.Events[1] = midi::MidiEvent::MakeNoteOff(40u, channel, 60u);
		state.Streams.push_back(stream);
	}
	ASSERT_TRUE(take->RestoreMidiFromExport(state));
	take->Select();
	scene.SetCameraSelectDepthForTest(Scene::VIEW_LOOP);
	const auto firstLoop = take->GetMidiLoops()[0];
	const auto secondLoop = take->GetMidiLoops()[1];
	firstLoop->StartRecord();
	EXPECT_FALSE(scene.OpenLoopGridEditor(take, {}, firstLoop));
	firstLoop->EndRecord(0u);
	EXPECT_FALSE(scene.OpenLoopGridEditor(take, {}, firstLoop));
	const auto returnPose = scene.CameraPoseForTest();
	ASSERT_TRUE(scene.OpenLoopGridEditor(take, {}, secondLoop));
	EXPECT_TRUE(scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN,
		{ 700, 450 }, 0, LeftMouseButtonMask)).IsEaten);
	EXPECT_FALSE(scene.EditorOwnsPointerForTest());
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, { 700, 450 }, 0, 0u));
	EXPECT_EQ(secondLoop, scene.LoopGridEditorMidiLoop());
	EXPECT_NE(firstLoop, scene.LoopGridEditorMidiLoop());
	EXPECT_FLOAT_EQ(0.0f, scene.CameraProjectionForTest()[3][3]);
	scene.SettleLoopGridEditorForTest();
	EXPECT_TRUE(scene.LoopGridEditorReady());
	const auto alignedEye = scene.EditorProbeEyeLocalForTest();
	EXPECT_NEAR(0.0f, alignedEye.x, 0.001f);
	EXPECT_NEAR(0.0f, alignedEye.z, 0.001f);
	const auto alignedRadius = glm::length(alignedEye);
	// Drag below the grid and away from the settings overlay.
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN,
		{ 700, 100 }, 0, LeftMouseButtonMask));
	ASSERT_FALSE(scene.EditorOwnsPointerForTest());
	scene.OnAction(MakeSceneTouchMove({ 660, 140 }, LeftMouseButtonMask));
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, { 660, 140 }, 0, 0u));
	const auto orbitEye = scene.EditorProbeEyeLocalForTest();
	EXPECT_LT(orbitEye.x, 0.0f);
	EXPECT_LT(orbitEye.z, 0.0f);
	EXPECT_NEAR(alignedRadius, glm::length(orbitEye), 0.001f);
	const auto forward = scene.CameraPoseForTest().Forward;
	EXPECT_NEAR(1.0f, glm::dot(glm::normalize(-orbitEye),
		glm::vec3(forward.X, forward.Y, forward.Z)), 0.001f);
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN,
		{ 700, 100 }, 2, RightMouseButtonMask));
	scene.OnAction(MakeSceneTouchMove({ 680, 120 }, RightMouseButtonMask));
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, { 680, 120 }, 2, 0u));
	EXPECT_NEAR(alignedRadius, glm::length(scene.EditorProbeEyeLocalForTest()), 0.001f);
	const auto editorPose = scene.CameraPoseForTest();
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, { 700, 450 }, 0, LeftMouseButtonMask));
	EXPECT_TRUE(scene.EditorOwnsPointerForTest());
	scene.OnAction(MakeSceneTouchMove({ 740, 480 }, RightMouseButtonMask));
	EXPECT_FALSE(scene.EditorOwnsPointerForTest());
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, { 700, 450 }, 0, LeftMouseButtonMask));
	scene.OnAction(MakeSceneTouchMove({ 740, 480 }, LeftMouseButtonMask));
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, { 740, 480 }, 0, 0u));
	EXPECT_FLOAT_EQ(editorPose.Eye.X, scene.CameraPoseForTest().Eye.X);
	scene.CloseLoopGridEditor();
	scene.SettleLoopGridEditorForTest();
	EXPECT_FALSE(scene.IsLoopGridEditorOpen());
	EXPECT_EQ(Scene::VIEW_LOOP, scene.CameraSelectDepthForTest());
	EXPECT_FLOAT_EQ(returnPose.Eye.Z, scene.CameraPoseForTest().Eye.Z);
	ASSERT_TRUE(scene.OpenLoopGridEditor(take, {}, secondLoop));
	scene.SettleLoopGridEditorForTest();
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, { 700, 450 }, 0, LeftMouseButtonMask));
	EXPECT_TRUE(scene.EditorOwnsPointerForTest());
	KeyAction escape;
	escape.KeyChar = 27u;
	escape.KeyActionType = KeyAction::KEY_UP;
	EXPECT_TRUE(scene.OnAction(escape).IsEaten);
	EXPECT_FALSE(scene.IsLoopGridEditorOpen());
	EXPECT_FALSE(scene.EditorOwnsPointerForTest());
	scene.SettleLoopGridEditorForTest();
	ASSERT_TRUE(scene.OpenLoopGridEditor(take, {}, secondLoop));
	scene.SettleLoopGridEditorForTest();
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, { 700, 450 }, 0, LeftMouseButtonMask));
	EXPECT_TRUE(scene.EditorOwnsPointerForTest());
	auto changedGrid = take->MidiQuantisation();
	changedGrid.Enabled = true;
	changedGrid.GrainSamps = 10u;
	take->SetMidiQuantisation(changedGrid);
	scene.SettleLoopGridEditorForTest();
	EXPECT_FALSE(scene.EditorOwnsPointerForTest());
	ASSERT_TRUE(take->RestoreMidiFromExport(state));
	scene.SettleLoopGridEditorForTest();
	EXPECT_FALSE(scene.IsLoopGridEditorOpen());
	EXPECT_EQ(nullptr, scene.LoopGridEditorMidiLoop());
	EXPECT_EQ(graphics::Camera::View::Front, scene.CameraViewForTest());
}

TEST(Scene, SpaceAndCtrlReachPhysicalStateWithEditorOpenAndFocusLossClearsHolds) {
	SceneParams params{ base::DrawableParams(), base::MoveableParams(), base::SizeableParams({ 1400u, 900u }) };
	TestScene scene(params, {});
	scene.PauseJobForTest();
	auto station = MakeTestStation("space-editor");
	scene.AddStationForTest(station);
	auto take = station->AddTake();
	LoopTake::MidiExportState state;
	state.LoopLengthSamps = 96000u;
	LoopTake::MidiStreamExport stream;
	stream.Loop.LoopLengthSamps = 96000u;
	stream.Loop.EventCount = 2u;
	stream.Loop.Events[0] = midi::MidiEvent::MakeNoteOn(12000u, 0u, 60u, 100u);
	stream.Loop.Events[1] = midi::MidiEvent::MakeNoteOff(14000u, 0u, 60u);
	state.Streams.push_back(stream);
	ASSERT_TRUE(take->RestoreMidiFromExport(state));
	take->Select();
	ASSERT_TRUE(scene.OpenLoopGridEditor(take, {}, take->GetMidiLoops().front()));
	scene.SettleLoopGridEditorForTest();
	scene.ClearGridForTest();
	KeyAction key;
	key.KeyChar = 17u;
	key.KeyActionType = KeyAction::KEY_DOWN;
	scene.OnAction(key);
	EXPECT_TRUE(scene.CtrlOverlayActiveForTest());
	EXPECT_FLOAT_EQ(0.0f, scene.GridAlphaForTest());
	key.KeyChar = 32u;
	key.Modifiers = base::Action::MODIFIER_CTRL;
	scene.OnAction(key);
	scene.OnAction(key); // OS repeat still belongs to the same physical press.
	EXPECT_TRUE(scene.SpaceHeldForTest());
	EXPECT_FLOAT_EQ(1.0f, scene.GridAlphaForTest());
	key.KeyActionType = KeyAction::KEY_UP;
	scene.OnAction(key);
	EXPECT_FALSE(scene.SpaceHeldForTest());
	key.KeyActionType = KeyAction::KEY_DOWN;
	scene.OnAction(key);
	scene.OnInputFocusLost();
	EXPECT_FALSE(scene.SpaceHeldForTest());
	EXPECT_FALSE(scene.CtrlOverlayActiveForTest());
}

TEST(Scene, SpaceStartedInTextCannotTurnIntoATapOnRepeatAfterFocusChanges) {
	SceneParams params{ base::DrawableParams(), base::MoveableParams(), base::SizeableParams({ 1400u, 900u }) };
	TestScene scene(params, {});
	scene.PauseJobForTest();
	scene.FocusTextForTest();
	scene.ClearGridForTest();
	KeyAction key;
	key.KeyChar = 17u;
	key.KeyActionType = KeyAction::KEY_DOWN;
	scene.OnAction(key);
	EXPECT_FALSE(scene.CtrlOverlayActiveForTest()); // Text entry owns contextual Ctrl.
	key.KeyChar = 32u;
	key.KeyActionType = KeyAction::KEY_DOWN;
	scene.OnAction(key);
	EXPECT_TRUE(scene.SpaceHeldForTest());
	EXPECT_FLOAT_EQ(0.0f, scene.GridAlphaForTest());
	scene.ClearTextFocusForTest();
	scene.OnAction(key);
	EXPECT_FLOAT_EQ(0.0f, scene.GridAlphaForTest());
	key.KeyActionType = KeyAction::KEY_UP;
	scene.OnAction(key);
	EXPECT_FALSE(scene.SpaceHeldForTest());
}

TEST(Scene, LoopGridEditorPreservesPaintExcursionAndReleaseBeforeNextFrame) {
	SceneParams sceneParams{ base::DrawableParams(), base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	TestScene scene(sceneParams, {});
	auto station = MakeTestStation("editor-paint");
	scene.AddStationForTest(station);
	auto take = station->AddTake();
	take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
	take->Record({}, "station", { 0u }, { "" });
	take->Play(0u, 400u, 0u);
	auto grid = take->MidiQuantisation();
	grid.Enabled = true;
	grid.GrainSamps = 10u;
	grid.Fraction = midi::MidiQuantisationFraction::Whole;
	take->SetMidiQuantisation(grid);
	take->Select();
	const auto loop = take->GetMidiLoops().front();
	// Apply the job-side grid publication before beginning UI input.
	ASSERT_TRUE(loop->SetQuantisation(take->ResolvedMidiQuantisation(),
		take->MidiQuantisationTransportStartSamps()));
	ASSERT_TRUE(scene.OpenLoopGridEditor(take, {}, loop));
	scene.SettleLoopGridEditorForTest();
	midi::MidiLoop::EditState before;
	ASSERT_TRUE(loop->SnapshotForEdit(before));
	ASSERT_EQ(0u, before.EventCount);
	ASSERT_TRUE(before.Quantisation.Enabled);
	scene.OnAction(MakeSceneTouchMove({ 700, 450 }, 0u));
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN,
		{ 700, 450 }, 0, LeftMouseButtonMask));
	ASSERT_TRUE(scene.EditorOwnsPointerForTest());
	scene.OnAction(MakeSceneTouchMove({ 900, 450 }, LeftMouseButtonMask));
	scene.OnAction(MakeSceneTouchMove({ 700, 450 }, LeftMouseButtonMask));
	midi::MidiLoop::EditState during;
	ASSERT_TRUE(loop->SnapshotForEdit(during));
	EXPECT_EQ(before.Revision, during.Revision);
	EXPECT_EQ(0u, during.EventCount);
	// No editor Tick between input samples: publication must include the excursion,
	// even though release returns to the starting cell before the next frame.
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, { 700, 450 }, 0, 0u));
	EXPECT_FALSE(scene.EditorOwnsPointerForTest());
	midi::MidiLoop::EditState after;
	ASSERT_TRUE(loop->SnapshotForEdit(after));
	EXPECT_GT(after.EventCount, 2u);
	EXPECT_GT(after.Revision, before.Revision);
	KeyAction undo;
	undo.KeyChar = 90u;
	undo.KeyActionType = KeyAction::KEY_UP;
	undo.Modifiers = base::Action::MODIFIER_CTRL;
	scene.OnAction(undo);
	ASSERT_TRUE(loop->SnapshotForEdit(after));
	EXPECT_EQ(0u, after.EventCount);
}

TEST(Scene, LoopGridEditorCanSelectMidiLoopAtEverySelectionDepthAndOpenWithE) {
	SceneParams sceneParams{ base::DrawableParams(), base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	TestScene scene(sceneParams, {});
	auto station = MakeTestStation("editor-midi-selection-depth");
	scene.AddStationForTest(station);
	auto take = station->AddTake();
	LoopTake::MidiExportState state;
	state.LoopLengthSamps = 400u;
	LoopTake::MidiStreamExport stream;
	stream.Channel = 0u;
	stream.Loop.LoopLengthSamps = 400u;
	stream.Loop.EventCount = 2u;
	stream.Loop.Events[0] = midi::MidiEvent::MakeNoteOn(20u, 0u, 60u, 100u);
	stream.Loop.Events[1] = midi::MidiEvent::MakeNoteOff(40u, 0u, 60u);
	state.Streams.push_back(stream);
	ASSERT_TRUE(take->RestoreMidiFromExport(state));
	station->CommitChanges();
	auto model = take->GetMidiLoops().front()->Model();
	ASSERT_NE(nullptr, model);

	std::vector<unsigned char> pickPath;
	for (const auto index : model->GlobalId())
		pickPath.push_back(static_cast<unsigned char>(index + 1u));
	const auto click = [&scene]() {
		scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, scene.CanvasPointForTest(), 0,
			LeftMouseButtonMask));
		scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, scene.CanvasPointForTest(), 0u, 0u));
	};
	for (const auto depth : { Scene::VIEW_STATION, Scene::VIEW_LOOPTAKE, Scene::VIEW_LOOP })
	{
		take->DeSelect();
		scene.SetSelectionDepthForTest(static_cast<unsigned int>(depth));
		scene.SetHover3d(pickPath, base::Action::MODIFIER_NONE);
		ASSERT_NE(nullptr, scene.CurrentHoverElementForTest()) << "selection depth=" << depth;
		click();
		EXPECT_TRUE(take->IsSelected()) << "selection depth=" << depth;
		EXPECT_TRUE(model->IsSelected()) << "selection depth=" << depth;
	}

	KeyAction edit;
	edit.KeyChar = 69u;
	edit.KeyActionType = KeyAction::KEY_UP;
	EXPECT_TRUE(scene.OnAction(edit).IsEaten);
	EXPECT_EQ(take->GetMidiLoops().front(), scene.LoopGridEditorMidiLoop());
	scene.CloseLoopGridEditor();
}

TEST(Scene, MiddleMutePaintAppliesImmediatelySuppressesHoverAndPreservesOtherTakes) {
	SceneParams params{ base::DrawableParams(), base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	TestScene scene(params, {});
	auto station = MakeTestStation("mute-paint");
	scene.AddStationForTest(station);
	auto midiTake = station->AddTake();
	midiTake->Record({}, "station", { 0u, 1u }, { "Keys" });
	auto audioTake = station->AddTake();
	audioTake->Record({ 0u }, "station", {}, {});
	auto untouched = station->AddTake();
	untouched->Record({}, "station", { 0u }, { "Other" });
	untouched->Mute();
	station->CommitChanges();
	scene.SetSelectionDepthForTest(Scene::VIEW_LOOP);
	const auto midiModel = midiTake->GetMidiLoops().front()->Model();
	const auto audioLoop = audioTake->GetLoops().front();
	const auto pickPath = [](const std::shared_ptr<base::GuiElement>& item) {
		std::vector<unsigned char> path;
		for (const auto index : item->GlobalId()) path.push_back(static_cast<unsigned char>(index + 1u));
		return path;
	};
	const auto midiPath = pickPath(midiModel);
	const auto audioPath = pickPath(audioLoop);
	const auto down = MakeSceneTouch(TouchAction::TOUCH_DOWN, scene.CanvasPointForTest(), 1u, 2u);
	const auto up = MakeSceneTouch(TouchAction::TOUCH_UP, scene.CanvasPointForTest({5, 0}), 1u, 0u);

	scene.SetHover3d(midiPath, base::Action::MODIFIER_NONE);
	scene.OnAction(down);
	EXPECT_FALSE(midiTake->IsMuted()); // Preview only until drag/release.
    scene.OnAction(MakeSceneTouchMove(scene.CanvasPointForTest({5,0}),2u));
    ASSERT_TRUE(scene.DesiredMuteForTest({engine::GroupTargetKind::Take,station->Id(),midiTake->Id(),{}}));
    EXPECT_FALSE(midiTake->IsMuted()); ASSERT_TRUE(scene.ApplyMuteBoundaryForTest());
    EXPECT_TRUE(midiTake->IsMuted());
	EXPECT_FALSE(midiModel->IsPicking3d());
	EXPECT_FALSE(midiTake->GetMidiLoops()[1]->Model()->IsPicking3d());
    scene.SetHover3d(audioPath,base::Action::MODIFIER_NONE);
    ASSERT_TRUE(scene.DesiredMuteForTest({engine::GroupTargetKind::AudioLoop,station->Id(),audioTake->Id(),audioLoop->Id()}));
    EXPECT_FALSE(audioLoop->IsMuted()); ASSERT_TRUE(scene.ApplyMuteBoundaryForTest());
    EXPECT_TRUE(audioLoop->IsMuted());
	EXPECT_FALSE(audioLoop->IsPicking3d());
	scene.SetHover3d(midiPath, base::Action::MODIFIER_NONE);
	EXPECT_TRUE(midiTake->IsMuted()); // Revisiting never toggles a painted item.
	scene.OnAction(up);
	EXPECT_TRUE(midiModel->IsPicking3d());
	EXPECT_TRUE(midiTake->GetMidiLoops()[1]->Model()->IsPicking3d());
	EXPECT_TRUE(untouched->IsMuted());

	// The cached MIDI target must resolve its take's muted state for the next stroke.
	scene.OnAction(down);
	EXPECT_TRUE(midiTake->IsMuted());
    scene.OnAction(MakeSceneTouchMove(scene.CanvasPointForTest({5,0}),2u));
    EXPECT_FALSE(scene.DesiredMuteForTest({engine::GroupTargetKind::Take,station->Id(),midiTake->Id(),{}}));
    EXPECT_TRUE(midiTake->IsMuted()); ASSERT_TRUE(scene.ApplyMuteBoundaryForTest());
    EXPECT_FALSE(midiTake->IsMuted());
    scene.SetHover3d(audioPath,base::Action::MODIFIER_NONE);
    EXPECT_FALSE(scene.DesiredMuteForTest({engine::GroupTargetKind::AudioLoop,station->Id(),audioTake->Id(),audioLoop->Id()}));
    EXPECT_TRUE(audioLoop->IsMuted()); ASSERT_TRUE(scene.ApplyMuteBoundaryForTest());
    EXPECT_FALSE(audioLoop->IsMuted());
	EXPECT_FALSE(audioLoop->IsPicking3d());
	scene.OnAction(up);
	EXPECT_TRUE(audioLoop->IsPicking3d());
	EXPECT_TRUE(untouched->IsMuted());

	// A plain click commits the pressed target even if release occurs elsewhere.
	scene.SetHover3d(midiPath, base::Action::MODIFIER_NONE);
	scene.OnAction(down);
	scene.SetHover3d(audioPath, base::Action::MODIFIER_NONE);
    scene.OnAction(up);
    ASSERT_TRUE(scene.DesiredMuteForTest({engine::GroupTargetKind::Take,station->Id(),midiTake->Id(),{}}));
    EXPECT_FALSE(midiTake->IsMuted()); ASSERT_TRUE(scene.ApplyMuteBoundaryForTest());
    EXPECT_TRUE(midiTake->IsMuted());
	EXPECT_FALSE(audioLoop->IsMuted());
	EXPECT_TRUE(untouched->IsMuted());
}

TEST(Scene, StationMuteClickUsesAggregateTakeState) {
	SceneParams params{ base::DrawableParams(), base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	TestScene scene(params, {});
	auto station = MakeTestStation("mute-station");
	scene.AddStationForTest(station);
	auto first = station->AddTake();
	first->Record({}, "station", { 0u }, { "Keys" });
	auto second = station->AddTake();
	second->Record({ 0u }, "station", {}, {});
	station->CommitChanges();
	scene.SetSelectionDepthForTest(Scene::VIEW_STATION);
	scene.SetHover3d({ 1u }, base::Action::MODIFIER_NONE);
	const auto click = [&scene]() {
		scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, scene.CanvasPointForTest(), 1u, 2u));
		scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, scene.CanvasPointForTest(), 1u, 0u));
	};
	click();
    ASSERT_TRUE(scene.DesiredMuteForTest({engine::GroupTargetKind::Station,station->Id(),{},{}}));
    EXPECT_FALSE(first->IsMuted()); EXPECT_FALSE(second->IsMuted());
    ASSERT_TRUE(scene.ApplyMuteBoundaryForTest());
	EXPECT_TRUE(first->IsMuted());
	EXPECT_TRUE(second->IsMuted());
	EXPECT_TRUE(station->AllTakesMuted());
	click();
    EXPECT_FALSE(scene.DesiredMuteForTest({engine::GroupTargetKind::Station,station->Id(),{},{}}));
    EXPECT_TRUE(first->IsMuted()); EXPECT_TRUE(second->IsMuted());
    ASSERT_TRUE(scene.ApplyMuteBoundaryForTest());
	EXPECT_FALSE(first->IsMuted());
	EXPECT_FALSE(second->IsMuted());
	EXPECT_FALSE(station->AllTakesMuted());
}

class EditorSelectionTestData
{
public:
	static std::shared_ptr<LoopTake> AddMidiTake(const std::shared_ptr<Station>& station,
		std::initializer_list<unsigned int> channels, int populatedChannel = -1, bool controllerOnly = false)
	{
		auto take = station->AddTake(); LoopTake::MidiExportState state; state.LoopLengthSamps = 400u;
		for (const auto channel : channels)
		{
			LoopTake::MidiStreamExport stream; stream.Channel = channel; stream.Loop.LoopLengthSamps = 400u;
			if (static_cast<int>(channel) == populatedChannel)
			{
				stream.Loop.EventCount = controllerOnly ? 1u : 2u;
				stream.Loop.Events[0] = controllerOnly ? midi::MidiEvent{20u, static_cast<std::uint8_t>(0xB0u | channel), 11u, 80u}
					: midi::MidiEvent::MakeNoteOn(20u, channel, 60u, 100u);
				if (!controllerOnly) stream.Loop.Events[1] = midi::MidiEvent::MakeNoteOff(40u, channel, 60u);
			}
			state.Streams.push_back(stream);
		}
		EXPECT_TRUE(take->RestoreMidiFromExport(state)); station->CommitChanges(); return take;
	}
	static void Hover(TestScene& scene, const std::shared_ptr<base::GuiElement>& target)
	{
		std::vector<unsigned char> path;
		for (const auto index : target->GlobalId()) path.push_back(static_cast<unsigned char>(index + 1u));
		scene.SetHover3d(path, base::Action::MODIFIER_NONE);
	}
	static void PaintSelection(TestScene& scene, const std::shared_ptr<base::GuiElement>& target,
		const std::shared_ptr<base::GuiElement>& repeatSelected = {})
	{
		Hover(scene, target);
		const auto point = scene.CanvasPointForTest();
		scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, point, 0, LeftMouseButtonMask));
		// Existing additive/subtractive paint commits selection without Shift's master shortcut.
		scene.OnAction(MakeSceneTouchMove(point + utils::Position2d{5, 0}, LeftMouseButtonMask));
		if (repeatSelected) Hover(scene, repeatSelected); // Repeated Select on an already selected target is not new recency.
		scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, point + utils::Position2d{5, 0}, 0, 0u));
	}
	static void OpenKey(TestScene& scene)
	{
		KeyAction key; key.KeyChar = 69u; key.KeyActionType = KeyAction::KEY_UP;
		EXPECT_TRUE(scene.OnAction(key).IsEaten);
	}
	static void Close(TestScene& scene) { scene.CloseLoopGridEditor(); scene.SettleLoopGridEditorForTest(); }

};

TEST(Scene, EditorPrefersSelectedHoverThenRecentSelectionAndUsesHoverWithoutSelection)
{
	for (const auto depth : {Scene::VIEW_LOOPTAKE, Scene::VIEW_LOOP})
	{
		SCOPED_TRACE(::testing::Message() << "selection depth " << depth);
		SceneParams params{base::DrawableParams(), base::MoveableParams(), base::SizeableParams({1400u, 900u})};
		TestScene scene(params, {}); scene.PauseJobForTest();
		auto station = MakeTestStation("editor-hover"); scene.AddStationForTest(station);
		auto first = EditorSelectionTestData::AddMidiTake(station, {0u}, 0);
		auto recent = EditorSelectionTestData::AddMidiTake(station, {1u}, 1);
		auto unselected = EditorSelectionTestData::AddMidiTake(station, {2u}, 2);
		scene.SetSelectionDepthForTest(depth);
		EditorSelectionTestData::PaintSelection(scene, first->GetMidiLoops()[0]->Model());
		EditorSelectionTestData::PaintSelection(scene, recent->GetMidiLoops()[0]->Model());
		ASSERT_TRUE(first->IsSelected()); ASSERT_TRUE(recent->IsSelected()); ASSERT_FALSE(unselected->IsSelected());
		// Hovering an unselected take must not prevent E from opening the last selection.
		EditorSelectionTestData::Hover(scene, unselected->GetMidiLoops()[0]->Model());
		EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(recent, scene.LoopGridEditorTake());
		EditorSelectionTestData::Close(scene);
		EditorSelectionTestData::Hover(scene, first->GetMidiLoops()[0]->Model());
		EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(first, scene.LoopGridEditorTake());
		EditorSelectionTestData::Close(scene);
		first->DeSelect(); recent->DeSelect();
		EditorSelectionTestData::Hover(scene, unselected->GetMidiLoops()[0]->Model());
		EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(unselected, scene.LoopGridEditorTake());
		EXPECT_FALSE(unselected->IsSelected()); // Opening hover must not change persistent selection.
		EditorSelectionTestData::Close(scene);
		scene.SetHover3d({}, base::Action::MODIFIER_NONE);
		EditorSelectionTestData::OpenKey(scene); EXPECT_FALSE(scene.IsLoopGridEditorOpen());
		unselected->GetMidiLoops()[0]->StartRecord();
		EditorSelectionTestData::Hover(scene, unselected->GetMidiLoops()[0]->Model());
		EditorSelectionTestData::OpenKey(scene); EXPECT_FALSE(scene.IsLoopGridEditorOpen());
	}
}

TEST(Scene, AudioEditorIgnoresUnselectedHoverUntilSelectionIsEmpty)
{
	for (const auto depth : {Scene::VIEW_LOOPTAKE, Scene::VIEW_LOOP})
	{
		SCOPED_TRACE(::testing::Message() << "selection depth " << depth);
		SceneParams params{base::DrawableParams(), base::MoveableParams(), base::SizeableParams({1400u, 900u})};
		TestScene scene(params, {}); scene.PauseJobForTest();
		auto station = MakeTestStation("audio-editor-hover"); scene.AddStationForTest(station);
		const auto addAudioTake = [&station]() {
			auto take = station->AddTake();
			const auto loop = take->AddLoop(0u, station->Name()); loop->Record();
			std::vector<float> samples(constants::MaxLoopFadeSamps + 400u, 0.25f);
			base::AudioWriteRequest write; write.samples = samples.data(); write.numSamps = static_cast<unsigned int>(samples.size());
			write.stride = 1; write.fadeCurrent = 0.0f; write.fadeNew = 1.0f; write.source = base::Audible::AUDIOSOURCE_ADC;
			loop->OnBlockWrite(write, 0); loop->EndWrite(write.numSamps, true); loop->Play(0u, 400u, false);
			station->CommitChanges(); EXPECT_TRUE(loop->CanEditAudioSource());
			return take;
		};
		auto first = addAudioTake(), recent = addAudioTake(), unselected = addAudioTake();
		const auto firstLoop = first->GetLoops()[0], recentLoop = recent->GetLoops()[0], hoveredLoop = unselected->GetLoops()[0];
		scene.SetSelectionDepthForTest(depth);
		EditorSelectionTestData::PaintSelection(scene, firstLoop);
		EditorSelectionTestData::PaintSelection(scene, recentLoop);
		ASSERT_TRUE(first->IsSelected()); ASSERT_TRUE(recent->IsSelected()); ASSERT_FALSE(unselected->IsSelected());
		EditorSelectionTestData::Hover(scene, hoveredLoop);
		EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(recent, scene.LoopGridEditorTake());
		EXPECT_EQ(recentLoop, scene.LoopGridEditorAudioLoop());
		EditorSelectionTestData::Close(scene);
		EditorSelectionTestData::Hover(scene, firstLoop);
		EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(first, scene.LoopGridEditorTake());
		EXPECT_EQ(firstLoop, scene.LoopGridEditorAudioLoop());
		EditorSelectionTestData::Close(scene);
		first->DeSelect(); recent->DeSelect();
		EditorSelectionTestData::Hover(scene, hoveredLoop);
		EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(unselected, scene.LoopGridEditorTake());
		EXPECT_EQ(hoveredLoop, scene.LoopGridEditorAudioLoop()); EXPECT_FALSE(unselected->IsSelected());
	}
}

TEST(Scene, EditorUsesCommittedRecentSelectionAcrossLifecycle)
{
	SceneParams params{base::DrawableParams(), base::MoveableParams(), base::SizeableParams({1400u, 900u})};
	TestScene scene(params, {}); scene.PauseJobForTest();
	auto stationA = MakeTestStation("recent-A"), stationB = MakeTestStation("recent-B");
	scene.AddStationForTest(stationA); scene.AddStationForTest(stationB);
	stationB->SetIndex(1u); // Test-only AddStation does not perform a rig membership reindex.
	auto a = EditorSelectionTestData::AddMidiTake(stationA, {0u});
	auto aggregate = EditorSelectionTestData::AddMidiTake(stationA, {8u}); aggregate->Select();
	auto b = EditorSelectionTestData::AddMidiTake(stationB, {4u}, 4);
	scene.SetSelectionDepthForTest(Scene::VIEW_LOOPTAKE);
	EditorSelectionTestData::PaintSelection(scene, a->GetMidiLoops()[0]->Model());
	EditorSelectionTestData::PaintSelection(scene, b->GetMidiLoops()[0]->Model(), a->GetMidiLoops()[0]->Model());
	ASSERT_TRUE(a->IsSelected()); ASSERT_TRUE(b->IsSelected()); ASSERT_TRUE(aggregate->IsSelected());
	scene.SetHover3d({}, base::Action::MODIFIER_NONE);
	EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(b, scene.LoopGridEditorTake());
	EXPECT_EQ(5u, midi::LoopGridEditorTestAccess::DisplayedChannel(scene.EditorForTest()));
	EditorSelectionTestData::Close(scene);
	// Replay an exclusive command with the same final selection in the opposite order.
	// This must not manufacture A as more recent than B.
	scene.ReplayExclusiveSelectionForTest(b, a); aggregate->Select();
	EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(b, scene.LoopGridEditorTake());
	EditorSelectionTestData::Close(scene);
	EditorSelectionTestData::Hover(scene, a->GetMidiLoops()[0]->Model());
	EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(a, scene.LoopGridEditorTake());
	EditorSelectionTestData::Close(scene);
	// A group recall reselects B without inventing recency for its old selection.
	scene.SelectionGroupForTest(GroupCommand::Store);
	EditorSelectionTestData::PaintSelection(scene, b->GetMidiLoops()[0]->Model()); ASSERT_FALSE(b->IsSelected());
	scene.SelectionGroupForTest(GroupCommand::RecallOrStore); ASSERT_TRUE(b->IsSelected());
	scene.SetHover3d({}, base::Action::MODIFIER_NONE);
	EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(a, scene.LoopGridEditorTake());
	EditorSelectionTestData::Close(scene);
	EditorSelectionTestData::PaintSelection(scene, b->GetMidiLoops()[0]->Model()); ASSERT_FALSE(b->IsSelected());
	EditorSelectionTestData::PaintSelection(scene, b->GetMidiLoops()[0]->Model()); ASSERT_TRUE(b->IsSelected());
	scene.ReverseStationsForTest(); scene.SetHover3d({}, base::Action::MODIFIER_NONE);
	EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(b, scene.LoopGridEditorTake());
	EditorSelectionTestData::Close(scene);
	b->GetMidiLoops()[0]->StartRecord(); // A recent incomplete stream must not block an older playable target.
	EditorSelectionTestData::Hover(scene, b->GetMidiLoops()[0]->Model());
	EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(a, scene.LoopGridEditorTake());
	EditorSelectionTestData::Close(scene);
	scene.RemoveStationForTest(stationB); // Externally retained B must not follow a reused hierarchy index.
	scene.SetHover3d({}, base::Action::MODIFIER_NONE);
	EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(a, scene.LoopGridEditorTake());
	EditorSelectionTestData::Close(scene);
	// Ordinary close preserves history; an explicit session-history reset leaves ambiguous aggregate selection alone.
	scene.EditorForTest().ClearSelectionHistory();
	EXPECT_EQ(0u, midi::LoopGridEditorTestAccess::SelectionHistorySize(scene.EditorForTest()));
	EditorSelectionTestData::OpenKey(scene); EXPECT_FALSE(scene.IsLoopGridEditorOpen());
	EXPECT_EQ("Select or hover a completed loop to edit", midi::LoopGridEditorTestAccess::Feedback(scene.EditorForTest()));
	a->DeSelect(); aggregate->DeSelect();
	EditorSelectionTestData::OpenKey(scene); EXPECT_FALSE(scene.IsLoopGridEditorOpen());
	EXPECT_EQ("Select or hover a completed loop to edit", midi::LoopGridEditorTestAccess::Feedback(scene.EditorForTest()));
}

TEST(Scene, EditorTakeEntryPrefersEligibleChannelFiveWhileLeafAndManualChoiceStayExplicit)
{
	SceneParams params{base::DrawableParams(), base::MoveableParams(), base::SizeableParams({1400u, 900u})};
	TestScene scene(params, {}); scene.PauseJobForTest();
	auto station = MakeTestStation("channel-five"); scene.AddStationForTest(station);
	auto take = EditorSelectionTestData::AddMidiTake(station, {0u, 4u, 7u}, 4, true);
	const auto empty = take->GetMidiLoops()[0], populated = take->GetMidiLoops()[1];
	scene.SetSelectionDepthForTest(Scene::VIEW_LOOPTAKE);
	EditorSelectionTestData::PaintSelection(scene, empty->Model());
	ASSERT_TRUE(take->IsSelected());
	EditorSelectionTestData::Hover(scene, empty->Model()); // Take-level empty channel 1 does not hide CC-only channel 5.
	EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(populated, scene.LoopGridEditorMidiLoop());
	EXPECT_EQ(5u, midi::LoopGridEditorTestAccess::DisplayedChannel(scene.EditorForTest()));
	EXPECT_TRUE(scene.EditorForTest().SelectMidiChannel(1u)); EXPECT_EQ(empty, scene.LoopGridEditorMidiLoop());
	EXPECT_EQ(1u, midi::LoopGridEditorTestAccess::DisplayedChannel(scene.EditorForTest()));
	EditorSelectionTestData::Close(scene);
	scene.SetSelectionDepthForTest(Scene::VIEW_LOOP);
	EditorSelectionTestData::Hover(scene, empty->Model());
	EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(empty, scene.LoopGridEditorMidiLoop());
	EXPECT_EQ(1u, midi::LoopGridEditorTestAccess::DisplayedChannel(scene.EditorForTest()));
	EditorSelectionTestData::Close(scene);
	// New session starts without any selection recency from this editor.
	TestScene replacement(params, {}); replacement.PauseJobForTest();
	auto replacementStation = MakeTestStation("replacement"); replacement.AddStationForTest(replacementStation);
	EditorSelectionTestData::AddMidiTake(replacementStation, {0u})->Select();
	EditorSelectionTestData::AddMidiTake(replacementStation, {4u})->Select();
	EditorSelectionTestData::OpenKey(replacement); EXPECT_FALSE(replacement.IsLoopGridEditorOpen());
}

TEST(Scene, MixedTakeEditorDefaultsToMidiButExplicitAudioHoverRemainsEligible)
{
	SceneParams params{base::DrawableParams(), base::MoveableParams(), base::SizeableParams({1400u, 900u})};
	TestScene scene(params, {}); scene.PauseJobForTest();
	auto station = MakeTestStation("mixed-editor"); scene.AddStationForTest(station);
	auto take = EditorSelectionTestData::AddMidiTake(station, {0u, 4u, 7u}, 4);
	const auto audio = take->AddLoop(0u, station->Name()); audio->Record();
	std::vector<float> samples(constants::MaxLoopFadeSamps + 400u, 0.25f);
	base::AudioWriteRequest write; write.samples = samples.data(); write.numSamps = static_cast<unsigned int>(samples.size());
	write.stride = 1; write.fadeCurrent = 0.0f; write.fadeNew = 1.0f; write.source = base::Audible::AUDIOSOURCE_ADC;
	audio->OnBlockWrite(write, 0); audio->EndWrite(write.numSamps, true); audio->Play(0u, 400u, false);
	station->CommitChanges(); ASSERT_TRUE(audio->CanEditAudioSource());
	scene.SetSelectionDepthForTest(Scene::VIEW_LOOPTAKE);
	EditorSelectionTestData::PaintSelection(scene, take->GetMidiLoops()[0]->Model());
	scene.SetHover3d({}, base::Action::MODIFIER_NONE);
	EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(take->GetMidiLoops()[1], scene.LoopGridEditorMidiLoop());
	EXPECT_EQ(5u, midi::LoopGridEditorTestAccess::DisplayedChannel(scene.EditorForTest()));
	EditorSelectionTestData::Close(scene);
	EditorSelectionTestData::Hover(scene, audio);
	EditorSelectionTestData::OpenKey(scene); EXPECT_EQ(audio, scene.LoopGridEditorAudioLoop());
	EditorSelectionTestData::Close(scene);
	// An incomplete populated stream cannot block the next eligible wired stream.
	take->GetMidiLoops()[1]->StartRecord();
	EditorSelectionTestData::Hover(scene, take->GetMidiLoops()[1]->Model());
	EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(take->GetMidiLoops()[0], scene.LoopGridEditorMidiLoop());
	EXPECT_EQ(1u, midi::LoopGridEditorTestAccess::DisplayedChannel(scene.EditorForTest()));
}

TEST(Scene, MidiStreamSelectionPreservesPickedEditorIdentity) {
	SceneParams sceneParams{ base::DrawableParams(), base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	TestScene scene(sceneParams, {});
	auto station = MakeTestStation("editor-midi-aggregate");
	scene.AddStationForTest(station);
	auto take = station->AddTake();
	LoopTake::MidiExportState state;
	state.LoopLengthSamps = 400u;
	for (unsigned int channel = 0u; channel < 2u; ++channel)
	{
		LoopTake::MidiStreamExport stream;
		stream.Channel = channel;
		stream.Loop.LoopLengthSamps = 400u;
		stream.Loop.EventCount = 2u;
		stream.Loop.Events[0] = midi::MidiEvent::MakeNoteOn(20u, channel, 60u, 100u);
		stream.Loop.Events[1] = midi::MidiEvent::MakeNoteOff(40u, channel, 60u);
		state.Streams.push_back(stream);
	}
	ASSERT_TRUE(take->RestoreMidiFromExport(state));
	station->CommitChanges();
	const auto& midiLoops = take->GetMidiLoops();
	ASSERT_EQ(2u, midiLoops.size());
	scene.SetSelectionDepthForTest(Scene::VIEW_LOOP);
	std::vector<unsigned char> pickPath;
	for (const auto index : midiLoops[1]->Model()->GlobalId())
		pickPath.push_back(static_cast<unsigned char>(index + 1u));
	scene.SetHover3d(pickPath, base::Action::MODIFIER_NONE);
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, scene.CanvasPointForTest(), 0, LeftMouseButtonMask));
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, scene.CanvasPointForTest(), 0u, 0u));
	EXPECT_FALSE(midiLoops[0]->Model()->IsSelected());
	EXPECT_TRUE(midiLoops[1]->Model()->IsSelected());

	std::shared_ptr<LoopTake> candidateTake;
	std::shared_ptr<Loop> audioLoop;
	std::shared_ptr<midi::MidiLoop> midiLoop;
	ASSERT_TRUE(scene.FindLoopGridEditorCandidateForTest(candidateTake, audioLoop, midiLoop));
	EXPECT_EQ(midiLoops[1], midiLoop);
	// Keep the same picker ID after the click: the next drag must start in
	// subtractive paint mode using the newly selected state.
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, scene.CanvasPointForTest(), 0, LeftMouseButtonMask));
	scene.OnAction(MakeSceneTouchMove(scene.CanvasPointForTest({5, 0}), LeftMouseButtonMask));
	EXPECT_FALSE(midiLoops[0]->Model()->IsSelected());
	EXPECT_FALSE(midiLoops[1]->Model()->IsSelected());
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, scene.CanvasPointForTest({5, 0}), 0, 0u));
	// Re-select to exercise the no-hover editor fallback separately.
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, scene.CanvasPointForTest(), 0, LeftMouseButtonMask));
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, scene.CanvasPointForTest(), 0, 0u));
	scene.SetHover3d({}, base::Action::MODIFIER_NONE);
	ASSERT_TRUE(scene.FindLoopGridEditorCandidateForTest(candidateTake, audioLoop, midiLoop));
	EXPECT_EQ(midiLoops[1], midiLoop);
}

TEST(Scene, MidiEditorDefaultsToFirstPopulatedWiredChannel) {
	SceneParams params{ base::DrawableParams(), base::MoveableParams(),
		base::SizeableParams({ 1400u, 900u }) };
	TestScene scene(params, {});
	auto station = MakeTestStation("editor-midi-default-channel");
	scene.AddStationForTest(station);
	auto take = station->AddTake();
	LoopTake::MidiExportState state;
	state.LoopLengthSamps = 400u;
	for (const unsigned int channel : {4u, 1u, 7u}) {
		LoopTake::MidiStreamExport stream;
		stream.Channel = channel;
		stream.Loop.LoopLengthSamps = 400u;
		state.Streams.push_back(stream);
	}
	ASSERT_TRUE(take->RestoreMidiFromExport(state));
	station->CommitChanges();
	take->Select();
	const auto& loops = take->GetMidiLoops();
	for (const auto& loop : loops) loop->Model()->Select();
	std::shared_ptr<LoopTake> candidateTake;
	std::shared_ptr<Loop> audioLoop;
	std::shared_ptr<midi::MidiLoop> candidate;
	ASSERT_TRUE(scene.FindLoopGridEditorCandidateForTest(candidateTake, audioLoop, candidate));
	EXPECT_EQ(loops[0], candidate); // All empty: first wired, not lowest channel number.
	EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(loops[0], scene.LoopGridEditorMidiLoop());
	EXPECT_EQ(5u, midi::LoopGridEditorTestAccess::DisplayedChannel(scene.EditorForTest()));
	EditorSelectionTestData::Close(scene);
	const std::array events{midi::MidiEvent::MakeNoteOn(20u, 7u, 60u, 100u),
		midi::MidiEvent::MakeNoteOff(40u, 7u, 60u)};
	loops[2]->ReplaceRecordedEvents(events.data(), events.size(), 400u);
	ASSERT_TRUE(scene.FindLoopGridEditorCandidateForTest(candidateTake, audioLoop, candidate));
	EXPECT_EQ(loops[2], candidate);
	loops[1]->ReplaceRecordedEvents(events.data(), events.size(), 400u);
	ASSERT_TRUE(scene.FindLoopGridEditorCandidateForTest(candidateTake, audioLoop, candidate));
	EXPECT_EQ(loops[1], candidate);
	EditorSelectionTestData::OpenKey(scene); ASSERT_EQ(loops[1], scene.LoopGridEditorMidiLoop());
	EXPECT_EQ(2u, midi::LoopGridEditorTestAccess::DisplayedChannel(scene.EditorForTest()));
	EditorSelectionTestData::Close(scene);
	std::vector<unsigned char> path;
	for (const auto index : loops[0]->Model()->GlobalId())
		path.push_back(static_cast<unsigned char>(index + 1u));
	scene.SetSelectionDepthForTest(Scene::VIEW_LOOP);
	scene.SetHover3d(path, base::Action::MODIFIER_NONE);
	ASSERT_TRUE(scene.FindLoopGridEditorCandidateForTest(candidateTake, audioLoop, candidate));
	EXPECT_EQ(loops[0], candidate); // Explicit loop hover retains that stream, even when empty.
}

TEST(CameraView, StationInteriorObservesRevisionWhenStationShiftsIndex) {
	graphics::Camera camera(graphics::CameraParams(base::MoveableParams(), 0u));
	const auto removedIdentity = std::make_shared<int>(1);
	const auto shiftedIdentity = std::make_shared<int>(2);
	const utils::Position3d shiftedPosition{ 300.0f, 0.0f, 0.0f };
	camera.RegisterStation(0u, removedIdentity, 0u);
	camera.RegisterStation(1u, shiftedIdentity, 0u);
	camera.CycleView({}, {}, {}, {}, {}, true);

	camera.ObserveStation(0u, shiftedIdentity, 1u, shiftedPosition);
	camera.CompleteStationObservation(1u, shiftedPosition);
	for (unsigned int tick = 0u; tick < 8u; ++tick)
		camera.TickBackgroundDrag(0.05f);
	EXPECT_FLOAT_EQ(300.0f, camera.CurrentPose().Eye.X);
}

TEST(CameraView, StationResetUpdatesLoopTakeRevision) {
	auto station = MakeTestStation("station-reset");
	station->AddTake();
	const auto revision = station->LoopTakeRevision();
	station->Reset();
	EXPECT_GT(station->LoopTakeRevision(), revision);
	EXPECT_TRUE(station->GetLoopTakeSnapshot().empty());
	EXPECT_EQ(0u, station->NumTakes());
	station->CommitChanges();
	EXPECT_TRUE(station->GetLoopTakeSnapshot().empty());
	EXPECT_EQ(0u, station->NumTakes());
}

TEST(Trigger, TriggerFromFileRejectsInvalidMidiBindingSpecsFromNonJsonCallers) {
	auto trigStruct = MakeMidiRigTrigger("TrigMidi");
	trigStruct.ControlBindings.Activate.front().Press.Code = 128u;

	TriggerParams trigParams;
	trigParams.DebounceMs = 0u;
	auto trigger = Trigger::FromFile(trigParams, trigStruct);

	EXPECT_FALSE(trigger.has_value());
}

// Regression: trigger-driven engine mutation from the job thread (MIDI/serial

// ---- Scene reset tests: key, MIDI, and serial trigger paths -------------

TEST(SceneReset, ConnectedEmptyPreservesTimingAndEachDisconnectClearsOnce) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams() };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);
	scene.PauseJobForTest();

	scene.SeedTimingForTest();
	scene.ObserveTimingAvailabilityForTest(true, 1u);
	scene.PumpEmptyLocalContentForTest();
	EXPECT_TRUE(scene.HasTimingForTest());
	EXPECT_FALSE(scene.IsSceneResetForTest());

	scene.ObserveTimingAvailabilityForTest(false, 1u);
	scene.PumpEmptyLocalContentForTest();
	EXPECT_FALSE(scene.HasTimingForTest());
	EXPECT_TRUE(scene.IsSceneResetForTest());

	scene.SeedTimingForTest();
	ASSERT_TRUE(scene.HasTimingForTest());
	scene.PumpEmptyLocalContentForTest();
	EXPECT_TRUE(scene.HasTimingForTest());

	// A fresh physical epoch while still empty preserves newly accepted timing,
	// and its later loss forms one new clear edge.
	scene.ObserveTimingAvailabilityForTest(true, 2u);
	scene.PumpEmptyLocalContentForTest();
	EXPECT_TRUE(scene.HasTimingForTest());
	EXPECT_FALSE(scene.IsSceneResetForTest());
	scene.ObserveTimingAvailabilityForTest(false, 2u);
	scene.PumpEmptyLocalContentForTest();
	EXPECT_FALSE(scene.HasTimingForTest());
	EXPECT_TRUE(scene.IsSceneResetForTest());
}

// FAILS before fix: _DispatchMidiTriggerEvent never called Reset() when ditch

class StereoCaptureSampleSink : public base::MultiAudioSink
{
public:
	void OnBlockWriteChannel(unsigned int channel, const base::AudioWriteRequest& request, int) override
	{
		if (channel < 2u && request.numSamps)
			Samples[channel] = request.fadeNew * request.samples[0] + request.fadeCurrent * Samples[channel];
	}
	std::array<float, 2> Samples{ 0.0f, 0.0f };
};

TEST(Trigger, PreparedStereoEnvelopeAdvancesOncePerCaptureBlock)
{
	auto mixer = std::make_shared<audio::AudioMixer>(Trigger::GetOverdubMixerParams({ 0u, 1u }));
	mixer->SetUnmutedLevel(1.0);
	auto writer = Trigger::CreateBounceWriter(mixer);
	auto sink = std::make_shared<StereoCaptureSampleSink>();
	std::array<float, 64> samples;
	samples.fill(1.0f);
	mixer->SetUnmutedLevel(0.0);
	for (unsigned int block = 0u; block < 200u; ++block)
	{
		const auto before = mixer->Level();
		sink->Samples.fill(0.0f);
		writer->BeginCaptureBlock(64u);
		writer->WriteBlock(sink, samples.data(), 64u, 0u);
		writer->WriteBlock(sink, samples.data(), 64u, 1u);
		EXPECT_DOUBLE_EQ(before, mixer->Level());
		EXPECT_FLOAT_EQ(sink->Samples[0], sink->Samples[1]);
		EXPECT_FLOAT_EQ(static_cast<float>(before), sink->Samples[0]);
		writer->EndCaptureBlock(64u);
	}
	EXPECT_LT(mixer->Level(), 0.1);
}

TEST(Trigger, NewOverdubUsesIndependentWriterWhileOldDelayedPunchDrains)
{
	auto source = std::make_shared<TestTriggerPunchTarget>();
	auto target = std::make_shared<TestTriggerPunchTarget>();
	auto receiver = std::make_shared<SequenceTriggerReceiver>(source, target);
	auto trigger = MakeDefaultTrigger(receiver, 0u);
	io::UserConfig cfg;
	cfg.Audio = { "", 48000, 256, 256, 0, 2, 2, 2 };
	cfg.Loop = { 0 };
	cfg.Trigger = { 64, 0 };
	base::Action action;
	auto press = [&](bool activate, bool down)
	{
		ASSERT_TRUE(trigger->QueueExternalControlAction(activate, down, action).IsEaten);
		TickAndComplete(trigger, 0u, cfg);
	};
	press(false, true);
	press(true, true);
	press(true, false);
	press(true, true);
	ASSERT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
	press(true, false);
	press(false, true);
	press(true, true);
	press(true, false);
	ASSERT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
	auto oldWriter = receiver->Actions().front().OverdubWriter;
	ASSERT_NE(nullptr, oldWriter);
	press(false, true);
	press(true, true);
	ASSERT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
	std::shared_ptr<base::BounceWriter> newWriter;
	for (const auto& request : receiver->Actions())
		if (request.ActionType == TriggerAction::TRIGGER_OVERDUB_START) newWriter = request.OverdubWriter;
	ASSERT_NE(nullptr, newWriter);
	EXPECT_NE(oldWriter, newWriter);
	trigger->OnTick(GetTime(), cfg.TriggerLoopAlignmentSamps(), cfg, std::nullopt);
	EXPECT_EQ(1u, target->PunchInCount);
	EXPECT_EQ(1u, target->PunchOutCount);
	EXPECT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
	press(true, false);
	press(true, true);
	trigger->OnTick(GetTime(), cfg.TriggerLoopAlignmentSamps(), cfg, std::nullopt);
	auto oldSink = std::make_shared<StereoCaptureSampleSink>();
	auto newSink = std::make_shared<StereoCaptureSampleSink>();
	std::array<float, 64> samples;
	samples.fill(1.0f);
	for (unsigned int block = 0u; block < 200u; ++block)
	{
		oldSink->Samples.fill(0.0f);
		newSink->Samples.fill(0.0f);
		oldWriter->BeginCaptureBlock(64u);
		newWriter->BeginCaptureBlock(64u);
		for (unsigned int channel = 0u; channel < 2u; ++channel)
		{
			oldWriter->WriteBlock(oldSink, samples.data(), 64u, channel);
			newWriter->WriteBlock(newSink, samples.data(), 64u, channel);
		}
		oldWriter->EndCaptureBlock(64u);
		newWriter->EndCaptureBlock(64u);
		EXPECT_FLOAT_EQ(oldSink->Samples[0], oldSink->Samples[1]);
		EXPECT_FLOAT_EQ(newSink->Samples[0], newSink->Samples[1]);
		EXPECT_FLOAT_EQ(1.0f, oldSink->Samples[0]);
	}
	EXPECT_LT(newSink->Samples[0], 0.1f);

}

TEST(Trigger, RemovedAndRejectedSessionsDoNotExhaustPreparedCapacity)
{
	for (const auto accepts : { false, true })
	{
		auto receiver = std::make_shared<ConfigurableTriggerReceiver>(accepts);
		auto trigger = MakeDefaultTrigger(receiver, 0u);
		base::Action action;
		auto press = [&](bool activate, bool down)
		{
			ASSERT_TRUE(trigger->QueueExternalControlAction(activate, down, action).IsEaten);
			TickAndComplete(trigger);
		};
		for (unsigned int session = 0u; session < 130u; ++session)
		{
			press(true, true);
			EXPECT_EQ(accepts ? engine::TRIGSTATE_RECORDING : engine::TRIGSTATE_DEFAULT, trigger->GetState());
			press(true, false);
			if (accepts) { press(false, true); press(false, false); }
			EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
		}
		EXPECT_TRUE(trigger->GetTakes().empty());
	}
}

TEST(Trigger, TwoAudioOrMixedTailsFinishIndependentlyWhileNewestCaptureStaysLive)
{
	for (const bool mixed : { false, true })
	{
		SCOPED_TRACE(mixed ? "mixed" : "audio");
		StationParams stationParams;
		stationParams.Name = "independent-tails";
		stationParams.Size = { 100u, 100u };
		audio::MergeMixBehaviourParams merge;
		auto station = std::make_shared<Station>(stationParams, Station::GetMixerParams(stationParams.Size, merge));
		station->SetAllowedMidiChannels({ 1u });
		TriggerParams params;
		params.InputChannels = { 0u, 1u };
		if (mixed) params.MidiInputDevices = { "Keys" };
		auto trigger = std::make_shared<Trigger>(params);
		trigger->SetReceiver(station);
		io::UserConfig cfg{};
		cfg.Loop = { 0u };
		base::Action action;
		std::uint32_t boundary = 0u;
		auto press = [&](bool down)
		{
			ASSERT_TRUE(trigger->QueueExternalControlAction(true, down, action).IsEaten);
			station->BeginCaptureAudioBoundary(boundary, boundary, boundary);
			trigger->OnTick(GetTime(), 0u, cfg, std::nullopt, 0u, boundary);
			CompleteQueuedStructuralAction(trigger, cfg);
			station->CommitChanges();
		};
		for (unsigned int recording = 0u; recording < 2u; ++recording)
		{
			press(true); press(false);
			trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
			boundary += 64u;
			press(true); press(false);
		}
		press(true); press(false);
		const auto takes = station->GetLoopTakes();
		ASSERT_EQ(3u, takes.size());
		EXPECT_EQ(LoopTake::STATE_PLAYINGRECORDING, takes[0]->TakeState());
		EXPECT_EQ(LoopTake::STATE_PLAYINGRECORDING, takes[1]->TakeState());
		EXPECT_EQ(LoopTake::STATE_RECORDING, takes[2]->TakeState());
		for (unsigned int tail = 0u; tail < 2u; ++tail)
		{
			std::array<float, 256u> silence{};
			base::AudioWriteRequest request;
			request.samples = silence.data();
			request.numSamps = static_cast<unsigned int>(silence.size());
			request.stride = 1u;
			request.source = base::Audible::AUDIOSOURCE_ADC;
			const auto sourceAge = takes[tail]->CaptureTiming().SourceAgeSamps;
			ASSERT_LT(sourceAge, constants::MaxLoopBufferSize);
			// The frozen source age includes the unused 200ms history reserve;
			// the legacy fade-only duration is not a source-coverage deadline.
			for (std::uint32_t elapsed = 0u; elapsed < sourceAge + 256u; elapsed += 256u)
			{
				takes[tail]->BeginCaptureAudioBoundary(boundary + elapsed, boundary + elapsed, boundary + elapsed);
				for (unsigned int channel = 0u; channel < 2u; ++channel)
					takes[tail]->OnBlockWriteChannel(channel, request, 0);
				takes[tail]->EndMultiWrite(256u, true, base::Audible::AUDIOSOURCE_ADC);
			}
			if (mixed) station->CompleteMidiIngressPump(boundary + sourceAge + 256u);
			bool completed = false;
			for (const auto& job : takes[tail]->CommitChanges())
				if (job.JobActionType == actions::JobAction::JOB_ENDRECORDING)
				{
					EXPECT_TRUE(takes[tail]->OnAction(job).IsEaten);
					completed = true;
				}
			EXPECT_TRUE(completed);
			EXPECT_EQ(LoopTake::STATE_PLAYING, takes[tail]->TakeState());
			EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
			EXPECT_EQ(LoopTake::STATE_RECORDING, takes[2]->TakeState());
		}
	}
}

TEST(Trigger, PunchAdmissionReservesDelayedAndStructuralReleaseCapacity)
{
	auto source = std::make_shared<TestTriggerPunchTarget>();
	auto target = std::make_shared<TestTriggerPunchTarget>();
	auto receiver = std::make_shared<SequenceTriggerReceiver>(source, target);
	auto trigger = MakeDefaultTrigger(receiver, 0u);
	io::UserConfig cfg;
	cfg.Audio = { "", 48000, 256, 256, 0, 2, 2, 2 };
	cfg.Trigger = { 1000000u, 0u };
	base::Action action;
	trigger->QueueExternalControlAction(false, true, action);
	TickAndComplete(trigger, 0u, cfg);
	trigger->QueueExternalControlAction(true, true, action);
	TickAndComplete(trigger, 0u, cfg);
	trigger->QueueExternalControlAction(true, false, action);
	trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
	unsigned int admitted = 0u;
	for (unsigned int attempt = 0u; attempt < 40u; ++attempt)
	{
		trigger->QueueExternalControlAction(true, true, action);
		trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
		if (trigger->GetState() == engine::TRIGSTATE_PUNCHEDIN) ++admitted;
		trigger->QueueExternalControlAction(true, false, action);
		trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
		EXPECT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
	}
	EXPECT_GT(admitted, 0u);
	EXPECT_LT(admitted, 40u);
	trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
	trigger->OnTick(GetTime(), cfg.TriggerLoopAlignmentSamps(), cfg, std::nullopt);
	EXPECT_EQ(admitted, target->PunchInCount);
	EXPECT_EQ(admitted, target->PunchOutCount);
	EXPECT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
}

TEST(Trigger, RejectedDitchReleasesRollbackCapacityAfterRestoredCommandsDrain)
{
	auto receiver = std::make_shared<ConfigurableTriggerReceiver>(true, actions::DitchDisposition::Failed);
	auto trigger = MakeDefaultTrigger(receiver, 0u);
	io::UserConfig cfg;
	cfg.Audio = { "", 48000, 256, 256, 0, 2, 2, 2 };
	cfg.Trigger = { 1000000u, 0u };
	base::Action action;
	auto press = [&](bool activate, bool down)
	{
		ASSERT_TRUE(trigger->QueueExternalControlAction(activate, down, action).IsEaten);
		TickAndComplete(trigger, 0u, cfg);
	};
	press(false, true);
	press(true, true);
	press(true, false);
	for (unsigned int pair = 0u; pair < 32u; ++pair)
	{
		press(true, true);
		ASSERT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
		press(true, false);
	}
	// This receiver rejects ditch; all delayed commands must be restored.
	press(false, true);
	press(false, false);
	ASSERT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
	trigger->OnTick(GetTime(), cfg.TriggerLoopAlignmentSamps(),
		cfg, std::nullopt);
	press(true, true);
	EXPECT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
	press(true, false);
	EXPECT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
}

TEST(Trigger, ContextualKeyboardCompletesOnlyAdmittedOrdinaryAndInverseReleases)
{
    for (const bool inverse : { false, true })
    for (const bool modalStillOpen : { false, true })
    {
        auto receiver = std::make_shared<SequenceTriggerReceiver>();
        engine::DualBinding binding;
        binding.SetDown(engine::TriggerBinding(engine::TRIGGER_KEY, ActivateChar, inverse ? 0u : 1u), true);
        TriggerParams params;
        params.Activate = { binding };
        auto trigger = std::make_shared<Trigger>(params);
        trigger->SetReceiver(receiver);
        engine::RigSnapshot rig;
        rig.Revision = 1u;
        engine::RigSnapshotTrigger runtime;
        runtime.Id = "stable-trigger";
        runtime.Instance = trigger;
        rig.Triggers = { runtime };
        rig.InputDispatch.KeyboardTriggers = { trigger };
        engine::ContextualKeyboardInput keyboard;
        engine::RigTriggerInputGate gate;
        ASSERT_TRUE(gate.Open(rig.Revision));
        KeyAction key;
        key.SetActionTime(GetTime());
        key.KeyChar = ActivateChar;
        key.KeyActionType = inverse ? KeyAction::KEY_UP : KeyAction::KEY_DOWN;
        std::optional<engine::KeyboardTriggerReceipt> receipt;
        ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, rig.Revision,
            engine::TRIGGER_KEY, ActivateChar, inverse ? 0u : 1u, key, {},
            std::nullopt, std::nullopt, &receipt).IsEaten);
        ASSERT_TRUE(receipt);
        keyboard.Record(rig, runtime, *receipt);
        keyboard.Record(rig, runtime, *receipt); // Repeat admission occupies one slot.
        EXPECT_EQ(1u, keyboard.Outstanding());
        TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
        ASSERT_TRUE(trigger->IsActivateInputDown());
        ASSERT_TRUE(gate.RequestCloseFromUi(rig.Revision));
        key.KeyActionType = inverse ? KeyAction::KEY_DOWN : KeyAction::KEY_UP;
        keyboard.Observe(key, modalStillOpen, gate.TryAcceptUi(rig.Revision));
        EXPECT_FALSE(gate.TryAcceptUi(rig.Revision));
        EXPECT_EQ(1u, keyboard.Outstanding());
        TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
        EXPECT_TRUE(trigger->IsActivateInputDown());
        // A name-only accepted revision preserves stable instance and binding identity.
        trigger->SetName("renamed");
        rig.Revision = 2u;
        ASSERT_TRUE(gate.Open(rig.Revision));
        ASSERT_TRUE(gate.TryAcceptUi(rig.Revision));
        keyboard.Flush(rig, key);
        EXPECT_EQ(0u, keyboard.Outstanding());
        TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
        EXPECT_FALSE(trigger->IsActivateInputDown());
        keyboard.Flush(rig, key);
        TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
        EXPECT_FALSE(trigger->IsActivateInputDown());
        // Swallowed modal presses cannot produce a newly configured inverse attack on close.
        key.KeyActionType = KeyAction::KEY_DOWN;
        keyboard.Observe(key, true);
        key.KeyActionType = KeyAction::KEY_UP;
        EXPECT_TRUE(keyboard.Observe(key, false));
        EXPECT_FALSE(keyboard.Observe(key, false));
        auto wrongSignature = *receipt;
        wrongSignature.Down.Value += 1u;
        EXPECT_FALSE(trigger->QueueAdmittedKeyboardRelease(wrongSignature, rig.Revision, key));
        key.KeyActionType = inverse ? KeyAction::KEY_UP : KeyAction::KEY_DOWN;
        ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, rig.Revision,
            engine::TRIGGER_KEY, ActivateChar, inverse ? 0u : 1u, key, {},
            std::nullopt, std::nullopt, &receipt).IsEaten);
        ASSERT_TRUE(receipt);
        keyboard.Record(rig, runtime, *receipt);
        TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
        ASSERT_TRUE(trigger->IsActivateInputDown());
        if (!inverse)
        {
            // An admitted press repeats inside a modal; its release arrives after close.
            keyboard.Observe(key, true);
            key.KeyActionType = KeyAction::KEY_UP;
            EXPECT_TRUE(keyboard.Observe(key, false, true));
            keyboard.Flush(rig, key);
            TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
            EXPECT_FALSE(trigger->IsActivateInputDown());
            key.KeyActionType = KeyAction::KEY_DOWN;
            ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, rig.Revision,
                engine::TRIGGER_KEY, ActivateChar, 1u, key, {}, std::nullopt, std::nullopt, &receipt).IsEaten);
            keyboard.Record(rig, runtime, *receipt);
            TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
            ASSERT_TRUE(gate.RequestCloseFromUi(rig.Revision));
            key.KeyActionType = KeyAction::KEY_UP;
            keyboard.Observe(key, false, false);
            ASSERT_TRUE(gate.Open(rig.Revision));
            // Reopened input admits another press before the next UI frame.
            key.KeyActionType = KeyAction::KEY_DOWN;
            keyboard.Flush(rig, key); // The Scene prologue drains old pending UP first.
            keyboard.Observe(key, false, true);
            ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, rig.Revision,
                engine::TRIGGER_KEY, ActivateChar, 1u, key, {}, std::nullopt, std::nullopt, &receipt).IsEaten);
            keyboard.Record(rig, runtime, *receipt);
            keyboard.Flush(rig, key); // A frame cannot release the newly admitted press.
            TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
            EXPECT_TRUE(trigger->IsActivateInputDown());
            EXPECT_EQ(1u, keyboard.Outstanding());
        }
        keyboard.FocusLost();
        keyboard.Flush(rig, key);
        TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
        EXPECT_FALSE(trigger->IsActivateInputDown());
        EXPECT_EQ(0u, keyboard.Outstanding());
    }
}

TEST(Trigger, FutureRigReleaseWaitsForAudioRevisionInBothIngressDomains)
{
    for (const auto domain : { engine::TRIGGER_INPUT_UI, engine::TRIGGER_INPUT_JOB })
    {
        auto receiver = std::make_shared<SequenceTriggerReceiver>();
        auto trigger = MakeDefaultTrigger(receiver, 0u);
        base::Action action;
        ASSERT_TRUE(trigger->QueueInputEvent(domain, 1u, engine::TRIGGER_KEY,
            ActivateChar, 1u, action).IsEaten);
        TickAndComplete(trigger, 0u, std::nullopt, 1u);
        ASSERT_TRUE(trigger->IsActivateInputDown());
        ASSERT_TRUE(trigger->QueueInputEvent(domain, 2u, engine::TRIGGER_KEY,
            ActivateChar, 0u, action).IsEaten);
        trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 1u);
        EXPECT_TRUE(trigger->IsActivateInputDown());
        trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 2u);
        EXPECT_FALSE(trigger->IsActivateInputDown());
    }
}

TEST(Trigger, FutureFallbackReleaseWaitsWhileCurrentOtherDomainStillProcesses)
{
    auto receiver = std::make_shared<SequenceTriggerReceiver>();
    auto trigger = MakeDefaultTrigger(receiver, 0u);
    base::Action action;
    trigger->QueueExternalControlAction(true, true, action, 1u);
    TickAndComplete(trigger, 0u, std::nullopt, 1u);
    ASSERT_TRUE(trigger->IsActivateInputDown());
    for (unsigned int index = 0u; index < 80u; ++index)
        trigger->QueueExternalControlAction(true, false, action, 2u);
    ASSERT_GT(trigger->UiInputDropCount(), 0u);
    trigger->QueueInputEvent(engine::TRIGGER_INPUT_JOB, 1u, engine::TRIGGER_KEY,
        DitchChar, 1u, action);
    trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 1u);
    EXPECT_TRUE(trigger->IsActivateInputDown());
    EXPECT_TRUE(trigger->IsDitchInputDown());
    trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 2u);
    EXPECT_FALSE(trigger->IsActivateInputDown());
}

TEST(Trigger, SkippedFutureRigReleaseIsDiscardedAsStale)
{
    auto receiver = std::make_shared<SequenceTriggerReceiver>();
    auto trigger = MakeDefaultTrigger(receiver, 0u);
    base::Action action;
    trigger->QueueExternalControlAction(true, true, action, 1u);
    TickAndComplete(trigger, 0u, std::nullopt, 1u);
    trigger->QueueExternalControlAction(true, false, action, 2u);
    trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 1u);
    EXPECT_TRUE(trigger->IsActivateInputDown());
    trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 3u);
    EXPECT_TRUE(trigger->IsActivateInputDown());
}

TEST(Trigger, ZeroLengthEndsRetireTheirSessionsWithoutConsumingHistoryCapacity)
{
    for (const bool overdub : { false, true })
    {
        SCOPED_TRACE(overdub ? "overdub" : "record");
        auto station = MakeTestStation("zero-length-retirement");
        TriggerParams params;
        params.InputChannels = { 0u };
        auto trigger = std::make_shared<Trigger>(params);
        trigger->SetReceiver(station);
        io::UserConfig cfg;
        cfg.Loop = { 0u };
        base::Action action;
        auto press = [&](bool activate, bool down)
        {
            trigger->QueueExternalControlAction(activate, down, action);
            TickAndComplete(trigger, 0u, cfg);
            station->CommitChanges();
            station->AcknowledgeAudioBoundary();
            station->ReleaseRetiredAudioStates();
        };
        // Keep an independent earlier audio tail throughout the rapid discarded captures.
        press(true, true); press(true, false);
        trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
        press(true, true); press(true, false);
        ASSERT_EQ(1u, trigger->GetTakes().size());
        const auto olderTake = station->GetLoopTakeSnapshot().front();
        const auto olderId = olderTake->Id();
        for (unsigned int capture = 0u; capture < 96u; ++capture)
        {
            SCOPED_TRACE(capture);
            if (overdub) press(false, true);
            press(true, true); press(true, false);
            ASSERT_EQ(overdub ? engine::TRIGSTATE_OVERDUBBING : engine::TRIGSTATE_RECORDING,
                trigger->GetState());
            ASSERT_EQ(2u, trigger->GetTakes().size());
            std::weak_ptr<LoopTake> discarded = station->GetLoopTakeSnapshot().back();
            if (overdub) press(false, true);
            press(true, true); press(true, false);
            if (overdub) press(false, false);
            EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
            ASSERT_EQ(1u, trigger->GetTakes().size());
            ASSERT_EQ(1u, station->GetLoopTakeSnapshot().size());
            EXPECT_EQ(olderId, station->GetLoopTakeSnapshot().front()->Id());
            trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
            EXPECT_TRUE(discarded.expired());
        }
        EXPECT_EQ(LoopTake::STATE_PLAYINGRECORDING, olderTake->TakeState());
        press(true, true); press(true, false);
        ASSERT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
        trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
        press(true, true); press(true, false);
        EXPECT_EQ(2u, trigger->GetTakes().size());
        EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
    }
}

TEST(Trigger, ActivateRecordsConfiguredMidiLanesWithoutConnectedDevices)
{
    for (const bool mixed : { false, true })
    {
        for (const bool partiallyConnected : { false, true })
        {
            SCOPED_TRACE(mixed);
            SCOPED_TRACE(partiallyConnected);
            auto station = MakeTestStation("disconnected-midi-record");
            station->SetAllowedMidiChannels({ 1 });
            TriggerParams params;
            params.MidiInputDevices = { "missing", "keys" };
            if (mixed) params.InputChannels = { 0u };
            auto trigger = std::make_shared<Trigger>(params);
            trigger->SetReceiver(station);
            io::UserConfig cfg;
            cfg.Trigger = { 0u, 0u };
            cfg.Loop = { 0u };
            cfg.Audio.NumChannelsIn = 2u;
            trigger->ConfirmAudioAvailabilityOnJob(1u, "audio", 2u);
            trigger->ConfirmMidiAvailabilityOnJob(
                partiallyConnected ? std::vector<std::string>{ "keys" } : std::vector<std::string>{}, {});
            base::Action action;
			std::uint32_t boundary = 0u;
            auto press = [&](bool down) {
                trigger->QueueExternalControlAction(true, down, action);
				station->BeginCaptureAudioBoundary(boundary, boundary, boundary);
				trigger->OnTick(GetTime(), 0u, cfg, std::nullopt, 0u, boundary);
				CompleteQueuedStructuralAction(trigger, cfg);
                station->CommitChanges();
            };
            press(true); press(false);
            ASSERT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
            ASSERT_EQ(1u, trigger->GetTakes().size());
            ASSERT_EQ(1u, station->GetLoopTakeSnapshot().size());
            auto take = station->GetLoopTakeSnapshot().front();
            EXPECT_EQ(mixed ? 1u : 0u, take->GetLoops().size());
            ASSERT_EQ(32u, take->GetMidiLoops().size());
            ASSERT_EQ(32u, take->MidiLoopDevices().size());
            ASSERT_EQ(32u, take->MidiLoopChannels().size());
            for (auto stream = 0u; stream < 32u; ++stream)
            {
                EXPECT_EQ(params.MidiInputDevices[stream / 16u], take->MidiLoopDevices()[stream]);
                EXPECT_EQ(stream % 16u, take->MidiLoopChannels()[stream]);
            }
            EXPECT_FALSE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "unrelated", 0u));
            trigger->OnTick(GetTime(), 256u, cfg, std::nullopt);
			boundary += 256u;
            press(true); press(false);
			station->CompleteMidiIngressPump(boundary + 4410u);
            EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
            ASSERT_EQ(1u, trigger->GetTakes().size());
            for (auto stream = 0u; stream < take->GetMidiLoops().size(); ++stream)
            {
                const auto& loop = take->GetMidiLoops()[stream];
                const auto channel = static_cast<std::uint8_t>(take->MidiLoopChannels()[stream]);
                EXPECT_EQ(midi::MidiLoopState::Playing, loop->State());
                EXPECT_GT(loop->CompletedLengthForEditor(), 0u);
                EXPECT_EQ(0u, loop->EventCount());
                midi::MidiLoop::EditState edit;
                ASSERT_TRUE(loop->SnapshotForEdit(edit));
                edit.Events[0] = midi::MidiEvent::MakeNoteOn(0u, channel, 60u, 100u);
                edit.Events[1] = midi::MidiEvent::MakeNoteOff(1u, channel, 60u);
                edit.EventCount = 2u;
                ASSERT_TRUE(loop->PublishEdit(edit));
                midi::MidiEvent published;
                ASSERT_TRUE(loop->TryGetPlaybackEvent(0u, published));
                EXPECT_TRUE(published.IsNoteOn());
            }
        }
    }
}

TEST(Trigger, MissingMidiDoesNotBypassInvalidAudioChannelValidation)
{
    auto station = MakeTestStation("invalid-mixed-audio");
    TriggerParams params;
    params.InputChannels = { 1u };
    params.MidiInputDevices = { "missing" };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    trigger->ConfirmAudioAvailabilityOnJob(1u, "audio", 1u);
    trigger->ConfirmMidiAvailabilityOnJob({}, {});
    io::UserConfig cfg;
    base::Action action;
    trigger->QueueExternalControlAction(true, true, action);
    TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
    EXPECT_TRUE(trigger->GetTakes().empty());
    EXPECT_TRUE(station->GetLoopTakeSnapshot().empty());
}

TEST(Trigger, ConfirmedActivationLossCancelsPendingStartBeforeAndAfterJobAcceptance)
{
    for (const bool acceptedByJob : { false, true })
    {
        SCOPED_TRACE(acceptedByJob);
        auto station = MakeTestStation("pending-source-loss");
        TriggerParams params;
        params.InputChannels = { 0u };
        auto trigger = std::make_shared<Trigger>(params);
        trigger->SetReceiver(station);
        io::UserConfig cfg;
        base::Action action;
        trigger->QueueExternalControlAction(true, true, action);
        trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
        if (acceptedByJob) trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
        trigger->ConfirmMidiAvailabilityOnJob({}, { "controller" }, true);
        // First audio observation can precede the outstanding start result.
        trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
        for (unsigned int step = 0u; step < 4u; ++step)
            TickAndComplete(trigger, 0u, cfg);
        EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
        EXPECT_TRUE(trigger->GetTakes().empty());
        EXPECT_FALSE(trigger->HasPendingSourceLoss());
        trigger->ConfirmMidiAvailabilityOnJob({ "controller" }, {});
        trigger->QueueExternalControlAction(true, true, action);
        TickAndComplete(trigger, 0u, cfg);
        EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    }
}

TEST(Trigger, ConfirmedMidiSourceLossPreservesAnotherTriggersLiveCapture)
{
    auto lostStation = MakeTestStation("lost-source");
    auto healthyStation = MakeTestStation("healthy-source");
    TriggerParams lostParams;
    lostParams.MidiInputDevices = { "lost" };
    TriggerParams healthyParams;
    healthyParams.MidiInputDevices = { "healthy" };
    auto lost = std::make_shared<Trigger>(lostParams);
    auto healthy = std::make_shared<Trigger>(healthyParams);
    lost->SetReceiver(lostStation);
    healthy->SetReceiver(healthyStation);
    io::UserConfig cfg;
    base::Action action;
    for (auto trigger : { lost, healthy })
    {
        trigger->ConfirmMidiAvailabilityOnJob({ "lost", "healthy" }, {});
        trigger->QueueExternalControlAction(true, true, action);
        TickAndComplete(trigger, 0u, cfg);
    }
    lost->ConfirmMidiAvailabilityOnJob({ "healthy" }, { "lost" }, false, true);
    healthy->ConfirmMidiAvailabilityOnJob({ "healthy" }, { "lost" });
    for (unsigned int step = 0u; step < 4u; ++step)
    {
        TickAndComplete(lost, 0u, cfg);
        TickAndComplete(healthy, 0u, cfg);
    }
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, lost->GetState());
    EXPECT_TRUE(lost->GetTakes().empty());
    EXPECT_EQ(engine::TRIGSTATE_RECORDING, healthy->GetState());
    EXPECT_EQ(1u, healthy->GetTakes().size());
}

TEST(Trigger, LosingOlderTailPreservesNewIndependentPunchAndItsQueuedRelease)
{
    auto oldStation = MakeTestStation("old-tail-source");
    auto healthyStation = MakeTestStation("new-punch-source");
    oldStation->SetAllowedMidiChannels({});
    healthyStation->SetAllowedMidiChannels({}); // Rack permissions do not suppress the wired MIDI capture.
    TriggerParams params;
    params.InputChannels = { 0u };
    params.MidiInputDevices = { "old" };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(oldStation);
    io::UserConfig cfg;
    cfg.Trigger = { 0u, 0u };
    base::Action action;
    auto press = [&](bool activate, bool down) {
        trigger->QueueExternalControlAction(activate, down, action);
        TickAndComplete(trigger, 0u, cfg);
        oldStation->CommitChanges();
        healthyStation->CommitChanges();
    };
    trigger->ConfirmMidiAvailabilityOnJob({ "old", "healthy" }, {});
    press(true, true); press(true, false);
    trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
    press(true, true); press(true, false);
    ASSERT_EQ(1u, trigger->GetTakes().size());
    ASSERT_EQ(1u, oldStation->GetLoopTakeSnapshot().front()->GetLoops().size());
    ASSERT_TRUE(oldStation->GetLoopTakeSnapshot().front()->HasPendingTriggerCapture());
    std::shared_ptr<base::ActionReceiver> receiver = healthyStation;
    std::vector<unsigned int> channels{ 0u };
    std::vector<std::string> names{ "healthy" };
    std::shared_ptr<audio::AudioMixer> mixer;
    std::shared_ptr<base::BounceWriter> writer;
    // Serialized test boundary installs a distinct bounce source. The older
    // cancelled target is deliberately not a dependency of this new punch.
    trigger->ApplyCaptureRouting(receiver, channels, names, mixer, writer);
    press(true, true); press(true, false);
    trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
    press(true, true); press(true, false);
    // The wired source is mixed MIDI/audio even with its rack channels disabled.
    // Supply the device-phase observation normally published by the audio boundary.
    healthyStation->GetLoopTakeSnapshot().back()->BeginCaptureAudioBoundary(0u,0u,0u);
    press(false, true);
    press(true, true); press(true, false);
    ASSERT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
    press(true, true);
    ASSERT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
    trigger->QueueExternalControlAction(true, false, action);
    trigger->ConfirmMidiAvailabilityOnJob({ "healthy" }, { "old" });
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
    EXPECT_FALSE(trigger->IsActivateInputDown());
    EXPECT_EQ(2u, trigger->GetTakes().size());
    EXPECT_TRUE(oldStation->GetLoopTakeSnapshot().empty());
}

TEST(Trigger, OverdubFromRestoredInactiveSourceIsNotMistakenForCancellation)
{
    auto station = MakeTestStation("restored-source-overdub");
    auto source = station->AddTake();
    source->AddLoop(0u, station->Name());
    station->CommitChanges();
    ASSERT_EQ(LoopTake::STATE_INACTIVE, source->TakeState());
    ASSERT_FALSE(source->IsTriggerCaptureInactive());
    TriggerParams params;
    params.InputChannels = { 0u };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    base::Action action;
    trigger->QueueExternalControlAction(false, true, action);
    TickAndComplete(trigger, 0u, cfg);
    trigger->QueueExternalControlAction(true, true, action);
    TickAndComplete(trigger, 0u, cfg);
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
    ASSERT_EQ(1u, trigger->GetTakes().size());
    EXPECT_EQ(source->Id(), trigger->GetTakes().front().SourceTakeId);
    EXPECT_FALSE(trigger->HasPendingSourceLoss());
}

TEST(Trigger, EmptyAudioRouteRemainsMidiOnlyAndStreamReplacementCancelsItsPunch)
{
    auto station = MakeTestStation("midi-only-stream-replacement");
    station->SetAllowedMidiChannels({ 1 });
    auto source = station->AddTake();
    source->Record({}, station->Name(), { 0u }, { "healthy" });
    source->Play(0u, 1000u, 0u);
    source->BeginCaptureAudioBoundary(0u, 0u, 0u);
    station->CommitChanges();
    TriggerParams params;
    params.MidiInputDevices = { "healthy" };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    cfg.Trigger = { 0u, 0u };
    cfg.Audio.NumChannelsIn = 2u;
    trigger->ConfirmAudioAvailabilityOnJob(1u, "same-device", 0u);
    trigger->ConfirmMidiAvailabilityOnJob({ "healthy" }, {});
    base::Action action;
    auto press = [&](bool activate, bool down) {
        trigger->QueueExternalControlAction(activate, down, action);
        TickAndComplete(trigger, 0u, cfg);
    };
    press(false, true);
    press(true, true); press(true, false);
    ASSERT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
    ASSERT_EQ(2u, station->GetLoopTakeSnapshot().size());
    auto target = station->GetLoopTakeSnapshot().back();
    EXPECT_TRUE(target->GetLoops().empty());
    ASSERT_FALSE(target->GetMidiLoops().empty());
    press(true, true);
    ASSERT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
    trigger->ConfirmAudioAvailabilityOnJob(2u, "same-device", 0u);
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
    EXPECT_TRUE(trigger->GetTakes().empty());
    EXPECT_FALSE(trigger->IsActivateInputDown());
    EXPECT_TRUE(target->IsTriggerCaptureInactive());
    EXPECT_FALSE(source->IsTriggerCaptureInactive());
}

TEST(Trigger, ConfirmedLossRemainsPendingWhenStructuralQueueIsFull)
{
    auto station = MakeTestStation("queue-full-source-loss");
    TriggerParams params;
    params.InputChannels = { 0u };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    base::Action action;
    trigger->QueueExternalControlAction(true, true, action);
    TickAndComplete(trigger, 0u, cfg);
    ASSERT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    ASSERT_GT(engine::TriggerSourceLossTestAccess::SaturateStructuralQueue(*trigger), 0u);
    trigger->ConfirmMidiAvailabilityOnJob({}, { "controller" }, true);
    trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
    EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    EXPECT_TRUE(trigger->HasPendingSourceLoss());
    for (unsigned int step = 0u; step < 5u; ++step) TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
    EXPECT_TRUE(trigger->GetTakes().empty());
    EXPECT_FALSE(trigger->HasPendingSourceLoss());
}

TEST(Trigger, LossDuringPendingEndSettlesBeforeReconnectAndRejectsOldQueuedRelease)
{
    auto station = MakeTestStation("pending-end-source-loss");
    TriggerParams params;
    params.InputChannels = { 0u };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    base::Action action;
    trigger->QueueExternalControlAction(true, true, action);
    TickAndComplete(trigger, 0u, cfg);
    station->CommitChanges();
    ASSERT_EQ(1u, station->GetLoopTakeSnapshot().front()->GetLoops().size());
    trigger->QueueExternalControlAction(true, false, action);
    TickAndComplete(trigger, 64u, cfg);
    trigger->QueueExternalControlAction(true, true, action);
    trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
    trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
    ASSERT_TRUE(station->GetLoopTakeSnapshot().front()->HasPendingTriggerCapture());
    trigger->QueueExternalControlAction(true, false, action);
    trigger->ConfirmMidiAvailabilityOnJob({}, { "controller" }, true);
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
    EXPECT_TRUE(trigger->GetTakes().empty());
    trigger->ConfirmMidiAvailabilityOnJob({ "controller" }, {});
    trigger->QueueExternalControlAction(true, true, action);
    TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    EXPECT_TRUE(trigger->IsActivateInputDown());
    EXPECT_FALSE(trigger->HasPendingSourceLoss());
}

TEST(Trigger, ConfirmedTailLossStaysStickyAfterCompletionAndPreservesEarlierCompletedHistory)
{
    auto station = MakeTestStation("sticky-tail-loss");
    station->SetAllowedMidiChannels({}); // Disable rack reception, retaining the physical loss source.
    TriggerParams params;
    params.InputChannels = { 0u };
    params.MidiInputDevices = { "lost" };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    base::Action action;
    auto press = [&](bool down) {
        trigger->QueueExternalControlAction(true, down, action);
        TickAndComplete(trigger, 0u, cfg);
        station->CommitChanges();
    };
    auto record = [&]() {
        press(true); press(false);
        trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
        press(true); press(false);
    };
    trigger->ConfirmMidiAvailabilityOnJob({ "lost" }, {});
    record();
    auto completed = station->GetLoopTakeSnapshot().front();
    completed->EndRecording();
    station->CompleteMidiIngressPump(100000u); // Close the wired MIDI side of the completed mixed take.
    ASSERT_FALSE(completed->HasPendingTriggerCapture());
    record();
    auto tail = station->GetLoopTakeSnapshot().back();
    ASSERT_TRUE(tail->HasPendingTriggerCapture());
    trigger->ConfirmMidiAvailabilityOnJob({}, { "lost" });
    tail->EndRecording(); // Completion races the already-confirmed request.
    station->CompleteMidiIngressPump(200000u);
    ASSERT_FALSE(tail->HasPendingTriggerCapture());
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger, 0u, cfg);
    ASSERT_EQ(1u, trigger->GetTakes().size());
    EXPECT_EQ(completed->Id(), trigger->GetTakes().front().TargetTakeId);
    EXPECT_FALSE(completed->IsTriggerCaptureInactive());
    EXPECT_TRUE(tail->IsTriggerCaptureInactive());
}

TEST(Trigger, ConfirmedLossBeforeAcceptedMidiOnlyEndCannotEscapeAsCompletedHistory)
{
    auto station = MakeTestStation("sticky-midi-end-loss");
    station->SetAllowedMidiChannels({ 1 });
    TriggerParams params;
    params.MidiInputDevices = { "lost" };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    base::Action action;
    trigger->ConfirmMidiAvailabilityOnJob({ "lost" }, {});
    trigger->QueueExternalControlAction(true, true, action);
    TickAndComplete(trigger, 0u, cfg);
    station->CommitChanges();
    auto target = station->GetLoopTakeSnapshot().front();
    ASSERT_TRUE(target->GetLoops().empty());
    ASSERT_FALSE(target->GetMidiLoops().empty());
    trigger->QueueExternalControlAction(true, false, action);
    TickAndComplete(trigger, 64u, cfg);
    trigger->QueueExternalControlAction(true, true, action);
    trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
    trigger->ConfirmMidiAvailabilityOnJob({}, { "lost" });
    trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
	// END remains pending until endpoint delivery coverage, so confirmed loss
	// must still cancel it before it can become completed history.
	ASSERT_TRUE(target->HasPendingTriggerCapture());
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger, 0u, cfg);
	EXPECT_FALSE(target->HasPendingTriggerCapture());
    EXPECT_TRUE(trigger->GetTakes().empty());
    EXPECT_TRUE(target->IsTriggerCaptureInactive());
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
}

TEST(Trigger, RapidUnpublishedAudioEndKeepsTailAndAllowsIndependentNewCapture)
{
    auto station = MakeTestStation("rapid-unpublished-tail");
    TriggerParams params;
    params.InputChannels = { 0u };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    base::Action action;
    auto press = [&](bool down) {
        trigger->QueueExternalControlAction(true, down, action);
        TickAndComplete(trigger, 0u, cfg);
    };
    press(true); press(false);
    trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
    press(true); press(false);
    auto oldTail = station->GetLoopTakeSnapshot().front();
    ASSERT_TRUE(oldTail->GetLoops().empty()); // No GUI publication yet.
    ASSERT_TRUE(oldTail->HasPendingTriggerCapture());
    press(true); press(false);
    EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    EXPECT_EQ(2u, trigger->GetTakes().size());
    EXPECT_TRUE(oldTail->HasPendingTriggerCapture());
    station->CommitChanges();
    EXPECT_EQ(1u, oldTail->GetLoops().size());
    EXPECT_EQ(Loop::STATE_PLAYINGRECORDING, oldTail->GetLoops().front()->PlayState());
}

TEST(Trigger, HistoricalReceiverRemovalDiscardsDelayedBorrowersWithoutCancellingSurvivor)
{
 auto removed = std::make_shared<SequenceTriggerReceiver>();
 auto survivor = std::make_shared<SequenceTriggerReceiver>();
 auto removedTarget = std::make_shared<TestTriggerPunchTarget>();
 auto survivorTarget = std::make_shared<TestTriggerPunchTarget>();
 auto trigger = MakeDefaultTrigger(survivor, 0u);
 // Represent completed older history after a rebind: current binding belongs
 // to a survivor, while latency borrowers still reference the outgoing take.
 engine::TriggerSourceLossTestAccess::SeedHistoricalDelayedBorrowers(*trigger,
  removed.get(), removedTarget.get(), survivorTarget.get());
 trigger->RequestReceiverRemoval(removed.get());
 trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt);
 ASSERT_TRUE(trigger->ReceiverRemovalReady());
 EXPECT_FALSE(engine::TriggerSourceLossTestAccess::HasRemovedDelayedBorrowers(*trigger));
 trigger->CompleteReceiverRemovalOnJob();
 trigger->OnTick(GetTime(), 128u, std::nullopt, std::nullopt);
 EXPECT_EQ(0u, removedTarget->PunchInCount);
 EXPECT_EQ(1u, survivorTarget->PunchInCount);
}

TEST(Trigger, PerTriggerPredelayAndOriginalMidiSampleSurviveStructuralHandoff)
{
	auto definition = MakeMidiRigTrigger("PredelayMidi");
	definition.PreDelayMs = -86.125;
	auto trigger = MakeTriggerFromRigDefinition(definition, 0u);
	ASSERT_NE(nullptr, trigger);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	trigger->SetReceiver(receiver);
	base::Action action;
	const auto now = GetTime();
	const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
		now.time_since_epoch()).count();
	const auto event = midi::MidiEvent::MakeNoteOn(0xfffffff0u, 0u, 60u, 100u);
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		event, action, micros, "TriggerPad").IsEaten);
	trigger->OnTick(now, 64u, std::nullopt, std::nullopt, 0u, 5000u);
	// The job can run much later without changing the admitted device timestamp.
	trigger->ProcessStructuralActionsOnJob(std::nullopt, std::nullopt);
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(event.sampleOffset, receiver->Actions()[0].MidiSample);
	EXPECT_DOUBLE_EQ(-86.125, receiver->Actions()[0].PreDelayMs);
	EXPECT_EQ(0xfffffff0u, event.sampleOffset);
}

TEST(Trigger, UntimestampedKeyboardUsesAdmissionBoundaryThroughDebounce)
{
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 20u);
	const auto start = GetTime();
	auto queue = [&](unsigned int state, unsigned int elapsedMs, std::uint32_t boundary)
	{
		base::Action action;
		action.SetActionTime(OffsetTime(start, elapsedMs));
		ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, 0u,
			engine::TRIGGER_KEY, ActivateChar, state, action).IsEaten);
		trigger->OnTick(OffsetTime(start, elapsedMs), 0u, std::nullopt, std::nullopt, 0u, boundary);
	};
	queue(1u, 0u, 1000u);
	CompleteQueuedStructuralAction(trigger);
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(1000u, receiver->Actions()[0].MidiSample);
	queue(0u, 30u, 2000u);
	// The next press is debounced, then admitted with its original boundary.
	queue(1u, 35u, 3000u);
	EXPECT_EQ(1u, receiver->Actions().size());
	trigger->OnTick(OffsetTime(start, 60u), 0u, std::nullopt, std::nullopt, 0u, 9000u);
	trigger->ProcessStructuralActionsOnJob(std::nullopt, std::nullopt);
	ASSERT_EQ(2u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_END, receiver->Actions()[1].ActionType);
	EXPECT_EQ(3000u, receiver->Actions()[1].MidiSample);
}

TEST(Trigger, KeyboardCaptureUsesForcedLiveChannelOnlyWhenPresent)
{
	for (const auto channel : {std::optional<std::uint8_t>{}, std::optional<std::uint8_t>{3u}})
	{
		auto receiver = std::make_shared<SequenceTriggerReceiver>();
		auto trigger = MakeDefaultTrigger(receiver, 0u);
		const auto start = GetTime();
		base::Action action;
		action.SetActionTime(start);
		ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, 0u,
			engine::TRIGGER_KEY, ActivateChar, 1u, action).IsEaten);
		trigger->OnTick(start, 0u, std::nullopt, std::nullopt, 0u, 1000u);
		trigger->ProcessStructuralActionsOnJob(std::nullopt, std::nullopt, channel);
		ASSERT_EQ(1u, receiver->Actions().size());
		const auto& recording = receiver->Actions().front();
		EXPECT_EQ(TriggerAction::TRIGGER_REC_START, recording.ActionType);
		ASSERT_EQ(channel.has_value(), recording.CaptureMidiSource.has_value());
		if (channel)
		{
			EXPECT_EQ(*channel, recording.CaptureMidiSource->EffectiveChannel);
			EXPECT_FALSE(recording.CaptureMidiSource->DeviceIndex);
		}
	}
}

TEST(Trigger, MidiCaptureKeepsIngressProvenanceWhenForcedChannelChanges)
{
	auto trigger = MakeTriggerFromRigDefinition(MakeMidiRigTrigger("TimedMidi"), 0u);
	ASSERT_TRUE(trigger);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	trigger->SetReceiver(receiver);
	const auto start = GetTime();
	base::Action action;
	action.SetActionTime(start);
	const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(start.time_since_epoch()).count();
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOn(1000u, 0u, 60u, 100u), action, micros, "TriggerPad",
		TriggerAction::MidiCaptureSource{2u, 1u}).IsEaten);
	trigger->OnTick(start, 0u, std::nullopt, std::nullopt);
	trigger->ProcessStructuralActionsOnJob(std::nullopt, std::nullopt, 3u);
	ASSERT_EQ(1u, receiver->Actions().size());
	const auto& source = receiver->Actions().front().CaptureMidiSource;
	ASSERT_TRUE(source);
	EXPECT_EQ(2u, source->EffectiveChannel);
	EXPECT_EQ(1u, source->DeviceIndex);
}

TEST(Trigger, UntimestampedSerialUsesAdmissionBoundary)
{
	TriggerParams params;
	params.Activate.emplace_back(
		engine::TriggerBinding(engine::TRIGGER_SERIAL, 7u, 1u, "pedal"),
		engine::TriggerBinding(engine::TRIGGER_SERIAL, 7u, 0u, "pedal"));
	auto trigger = std::make_shared<Trigger>(params);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	trigger->SetReceiver(receiver);
	base::Action action;
	ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		engine::TRIGGER_SERIAL, 7u, 1u, action, "pedal").IsEaten);
	trigger->OnTick(GetTime(), 64u, std::nullopt, std::nullopt, 0u, 12345u);
	trigger->ProcessStructuralActionsOnJob(std::nullopt, std::nullopt);
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(12345u, receiver->Actions()[0].MidiSample);
	EXPECT_DOUBLE_EQ(0.0, receiver->Actions()[0].PreDelayMs);
}

// Build real completed members: admission must not depend on test-only state setters.
static std::shared_ptr<LoopTake> AddCompletedOverdubSource(const std::shared_ptr<Station>& station,
	const std::string& id, unsigned long length = 128ul)
{
	station->SetVisible(true);
	station->SetEnabled(true);
	auto take = MakeTestLoopTake(id);
	station->AddTake(take);
	take->Record({0u}, station->Name());
	take->CommitChanges();
	take->EndMultiWrite(constants::MaxLoopFadeSamps + length, true, base::Audible::AUDIOSOURCE_ADC);
	take->Play(constants::MaxLoopFadeSamps, length, 0u);
	station->CommitChanges();
	return take;
}

TEST(Trigger, ExplicitNextSourceIsOneShotAndActiveCaptureRemainsPinnedAcrossRebind)
{
	auto station = MakeTestStation();
	auto a = AddCompletedOverdubSource(station, "armed-A");
	auto b = AddCompletedOverdubSource(station, "latest-B", 256ul);
	auto trigger = MakeDefaultTrigger(station, 0u);
	ASSERT_TRUE(a->IsCompletedRecording());
	a->Mute(); // User mute is not an eligibility restriction.
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, a));
	io::UserConfig cfg;
	cfg.Audio = { "", 48000, 256, 256, 0, 2, 2, 2 };
	cfg.Trigger = { 0, 0 };
	base::Action action;
	auto press = [&](bool activate, bool down)
	{
		ASSERT_TRUE(trigger->QueueExternalControlAction(activate, down, action).IsEaten);
		TickAndComplete(trigger, 0u, cfg);
	};
	press(false, true);
	press(true, true);
	ASSERT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
	ASSERT_FALSE(trigger->GetTakes().empty());
	EXPECT_EQ(a->Id(), trigger->GetTakes().back().SourceTakeId);
	EXPECT_FALSE(trigger->HasExplicitNextOverdubSource());
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, b));
	press(true, false);
	press(true, true);
	ASSERT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
	EXPECT_EQ(a->Id(), trigger->GetTakes().back().SourceTakeId);
	EXPECT_EQ(b, trigger->NextOverdubSource());
	EXPECT_FALSE(b->IsSourceMuted());
	trigger->Reset();
	EXPECT_FALSE(trigger->HasExplicitNextOverdubSource());
}

TEST(Trigger, SupersededQueuedExplicitStartRejectsAndKeepsNewerBinding)
{
	auto station = MakeTestStation();
	auto a = AddCompletedOverdubSource(station, "queued-A");
	auto b = AddCompletedOverdubSource(station, "queued-B");
	auto trigger = MakeDefaultTrigger(station, 0u);
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, a));
	base::Action action;
	ASSERT_TRUE(trigger->QueueExternalControlAction(false, true, action).IsEaten);
	TickAndComplete(trigger);
	ASSERT_TRUE(trigger->QueueExternalControlAction(true, true, action).IsEaten);
	trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt);
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, b));
	CompleteQueuedStructuralAction(trigger);
	EXPECT_EQ(2u, station->GetLoopTakes().size());
	EXPECT_TRUE(trigger->GetTakes().empty());
	EXPECT_EQ(b, trigger->NextOverdubSource());
	EXPECT_NE(std::string::npos, trigger->NextOverdubSourceStatus().find("changed before start"));
}

TEST(Trigger, QueuedUnboundStartKeepsLatestAndDoesNotConsumeLaterArmedChoice)
{
	auto station = MakeTestStation();
	auto a = AddCompletedOverdubSource(station, "later-A");
	auto b = AddCompletedOverdubSource(station, "latest-B");
	auto trigger = MakeDefaultTrigger(station, 0u);
	base::Action action;
	ASSERT_TRUE(trigger->QueueExternalControlAction(false, true, action).IsEaten);
	TickAndComplete(trigger);
	ASSERT_TRUE(trigger->QueueExternalControlAction(true, true, action).IsEaten);
	trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt);
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, a));
	CompleteQueuedStructuralAction(trigger);
	ASSERT_FALSE(trigger->GetTakes().empty());
	EXPECT_EQ(b->Id(), trigger->GetTakes().back().SourceTakeId);
	EXPECT_EQ(a, trigger->NextOverdubSource());
}

TEST(Trigger, RemovedOrReroutedExplicitSourceLeavesInvalidTombstoneUntilClear)
{
	auto station = MakeTestStation();
	auto a = AddCompletedOverdubSource(station, "removed-A");
	auto b = AddCompletedOverdubSource(station, "surviving-B");
	auto trigger = MakeDefaultTrigger(station, 0u);
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, a));
	actions::TriggerAction ditch;
	ditch.ActionType = TriggerAction::TRIGGER_DITCH;
	ditch.TargetId = a->Id();
	ASSERT_TRUE(station->OnAction(ditch).IsEaten);
	EXPECT_TRUE(trigger->NextOverdubSourceInvalid());
	EXPECT_EQ(nullptr, trigger->NextOverdubSource());
	EXPECT_TRUE(trigger->HasExplicitNextOverdubSource());
	base::Action action;
	trigger->QueueExternalControlAction(false, true, action);
	TickAndComplete(trigger);
	trigger->QueueExternalControlAction(true, true, action);
	TickAndComplete(trigger);
	EXPECT_TRUE(trigger->GetTakes().empty());
	EXPECT_EQ(1u, station->GetLoopTakes().size());
	trigger->Reset();
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, b));
	std::shared_ptr<base::ActionReceiver> route = MakeTestStation("replacement");
	std::vector<unsigned int> channels;
	std::vector<std::string> devices;
	std::shared_ptr<audio::AudioMixer> mixer;
	std::shared_ptr<base::BounceWriter> writer;
	trigger->ApplyCaptureRouting(route, channels, devices, mixer, writer);
	EXPECT_TRUE(trigger->NextOverdubSourceInvalid());
	trigger->ClearNextOverdubSource();
	EXPECT_FALSE(trigger->HasExplicitNextOverdubSource());
}

TEST(Trigger, RejectedAdmissionRetainsBindingAndTimingFailureCreatesNoTake)
{
	auto station = MakeTestStation();
	auto a = AddCompletedOverdubSource(station, "retained-A");
	auto trigger = MakeDefaultTrigger(station, 0u);
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, a));
	station->SetEnabled(false);
	base::Action action;
	trigger->QueueExternalControlAction(false, true, action);
	TickAndComplete(trigger);
	trigger->QueueExternalControlAction(true, true, action);
	TickAndComplete(trigger);
	EXPECT_EQ(a, trigger->NextOverdubSource());
	EXPECT_FALSE(trigger->NextOverdubSourceStatus().empty());
	EXPECT_EQ(1u, station->GetLoopTakes().size());
	station->SetEnabled(true);
	TriggerAction start;
	start.ActionType = TriggerAction::TRIGGER_OVERDUB_START;
	start.SourceId = a->Id();
	start.PreDelayMs = std::numeric_limits<double>::quiet_NaN();
	EXPECT_FALSE(station->OnAction(start).IsEaten);
	EXPECT_EQ(1u, station->GetLoopTakes().size());
	auto recording = station->AddTake();
	recording->Record({0u}, station->Name());
	EXPECT_FALSE(trigger->BindNextOverdubSource(station, recording));
	EXPECT_EQ(a, trigger->NextOverdubSource());
	station->SetMembershipRemoving(true);
	EXPECT_TRUE(trigger->NextOverdubSourceInvalid());
}


class ManualTriggerRoutingTest : public testing::Test
{
protected:
	static constexpr std::uint64_t Revision = 12u;
	static constexpr unsigned int First = 65u, Second = 66u, DitchA = 67u, DitchB = 68u;

	engine::ManualTriggerRouting Routing;
	std::shared_ptr<engine::RigSnapshot> Rig = std::make_shared<engine::RigSnapshot>();
	std::shared_ptr<SequenceTriggerReceiver> FirstReceiver = std::make_shared<SequenceTriggerReceiver>();
	std::shared_ptr<SequenceTriggerReceiver> SecondReceiver = std::make_shared<SequenceTriggerReceiver>();
	std::shared_ptr<Trigger> A = std::make_shared<Trigger>(TriggerParams{});
	std::shared_ptr<Trigger> B = std::make_shared<Trigger>(TriggerParams{});
	std::shared_ptr<Trigger> Unassigned = std::make_shared<Trigger>(TriggerParams{});
	std::int64_t TimeUsec = 100000;
	std::optional<io::UserConfig> Config;

	void SetUp() override
	{
		Rig->Revision = Revision;
		Rig->Triggers = {{"a", 0u, A, 0u}, {"b", 1u, B, 1u}, {"unassigned", 2u, Unassigned}};
		A->SetReceiver(FirstReceiver);
		B->SetReceiver(SecondReceiver);
		Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_KEY, First, First);
		Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_KEY, Second, Second);
		Binding(engine::TRIGGER_CONTROL_DITCH, engine::TRIGGER_KEY, DitchA, DitchA);
		Binding(engine::TRIGGER_CONTROL_DITCH, engine::TRIGGER_KEY, DitchB, DitchB);
	}

	void Binding(engine::TriggerControl role, engine::TriggerSource source, unsigned int press,
		unsigned int release, const std::string& device = {}, unsigned int releaseState = 0u)
	{
		Rig->InputDispatch.ManualBindings.Add(role, {{source, press, 1u, device}, {source, release, releaseState, device}});
	}

	void Apply(std::initializer_list<std::string> ids)
	{
		Routing.PublishRig(Rig);
		for (const auto& id : ids) ASSERT_TRUE(Routing.Toggle(Revision, id));
		Boundary();
		Routing.Pump();
	}

	void Boundary()
	{
		for (const auto& row : Rig->Triggers) row.Instance->OnTick(GetTime(), 0u, Config, {}, Rig->Revision);
	}

	void Settle()
	{
		// One input edge may be parked while an earlier structural command waits for its result.
		for (int i = 0; i < 5; ++i)
		{
			Boundary();
			for (const auto& row : Rig->Triggers) row.Instance->ProcessStructuralActionsOnJob(Config, {});
		}
		Boundary();
		Routing.Pump();
	}

	bool Key(unsigned int key, bool down, std::optional<std::uint32_t> sample = {})
	{
		return Physical(engine::TRIGGER_KEY, key, key, down, "", sample);
	}

	bool Physical(engine::TriggerSource source, unsigned int effective, unsigned int physical, bool down,
		const std::string& device, std::optional<std::uint32_t> sample = {})
	{
		TimeUsec += 100000;
		return Routing.Route(Rig->Revision, source == engine::TRIGGER_KEY ? engine::TRIGGER_INPUT_UI : engine::TRIGGER_INPUT_JOB,
			{source, effective, down ? 1u : 0u, physical, device, TimeUsec, sample}, true, true, {});
	}
};

TEST_F(ManualTriggerRoutingTest, ConfiguredSourcesFanOutToSelectedRowsWithEmptyLocalBindings)
{
	Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_SERIAL, 5u, 5u, "pedals");
	Binding(engine::TRIGGER_CONTROL_DITCH, engine::TRIGGER_KEY, First, First);
	Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_KEY, First, First);
	Routing.PublishRig(Rig);
	bool legacy = false;
	EXPECT_FALSE(Routing.Route(Revision, engine::TRIGGER_INPUT_UI,
		{engine::TRIGGER_KEY, First, 1u, First, "", TimeUsec, {}}, true, true, [&](auto*) { legacy = true; }));
	EXPECT_TRUE(legacy);
	Routing.Route(Revision, engine::TRIGGER_INPUT_UI,
		{engine::TRIGGER_KEY, First, 0u, First, "", TimeUsec, {}}, true, true, [](auto*) {});

	Apply({"a", "b", "unassigned"});
	EXPECT_FALSE(Key(90u, true));
	EXPECT_FALSE(Physical(engine::TRIGGER_SERIAL, 5u, 5u, true, "other"));
	EXPECT_TRUE(Physical(engine::TRIGGER_SERIAL, 5u, 5u, true, "pedals"));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_EQ(Unassigned->GetState(), engine::TRIGSTATE_DEFAULT);
	Physical(engine::TRIGGER_SERIAL, 5u, 5u, false, "pedals");
	EXPECT_TRUE(Key(First, true));
	Settle();
	ASSERT_EQ(FirstReceiver->Actions().size(), 2u);
	ASSERT_EQ(SecondReceiver->Actions().size(), 2u);
	EXPECT_EQ(FirstReceiver->Actions().back().ActionType, TriggerAction::TRIGGER_REC_END);
	EXPECT_FALSE(A->IsDitchInputDown());
}

TEST_F(ManualTriggerRoutingTest, IndependentActivateHoldsAndStaleStop)
{
	Apply({"a"});
	EXPECT_TRUE(Key(First, true, 1000u));
	Settle();
	EXPECT_TRUE(Key(Second, true, 999u));
	EXPECT_TRUE(Key(Second, false, 1200u));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_TRUE(A->IsActivateInputDown());
	EXPECT_TRUE(Key(Second, true, 1500u));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_TRUE(Key(First, false, 1600u));
	Boundary();
	EXPECT_TRUE(A->IsActivateInputDown());
	EXPECT_TRUE(Key(Second, false, 1700u));
	Boundary();
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_TRUE(SecondReceiver->Actions().empty());
}

TEST_F(ManualTriggerRoutingTest, TwoDitchReleasesCannotDiscardSuccessiveTakes)
{
	Apply({"a"});
	for (int i = 0; i < 2; ++i)
	{
		Key(First, true);
		Settle();
		Key(First, false);
		Key(Second, true);
		Settle();
		Key(Second, false);
		Boundary();
	}
	EXPECT_TRUE(Key(DitchA, true));
	EXPECT_TRUE(Key(DitchB, true));
	EXPECT_TRUE(Key(DitchB, false));
	EXPECT_TRUE(Key(DitchA, false));
	Settle();
	const auto count = std::count_if(FirstReceiver->Actions().begin(), FirstReceiver->Actions().end(),
		[](const auto& command) { return command.ActionType == TriggerAction::TRIGGER_DITCH; });
	EXPECT_EQ(count, 1);
	EXPECT_FALSE(A->IsDitchInputDown());
}

TEST_F(ManualTriggerRoutingTest, FirstAndLastSelectionQuarantineHoldsAcrossCutovers)
{
	Routing.PublishRig(Rig);
	Key(First, true);
	ASSERT_TRUE(Routing.Toggle(Revision, "a"));
	ASSERT_TRUE(Routing.Toggle(Revision, "b"));
	ASSERT_TRUE(Routing.Toggle(Revision, "b"));
	EXPECT_TRUE(Routing.Applied()->Selected.empty());
	Routing.Pump();
	EXPECT_TRUE(Routing.Applied()->Selected.empty());
	Boundary();
	Routing.Pump();
	EXPECT_EQ(Routing.Applied()->Selected, std::vector<std::string>{"a"});
	EXPECT_TRUE(Key(First, true)); // Repeat from before the cutover.
	Settle();
	EXPECT_TRUE(FirstReceiver->Actions().empty());
	EXPECT_TRUE(Key(First, false));
	EXPECT_TRUE(Key(First, true));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);

	ASSERT_TRUE(Routing.Toggle(Revision, "a"));
	EXPECT_TRUE(Key(DitchA, true)); // Press while the fence is closed.
	Boundary();
	Routing.Pump();
	EXPECT_TRUE(Routing.Applied()->Selected.empty());
	EXPECT_TRUE(Key(First, false));
	EXPECT_TRUE(Key(DitchA, false));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_FALSE(A->IsDitchInputDown());
}

TEST_F(ManualTriggerRoutingTest, SplitMidiReleasePinsDeviceAndOriginalChannelAcrossOverrideChanges)
{
	const auto original = Trigger::MidiValueOnChannel(0x103cu, 1u);
	const auto another = Trigger::MidiValueOnChannel(0x103cu, 2u);
	const auto effective = Trigger::MidiValueOnChannel(0x103cu, 7u);
	const auto release = Trigger::MidiValueOnChannel(0x103du, 7u);
	const auto physicalRelease = Trigger::MidiValueOnChannel(0x103du, 1u);
	const auto otherRelease = Trigger::MidiValueOnChannel(0x103du, 2u);
	Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_MIDI, effective, release, "pad", 1u);
	Binding(engine::TRIGGER_CONTROL_DITCH, engine::TRIGGER_MIDI, release, release, "pad");
	Apply({"a"});
	EXPECT_TRUE(Physical(engine::TRIGGER_MIDI, effective, original, true, "pad", 100u));
	Settle();
	EXPECT_TRUE(Physical(engine::TRIGGER_MIDI, effective, another, true, "pad", 200u));
	Settle();
	EXPECT_FALSE(Physical(engine::TRIGGER_MIDI, physicalRelease, physicalRelease, true, "other", 211u));
	EXPECT_TRUE(Physical(engine::TRIGGER_MIDI, physicalRelease, physicalRelease, true, "pad", 213u));
	Boundary();
	EXPECT_TRUE(A->IsActivateInputDown());
	EXPECT_TRUE(Physical(engine::TRIGGER_MIDI, otherRelease, otherRelease, true, "pad", 214u));
	Boundary();
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_FALSE(A->IsDitchInputDown());
	EXPECT_EQ(FirstReceiver->Actions().size(), 2u);
}

TEST_F(ManualTriggerRoutingTest, ManualMidiStartKeepsStationChannelAndEachRecipientsCaptureDevice)
{
	const auto physical = Trigger::MidiValueOnChannel(0x103cu, 1u);
	const auto effectiveTrigger = Trigger::MidiValueOnChannel(0x103cu, 7u);
	constexpr std::uint8_t effectiveStation = 4u;
	const std::string device = "pad";
	Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_MIDI, effectiveTrigger, effectiveTrigger, device);
	Rig->Rig.Triggers.resize(3u);
	Rig->Rig.Triggers[0].CaptureInputs.Midi = {"keys", device};
	Rig->Rig.Triggers[1].CaptureInputs.Midi = {device, "keys"};
	Rig->Rig.Triggers[2].CaptureInputs.Midi = {"keys"};
	auto thirdReceiver = std::make_shared<SequenceTriggerReceiver>();
	Unassigned->SetReceiver(thirdReceiver);
	Apply({"a", "b", "unassigned"});

	ASSERT_TRUE(Routing.Route(Revision, engine::TRIGGER_INPUT_JOB,
		{engine::TRIGGER_MIDI, effectiveTrigger, 1u, physical, device, TimeUsec, 100u, effectiveStation},
		true, true, {}));
	Settle();

	const auto expectSource = [=](const auto& receiver, std::optional<std::uint16_t> deviceIndex)
	{
		ASSERT_EQ(receiver->Actions().size(), 1u);
		const auto& action = receiver->Actions().front();
		EXPECT_EQ(action.ActionType, TriggerAction::TRIGGER_REC_START);
		ASSERT_TRUE(action.CaptureMidiSource);
		EXPECT_EQ(action.CaptureMidiSource->EffectiveChannel, effectiveStation);
		EXPECT_EQ(action.CaptureMidiSource->DeviceIndex, deviceIndex);
	};
	expectSource(FirstReceiver, 1u);
	expectSource(SecondReceiver, 0u);
	expectSource(thirdReceiver, std::nullopt);
}

TEST_F(ManualTriggerRoutingTest, NormalMidiReleaseUsesAdmittedBindingAcrossOverrideChanges)
{
	using namespace engine;
	const auto original = Trigger::MidiValueOnChannel(0x103cu, 1u);
	const auto effective = Trigger::MidiValueOnChannel(0x103cu, 7u);
	const auto splitRelease = Trigger::MidiValueOnChannel(0x103du, 7u);
	const auto physicalRelease = Trigger::MidiValueOnChannel(0x103du, 1u);
	const std::string device = "pad";
	Binding(TRIGGER_CONTROL_ACTIVATE, TRIGGER_MIDI, effective, splitRelease, device, 1u);
	ASSERT_TRUE(A->AddBinding({{TRIGGER_MIDI, effective, 1u, device}, {TRIGGER_MIDI, splitRelease, 1u, device}}, {}));
	Apply({});

	int normalDispatches = 0;
	auto press = [&]
	{
		TimeUsec += 100000;
		const auto normal = [&](std::vector<ManualTriggerRouting::NormalDestination>* recipients)
		{
			++normalDispatches;
			ASSERT_NE(recipients, nullptr);
			base::Action action;
			std::optional<KeyboardTriggerReceipt> receipt;
			A->QueueInputEvent(TRIGGER_INPUT_JOB, Revision, TRIGGER_MIDI, effective, 1u, action, device,
				TimeUsec, {}, &receipt);
			ASSERT_TRUE(receipt);
			recipients->push_back({A, *receipt});
		};
		Routing.Route(Revision, TRIGGER_INPUT_JOB,
			{TRIGGER_MIDI, effective, 1u, original, device, TimeUsec, {}}, true, true, normal);
	};
	press();
	Settle();
	ASSERT_TRUE(A->IsActivateInputDown());

	TimeUsec += 100000;
	Routing.Route(Revision, TRIGGER_INPUT_JOB,
		{TRIGGER_MIDI, physicalRelease, 1u, physicalRelease, device, TimeUsec, {}},
		true, true, [&](auto*) { ++normalDispatches; });
	Settle();
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_EQ(normalDispatches, 1);
	press();
	Settle();
	EXPECT_EQ(normalDispatches, 2);
	ASSERT_EQ(FirstReceiver->Actions().size(), 2u);
	EXPECT_EQ(FirstReceiver->Actions().back().ActionType, TriggerAction::TRIGGER_REC_END);
}

TEST_F(ManualTriggerRoutingTest, SharedSplitReleaseRetiresEveryMatchingManualPress)
{
	using namespace engine;
	Binding(TRIGGER_CONTROL_ACTIVATE, TRIGGER_SERIAL, 10u, 12u, "pedals", 1u);
	Binding(TRIGGER_CONTROL_ACTIVATE, TRIGGER_SERIAL, 11u, 12u, "pedals", 1u);
	Binding(TRIGGER_CONTROL_DITCH, TRIGGER_SERIAL, 12u, 13u, "pedals");
	Apply({"a"});

	ASSERT_TRUE(Physical(TRIGGER_SERIAL, 10u, 10u, true, "pedals"));
	Settle();
	ASSERT_TRUE(Physical(TRIGGER_SERIAL, 11u, 11u, true, "pedals"));
	Settle();
	ASSERT_TRUE(A->IsActivateInputDown());
	EXPECT_TRUE(Physical(TRIGGER_SERIAL, 12u, 12u, true, "pedals"));
	Settle();
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_FALSE(A->IsDitchInputDown());
}

TEST_F(ManualTriggerRoutingTest, NormalSplitReleaseAlsoAdmitsAnotherTriggersPress)
{
	using namespace engine;
	const auto cc = [](unsigned int number)
	{
		midi::MidiEvent event{};
		event.status = 0xB0u;
		event.data1 = static_cast<std::uint8_t>(number);
		event.data2 = 127u;
		unsigned int value = 0u, state = 0u;
		EXPECT_TRUE(Trigger::TryEncodeMidiEvent(event, value, state));
		return value;
	};
	const std::string device = "pad";
	Binding(TRIGGER_CONTROL_ACTIVATE, TRIGGER_MIDI, cc(10u), cc(11u), device, 1u);
	Binding(TRIGGER_CONTROL_ACTIVATE, TRIGGER_MIDI, cc(11u), cc(12u), device, 1u);
	ASSERT_TRUE(A->AddBinding({{TRIGGER_MIDI, cc(10u), 1u, device}, {TRIGGER_MIDI, cc(11u), 1u, device}}, {}));
	ASSERT_TRUE(B->AddBinding({{TRIGGER_MIDI, cc(11u), 1u, device}, {TRIGGER_MIDI, cc(12u), 1u, device}}, {}));
	Apply({});

	const auto routeControl = [&](unsigned int number)
	{
		TimeUsec += 100000;
		const auto value = cc(number);
		const auto dispatch = [&](std::vector<ManualTriggerRouting::NormalDestination>* recipients, bool pressOnly)
		{
			for (const auto& trigger : {A, B})
			{
				base::Action action;
				std::optional<KeyboardTriggerReceipt> admitted, released;
				trigger->QueueInputEvent(TRIGGER_INPUT_JOB, Revision, TRIGGER_MIDI, value, 1u, action, device,
					TimeUsec, {}, &admitted, &released, std::nullopt, pressOnly);
				EXPECT_FALSE(released);
				if (admitted && recipients) recipients->push_back({trigger, *admitted});
			}
		};
		Routing.Route(Revision, TRIGGER_INPUT_JOB, {TRIGGER_MIDI, value, 1u, value, device, TimeUsec, {}},
			true, true, [&](auto* recipients) { dispatch(recipients, false); },
			[&](auto* recipients) { dispatch(recipients, true); });
		Settle();
	};

	routeControl(10u);
	ASSERT_TRUE(A->IsActivateInputDown());
	ASSERT_FALSE(B->IsActivateInputDown());
	routeControl(11u);
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_TRUE(B->IsActivateInputDown());
	routeControl(12u);
	EXPECT_FALSE(B->IsActivateInputDown());
	ASSERT_EQ(FirstReceiver->Actions().size(), 1u);
	ASSERT_EQ(SecondReceiver->Actions().size(), 1u);
}

TEST_F(ManualTriggerRoutingTest, ExcludedAssignedPedalAndSourceCancellationUseTheManualRecipients)
{
	Apply({"a"});
	TouchAction pointer;
	pointer.State = TouchAction::TOUCH_DOWN;
	pointer.Touch = TouchAction::TOUCH_MOUSE;
	pointer.Index = 0;
	pointer.SetActionTime(GetTime());
	EXPECT_TRUE(Routing.Direct(B, true, Revision, pointer, true).IsEaten);
	pointer.State = TouchAction::TOUCH_UP;
	Routing.Direct(B, true, Revision, pointer, true);
	Settle();
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);

	Key(DitchA, true);
	Boundary();
	Routing.RetireEndpoint(engine::TRIGGER_KEY, std::nullopt, engine::TRIGGER_INPUT_UI, false);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_FALSE(A->IsDitchInputDown());
	EXPECT_TRUE(Key(DitchA, false));
	EXPECT_EQ(FirstReceiver->Actions().size(), 1u);
}

TEST_F(ManualTriggerRoutingTest, UnassignedGuiPedalsUseManualRecipients)
{
	Apply({"a", "b"});
	TouchAction pointer;
	pointer.Touch = TouchAction::TOUCH_MOUSE;
	pointer.Index = 0;
	pointer.State = TouchAction::TOUCH_DOWN;
	pointer.SetActionTime(GetTime());
	EXPECT_TRUE(Routing.Direct(Unassigned, true, Revision, pointer, true).IsEaten);
	pointer.State = TouchAction::TOUCH_UP;
	Routing.Direct(Unassigned, true, Revision, pointer, true);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_EQ(Unassigned->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_FALSE(A->IsActivateInputDown());

	pointer.State = TouchAction::TOUCH_DOWN;
	Routing.Direct(Unassigned, false, Revision, pointer, true);
	pointer.State = TouchAction::TOUCH_UP;
	Routing.Direct(Unassigned, false, Revision, pointer, true);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_TRUE(A->GetTakes().empty());
	EXPECT_TRUE(B->GetTakes().empty());
	EXPECT_EQ(std::count_if(FirstReceiver->Actions().begin(), FirstReceiver->Actions().end(),
		[](const auto& command) { return command.ActionType == TriggerAction::TRIGGER_DITCH; }), 1);
}

TEST_F(ManualTriggerRoutingTest, SelectedPedalReachesEverySelectedTriggerAndNormalModeStaysAddressed)
{
	Apply({"a", "b"});
	TouchAction pointer;
	pointer.Touch = TouchAction::TOUCH_MOUSE;
	pointer.Index = 0;
	pointer.SetActionTime(GetTime());
	const auto activate = [&]
	{
		pointer.State = TouchAction::TOUCH_DOWN;
		Routing.Direct(A, true, Revision, pointer, true);
		pointer.State = TouchAction::TOUCH_UP;
		Routing.Direct(A, true, Revision, pointer, true);
		Settle();
	};
	activate();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
	ASSERT_TRUE(Routing.Toggle(Revision, "a"));
	ASSERT_TRUE(Routing.Toggle(Revision, "b"));
	Boundary();
	Routing.Pump();
	activate();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
}

TEST_F(ManualTriggerRoutingTest, FullDestinationRejectsPressAndFailedReleaseFencesAllRecipients)
{
	Apply({"a", "b"});
	base::Action fill;
	while (B->CanQueueManualEdge(engine::TRIGGER_INPUT_UI)) B->QueueExternalControlAction(false, false, fill, Revision);
	EXPECT_TRUE(Key(First, true));
	Settle();
	EXPECT_TRUE(FirstReceiver->Actions().empty());
	EXPECT_TRUE(SecondReceiver->Actions().empty());
	EXPECT_TRUE(Key(First, false));
	EXPECT_TRUE(Key(First, true));
	Settle();
	while (B->CanQueueManualEdge(engine::TRIGGER_INPUT_UI)) B->QueueExternalControlAction(false, false, fill, Revision);
	EXPECT_TRUE(Key(First, false));
	Boundary();
	Routing.Pump();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_FALSE(B->IsActivateInputDown());
	EXPECT_TRUE(Key(Second, true));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_DEFAULT);
}

TEST_F(ManualTriggerRoutingTest, ConsumerParksEachUncommittedBatchHeadAndUsesAdmissionSequence)
{
	Apply({"a", "b"});
	std::atomic<std::uint64_t> committed{0u};
	engine::ManualTriggerGesture firstA, firstB, secondA;
	firstA.Id = firstB.Id = 1u;
	secondA.Id = 2u;
	engine::TriggerInputEdge press{Revision, 0u, engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_EDGE_DOWN, 500u};
	press.ManualGeneration = 1u;
	press.ManualSequence = 1u;
	press.CommittedSequence = &committed;
	press.Gesture = &firstA;
	A->QueueManualEdge(engine::TRIGGER_INPUT_JOB, press);
	Settle(); // Tick after the first write and before the rest of the publication.
	EXPECT_TRUE(FirstReceiver->Actions().empty());
	press.Gesture = &firstB;
	B->QueueManualEdge(engine::TRIGGER_INPUT_JOB, press);
	committed.store(1u, std::memory_order_release);
	press.Gesture = &secondA;
	press.ManualSequence = 2u;
	press.EventTimeUsec = 300u;
	A->QueueManualEdge(engine::TRIGGER_INPUT_UI, press);
	committed.store(2u, std::memory_order_release);
	Settle();
	ASSERT_EQ(FirstReceiver->Actions().size(), 2u);
	EXPECT_EQ(FirstReceiver->Actions().front().ActionType, TriggerAction::TRIGGER_REC_START);
	EXPECT_EQ(FirstReceiver->Actions().back().ActionType, TriggerAction::TRIGGER_REC_END);
	EXPECT_EQ(SecondReceiver->Actions().size(), 1u);
}


TEST_F(ManualTriggerRoutingTest, AcceptedEditKeepsStableSelectionAndUsesNewUnion)
{
	Apply({"a", "b"});
	EXPECT_FALSE(Routing.PrepareRigChange(Revision + 1u));
	Boundary();
	Routing.Pump();
	EXPECT_TRUE(Routing.PrepareRigChange(Revision + 1u));

	const auto before = Rig;
	Rig = std::make_shared<engine::RigSnapshot>();
	Rig->Revision = Revision + 1u;
	Rig->Triggers = {{"added", 0u, Unassigned}, {"a", 1u, A}};
	for (unsigned int i = 0; i < 128u; ++i)
		Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_MIDI, 0x1000u + i, 0x1000u + i, "big");
	Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_KEY, 'M', 'M');
	Routing.PublishRig(Rig);
	Routing.PublishRig(before);
	Boundary();
	Routing.Pump();
	EXPECT_EQ(Routing.Applied()->Selected, std::vector<std::string>{"a"});
	EXPECT_EQ(Routing.Applied()->RigRevision, Revision + 1u);
	EXPECT_FALSE(Routing.Toggle(Revision, "a"));
	EXPECT_FALSE(Key(First, true));
	EXPECT_TRUE(Physical(engine::TRIGGER_MIDI, 0x107fu, 0x107fu, true, "big"));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_TRUE(Key('M', true));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_TRUE(SecondReceiver->Actions().empty());
}

TEST_F(ManualTriggerRoutingTest, DitchChordInvalidatesLateReleasesAndOnlyPunchOwnerCanEndPunch)
{
	auto source = std::make_shared<TestTriggerPunchTarget>();
	auto target = std::make_shared<TestTriggerPunchTarget>();
	FirstReceiver = std::make_shared<SequenceTriggerReceiver>(source, target);
	A->SetReceiver(FirstReceiver);
	Apply({"a", "b"});
	Key(DitchA, true);
	Key(DitchB, true);
	Key(First, true);
	Settle();
	ASSERT_EQ(A->GetState(), engine::TRIGSTATE_OVERDUBBING);
	Key(First, false);
	Key(DitchB, false);
	Key(DitchA, false);
	Key(First, true);
	Settle();
	ASSERT_EQ(A->GetState(), engine::TRIGSTATE_PUNCHEDIN);
	Key(Second, true);
	Key(Second, false);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_PUNCHEDIN);
	ASSERT_TRUE(Routing.Toggle(Revision, "b"));
	Boundary();
	Routing.Pump();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_OVERDUBBING);
	EXPECT_FALSE(A->IsDitchInputDown());
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_TRUE(Key(First, false));
	EXPECT_EQ(std::count_if(FirstReceiver->Actions().begin(), FirstReceiver->Actions().end(),
		[](const auto& command) { return command.ActionType == TriggerAction::TRIGGER_DITCH; }), 0);
}

TEST_F(ManualTriggerRoutingTest, DebounceIsPerPhysicalControlAndARejectedGestureIsNeverReplayed)
{
	TriggerParams parameters;
	parameters.DebounceMs = 500u;
	A = std::make_shared<Trigger>(parameters);
	A->SetReceiver(FirstReceiver);
	Rig->Triggers[0].Instance = A;
	Apply({"a"});
	Key(First, true);
	Settle();
	Key(First, false);
	Key(First, true);
	Key(First, false);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_FALSE(A->IsActivateInputDown());
	Key(Second, true);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_EQ(FirstReceiver->Actions().size(), 2u);
}


TEST_F(ManualTriggerRoutingTest, SharedStationKeepsIndependentCaptureOwnership)
{
	Config.emplace();
	Config->Audio.NumChannelsIn = 2u;
	Config->Trigger = {0u, 0u};
	Config->Loop = {0u};
	auto station = MakeTestStation("manual-shared-station");
	TriggerParams record;
	record.InputChannels = {0u};
	A = std::make_shared<Trigger>(record);
	B = std::make_shared<Trigger>(record);
	A->SetReceiver(station);
	B->SetReceiver(station);
	Rig->Triggers[0].Instance = A;
	Rig->Triggers[1].Instance = B;
	Apply({"a", "b"});
	Key(First, true, 10000u);
	Settle();
	ASSERT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	ASSERT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
	ASSERT_EQ(A->GetTakes().size(), 1u);
	ASSERT_EQ(B->GetTakes().size(), 1u);
	const auto aId = A->GetTakes()[0].TargetTakeId;
	const auto bId = B->GetTakes()[0].TargetTakeId;
	EXPECT_NE(aId, bId);
	EXPECT_EQ(station->GetLoopTakeSnapshot().size(), 2u);

	ASSERT_TRUE(Routing.Toggle(Revision, "b"));
	Boundary();
	Routing.Pump();
	Key(First, false, 10200u);
	Key(DitchA, true, 10300u);
	Key(DitchA, false, 10400u);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
	ASSERT_EQ(station->GetLoopTakeSnapshot().size(), 1u);
	EXPECT_EQ(station->GetLoopTakeSnapshot().front()->Id(), bId);
}
