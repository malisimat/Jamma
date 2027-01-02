#include "EngineTestBuilders.h"
#include "SceneTestFixture.h"
#include "../gui/LoopGridEditorTestAccess.h"

#include <glm/ext.hpp>
#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <vector>

#include "gtest/gtest.h"
#include "gui/GuiButton.h"
#include "gui/GuiRack.h"
#include "gui/LinkedGain.h"
#include "engine/StationRemote.h"
#include "midi/MidiEvent.h"
#include "midi/MidiLoopEditUndo.h"
#include "engine/TakeRemovalRequest.h"

using actions::KeyAction;
using actions::TouchAction;
using engine::GroupCommand;
using engine::Loop;
using engine::LoopTake;
using engine::Scene;
using engine::SceneParams;
using engine::Station;
using test::LeftMouseButtonMask;
using test::MakeSceneTouch;
using test::MakeSceneTouchMove;
using test::MakeTestStation;
using test::RightMouseButtonMask;
using test::TestScene;

static gui::GuiButtonParams MakeSceneButtonParams(utils::Position2d position,
	utils::Size2d size)
{
	gui::GuiButtonParams params;
	params.Position = position;
	params.Size = size;
	params.MinSize = size;
	return params;
}

TEST(Scene, PopupTouchUpClearsAnEarlierTouchCapture) {
	TestScene scene;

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
	TestScene scene;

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
	TestScene scene;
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

class EditorSelectionTestData
{
public:
	static LoopTake::MidiExportState MakeMidiExportState(
		std::initializer_list<unsigned int> channels,
		std::initializer_list<unsigned int> populatedChannels = {}, bool controllerOnly = false)
	{
		LoopTake::MidiExportState state;
		state.LoopLengthSamps = 400u;
		for (const auto channel : channels)
		{
			LoopTake::MidiStreamExport stream;
			stream.Channel = channel;
			stream.Loop.LoopLengthSamps = 400u;
			if (std::find(populatedChannels.begin(), populatedChannels.end(), channel) != populatedChannels.end())
			{
				stream.Loop.EventCount = controllerOnly ? 1u : 2u;
				stream.Loop.Events[0] = controllerOnly ? midi::MidiEvent{20u, static_cast<std::uint8_t>(0xB0u | channel), 11u, 80u}
					: midi::MidiEvent::MakeNoteOn(20u, channel, 60u, 100u);
				if (!controllerOnly) stream.Loop.Events[1] = midi::MidiEvent::MakeNoteOff(40u, channel, 60u);
			}
			state.Streams.push_back(stream);
		}
		return state;
	}

	static std::shared_ptr<LoopTake> AddMidiTake(const std::shared_ptr<Station>& station,
		std::initializer_list<unsigned int> channels,
		std::initializer_list<unsigned int> populatedChannels = {}, bool controllerOnly = false)
	{
		auto take = station->AddTake();
		const auto state = MakeMidiExportState(channels, populatedChannels, controllerOnly);
		EXPECT_TRUE(take->RestoreMidiFromExport(state));
		station->CommitChanges();
		return take;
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

TEST(Scene, LoopGridEditorTracksOneMidiLoopAndClosesWhenItIsReplaced) {
	TestScene scene;
	auto station = MakeTestStation("editor-midi");
	scene.AddStationForTest(station);
	auto take = station->AddTake();
	const auto state = EditorSelectionTestData::MakeMidiExportState({0u, 1u}, {0u, 1u});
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
	TestScene scene;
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
	TestScene scene;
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
	TestScene scene;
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
	TestScene scene;
	auto station = MakeTestStation("editor-midi-selection-depth");
	scene.AddStationForTest(station);
	auto take = station->AddTake();
	const auto state = EditorSelectionTestData::MakeMidiExportState({0u}, {0u});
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
	TestScene scene;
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
	TestScene scene;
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

TEST(Scene, EditorPrefersSelectedHoverThenRecentSelectionAndUsesHoverWithoutSelection)
{
	for (const auto depth : {Scene::VIEW_LOOPTAKE, Scene::VIEW_LOOP})
	{
		SCOPED_TRACE(::testing::Message() << "selection depth " << depth);
		TestScene scene; scene.PauseJobForTest();
		auto station = MakeTestStation("editor-hover"); scene.AddStationForTest(station);
		auto first = EditorSelectionTestData::AddMidiTake(station, {0u}, {0u});
		auto recent = EditorSelectionTestData::AddMidiTake(station, {1u}, {1u});
		auto unselected = EditorSelectionTestData::AddMidiTake(station, {2u}, {2u});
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
		TestScene scene; scene.PauseJobForTest();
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

TEST(Scene, MiddleClickUsesPendingDirectionAndOnlyExpandsAudioLoopsAfterRelease)
{
	TestScene scene;
	scene.PauseJobForTest();
	auto station = MakeTestStation();
	scene.AddStationForTest(station);
	auto a = EditorSelectionTestData::AddMidiTake(station, {0u});
	auto first = a->AddLoop(0, station->Id());
	auto sibling = a->AddLoop(1, station->Id());
	auto b = station->AddTake();
	auto other = b->AddLoop(0, station->Id());
	station->CommitChanges();
	scene.SetSelectionDepthForTest(Scene::VIEW_LOOP);
	auto midi = a->GetMidiLoops().front()->Model();
	midi->Select();
	first->Select();
	other->Select();
	other->SetGroupMutedAudio(true);
	const auto point = scene.CanvasPointForTest();
	auto click = [&](const auto& element) {
		EditorSelectionTestData::Hover(scene, element);
		scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, point, 1, 2u));
		scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, point, 1, 0u));
	};
	const engine::GroupTargetId id{engine::GroupTargetKind::AudioLoop, station->Id(), a->Id(), first->Id()};
	EditorSelectionTestData::Hover(scene, first);
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, point, 1, 2u));
	scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, point + utils::Position2d{18, 0}, 1, 0u));
	EXPECT_FALSE(scene.DesiredMuteForTest(id)); // A coalesced drag is not a group click.
	click(first);
	EXPECT_TRUE(scene.DesiredMuteForTest(id));
	click(first);
	EXPECT_FALSE(scene.DesiredMuteForTest(id));
	ASSERT_TRUE(scene.ApplyMuteBoundaryForTest());
	EXPECT_FALSE(first->IsMuted());
	EXPECT_FALSE(other->IsMuted());
	click(other);
	ASSERT_TRUE(scene.ApplyMuteBoundaryForTest());
	EXPECT_TRUE(first->IsMuted());
	EXPECT_TRUE(other->IsMuted());
	EXPECT_FALSE(sibling->IsMuted());
	EXPECT_FALSE(a->IsMuted());
	click(midi);
	ASSERT_TRUE(scene.ApplyMuteBoundaryForTest());
	EXPECT_TRUE(a->IsMuted());
	EXPECT_FALSE(b->IsMuted());
}

TEST(Scene, TakeGainDragPublishesBeforeReleaseAndUndoesTheOriginalOwners)
{
	TestScene scene;
	scene.PauseJobForTest();
	auto a = MakeTestStation("A"), b = MakeTestStation("B");
	auto leader = a->AddTake(), peer = b->AddTake();
	leader->AddLoop(0, "leader");
	peer->AddLoop(0, "peer");
	a->CommitChanges();
	b->CommitChanges();
	scene.AddStationForTest(a);
	scene.AddStationForTest(b);
	scene.SetSelectionDepthForTest(Scene::VIEW_LOOPTAKE);
	leader->Select();
	peer->Select();
	leader->SetRackVisibility(true);
	peer->SetRackVisibility(false);
	auto rack = leader->GetGuiRack();
	rack->SetMasterControlsVisible(true);
	auto slider = rack->GetMasterSlider();
	auto hidden = peer->GetGuiRack()->GetMasterSlider();
	const auto& params = slider->ScaleParams();
	slider->SetSize({40u, 136u + params.DragControlSize.Height + 2u * params.DragGap.Height});
	const auto point = scene.CanvasPointForTest();
	rack->SetPosition(rack->Position() + (point - slider->GlobalPosition()) - utils::Position2d{10, 10});
	auto gain = [](double db) { return std::pow(10., db / 20.); };
	leader->SetMasterGain(gain(-6));
	peer->SetMasterGain(1.);
	auto press = [&] { scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, point, 0, LeftMouseButtonMask)); };
	auto move = [&](int distance) { scene.OnAction(MakeSceneTouchMove(point + utils::Position2d{0, distance}, LeftMouseButtonMask)); };
	auto release = [&] { scene.OnAction(MakeSceneTouch(TouchAction::TOUCH_UP, point, 0, 0u)); };
	press();
	ASSERT_TRUE(slider->Dragging());
	for (int pixels : {3, 6, 6})
	{
		move(pixels);
		EXPECT_NEAR(gain(-6. + pixels * .5), leader->MasterLevelForExport(), 1.e-10);
		EXPECT_NEAR(gain(pixels * .5), peer->MasterLevelForExport(), 1.e-10);
		EXPECT_EQ(leader->MasterLevelForExport(), slider->Value());
		EXPECT_EQ(peer->MasterLevelForExport(), hidden->Value());
	}
	release();
	peer->DeSelect();
	KeyAction undo;
	undo.KeyChar = 'Z';
	undo.Modifiers = base::Action::MODIFIER_CTRL;
	undo.KeyActionType = KeyAction::KEY_UP;
	scene.OnAction(undo);
	EXPECT_EQ(gain(-6), leader->MasterLevelForExport());
	EXPECT_EQ(1., peer->MasterLevelForExport());
	peer->Select();
	peer->SetMasterGain(gain(19));
	press();
	move(6);
	EXPECT_DOUBLE_EQ(10., hidden->Value());
	move(0);
	EXPECT_EQ(gain(19), hidden->Value());
	move(-8);
	scene.OnAction(MakeSceneTouchMove(point, 0u));
	EXPECT_EQ(gain(19), hidden->Value());
	EXPECT_EQ(gain(-6), slider->Value());
	release();

	leader->SetMasterGain(1.);
	peer->SetMasterGain(0.);
	press();
	move(6);
	EXPECT_NEAR(gain(-45), hidden->Value(), 1.e-10);
	move(0);
	release();
	EXPECT_EQ(0., hidden->Value());
	press();
	release();
	press();
	release();
	EXPECT_EQ(1., peer->MasterLevelForExport());
	scene.OnAction(undo);
	EXPECT_EQ(0., peer->MasterLevelForExport());

	press();
	move(6);
	slider->Parent()->SetVisible(false);
	release();
	EXPECT_NEAR(gain(-45), peer->MasterLevelForExport(), 1.e-10);
	scene.OnAction(undo);
	EXPECT_EQ(1., leader->MasterLevelForExport());
	EXPECT_EQ(0., peer->MasterLevelForExport());
}

TEST(Scene, SliderUndoRetainsDisabledTargetAndDiscardsStaleTargets)
{
	TestScene scene;
	scene.PauseJobForTest();
	auto older = std::make_shared<gui::GuiSlider>(gui::GuiSliderParams::PanelHorizontal("", 120u));
	auto rebound = std::make_shared<gui::GuiSlider>(gui::GuiSliderParams::PanelHorizontal("", 120u));
	auto expired = std::make_shared<gui::GuiSlider>(gui::GuiSliderParams::PanelHorizontal("", 120u));
	auto detached = std::make_shared<gui::GuiSlider>(gui::GuiSliderParams::PanelHorizontal("", 120u));
	detached->SetReceiver(older);
	auto addEdit = [&](const auto& slider) {
		slider->SetValue(.25, true);
		auto press = MakeSceneTouch(TouchAction::TOUCH_DOWN, {20, 10}, 0, LeftMouseButtonMask);
		ASSERT_TRUE(slider->OnAction(press).IsEaten);
		slider->OnAction(MakeSceneTouchMove({30, 10}, LeftMouseButtonMask));
		press.State = TouchAction::TOUCH_UP;
		auto edit = slider->OnAction(press).Undo;
		ASSERT_TRUE(edit);
		scene.UndoForTest().Add(edit);
	};
	addEdit(older);
	addEdit(rebound);
	addEdit(expired);
	addEdit(detached);
	rebound->InvalidateUndoHistory();
	expired.reset();
	detached->DetachGuiOwnershipForRetirement();

	KeyAction undo;
	undo.KeyChar = 'Z';
	undo.Modifiers = base::Action::MODIFIER_CTRL;
	undo.KeyActionType = KeyAction::KEY_UP;
	EXPECT_TRUE(scene.OnAction(undo).IsEaten);
	EXPECT_GT(detached->Value(), .25);
	EXPECT_TRUE(scene.OnAction(undo).IsEaten);
	EXPECT_TRUE(scene.OnAction(undo).IsEaten);
	EXPECT_GT(rebound->Value(), .25);
	older->SetEnabled(false);
	scene.OnAction(undo);
	EXPECT_GT(older->Value(), .25);
	older->SetEnabled(true);
	ASSERT_TRUE(older->OnAction(MakeSceneTouch(TouchAction::TOUCH_DOWN, {20, 10}, 0, LeftMouseButtonMask)).IsEaten);
	ASSERT_TRUE(older->Dragging());
	scene.OnAction(undo);
	EXPECT_GT(older->Value(), .25);
	older->AbandonDrag();
	EXPECT_TRUE(scene.OnAction(undo).IsEaten);
	EXPECT_EQ(.25, older->Value());
}

TEST(Scene, GainUndoRetainsBusyGroupAndDiscardsReboundGroup)
{
	TestScene scene;
	scene.PauseJobForTest();
	auto a = MakeTestStation("gain-a"), b = MakeTestStation("gain-b");
	scene.AddStationForTest(a);
	scene.AddStationForTest(b);
	const gui::LinkedGain::Stations stations{a, b};
	engine::HierarchySelection::SelectAllLocal(engine::HierarchySelection::BorrowLocked(stations), base::DEPTH_STATION);
	const auto slider = a->GetGuiRack()->GetMasterSlider();
	auto older = gui::LinkedGain::Capture(stations, base::DEPTH_STATION, slider);
	ASSERT_TRUE(older);
	a->SetMasterGain(.5);
	older->Apply(stations, false);
	scene.UndoForTest().Add(older->Finish());

	auto takeA = a->AddTake(), takeB = b->AddTake();
	takeA->AddLoop(0, "gain-a");
	takeB->AddLoop(0, "gain-b");
	a->CommitChanges();
	b->CommitChanges();
	takeA->Select();
	takeB->Select();
	auto addTakeEdit = [&] {
		auto edit = gui::LinkedGain::Capture(stations, base::DEPTH_LOOPTAKE, takeA->GetGuiRack()->GetMasterSlider());
		ASSERT_TRUE(edit);
		takeA->SetMasterGain(.25);
		edit->Apply(stations, false);
		scene.UndoForTest().Add(edit->Finish());
	};
	addTakeEdit();

	KeyAction undo;
	undo.KeyChar = 'Z';
	undo.Modifiers = base::Action::MODIFIER_CTRL;
	undo.KeyActionType = KeyAction::KEY_UP;
	b->SetMembershipRemoving(true);
	scene.OnAction(undo);
	EXPECT_NEAR(.25, takeA->MasterLevelForExport(), 1.e-10);
	EXPECT_NEAR(.25, takeB->MasterLevelForExport(), 1.e-10);
	b->SetMembershipRemoving(false);
	scene.OnAction(undo);
	EXPECT_EQ(1., takeA->MasterLevelForExport());
	EXPECT_EQ(1., takeB->MasterLevelForExport());
	EXPECT_NEAR(.5, b->MasterLevelForExport(), 1.e-10);

	addTakeEdit();
	takeB->GetGuiRack()->GetMasterSlider()->InvalidateUndoHistory();
	EXPECT_TRUE(scene.OnAction(undo).IsEaten);
	EXPECT_NEAR(.25, takeA->MasterLevelForExport(), 1.e-10);
	EXPECT_NEAR(.25, takeB->MasterLevelForExport(), 1.e-10);
	EXPECT_EQ(.5, a->MasterLevelForExport());
	scene.OnAction(undo);
	EXPECT_EQ(1., a->MasterLevelForExport());
	EXPECT_EQ(1., b->MasterLevelForExport());
}

TEST(Scene, DeletedMidiStreamAndReorderedGainTargetDoNotBlockEarlierUndo)
{
	TestScene scene;
	scene.PauseJobForTest();
	auto a = MakeTestStation("gain-a"), b = MakeTestStation("gain-b");
	scene.AddStationForTest(a);
	scene.AddStationForTest(b);
	const gui::LinkedGain::Stations stations{a, b};
	a->Select();
	b->Select();
	auto gain = gui::LinkedGain::Capture(stations, base::DEPTH_STATION, a->GetGuiRack()->GetMasterSlider());
	ASSERT_TRUE(gain);
	a->SetMasterGain(.5);
	gain->Apply(stations, false);
	auto& history = scene.UndoForTest();
	history.Add(gain->Finish());
	auto first = EditorSelectionTestData::AddMidiTake(a, {0u, 1u}, {0u, 1u});
	auto second = EditorSelectionTestData::AddMidiTake(a, {2u}, {2u});
	first->Select();
	second->Select();
	auto pair = gui::LinkedGain::Capture(stations, base::DEPTH_LOOPTAKE, first->GetGuiRack()->GetMasterSlider());
	ASSERT_TRUE(pair);
	first->SetMasterGain(.25);
	pair->Apply(stations, false);
	history.Add(pair->Finish());
	const auto removed = first->GetMidiLoops().front();
	auto state = std::make_unique<midi::MidiLoop::EditState>();
	ASSERT_TRUE(removed->SnapshotForEdit(*state));
	history.Add(std::make_shared<actions::MidiLoopEditUndo>(first, removed, *state, *state, state->SourceRevision,
		std::make_shared<actions::MidiEditRevisionCursor>()));
	ASSERT_TRUE(a->ReorderTakes(a->LoopTakeRevision(), a->TakeDisplayRevision(), {second->Id(), first->Id()}));
	EXPECT_EQ("Station 1 / take 1", engine::TakeRemovalRequest::Capture(a, second, stations).Label);
	auto edit = first->PrepareChildRemoval({}, {removed});
	ASSERT_TRUE(edit && a->RemoveChildren(first, *edit));
	EXPECT_EQ((std::vector{second, first}), a->GetLoopTakesInDisplayOrder());
	engine::Station::Removal batch;
	batch.Whole.push_back(second);
	ASSERT_TRUE(a->PrepareRemoval(batch));
	a->AdoptRemovalAtAudioBoundary(batch);
	a->CommitRemoval(batch);
	a->FinishRemoval(batch);
	KeyAction undo;
	undo.KeyChar = 'Z';
	undo.Modifiers = base::Action::MODIFIER_CTRL;
	undo.KeyActionType = KeyAction::KEY_UP;
	ASSERT_TRUE(scene.OnAction(undo).IsEaten); // Removed MIDI stream, still pinned.
	ASSERT_TRUE(scene.OnAction(undo).IsEaten); // One gain target was deleted.
	EXPECT_EQ(.25, first->MasterLevelForExport());
	EXPECT_EQ(.5, a->MasterLevelForExport());
	ASSERT_TRUE(scene.OnAction(undo).IsEaten);
	EXPECT_EQ(1., a->MasterLevelForExport());
	EXPECT_EQ(1., b->MasterLevelForExport());
}

TEST(Scene, GainScopeRequiresGrabbedOwnerAtDepthAndDeduplicatesStereo)
{
	using Selection = engine::HierarchySelection;
	using Restore = gui::LinkedGain::RestoreResult;
	auto a = MakeTestStation("left"), b = MakeTestStation("right");
	engine::StationParams params;
	params.Size = {100, 100};
	auto remote = std::make_shared<engine::StationRemote>(params,
		Station::GetMixerParams(params.Size, audio::MergeMixBehaviourParams{}));
	gui::LinkedGain::Stations stations{a, remote, b};
	const auto view = Selection::BorrowLocked(stations);
	auto first = a->AddTake();
	auto second = EditorSelectionTestData::AddMidiTake(b, {0u});
	auto unselected = b->AddTake();
	auto lead = first->AddLoop(0, "a");
	auto left = second->AddLoop(0, "b");
	auto right = second->AddLoop(1, "b");
	a->SetNumBusChannels(2);
	b->SetNumBusChannels(2);
	a->CommitChanges();
	b->CommitChanges();
	remote->Select();
	Selection::SelectAllLocal(view, base::DEPTH_STATION);
	EXPECT_EQ(2u, Selection::SelectedLocal(view, base::DEPTH_STATION).size());
	auto masters = gui::LinkedGain::Capture(stations, base::DEPTH_STATION, a->GetGuiRack()->GetMasterSlider());
	ASSERT_TRUE(masters);
	a->SetMasterGain(.5);
	masters->Apply(stations, false);
	EXPECT_NEAR(.5, b->MasterLevelForExport(), 1.e-10);
	EXPECT_EQ(1., first->MasterLevelForExport());
	auto entry = std::dynamic_pointer_cast<gui::LinkedGainUndo>(masters->Finish());
	ASSERT_TRUE(entry);
	auto replacement = MakeTestStation("right");
	EXPECT_EQ(Restore::Stale, entry->Edit.Restore({a, remote, replacement}));
	EXPECT_EQ(.5, a->MasterLevelForExport());
	EXPECT_EQ(Restore::Restored, entry->Edit.Restore(stations));
	EXPECT_EQ(1., a->MasterLevelForExport());
	unselected->DeSelect();
	second->SetRackVisibility(false);
	ASSERT_TRUE(gui::LinkedGain::Capture(stations, base::DEPTH_LOOPTAKE, first->GetGuiRack()->GetMasterSlider()));
	EXPECT_FALSE(gui::LinkedGain::Capture(stations, base::DEPTH_LOOPTAKE, unselected->GetGuiRack()->GetMasterSlider()));
	EXPECT_FALSE(gui::LinkedGain::Capture(stations, base::DEPTH_STATION, first->GetGuiRack()->GetMasterSlider()));
	ASSERT_TRUE(second->SetChannelControl(1, .7));
	ASSERT_TRUE(second->ToggleStereoLink(0));
	EXPECT_TRUE(first->GetStereoLinks().empty());
	lead->Select();
	left->DeSelect();
	right->Select();
	second->GetMidiLoops().front()->Model()->Select();
	auto capture = gui::LinkedGain::Capture(stations, base::DEPTH_LOOP, first->GetGuiRack()->GetChannelSlider(0));
	ASSERT_TRUE(capture);
	EXPECT_EQ(2u, capture->Size());
	EXPECT_EQ(3u, Selection::SelectedFor(view, base::DEPTH_LOOP, lead).size());
	EXPECT_FALSE(gui::LinkedGain::Capture(stations, base::DEPTH_LOOP, second->GetGuiRack()->GetChannelSlider(0)));
	left->Select();
	EXPECT_FALSE(gui::LinkedGain::Capture(stations, base::DEPTH_LOOP, second->GetGuiRack()->GetChannelSlider(1)));
	Selection::Clear(view);
	EXPECT_TRUE(capture->Current(stations));
	first->SetChannelControl(0, 2.);
	EXPECT_NE(std::string::npos, capture->Apply(stations, false).find("1 stereo"));
	EXPECT_NEAR(2., left->Mixer()->UnmutedLevel(), 1.e-10);
	EXPECT_NEAR(1.4, right->Mixer()->UnmutedLevel(), 1.e-6);
	const auto balance = second->GetStereoLinks().front().Balance;
	ASSERT_TRUE(second->SetChannelControl(1, -.5));
	EXPECT_EQ(Restore::Blocked, capture->Restore(stations));
	EXPECT_EQ(2., lead->Mixer()->UnmutedLevel());
	ASSERT_TRUE(second->SetChannelControl(1, balance));
	ASSERT_EQ(Restore::Restored, capture->Restore(stations));
	EXPECT_EQ(.7, right->Mixer()->UnmutedLevel());

	// Resetting the linked leader to its current peak can round its quieter channel through float balance.
	lead->Select();
	left->Select();
	auto samePeak = gui::LinkedGain::Capture(stations, base::DEPTH_LOOP, second->GetGuiRack()->GetChannelSlider(0));
	ASSERT_TRUE(samePeak);
	ASSERT_TRUE(second->SetChannelControl(0, 1.));
	samePeak->Apply(stations, true);
	EXPECT_EQ(1., left->Mixer()->UnmutedLevel());
	ASSERT_NE(.7, right->Mixer()->UnmutedLevel());
	auto stereoEntry = std::dynamic_pointer_cast<gui::LinkedGainUndo>(samePeak->Finish());
	ASSERT_TRUE(stereoEntry);
	ASSERT_EQ(Restore::Restored, stereoEntry->Edit.Restore(stations));
	EXPECT_EQ(.7, right->Mixer()->UnmutedLevel());

	first->SetChannelControl(0, 2.);
	capture->Apply(stations, false);
	ASSERT_TRUE(second->ToggleStereoLink(0));
	EXPECT_FALSE(capture->Current(stations));
	EXPECT_EQ(Restore::Stale, capture->Restore(stations));
	EXPECT_EQ(2., lead->Mixer()->UnmutedLevel());
}

TEST(Scene, EditorUsesCommittedRecentSelectionAcrossLifecycle)
{
	TestScene scene; scene.PauseJobForTest();
	auto stationA = MakeTestStation("recent-A"), stationB = MakeTestStation("recent-B");
	scene.AddStationForTest(stationA); scene.AddStationForTest(stationB);
	stationB->SetIndex(1u); // Test-only AddStation does not perform a rig membership reindex.
	auto a = EditorSelectionTestData::AddMidiTake(stationA, {0u});
	auto aggregate = EditorSelectionTestData::AddMidiTake(stationA, {8u}); aggregate->Select();
	auto b = EditorSelectionTestData::AddMidiTake(stationB, {4u}, {4u});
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
	const auto recalled = gui::LinkedGain::Capture({stationA, stationB}, base::DEPTH_LOOPTAKE, a->GetGuiRack()->GetMasterSlider());
	ASSERT_TRUE(recalled);
	EXPECT_EQ(3u, recalled->Size());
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
	TestScene scene; scene.PauseJobForTest();
	auto station = MakeTestStation("channel-five"); scene.AddStationForTest(station);
	auto take = EditorSelectionTestData::AddMidiTake(station, {0u, 4u, 7u}, {4u}, true);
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
	TestScene replacement; replacement.PauseJobForTest();
	auto replacementStation = MakeTestStation("replacement"); replacement.AddStationForTest(replacementStation);
	EditorSelectionTestData::AddMidiTake(replacementStation, {0u})->Select();
	EditorSelectionTestData::AddMidiTake(replacementStation, {4u})->Select();
	EditorSelectionTestData::OpenKey(replacement); EXPECT_FALSE(replacement.IsLoopGridEditorOpen());
}

TEST(Scene, MixedTakeEditorDefaultsToMidiButExplicitAudioHoverRemainsEligible)
{
	TestScene scene; scene.PauseJobForTest();
	auto station = MakeTestStation("mixed-editor"); scene.AddStationForTest(station);
	auto take = EditorSelectionTestData::AddMidiTake(station, {0u, 4u, 7u}, {4u});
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
	TestScene scene;
	auto station = MakeTestStation("editor-midi-aggregate");
	scene.AddStationForTest(station);
	auto take = station->AddTake();
	const auto state = EditorSelectionTestData::MakeMidiExportState({0u, 1u}, {0u, 1u});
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
	TestScene scene;
	auto station = MakeTestStation("editor-midi-default-channel");
	scene.AddStationForTest(station);
	auto take = station->AddTake();
	const auto state = EditorSelectionTestData::MakeMidiExportState({4u, 1u, 7u});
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

TEST(Scene, NinjamDisconnectClosesTempoPromptBeforeNextFrame) {
	class TempoPromptScene : public TestScene
	{
	public:
		void ShowTempoPrompt()
		{
			_workspace->SynchronizeTempoPrompt(ninjam::NinjamTempoProposal{
				{ 1u, 1u }, { 144000u, 44100u, 18000u, 147.0f, 8u } });
		}
		bool TempoPromptOpen() const { return _workspace->PopupOpen(); }
	};
	TempoPromptScene scene;
	scene.ShowTempoPrompt();
	ASSERT_TRUE(scene.TempoPromptOpen());

	scene.DisconnectNinjam();

	EXPECT_FALSE(scene.TempoPromptOpen());
}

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

TEST(MoveSlots, EverySmallSubsetPreservesMembershipBothRelativeOrdersAndGaps)
{
	for (int n = 1; n <= 8; ++n)
		for (int mask = 1; mask < (1 << n); ++mask)
		{
			std::vector<int> moving, others;
			for (int i = 0; i < n; ++i) ((mask >> i) & 1 ? moving : others).push_back(i);
			for (int d = -n; d <= n; ++d)
			{
				const auto order = gui::MoveSlots::Order(n, moving, d);
				std::vector<int> moved, rest;
				for (int i = 0; i < n; ++i)
				{
					ASSERT_GE(order[i], 0);
					ASSERT_LT(order[i], n);
					((mask >> order[i]) & 1 ? moved : rest).push_back(order[i]);
					if (!d) EXPECT_EQ(i, order[i]);
				}
				EXPECT_EQ(moving, moved);
				EXPECT_EQ(others, rest);
				if (d == n) EXPECT_TRUE(std::equal(moving.rbegin(), moving.rend(), order.rbegin()));
				if (d == -n) EXPECT_TRUE(std::equal(moving.begin(), moving.end(), order.begin()));
			}
		}
}

TEST(MoveSlots, ReversesImmediatelyAfterCompressionFromEitherGripAndResistsJitter)
{
	for (const int grip : {1, 3})
	{
		gui::MoveSlots slots({0, 100, 200, 300, 400, 500, 600, 700}, {1, 3}, grip);
		EXPECT_FALSE(slots.Travel(51));
		EXPECT_TRUE(slots.Travel(4));
		EXPECT_FALSE(slots.Travel(-6));
		slots.Travel(251);
		EXPECT_EQ((std::vector<int>{0, 2, 4, 5, 1, 6, 3, 7}), slots.Current());
		slots.Travel(100);
		const std::vector<int> nearEnd{0, 2, 4, 5, 6, 1, 7, 3};
		EXPECT_EQ(nearEnd, slots.Current());
		slots.Travel(1000);
		EXPECT_FLOAT_EQ(grip == 1 ? 6.0f : 7.0f, slots.GrabbedPosition());
		EXPECT_EQ((std::vector<int>{0, 2, 4, 5, 6, 7, 1, 3}), slots.Current());
		slots.Travel(-100);
		EXPECT_EQ(nearEnd, slots.Current());
		slots.Travel(-400);
		EXPECT_EQ((std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}), slots.Current());
		slots.Travel(-1000);
		EXPECT_FLOAT_EQ(grip == 1 ? 0.0f : 1.0f, slots.GrabbedPosition());
		EXPECT_EQ((std::vector<int>{1, 3, 0, 2, 4, 5, 6, 7}), slots.Current());
	}
}

TEST(Scene, MovingStationGripPreviewsOnlyAndConsumesLostCaptureRelease)
{
	const auto a = MakeTestStation("A"), b = MakeTestStation("B");
	a->SetModelPosition({-300, 0, 0});
	b->SetModelPosition({300, 0, 0});
	a->Select();
	b->DeSelect();
	gui::GuiHudParams params;
	params.Size = {1000, 800};
	auto hud = std::make_shared<gui::GuiHud>(params);
	gui::GuiStationControls controls;
	const auto view = glm::scale(glm::mat4(1.0f), glm::vec3(0.001f));
	b->GetGuiRack()->SetMasterControlsVisible(false);
	controls.Update({a, b}, view, params.Size, true, true, false, true);
	ASSERT_EQ(2u, controls.Grips().size());
	EXPECT_FALSE(controls.Grips().back().Button->IsVisible());
	EXPECT_EQ(nullptr, controls.GripAt(controls.Grips().back().Centre()));
	EXPECT_EQ(48u, controls.Grips().front().Button->GetSize().Width);
	EXPECT_EQ(48u, controls.Grips().front().Button->GetSize().Height);
	const auto start = controls.Grips().front().Button->Position() + utils::Position2d{5, 5};
	const auto grip = controls.Grips().front().Button;
	const auto end = start + utils::Position2d{350, 0};
	gui::MoveGesture gesture;
	auto down = MakeSceneTouch(TouchAction::TOUCH_DOWN, start, 0, LeftMouseButtonMask);
	auto up = MakeSceneTouch(TouchAction::TOUCH_UP, end, 0, 0);
	EXPECT_FALSE(gesture.Press(down, base::DEPTH_LOOP, {a, b}, controls, *hud));
	ASSERT_TRUE(gesture.Press(down, base::DEPTH_STATION, {a, b}, controls, *hud));
	EXPECT_EQ(gui::GuiMoveGrip::STATE_DOWN, grip->GestureState());
	gesture.Move(MakeSceneTouchMove(end, LeftMouseButtonMask), *hud);
	EXPECT_FLOAT_EQ(300, a->PresentationModelPosition().X);
	EXPECT_FLOAT_EQ(-300, a->ModelPosition().X);
	EXPECT_FALSE(gesture.Current(base::DEPTH_STATION, {a, MakeTestStation("B")}, *hud));
	gesture.Move(MakeSceneTouchMove(end, 0), *hud);
	EXPECT_FALSE(gesture.Captured());
	EXPECT_EQ(gui::GuiMoveGrip::STATE_NORMAL, grip->GestureState());
	EXPECT_TRUE(gesture.ConsumeRelease(up));
	gesture.Advance(0.2f, params.Size, *hud);
	EXPECT_FLOAT_EQ(-300, a->PresentationModelPosition().X);
	EXPECT_TRUE(a->IsSelected() && !b->IsSelected());
	b->Select();
	ASSERT_TRUE(gesture.Press(down, base::DEPTH_STATION, {a, b}, controls, *hud));
	gesture.Move(MakeSceneTouchMove(end, LeftMouseButtonMask), *hud);
	EXPECT_FALSE(gesture.Release(up)); // Both selected at Station depth.
	EXPECT_EQ(gui::GuiMoveGrip::STATE_NORMAL, grip->GestureState());
}

TEST(Scene, ProjectedGripUnderSettingsBecomesReachableWhenCtrlSuppressesSettings)
{
	class GripScene : public TestScene
	{
	public:
		gui::Workspace& Workspace() { return *_workspace; }
	};
	GripScene scene;
	scene.PauseJobForTest();
	auto& workspace = scene.Workspace();
	const auto panel = workspace.MainPanel();
	const auto handle = panel->TryGetChild(1u);
	ASSERT_TRUE(handle);
	const auto point = handle->GlobalPosition() + utils::Position2d{ 5, 5 };
	ASSERT_TRUE(panel->RouteHitTest(panel->GlobalToLocal(point)));

	const auto first = MakeTestStation("first"), second = MakeTestStation("second");
	first->SetModelPosition({ -300, 0, 0 });
	second->SetModelPosition({ 300, 0, 0 });
	auto& controls = gui::WorkspaceTestAccess::StationControls(workspace);
	const auto projection = glm::scale(glm::mat4(1.0f), glm::vec3(0.001f));
	controls.Update({ first, second }, projection, { 1400u, 900u }, true, true, false, true);
	ASSERT_EQ(2u, controls.Grips().size());
	const auto grip = controls.Grips().front().Button;
	grip->SetPosition(point - utils::Position2d{ 24, 24 });
	ASSERT_TRUE(controls.GripAt(point));
	EXPECT_FALSE(gui::WorkspaceTestAccess::HitMoveGrip(workspace, point));

	KeyAction ctrl;
	ctrl.KeyChar = 17u;
	ctrl.KeyActionType = KeyAction::KEY_DOWN;
	scene.OnAction(ctrl);
	ASSERT_TRUE(workspace.EditControlsSuppressed());
	EXPECT_EQ(grip, gui::WorkspaceTestAccess::HitMoveGrip(workspace, point));
}

TEST(Scene, SoleTakePreviewsTheNearestProjectedStationAndCancelsWithoutMovingAudio)
{
	const auto a = MakeTestStation("A"), b = MakeTestStation("B"), c = MakeTestStation("C");
	a->SetModelPosition({-600, 0, 0});
	b->SetModelPosition({0, 0, 0});
	c->SetModelPosition({600, 0, 0});
	const auto take = a->AddTake();
	a->CommitChanges();
	gui::GuiHudParams params;
	params.Size = {1000, 800};
	auto hud = std::make_shared<gui::GuiHud>(params);
	gui::GuiStationControls controls;
	const auto view = glm::scale(glm::mat4(1.f), glm::vec3(.001f));
	controls.Update({a, b, c}, view, params.Size, true, false, true, true);
	ASSERT_EQ(1u, controls.Grips().size());
	const auto start = controls.Grips().front().Centre();
	const auto down = MakeSceneTouch(TouchAction::TOUCH_DOWN, start, 0, LeftMouseButtonMask);
	gui::MoveGesture gesture;
	ASSERT_TRUE(gesture.Press(down, base::DEPTH_LOOPTAKE, {a,b,c}, controls, *hud));
	ASSERT_TRUE(gesture.Captured());
	const auto move = [&](int x) { gesture.Move(MakeSceneTouchMove(start + utils::Position2d{x, 20}, LeftMouseButtonMask), *hud); };
	move(100);
	EXPECT_FALSE(gesture.PreviewDestination());
	move(101);
	EXPECT_EQ(b, gesture.PreviewDestination());
	EXPECT_TRUE(take->HasMovePreview());
	move(600);
	EXPECT_EQ(c, gesture.PreviewDestination());
	move(0);
	EXPECT_FALSE(gesture.PreviewDestination());
	EXPECT_FALSE(take->HasMovePreview());
	move(300);
	gesture.Cancel();
	EXPECT_FALSE(take->HasMovePreview());
	EXPECT_EQ(a, take->Parent());
	EXPECT_EQ(0u, b->NumTakes());
}

TEST(Scene, TakeGripMovesOnlySelectedSiblingsAndRejectsChangedMembership)
{
	const auto a = MakeTestStation("A"), b = MakeTestStation("B");
	a->SetSize({300, 800});
	a->SetModelPosition({-300, -400, 0});
	b->SetModelPosition({300, 0, 0});
	const auto one = a->AddTake(), two = a->AddTake(), three = a->AddTake(), four = a->AddTake();
	const auto foreign = b->AddTake();
	a->CommitChanges();
	b->CommitChanges();
	one->Select();
	three->Select();
	foreign->Select();
	gui::GuiHudParams params;
	params.Size = {1000, 800};
	auto hud = std::make_shared<gui::GuiHud>(params);
	gui::GuiStationControls controls;
	const auto view = glm::scale(glm::mat4(1.0f), glm::vec3(0.001f));
	gui::MoveGesture gesture;
	const auto drag = [&] {
		controls.Update({a, b}, view, params.Size, true, false, true, true);
		std::vector<utils::Position2d> points;
		for (const auto& grip : controls.Grips())
			if (grip.Station.lock() == a) points.push_back(grip.Centre());
		ASSERT_EQ(4u, points.size());
		auto down = MakeSceneTouch(TouchAction::TOUCH_DOWN, points[0], 0, LeftMouseButtonMask);
		ASSERT_TRUE(gesture.Press(down, base::DEPTH_LOOPTAKE, {a, b}, controls, *hud));
		ASSERT_TRUE(gesture.Captured());
		gesture.Move(MakeSceneTouchMove(points[3], LeftMouseButtonMask), *hud);
	};
	drag();
	const auto request = gesture.Release(MakeSceneTouch(TouchAction::TOUCH_UP, {}, 0, 0));
	ASSERT_TRUE(request && request->Matches({a, b}));
	EXPECT_EQ((std::vector<int>{1, 3, 0, 2}), request->Order);
	std::vector<std::string> ids;
	for (auto index : request->Order) ids.push_back(request->Items[index].Id);
	ASSERT_TRUE(a->ReorderTakes(request->Membership, request->DisplayRevision, ids));
	gesture.Complete(true, *hud);
	const auto busy = controls.Grips().back().Centre();
	EXPECT_TRUE(gesture.Press(MakeSceneTouch(TouchAction::TOUCH_DOWN, busy, 0, LeftMouseButtonMask),
		base::DEPTH_LOOPTAKE, {a, b}, controls, *hud));
	EXPECT_FALSE(gesture.Captured());
	EXPECT_TRUE(gesture.ConsumeRelease(MakeSceneTouch(TouchAction::TOUCH_UP, busy, 0, 0)));
	gesture.Advance(0.2f, params.Size, *hud);
	EXPECT_EQ((std::vector{one, two, three, four}), a->GetLoopTakes());
	EXPECT_EQ((std::vector{two, four, one, three}), a->GetLoopTakesInDisplayOrder());
	drag();
	const auto added = a->AddTake();
	EXPECT_FALSE(gesture.Current(base::DEPTH_LOOPTAKE, {a, b}, *hud));
	ASSERT_TRUE(a->DitchTake(four));
	a->CommitChanges();
	const auto stale = gesture.Release(MakeSceneTouch(TouchAction::TOUCH_UP, {}, 0, 0));
	ASSERT_TRUE(stale);
	EXPECT_FALSE(stale->Matches({a, b}));
	gesture.Complete(false, *hud);
	gesture.Advance(0.2f, params.Size, *hud);
	EXPECT_FALSE(a->ReorderTakes(stale->Membership, stale->DisplayRevision, ids));
	EXPECT_EQ((std::vector{two, one, three, added}), a->GetLoopTakesInDisplayOrder());
	EXPECT_TRUE(one->IsSelected() && three->IsSelected() && foreign->IsSelected());

	// With eight takes on a normal Station the projected pitch can be
	// smaller than the grip. Every visible centre must hit its own owner.
	a->SetSize({136, 300});
	for (int i = 0; i < 4; ++i) a->AddTake();
	a->CommitChanges();
	controls.Update({a, b}, view, params.Size, true, false, true, true);
	ASSERT_EQ(9u, controls.Grips().size());
	EXPECT_TRUE(std::ranges::all_of(controls.Grips(), [](const auto& g) { return g.IsTake; }));
	for (const auto& grip : controls.Grips())
		EXPECT_EQ(&grip, controls.GripAt(grip.Centre()));
}
