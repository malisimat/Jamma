#include <array>
#include <memory>
#include <mutex>
#include <vector>

#include "gtest/gtest.h"
#include "actions/ActionUndoHistory.h"
#include "actions/KeyAction.h"
#include "actions/TouchAction.h"
#include "actions/TouchMoveAction.h"
#include "engine/Loop.h"
#include "glm/ext.hpp"
#include "graphics/LoopGridProjection.h"
#include "graphics/MidiModel.h"
#include "midi/LoopGridEditor.h"
#include "midi/MidiEditOperations.h"
#include "midi/MidiGridGesture.h"
#include "midi/MidiGridTargets.h"
#include "midi/MidiLoopEditUndo.h"
#include "../engine/EngineTestBuilders.h"

using actions::TouchAction;
using actions::TouchMoveAction;
using engine::LoopTake;
using engine::Station;
using midi::MidiEvent;
using midi::MidiLoop;
using midi::MidiQuantisationFraction;
using test::MakeLoopTake;
using test::MakeTestStation;

class MidiPointerEditorTest : public testing::Test
{
protected:
	void SetUp() override
	{
		station = MakeTestStation("pointer-editor");
		station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
		take = MakeLoopTake("pointer-editor-take");
		take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
		take->Record({}, "station", {0u, 1u}, {"", ""});
		take->Play(0u, 100u, 0u);
		auto settings = take->ResolvedMidiQuantisation();
		settings.Enabled = true; settings.GrainSamps = 10u;
		settings.Fraction = MidiQuantisationFraction::Whole;
		take->SetMidiQuantisation(settings);
		loop = take->GetMidiLoops().at(0u);
		const std::array events{MidiEvent::MakeNoteOn(10u, 0u, 60u, 80u), MidiEvent::MakeNoteOff(30u, 0u, 60u)};
		loop->ReplaceRecordedEvents(events.data(), events.size(), 100u);
		ASSERT_TRUE(loop->SetQuantisation(take->ResolvedMidiQuantisation(), take->MidiQuantisationTransportStartSamps()));
		station->AddTake(take);
		stations.push_back(station);
		station->SetModelPosition({0,0,0}); station->SetModelScale(1);
		take->SetModelPosition({0,0,0}); take->SetModelScale(1);
		ASSERT_TRUE(loop->Model());
		loop->Model()->SetModelPosition({0,0,0}); loop->Model()->SetModelScale(1);
		loop->Model()->UpdateModel({midi::MidiNote{10u, 20u, 0u, 60u, 80u, 0u}}, 100u);
		take->Select(); loop->Model()->Select();
		vp = glm::ortho(-70.0f, 70.0f, -70.0f, 70.0f, 1.0f, 1000.0f)
			* glm::lookAt(glm::vec3(0,400,0), glm::vec3(0), glm::vec3(0,0,-1));
		editor = std::make_unique<midi::LoopGridEditor>(midi::LoopGridEditor::Host{
			camera, history, mutex, stations, [this] { return hovered; }, [this](float) { return vp; }, {},
			[this](int button, utils::Position2d) { relativeButton = button; return allowRelative; },
			[this](int) { relativeButton = -1; ++endCount; }}, utils::Size2d{800u,800u});
		ASSERT_TRUE(editor->Open(take, nullptr, loop));
		for (int frame = 0; frame < 10; ++frame)
		{ camera.TickBackgroundDrag(0.05f); editor->Tick(0.05f); }
		ASSERT_TRUE(editor->IsReady());
		loop->Model()->SetEditorPitchRange(48,24);
	}
	utils::Position2d Pixel(double u, int pitch)
	{
		const auto v = (pitch + 0.5 - loop->Model()->EditorBottomPitch()) / loop->Model()->EditorVisibleRows();
		return *graphics::LoopGridProjection::Project(vp, glm::mat4(1.0f),
			{static_cast<float>((u-0.5)*100), 2.0f, static_cast<float>((0.5-v)*78)},800,800);
	}
	void Button(int index, bool down, utils::Position2d pixel, unsigned int buttons, bool control=false, bool alt=false)
	{
		TouchAction action;
		action.Index=index; action.State=down ? TouchAction::TOUCH_DOWN : TouchAction::TOUCH_UP;
		action.Position=pixel; action.MouseButtonsDown=buttons;
		action.Modifiers=static_cast<base::Action::Modifiers>((control ? base::Action::MODIFIER_CTRL : 0) | (alt ? base::Action::MODIFIER_ALT : 0));
		editor->OnAction(action);
	}
	void Relative(int dx, int dy, unsigned int buttons)
	{
		TouchMoveAction move; move.IsRelative=true; move.RelativeDelta={dx,dy};
		move.MouseButtonsDown=buttons; editor->OnAction(move);
	}
	std::shared_ptr<Station> station;
	std::shared_ptr<LoopTake> take;
	std::shared_ptr<MidiLoop> loop;
	std::shared_ptr<base::GuiElement> hovered;
	std::vector<std::shared_ptr<Station>> stations;
	graphics::Camera camera{graphics::CameraParams(base::MoveableParams(),0u)};
	actions::ActionUndoHistory history;
	std::mutex mutex;
	glm::mat4 vp{1};
	std::unique_ptr<midi::LoopGridEditor> editor;
	int relativeButton=-1, endCount=0;
	bool allowRelative=true;
};

TEST_F(MidiPointerEditorTest, AltEdgeStationarySystemKeyReleaseSnapsContinuesAndCreatesOneUndo)
{
	auto key = [&](bool down) { actions::KeyAction action; action.KeyChar=18u; action.IsSystem=true;
		action.KeyActionType=down ? actions::KeyAction::KEY_DOWN : actions::KeyAction::KEY_UP;
		action.Modifiers=down ? base::Action::MODIFIER_ALT : base::Action::MODIFIER_NONE; editor->OnAction(action); };
	auto move = [&](double at, bool alt) { TouchMoveAction action; action.Position=Pixel(at,60); action.MouseButtonsDown=1u;
		action.Modifiers=alt ? base::Action::MODIFIER_ALT : base::Action::MODIFIER_NONE; editor->OnAction(action); };
	const auto revision=loop->Revision(); const auto before=std::make_unique<MidiLoop::EditState>(); ASSERT_TRUE(loop->SnapshotForEdit(*before));
	key(true); move(0.30,true); editor->Tick(0.0f); EXPECT_EQ(midi::LoopGridGeometry::EditHandle::Right,editor->EditHandle());
	Button(0,true,Pixel(0.30,60),1u,false,true); ASSERT_TRUE(editor->OwnsPointer()); EXPECT_FALSE(editor->IsOrbitDragging());
	move(0.37,true); EXPECT_EQ(revision,loop->Revision()); key(false); EXPECT_EQ(revision,loop->Revision());
	key(true); move(0.39,true); key(false); move(0.48,false); Button(0,false,Pixel(0.48,60),0u);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(revision+1u,loop->Revision());
	midi::MidiLoop::EditState edited; ASSERT_TRUE(loop->SnapshotForEdit(edited));
	const auto projected=midi::MidiGridTargets::Build(edited); ASSERT_EQ(1u,projected.Notes.size());
	EXPECT_EQ(10u,projected.Notes[0].Start); EXPECT_EQ(50u,projected.Notes[0].End);
	EXPECT_TRUE(edited.Events[0].HasExactTiming()); EXPECT_TRUE(edited.Events[1].HasExactTiming());
	EXPECT_EQ(before->Tokens[0],edited.Tokens[0]); ASSERT_TRUE(history.Undo()); EXPECT_FALSE(history.Undo()); ASSERT_TRUE(history.Redo()); EXPECT_FALSE(history.Redo());
}

TEST_F(MidiPointerEditorTest, AltEdgeMouseUpCommitsFreeBeforeLaterModifierReleaseAndNoMotionIsNoop)
{
	actions::KeyAction key; key.KeyChar=18u; key.IsSystem=true; key.KeyActionType=actions::KeyAction::KEY_DOWN; key.Modifiers=base::Action::MODIFIER_ALT; editor->OnAction(key);
	const auto revision=loop->Revision(); Button(0,true,Pixel(0.10,60),1u,false,true); Button(0,false,Pixel(0.10,60),0u,false,true);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
	Button(0,true,Pixel(0.30,60),1u,false,true); ASSERT_TRUE(editor->OwnsPointer());
	TouchMoveAction move; move.Position=Pixel(0.37,60); move.MouseButtonsDown=1u; move.Modifiers=base::Action::MODIFIER_ALT; editor->OnAction(move);
	Button(0,false,move.Position,0u,false,true); const auto accepted=loop->Revision(); EXPECT_EQ(revision+1u,accepted);
	midi::MidiLoop::EditState edited; ASSERT_TRUE(loop->SnapshotForEdit(edited));
	const auto end=edited.Events[1].sampleOffset; EXPECT_GE(end,36u); EXPECT_LE(end,38u); EXPECT_NE(40u,end);
	key.KeyActionType=actions::KeyAction::KEY_UP; key.Modifiers=base::Action::MODIFIER_NONE; editor->OnAction(key);
	EXPECT_EQ(accepted,loop->Revision()); ASSERT_TRUE(history.Undo()); EXPECT_FALSE(history.Undo());
}

TEST_F(MidiPointerEditorTest, AltWrappedHeadLightsAndCapturesSameRightEdge)
{
	const std::array events{MidiEvent::MakeNoteOff(20u,0u,60u).WithFlags(MidiEvent::ExactTiming | MidiEvent::TriggerSeamEndpoint),
		MidiEvent::MakeNoteOn(80u,0u,60u,80u).WithFlags(MidiEvent::ExactTiming | MidiEvent::TriggerSeamEndpoint)};
	loop->ReplaceRecordedEvents(events.data(),events.size(),100u); ASSERT_TRUE(loop->UpdateModelFromEvents(100u,true));
	actions::KeyAction key; key.KeyChar=18u; key.IsSystem=true; key.KeyActionType=actions::KeyAction::KEY_DOWN; key.Modifiers=base::Action::MODIFIER_ALT; editor->OnAction(key);
	TouchMoveAction move; move.Position=Pixel(0.20,60); move.Modifiers=base::Action::MODIFIER_ALT; editor->OnAction(move); editor->Tick(0.0f);
	EXPECT_EQ(midi::LoopGridGeometry::EditHandle::Right,editor->EditHandle());
	Button(0,true,move.Position,1u,false,true); ASSERT_TRUE(editor->OwnsPointer()); EXPECT_EQ(midi::LoopGridGeometry::EditHandle::Right,editor->EditHandle());
	editor->CancelInput(); EXPECT_FALSE(history.Undo());
}

TEST_F(MidiPointerEditorTest, AltWithControlKeepsSnappedMoveAndShiftDoesNotAdmitEdge)
{
	const auto revision=loop->Revision(); Button(0,true,Pixel(0.15,60),1u,true,true);
	ASSERT_TRUE(editor->OwnsPointer()); EXPECT_EQ(midi::LoopGridGeometry::EditHandle::Move,editor->EditHandle()); editor->CancelInput();
	TouchAction down; down.Index=0; down.State=TouchAction::TOUCH_DOWN; down.Position=Pixel(0.30,60); down.MouseButtonsDown=1u;
	down.Modifiers=static_cast<base::Action::Modifiers>(base::Action::MODIFIER_ALT | base::Action::MODIFIER_SHIFT); editor->OnAction(down);
	EXPECT_EQ(midi::LoopGridGeometry::EditHandle::None,editor->EditHandle()); editor->CancelInput();
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
}

TEST_F(MidiPointerEditorTest, AltEdgeCancellationAndInvalidAdmissionNeverPaintOrPublish)
{
	for (auto cancellation = 0u; cancellation < 3u; ++cancellation)
	{
		SCOPED_TRACE(cancellation);
		for (auto frame=0u; frame<20u; ++frame) { camera.TickBackgroundDrag(0.05f); editor->Tick(0.05f); }
		ASSERT_TRUE(editor->IsReady());
		const auto revision=loop->Revision(); Button(0,true,Pixel(0.30,60),1u,false,true); ASSERT_TRUE(editor->OwnsPointer());
		TouchMoveAction move; move.Position=Pixel(0.37,60); move.MouseButtonsDown=1u; move.Modifiers=base::Action::MODIFIER_ALT; editor->OnAction(move);
		if (cancellation == 0u) editor->CancelInput();
		else if (cancellation == 1u) editor->SetSize({900u,800u});
		else { move.MouseButtonsDown=0u; editor->OnAction(move); }
		EXPECT_FALSE(editor->OwnsPointer()); Button(0,false,move.Position,0u,false,true);
		EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo()); editor->SetSize({800u,800u});
	}
	for (auto frame=0u; frame<20u; ++frame) { camera.TickBackgroundDrag(0.05f); editor->Tick(0.05f); }
	ASSERT_TRUE(editor->IsReady());
	const auto revision=loop->Revision(); Button(0,true,Pixel(0.70,65),1u,false,true); Button(0,false,Pixel(0.70,65),0u,false,true);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_FALSE(editor->IsOrbitDragging()); EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
}

TEST_F(MidiPointerEditorTest, MultipleSelectedMidiStreamsRequireHoverDisambiguation)
{
	const auto second = take->GetMidiLoops().at(1u);
	second->Model()->Select();
	std::shared_ptr<LoopTake> candidateTake;
	std::shared_ptr<engine::Loop> audioLoop;
	std::shared_ptr<MidiLoop> midiLoop;

	EXPECT_FALSE(editor->FindCandidate(candidateTake, audioLoop, midiLoop));

	hovered = second->Model();
	ASSERT_TRUE(editor->FindCandidate(candidateTake, audioLoop, midiLoop));
	EXPECT_EQ(take, candidateTake);
	EXPECT_EQ(nullptr, audioLoop);
	EXPECT_EQ(second, midiLoop);
}

TEST_F(MidiPointerEditorTest, SoleSelectedNonFirstMidiStreamKeepsItsIdentity)
{
	const auto second = take->GetMidiLoops().at(1u);
	for (const auto& stream : take->GetMidiLoops()) stream->Model()->DeSelect();
	second->Model()->Select();
	std::shared_ptr<LoopTake> candidateTake;
	std::shared_ptr<engine::Loop> audioLoop;
	std::shared_ptr<MidiLoop> midiLoop;

	ASSERT_TRUE(editor->FindCandidate(candidateTake, audioLoop, midiLoop));
	EXPECT_EQ(take, candidateTake);
	EXPECT_EQ(nullptr, audioLoop);
	EXPECT_EQ(second, midiLoop);
}

TEST_F(MidiPointerEditorTest, NumericChannelControlCommitsTypedChannel)
{
	const auto second = take->GetMidiLoops().at(1u);
	const std::array events{MidiEvent::MakeNoteOn(10u, 1u, 67u, 80u), MidiEvent::MakeNoteOff(30u, 1u, 67u)};
	second->ReplaceRecordedEvents(events.data(), events.size(), 100u);
	editor->UpdateUi(vp);
	const auto anchor = editor->ChannelControlPosition();
	const utils::Position2d pixel{anchor.X + 16, anchor.Y + 16};
	Button(0,true,pixel,1u); Button(0,false,pixel,0u);
	for (const auto key : {36u, 46u, 50u, 13u}) // Home, Delete, 2, Enter.
	{
		actions::KeyAction action;
		action.KeyChar = key; action.KeyActionType = actions::KeyAction::KEY_DOWN;
		editor->OnAction(action);
	}
	EXPECT_EQ(second, editor->TargetMidiLoop());
}

TEST_F(MidiPointerEditorTest, ChannelSelectionCancelsGestureAndCreatesOnSelectedChannel)
{
	const auto first = loop;
	const auto second = take->GetMidiLoops().at(1u);
	const std::array events{MidiEvent::MakeNoteOn(10u, 1u, 67u, 80u), MidiEvent::MakeNoteOff(30u, 1u, 67u)};
	second->ReplaceRecordedEvents(events.data(), events.size(), 100u);
	ASSERT_TRUE(second->SetQuantisation(take->ResolvedMidiQuantisation(), take->MidiQuantisationTransportStartSamps()));
	second->Model()->SetModelPosition({0,0,0}); second->Model()->SetModelScale(1);
	const auto revision = first->Revision();
	Button(2,true,Pixel(0.15,60),4u);
	ASSERT_TRUE(editor->OwnsPointer());
	Relative(0,40,4u);
	ASSERT_TRUE(editor->SelectMidiChannel(2u));
	EXPECT_FALSE(editor->OwnsPointer());
	EXPECT_EQ(revision, first->Revision());
	EXPECT_FALSE(history.Undo());
	EXPECT_EQ(second, editor->TargetMidiLoop());
	EXPECT_FALSE(editor->SelectMidiChannel(3u));
	EXPECT_FALSE(editor->SelectMidiChannel(0u));
	EXPECT_FALSE(editor->SelectMidiChannel(17u));
	EXPECT_EQ(second, editor->TargetMidiLoop());
	loop = second;
	for (int frame = 0; frame < 10; ++frame)
	{ camera.TickBackgroundDrag(0.05f); editor->Tick(0.05f); }
	loop->Model()->SetEditorPitchRange(48,24);
	const auto pixel = Pixel(0.55,65);
	Button(0,true,pixel,1u); Button(0,false,pixel,0u);
	MidiLoop::EditState edited;
	ASSERT_TRUE(second->SnapshotForEdit(edited));
	ASSERT_EQ(4u, edited.EventCount);
	for (std::size_t i = 0; i < edited.EventCount; ++i) EXPECT_EQ(1u, edited.Events[i].Channel());
	EXPECT_EQ(revision, first->Revision());
	ASSERT_TRUE(history.Undo());
	ASSERT_TRUE(second->SnapshotForEdit(edited)); EXPECT_EQ(2u, edited.EventCount);
	ASSERT_TRUE(history.Redo());
	ASSERT_TRUE(editor->SelectMidiChannel(1u));
	EXPECT_EQ(first, editor->TargetMidiLoop());
}

TEST_F(MidiPointerEditorTest, RightNoteOwnsReleaseAndModifierChangesCannotSwitchMode)
{
	const auto pixel=Pixel(0.15,60);
	const auto revision=loop->Revision();
	Button(2,true,pixel,4u,true);
	ASSERT_TRUE(editor->OwnsPointer()); EXPECT_EQ(2,relativeButton);
	EXPECT_EQ(1,loop->Model()->EditorHeldInstance());
	EXPECT_EQ(80,loop->Model()->EditorPreviewVelocity());
	Relative(500,40,4u);
	EXPECT_EQ(90,loop->Model()->EditorPreviewVelocity());
	Button(0,true,Pixel(0.7,65),5u);
	Button(0,false,Pixel(0.7,65),4u);
	EXPECT_TRUE(editor->OwnsPointer()); EXPECT_EQ(revision,loop->Revision());
	Button(2,false,pixel,0u);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	EXPECT_EQ(revision+1u,loop->Revision());
	MidiEvent on; ASSERT_TRUE(loop->TryGetEvent(0u,on)); EXPECT_EQ(90u,on.data2);
	EXPECT_EQ(10u,on.sampleOffset); EXPECT_EQ(60u,on.data1);
	EXPECT_EQ(-1,loop->Model()->EditorHeldInstance());
	EXPECT_TRUE(history.Undo()); EXPECT_FALSE(history.Undo()); EXPECT_TRUE(history.Redo());
}

TEST_F(MidiPointerEditorTest, RightEmptyViewAndControlEmptyNeverPublish)
{
	const auto pixel=Pixel(0.7,65);
	const auto revision=loop->Revision();
	Button(2,true,pixel,4u);
	ASSERT_TRUE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	TouchMoveAction move; move.Position={pixel.X,pixel.Y+24}; move.MouseButtonsDown=4u;
	editor->OnAction(move);
	EXPECT_EQ(24,loop->Model()->EditorVisibleRows());
	EXPECT_EQ(47,loop->Model()->EditorBottomPitch());
	move.Position.X += 16; editor->OnAction(move);
	EXPECT_EQ(26,loop->Model()->EditorVisibleRows());
	EXPECT_EQ(45,loop->Model()->EditorBottomPitch());
	Button(0,true,pixel,5u,true); Button(0,false,pixel,4u,true);
	EXPECT_TRUE(editor->OwnsPointer());
	Button(2,false,pixel,0u);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
	Button(0,true,pixel,1u,true);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	Button(0,false,pixel,0u,true); EXPECT_EQ(revision,loop->Revision());
}

TEST_F(MidiPointerEditorTest, FailedAnchorAndCaptureLossLeaveSourceAndUndoUnchanged)
{
	const auto pixel=Pixel(0.15,60); const auto revision=loop->Revision();
	allowRelative=false; Button(2,true,pixel,4u);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(revision,loop->Revision());
	allowRelative=true; Button(2,true,pixel,4u); Relative(0,40,4u);
	editor->CancelInput();
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	EXPECT_EQ(-1,loop->Model()->EditorHeldInstance());
	Button(2,false,pixel,0u); EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
	take->CancelCapture();
	editor->Tick(0.0f);
	EXPECT_FALSE(editor->IsOpen());
	EXPECT_FALSE(editor->OwnsPointer());
}

TEST_F(MidiPointerEditorTest, ControlMoveReplacesOnReleaseAndUndoRestoresBothNotes)
{
	MidiLoop::EditState source;
	ASSERT_TRUE(loop->SnapshotForEdit(source));
	ASSERT_TRUE(midi::MidiEditOperations::Create(source, 40u, 20u, 0u, 64u));
	ASSERT_TRUE(take->PublishMidiEdit(loop, source));
	loop->Model()->UpdateModel(midi::MidiNote::ExtractSpans(source.Events.data(),
		source.EventCount, source.LoopLengthSamps), source.LoopLengthSamps);
	const auto revision = loop->Revision();
	const auto note = Pixel(0.15,60), destination = Pixel(0.45,64);
	Button(0,true,note,1u,true);
	TouchMoveAction move; move.Position=destination; move.MouseButtonsDown=1u;
	editor->OnAction(move);
	EXPECT_TRUE(editor->OwnsPointer()); EXPECT_EQ(revision,loop->Revision());
	Button(0,false,destination,0u);
	MidiLoop::EditState moved;
	ASSERT_TRUE(loop->SnapshotForEdit(moved)); ASSERT_EQ(2u,moved.EventCount);
	EXPECT_EQ(40u,moved.Events[0].sampleOffset); EXPECT_EQ(64u,moved.Events[0].data1);
	EXPECT_EQ(80u,moved.Events[0].data2);
	ASSERT_TRUE(history.Undo());
	ASSERT_TRUE(loop->SnapshotForEdit(moved)); EXPECT_EQ(4u,moved.EventCount);
	EXPECT_EQ(10u,moved.Events[0].sampleOffset); EXPECT_EQ(60u,moved.Events[0].data1);
	ASSERT_TRUE(history.Redo());
	ASSERT_TRUE(loop->SnapshotForEdit(moved)); EXPECT_EQ(2u,moved.EventCount);
}

TEST_F(MidiPointerEditorTest, ControlMoveReleasedOutsideGridDoesNotPublish)
{
	const auto revision = loop->Revision();
	Button(0,true,Pixel(0.15,60),1u,true);
	TouchMoveAction move; move.Position=Pixel(0.45,64); move.MouseButtonsDown=1u;
	editor->OnAction(move);
	move.Position={-100,-100}; editor->OnAction(move);
	EXPECT_TRUE(editor->OwnsPointer());
	Button(0,false,move.Position,0u);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
}

TEST_F(MidiPointerEditorTest, ControlNoteMovesAbsolutelyWhilePlainLeftStillPaints)
{
	const auto note=Pixel(0.15,60), destination=Pixel(0.45,64);
	Button(0,true,note,1u,true);
	ASSERT_TRUE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	TouchMoveAction move; move.Position=destination; move.MouseButtonsDown=1u;
	editor->OnAction(move); Button(0,false,destination,0u);
	MidiEvent on; ASSERT_TRUE(loop->TryGetEvent(0u,on));
	EXPECT_EQ(40u,on.sampleOffset); EXPECT_EQ(64u,on.data1); EXPECT_EQ(80u,on.data2);
	ASSERT_TRUE(history.Undo());
	const auto empty=Pixel(0.75,66);
	Button(0,true,empty,1u); Button(0,false,empty,0u);
	EXPECT_EQ(4u,loop->EventCount());
}

TEST_F(MidiPointerEditorTest, NoteClickAndReturnToStartingVelocityAreNoOps)
{
	const auto pixel=Pixel(0.15,60); const auto revision=loop->Revision();
	Button(2,true,pixel,4u); Button(2,false,pixel,0u);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
	Button(2,true,pixel,4u); Relative(0,40,4u); Relative(0,-40,4u);
	Button(2,false,pixel,0u);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
}

TEST_F(MidiPointerEditorTest, ModelReplacementAndResizeCancelCapturedEdit)
{
	const auto pixel=Pixel(0.15,60); const auto revision=loop->Revision();
	Button(2,true,pixel,4u); Relative(0,40,4u);
	loop->Model()->UpdateModel({midi::MidiNote{10u,20u,0u,60u,80u,0u}},100u);
	Button(2,false,pixel,0u);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(editor->OwnsPointer());
	Button(2,true,pixel,4u); Relative(0,40,4u);
	editor->SetSize({640u,480u});
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
	station->SetMembershipRemoving(true);
	editor->Tick(0.0f);
	EXPECT_FALSE(editor->IsOpen());
	EXPECT_FALSE(editor->OwnsPointer());
}

TEST_F(MidiPointerEditorTest, ControlNoteWithoutGridRejectsInsteadOfPainting)
{
	auto q=take->ResolvedMidiQuantisation(); q.Enabled=false; take->SetMidiQuantisation(q);
	ASSERT_TRUE(loop->SetQuantisation(take->ResolvedMidiQuantisation(),take->MidiQuantisationTransportStartSamps()));
	const auto revision=loop->Revision(); const auto count=loop->EventCount();
	const auto pixel=Pixel(0.15,60);
	Button(0,true,pixel,1u,true); Button(0,false,pixel,0u);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	EXPECT_EQ(count,loop->EventCount()); EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
}

TEST_F(MidiPointerEditorTest, StaleDisplayedInstanceCannotCaptureDifferentSourceNote)
{
	const std::array replacement{MidiEvent::MakeNoteOn(10u,0u,60u,100u), MidiEvent::MakeNoteOff(30u,0u,60u)};
	loop->ReplaceRecordedEvents(replacement.data(),replacement.size(),100u);
	const auto revision=loop->Revision();
	Button(2,true,Pixel(0.15,60),4u);
	EXPECT_FALSE(editor->OwnsPointer()); EXPECT_EQ(-1,relativeButton);
	Relative(0,40,4u); Button(2,false,Pixel(0.15,60),0u);
	EXPECT_EQ(revision,loop->Revision()); EXPECT_FALSE(history.Undo());
}
