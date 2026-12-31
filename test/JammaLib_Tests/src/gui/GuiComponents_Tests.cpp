#include "../gui/WorkspaceTestAccess.h"
#include "gtest/gtest.h"
#include "gui/GuiButton.h"
#include "gui/GuiToggle.h"
#include "gui/GuiFocusManager.h"
#include "gui/GuiStationLabel.h"
#include "gui/GuiTriggerRename.h"
#include "gui/TriggerLearnController.h"
#include "gui/GuiPopup.h"
#include "gui/GuiPopupManager.h"
#include "gui/RuntimeDialogs.h"
#include <thread>
#include <stdexcept>
#include "gui/GuiTextBox.h"
#include "gui/GuiNumericInput.h"
#include "gui/GuiDropDown.h"
#include "gui/GuiScrollBar.h"
#include "gui/GuiScrollPanel.h"
#include "gui/GuiMainPanel.h"
#include "engine/Scene.h"
#include "graphics/GlDrawContext.h"
#include <limits>
#include <type_traits>

static_assert(!std::is_copy_constructible_v<graphics::GlDrawContext>);
static_assert(!std::is_copy_assignable_v<graphics::GlDrawContext>);
#include "actions/KeyAction.h"
#include "actions/TouchAction.h"
#include "actions/TouchMoveAction.h"
#include "base/Action.h"

using base::Action;
using gui::GuiButton;
using gui::GuiButtonParams;
using gui::GuiToggle;
using gui::GuiToggleParams;
using gui::GuiFocusManager;
using gui::GuiPopup;
using gui::GuiPopupButtonConfig;
using gui::GuiPopupManager;
using gui::GuiTextBox;
using gui::GuiTextBoxParams;
using gui::GuiNumericInput;
using gui::GuiNumericInputParams;
using gui::GuiDropDown;
using gui::GuiDropDownParams;
using gui::GuiScrollBar;
using gui::GuiScrollBarParams;
using gui::GuiScrollPanel;
using gui::GuiScrollPanelParams;
using gui::GuiScrollOrientation;
using actions::KeyAction;
using actions::TouchAction;
using actions::TouchMoveAction;
using actions::GuiAction;

class GuiRecordingActionReceiver : public base::ActionReceiver
{
public:
	actions::ActionResult OnAction(actions::GuiAction action) override
	{
		LastAction = action;
		ActionCount++;
		return actions::ActionResult::NoAction();
	}

	int ActionCount = 0;
	std::optional<actions::GuiAction> LastAction;
};

static GuiButtonParams MakeSizedButton(utils::Position2d pos, utils::Size2d size)
{
	GuiButtonParams p;
	p.Position = pos;
	p.Size = size;
	p.MinSize = size;
	return p;
}

static KeyAction MakeKey(unsigned int vk,
	int type = KeyAction::KEY_DOWN,
	int modifiers = 0)
{
	KeyAction k;
	k.KeyChar = vk;
	k.KeyActionType = (decltype(k.KeyActionType))type;
	k.Modifiers = (Action::Modifiers)modifiers;
	return k;
}

static TouchAction MakeTouch(TouchAction::TouchState state, utils::Position2d pos)
{
	TouchAction a;
	a.Touch = TouchAction::TOUCH_MOUSE;
	a.Position = pos;
	a.Index = 0;
	a.State = state;
	return a;
}

static TouchMoveAction MakeTouchMove(utils::Position2d pos)
{
	TouchMoveAction a;
	a.Touch = TouchAction::TOUCH_MOUSE;
	a.Position = pos;
	a.Index = 0;
	return a;
}

static void TypeChars(const std::shared_ptr<GuiTextBox>& tb, const std::string& vkeys)
{
	for (char vk : vkeys)
		tb->OnAction(MakeKey((unsigned int)(unsigned char)vk));
}

// GuiFocusManager tests

TEST(GuiFocusManager, RequestFocusIsSingleOwner) {
	GuiFocusManager fm;
	auto a = std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 20, 20 }));
	auto b = std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 20, 20 }));

	ASSERT_TRUE(fm.RequestFocus(a));
	ASSERT_TRUE(a->HasFocus());

	ASSERT_TRUE(fm.RequestFocus(b));
	EXPECT_FALSE(a->HasFocus());
	EXPECT_TRUE(b->HasFocus());
	EXPECT_TRUE(fm.HasFocus(b));
}

TEST(GuiFocusManager, ClearFocusReleasesOwner) {
	GuiFocusManager fm;
	auto a = std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 20, 20 }));

	fm.RequestFocus(a);
	fm.ClearFocus();

	EXPECT_FALSE(a->HasFocus());
	EXPECT_EQ(nullptr, fm.CurrentFocus());
}

TEST(GuiFocusManager, IsEditingTextTracksFocusedTextBox) {
	GuiFocusManager fm;
	GuiTextBoxParams tp;
	tp.Size = { 80, 24 };
	tp.MinSize = { 80, 24 };
	auto tb = std::make_shared<GuiTextBox>(tp);

	EXPECT_FALSE(fm.IsEditingText());
	fm.RequestFocus(tb);
	EXPECT_TRUE(fm.IsEditingText());
	fm.ClearFocus();
	EXPECT_FALSE(fm.IsEditingText());
}

// GuiPopupManager tests

TEST(GuiPopupManager, OpenAndCloseTrackTopmost) {
	GuiPopupManager host;
	auto popup = std::make_shared<GuiButton>(MakeSizedButton({ 100, 100 }, { 50, 50 }));

	EXPECT_FALSE(host.IsOpen());
	host.Open(popup);
	EXPECT_TRUE(host.IsOpen());
	EXPECT_EQ(popup, host.Top());

	host.Close();
	EXPECT_FALSE(host.IsOpen());
}

TEST(GuiElement, ExclusiveHoverSelectsOnlyTheTopmostOverlap) {
	auto root = std::make_shared<base::GuiElement>(base::GuiElementParams{});
	root->SetSize({ 40u, 20u });
	auto underneath = std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 30, 20 }));
	auto topmost = std::make_shared<GuiButton>(MakeSizedButton({ 20, 0 }, { 20, 20 }));
	root->AddChild(underneath);
	root->AddChild(topmost);

	root->ApplyExclusiveHoverPoint({ 25, 10 });

	EXPECT_EQ(base::GuiElement::STATE_NORMAL, underneath->GetState());
	EXPECT_EQ(base::GuiElement::STATE_OVER, topmost->GetState());
}

TEST(GuiElement, ExclusiveHoverReachesScrollPanelContent) {
	GuiScrollPanelParams params;
	params.Size = { 100u, 50u };
	params.MinSize = params.Size;
	auto panel = std::make_shared<GuiScrollPanel>(params);
	auto button = std::make_shared<GuiButton>(MakeSizedButton({ 5, 75 }, { 40, 20 }));
	base::GuiElementParams contentParams;
	contentParams.Size = { 80u, 100u };
	contentParams.MinSize = contentParams.Size;
	auto content = std::make_shared<base::GuiElement>(contentParams);
	content->AddChild(button);
	panel->SetContent(content);

	panel->ApplyExclusiveHoverPoint({ 10, 30 });

	EXPECT_EQ(base::GuiElement::STATE_OVER, button->GetState());
}

TEST(GuiPopupManager, OutsidePressDismissesAndConsumes) {
	GuiPopupManager host;
	auto popup = std::make_shared<GuiButton>(MakeSizedButton({ 100, 100 }, { 50, 50 }));
	host.Open(popup);

	auto res = host.OnAction(MakeTouch(TouchAction::TOUCH_DOWN, { 0, 0 }));

	EXPECT_TRUE(res.IsEaten);
	EXPECT_FALSE(host.IsOpen());
	EXPECT_TRUE(host.ConsumeDismissedRelease(MakeTouch(TouchAction::TOUCH_UP, { 0, 0 })));

	bool canDismiss = false;
	int closed = 0;
	const auto open = [&]() { host.Open(popup, nullptr, [&]() { ++closed; }, [&]() { return canDismiss; }); };
	open();
	EXPECT_TRUE(host.OnAction(MakeTouch(TouchAction::TOUCH_DOWN, { 0, 0 })).IsEaten);
	EXPECT_TRUE(host.IsOpen());
	EXPECT_TRUE(host.ConsumeDismissedRelease(MakeTouch(TouchAction::TOUCH_UP, { 0, 0 })));
	EXPECT_TRUE(host.OnAction(MakeKey(27, KeyAction::KEY_UP)).IsEaten);
	EXPECT_TRUE(host.IsOpen());
	EXPECT_EQ(0, closed);
	host.Close(popup); // Owner teardown remains authoritative during pending work.
	host.Close(popup);
	EXPECT_FALSE(host.IsOpen());
	EXPECT_EQ(1, closed);

	canDismiss = true;
	open();
	EXPECT_TRUE(host.OnAction(MakeTouch(TouchAction::TOUCH_DOWN, { 0, 0 })).IsEaten);
	EXPECT_FALSE(host.IsOpen());
	EXPECT_TRUE(host.ConsumeDismissedRelease(MakeTouch(TouchAction::TOUCH_UP, { 0, 0 })));
	EXPECT_EQ(2, closed);
	open();
	EXPECT_TRUE(host.OnAction(MakeKey(27, KeyAction::KEY_UP)).IsEaten);
	EXPECT_FALSE(host.IsOpen());
	EXPECT_EQ(3, closed);
}

TEST(GuiPopupManager, InsidePressRoutesToPopup) {
	GuiPopupManager host;
	auto popup = std::make_shared<GuiButton>(MakeSizedButton({ 100, 100 }, { 50, 50 }));
	host.Open(popup);

	auto res = host.OnAction(MakeTouch(TouchAction::TOUCH_DOWN, { 110, 110 }));

	EXPECT_TRUE(res.IsEaten);
	EXPECT_TRUE(host.IsOpen());
}

TEST(GuiPopupManager, EscapeDismissesTopmost) {
	GuiPopupManager host;
	auto popup = std::make_shared<GuiButton>(MakeSizedButton({ 100, 100 }, { 50, 50 }));
	host.Open(popup);

	auto res = host.OnAction(MakeKey(27, KeyAction::KEY_UP));

	EXPECT_TRUE(res.IsEaten);
	EXPECT_FALSE(host.IsOpen());
}

TEST(GuiPopupManager, OpenClearsOwnerPointerPresentation) {
	GuiPopupManager host;
	auto owner = std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 40, 20 }));
	auto sibling = std::make_shared<GuiButton>(MakeSizedButton({ 20, 0 }, { 20, 20 }));
	auto root = std::make_shared<base::GuiElement>(base::GuiElementParams{});
	root->SetSize({ 40u, 20u });
	root->AddChild(owner);
	root->AddChild(sibling);

	owner->ApplyHoverState(true);
	sibling->ApplyHoverState(true);
	host.Open(std::make_shared<GuiButton>(MakeSizedButton({ 100, 100 }, { 50, 50 })), owner);

	EXPECT_EQ(base::GuiElement::STATE_NORMAL, owner->GetState());
	EXPECT_EQ(base::GuiElement::STATE_NORMAL, sibling->GetState());
}

TEST(GuiPopup, ConfirmationButtonsDispatchConfiguredActions) {
	auto popup = std::make_shared<GuiPopup>();
	GuiPopupButtonConfig config;
	config.Actions = { { "Cancel", 2u }, { "Delete", 1u } };
	popup->ConfigureButtons(config);

	auto cancelButton = std::dynamic_pointer_cast<GuiButton>(popup->TryGetChild(6u));
	auto deleteButton = std::dynamic_pointer_cast<GuiButton>(popup->TryGetChild(7u));
	ASSERT_NE(nullptr, cancelButton);
	ASSERT_NE(nullptr, deleteButton);
	EXPECT_EQ(nullptr, popup->TryGetChild(8u));
	const auto center = [](const std::shared_ptr<GuiButton>& button) {
		const auto size = button->GetSize();
		return button->Position() + utils::Position2d{ static_cast<int>(size.Width / 2u), static_cast<int>(size.Height / 2u) };
	};

	auto receiver = std::make_shared<GuiRecordingActionReceiver>();
	popup->SetButtonReceiver(receiver);
	popup->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, center(cancelButton)));
	popup->OnAction(MakeTouch(TouchAction::TOUCH_UP, center(cancelButton)));
	ASSERT_EQ(1, receiver->ActionCount);
	ASSERT_TRUE(receiver->LastAction.has_value());
	EXPECT_EQ(GuiAction::ACTIONELEMENT_BUTTON, receiver->LastAction->ElementType);
	EXPECT_EQ(2u, receiver->LastAction->Index);

	popup->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, center(deleteButton)));
	popup->OnAction(MakeTouch(TouchAction::TOUCH_UP, center(deleteButton)));
	ASSERT_EQ(2, receiver->ActionCount);
	ASSERT_TRUE(receiver->LastAction.has_value());
	EXPECT_EQ(1u, receiver->LastAction->Index);
}


TEST(GuiPopup, RequiredPressRejectsAnotherPointerRelease) {
	auto popup = std::make_shared<GuiPopup>();
	popup->ConfigureButtons({ { { "Follow server", 1u } }, true });
	auto receiver = std::make_shared<GuiRecordingActionReceiver>();
	popup->SetButtonReceiver(receiver);
	const auto button = popup->TryGetChild(6u);
	ASSERT_TRUE(button);
	const auto point = button->Position() + utils::Position2d{ 10, 10 };
	auto down = MakeTouch(TouchAction::TOUCH_DOWN, point);
	down.Touch = TouchAction::TOUCH_FINGER;
	down.Index = 1;
	popup->OnAction(down);
	auto up = down;
	up.State = TouchAction::TOUCH_UP;
	up.Index = 2;
	popup->OnAction(up);
	EXPECT_EQ(0, receiver->ActionCount);
	up.Index = 1;
	popup->OnAction(up);
	EXPECT_EQ(1, receiver->ActionCount);
}

TEST(GuiPopupManager, InterruptedRequiredPressCannotConfirmOnLaterRelease) {
	GuiPopupManager host;
	auto popup = std::make_shared<GuiPopup>();
	popup->ConfigureButtons({ { { "Follow server", 1u } }, true });
	auto receiver = std::make_shared<GuiRecordingActionReceiver>();
	popup->SetButtonReceiver(receiver);
	const auto button = popup->TryGetChild(6u);
	ASSERT_TRUE(button);
	const auto point = popup->Position() + button->Position() + utils::Position2d{ 10, 10 };
	host.Open(popup);
	host.OnAction(MakeTouch(TouchAction::TOUCH_DOWN, point));
	host.OnAction(MakeTouch(TouchAction::TOUCH_UP, { -1, -1 }));
	host.OnAction(MakeTouch(TouchAction::TOUCH_UP, point));
	EXPECT_EQ(0, receiver->ActionCount);

	host.OnAction(MakeTouch(TouchAction::TOUCH_DOWN, point));
	host.Open(std::make_shared<GuiPopup>());
	host.Close();
	host.OnAction(MakeTouch(TouchAction::TOUCH_UP, point));
	EXPECT_EQ(0, receiver->ActionCount);

	host.OnAction(MakeTouch(TouchAction::TOUCH_DOWN, point));
	host.OnAction(MakeTouch(TouchAction::TOUCH_UP, point));
	EXPECT_EQ(1, receiver->ActionCount);
}


TEST(GuiPopupManager, ReleaseOverAnotherButtonDisarmsRequiredPress) {
	GuiPopupManager host;
	auto popup = std::make_shared<GuiPopup>();
	popup->ConfigureButtons({ { { "Cancel", 2u }, { "Follow server", 1u } }, true });
	auto receiver = std::make_shared<GuiRecordingActionReceiver>();
	popup->SetButtonReceiver(receiver);
	const auto cancel = popup->TryGetChild(6u);
	const auto follow = popup->TryGetChild(7u);
	ASSERT_TRUE(cancel);
	ASSERT_TRUE(follow);
	const auto cancelPoint = popup->Position() + cancel->Position() + utils::Position2d{ 10, 10 };
	const auto followPoint = popup->Position() + follow->Position() + utils::Position2d{ 10, 10 };
	host.Open(popup);
	host.OnAction(MakeTouch(TouchAction::TOUCH_DOWN, cancelPoint));
	host.OnAction(MakeTouch(TouchAction::TOUCH_UP, followPoint));
	host.OnAction(MakeTouch(TouchAction::TOUCH_UP, cancelPoint));
	EXPECT_EQ(0, receiver->ActionCount);
	host.OnAction(MakeTouch(TouchAction::TOUCH_DOWN, followPoint));
	host.OnAction(MakeTouch(TouchAction::TOUCH_UP, followPoint));
	EXPECT_EQ(1, receiver->ActionCount);
}


TEST(GuiPopupManager, MouseCaptureLossDisarmsRequiredPress) {
	GuiPopupManager host;
	auto popup = std::make_shared<GuiPopup>();
	popup->ConfigureButtons({ { { "Follow server", 1u } }, true });
	auto receiver = std::make_shared<GuiRecordingActionReceiver>();
	popup->SetButtonReceiver(receiver);
	const auto button = popup->TryGetChild(6u);
	ASSERT_TRUE(button);
	const auto point = popup->Position() + button->Position() + utils::Position2d{ 10, 10 };
	host.Open(popup);
	host.OnAction(MakeTouch(TouchAction::TOUCH_DOWN, point));
	auto move = MakeTouchMove(point);
	move.MouseButtonsDown = 0u;
	host.OnAction(move);
	host.OnAction(MakeTouch(TouchAction::TOUCH_UP, point));
	EXPECT_EQ(0, receiver->ActionCount);

	host.OnAction(MakeTouch(TouchAction::TOUCH_DOWN, point));
	move.MouseButtonsDown = 1u;
	host.OnAction(move);
	host.OnAction(MakeTouch(TouchAction::TOUCH_UP, point));
	EXPECT_EQ(1, receiver->ActionCount);
}

TEST(GuiPopup, FitsViewportAndKeepsContentAndActionsInsideAfterResize)
{
	auto popup = std::make_shared<GuiPopup>();
	popup->SetTitle("Current server tempo");
	popup->SetBodyLines({ "Tempo: 120 BPM", "Remote master interval", "Apply locally?" });
	popup->ConfigureButtons({ { { "Cancel", 2u }, { "Follow server", 1u } } });
	auto receiver = std::make_shared<GuiRecordingActionReceiver>(); popup->SetButtonReceiver(receiver);
	for (const auto viewport : { utils::Size2d{ 320, 180 }, utils::Size2d{ 184, 161 },
		utils::Size2d{ 10, 10 }, utils::Size2d{ 0, 0 }, utils::Size2d{ 800, 600 } }) {
		popup->FitToViewport(viewport);
		const auto size = popup->GetSize(); const auto position = popup->Position();
		EXPECT_GE(position.X, 0); EXPECT_GE(position.Y, 0);
		EXPECT_LE(position.X + static_cast<int>(size.Width), static_cast<int>(viewport.Width));
		EXPECT_LE(position.Y + static_cast<int>(size.Height), static_cast<int>(viewport.Height));
		for (unsigned char index = 0; index < 8; ++index) {
			const auto child = popup->TryGetChild(index); ASSERT_TRUE(child);
			const auto pos = child->Position(); const auto frame = child->GetSize();
			EXPECT_GE(pos.X, 0); EXPECT_GE(pos.Y, 0);
			EXPECT_LE(pos.X + static_cast<int>(frame.Width), static_cast<int>(size.Width));
			EXPECT_LE(pos.Y + static_cast<int>(frame.Height), static_cast<int>(size.Height));
		}
		if (viewport.Width >= 184 && viewport.Height >= 161) {
			const auto button = popup->TryGetChild(7); const auto pos = button->Position(); const auto frame = button->GetSize();
			const utils::Position2d point{ pos.X + static_cast<int>(frame.Width / 2), pos.Y + static_cast<int>(frame.Height / 2) };
			const auto before = receiver->ActionCount;
			EXPECT_TRUE(popup->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, point)).IsEaten);
			EXPECT_TRUE(popup->OnAction(MakeTouch(TouchAction::TOUCH_UP, point)).IsEaten);
			EXPECT_EQ(before + 1, receiver->ActionCount); EXPECT_EQ(1u, receiver->LastAction->Index);
		}
	}
	EXPECT_EQ(460u, popup->GetSize().Width); EXPECT_EQ(210u, popup->GetSize().Height);
}

// GuiToggle keyboard tests

TEST(RuntimeDialogs, WorkerNoticesOwnTheirValuesAndFallbackRunsOnlyOnUiPump)
{
    gui::RuntimeDialogs dialogs; GuiPopupManager manager;
    const auto ui = std::this_thread::get_id();
    std::vector<std::string> delivered;
    dialogs.SetFallback([&](const auto& title, const auto& message) {
        EXPECT_EQ(ui,std::this_thread::get_id()); delivered.push_back(title + ":" + message);
    });
    std::thread producer([&] {
        std::string text = "detached worker failure";
        dialogs.Notify("Worker",text); text.assign("reused producer storage");
        dialogs.Notify("Second","another failure");
    });
    producer.join(); EXPECT_TRUE(delivered.empty()); EXPECT_FALSE(manager.IsOpen());
    dialogs.Pump(manager,{800u,600u},true); EXPECT_TRUE(manager.IsOpen()); EXPECT_TRUE(delivered.empty());
    dialogs.Pump(manager,{800u,600u},false); EXPECT_FALSE(manager.IsOpen());
    EXPECT_EQ((std::vector<std::string>{"Worker:detached worker failure","Second:another failure"}),delivered);
    dialogs.Pump(manager,{800u,600u},false); EXPECT_EQ(2u,delivered.size());
}

TEST(RuntimeDialogs, EnterEscapeAndOutsideDismissalCancelWithoutAccepting)
{
    gui::RuntimeDialogs dialogs; GuiPopupManager manager;
    for (const auto dismissal : {0,1,2})
    {
        auto decision = dialogs.Confirm("Remove VST","Remove captured slot?","Remove");
        dialogs.Pump(manager,{800u,600u},true); ASSERT_TRUE(manager.IsOpen());
        if (dismissal < 2) manager.OnAction(MakeKey(dismissal == 0 ? VK_RETURN : VK_ESCAPE,KeyAction::KEY_UP));
        else manager.OnAction(MakeTouch(TouchAction::TOUCH_DOWN,{-1000,-1000}));
        EXPECT_FALSE(decision->has_value());
        dialogs.Pump(manager,{800u,600u},true);
        ASSERT_TRUE(decision->has_value()); EXPECT_FALSE(decision->value()); EXPECT_FALSE(manager.IsOpen());
    }
}

TEST(RuntimeDialogs, ResizePreservesConfirmationAndInterruptedPressCannotAccept)
{
    gui::RuntimeDialogs dialogs; GuiPopupManager manager;
    auto decision = dialogs.Confirm("Remove VST","Remove captured slot?","Remove");
    dialogs.Pump(manager,{800u,600u},true);
    const auto popup = manager.Top(); ASSERT_TRUE(popup);
    dialogs.Pump(manager,{160u,180u},true); EXPECT_EQ(popup,manager.Top());
    EXPECT_LE(popup->GetSize().Width,160u); EXPECT_LE(popup->GetSize().Height,180u);
    const auto accept = popup->TryGetChild(7u); ASSERT_TRUE(accept);
    auto point = accept->GlobalPosition() + utils::Position2d{2,2};
    manager.OnAction(MakeTouch(TouchAction::TOUCH_UP,point));
    dialogs.Pump(manager,{160u,180u},true); EXPECT_FALSE(decision->has_value());
    manager.OnAction(MakeTouch(TouchAction::TOUCH_DOWN,point));
    auto lost = MakeTouchMove(point); lost.MouseButtonsDown = 0u; manager.OnAction(lost);
    manager.OnAction(MakeTouch(TouchAction::TOUCH_UP,point));
    dialogs.Pump(manager,{160u,180u},true); EXPECT_FALSE(decision->has_value());
    manager.OnAction(MakeTouch(TouchAction::TOUCH_DOWN,point));
    manager.OnAction(MakeTouch(TouchAction::TOUCH_UP,point));
    dialogs.Pump(manager,{160u,180u},true); ASSERT_TRUE(decision->has_value()); EXPECT_TRUE(decision->value());
}

TEST(RuntimeDialogs, MissingRendererCancelsConfirmationAndFallbackFailureKeepsStderrDelivery)
{
    gui::RuntimeDialogs dialogs; GuiPopupManager manager; unsigned int fallback = 0u;
    dialogs.SetFallback([&](const auto&,const auto&) { ++fallback; throw std::runtime_error("native unavailable"); });
    auto decision = dialogs.Confirm("Remove VST","Remove captured slot?","Remove");
    testing::internal::CaptureStderr();
    EXPECT_NO_THROW(dialogs.Pump(manager,{800u,600u},false));
    EXPECT_NE(std::string::npos,testing::internal::GetCapturedStderr().find("Remove captured slot?"));
    ASSERT_TRUE(decision->has_value()); EXPECT_FALSE(decision->value()); EXPECT_EQ(1u,fallback);
    EXPECT_FALSE(manager.IsOpen());
    auto cancelled = dialogs.Confirm("Old target","Never show cancelled work","Remove");
    *cancelled = false; dialogs.Pump(manager,{800u,600u},true);
    EXPECT_FALSE(manager.IsOpen()); EXPECT_EQ(1u,fallback);
}

TEST(RuntimeDialogs, NonAsciiPluginPathUsesOwnedNativeFallbackAndCancelsConfirmation)
{
    gui::RuntimeDialogs dialogs; GuiPopupManager manager;
    const auto ui = std::this_thread::get_id();
    const std::string path = "C:\\Plugins\\Pian\xC3\xB3\\\xE7\x90\xB4.vst3";
    const auto message = "Could not load VST: " + path;
    std::vector<std::string> shown;
    dialogs.SetFallback([&](const auto& title,const auto& text) {
        EXPECT_EQ(ui,std::this_thread::get_id()); EXPECT_EQ("VST",title); shown.push_back(text);
    });
    dialogs.Notify("VST",message);
    testing::internal::CaptureStderr();
    dialogs.Pump(manager,{800u,600u},true);
    const auto logged = testing::internal::GetCapturedStderr();
    EXPECT_FALSE(manager.IsOpen());
    ASSERT_EQ(1u,shown.size()); EXPECT_EQ(message,shown[0]);
    EXPECT_NE(std::string::npos,logged.find(path));
    auto decision = dialogs.Confirm("VST",message,"Remove");
    dialogs.Pump(manager,{800u,600u},true);
    EXPECT_FALSE(manager.IsOpen());
    ASSERT_TRUE(decision->has_value()); EXPECT_FALSE(decision->value());
    ASSERT_EQ(2u,shown.size()); EXPECT_EQ(message,shown[1]);
}

TEST(RuntimeDialogs, ActualMissingResourcesCancelActiveAndQueuedConfirmations)
{
    gui::RuntimeDialogs dialogs; GuiPopupManager manager;
    unsigned int fallback = 0u;
    dialogs.SetFallback([&](const auto&,const auto&) { ++fallback; });
    auto active = dialogs.Confirm("Remove VST","Remove captured slot?","Remove");
    dialogs.Pump(manager,{800u,600u},true); ASSERT_TRUE(manager.IsOpen());
    resources::ResourceLib missingResources;
    const bool ready = dialogs.InitResources(missingResources,false);
    EXPECT_FALSE(ready); // Exercises actual missing fonts/shaders, without GL or a false renderer seam.
    dialogs.Pump(manager,{800u,600u},ready);
    EXPECT_FALSE(manager.IsOpen()); ASSERT_TRUE(active->has_value()); EXPECT_FALSE(active->value());
    auto queued = dialogs.Confirm("Remove VST","Remove another slot?","Remove");
    dialogs.Pump(manager,{800u,600u},ready);
    EXPECT_FALSE(manager.IsOpen()); ASSERT_TRUE(queued->has_value()); EXPECT_FALSE(queued->value());
    EXPECT_EQ(2u,fallback);
}

TEST(RuntimeDialogs, AssetChoicesKeepSkipDistinctFromCancelAndHandleUnicodePaths)
{
	gui::RuntimeDialogs dialogs;
	GuiPopupManager manager;
	unsigned int fallback = 0u;
	dialogs.SetFallback([&](const auto&, const auto&) { ++fallback; });
	const std::vector<gui::GuiPopupAction> actions{{"Locate", 1u}, {"Skip", 2u}, {"Cancel Load", 0u}};
	const std::string message = "Missing audio\n\nC:\\Pian\xC3\xB3.wav";
	auto skip = dialogs.Choose("Session asset unavailable", message, actions);
	dialogs.Pump(manager, {800u, 600u}, true);
	const auto popup = manager.Top();
	ASSERT_TRUE(popup);
	const auto button = popup->TryGetChild(7u);
	ASSERT_TRUE(button);
	const auto point = button->GlobalPosition() + utils::Position2d{2, 2};
	manager.OnAction(MakeTouch(TouchAction::TOUCH_DOWN, point));
	manager.OnAction(MakeTouch(TouchAction::TOUCH_UP, point));
	dialogs.Pump(manager, {800u, 600u}, true);
	EXPECT_EQ(2u, *skip);
	EXPECT_FALSE(manager.IsOpen());

	auto cancel = dialogs.Choose("Session asset unavailable", message, actions);
	dialogs.Pump(manager, {800u, 600u}, true);
	manager.OnAction(MakeKey(VK_ESCAPE, KeyAction::KEY_UP));
	ASSERT_TRUE(manager.IsOpen());
	manager.OnAction(MakeTouch(TouchAction::TOUCH_DOWN, point));
	manager.OnAction(MakeTouch(TouchAction::TOUCH_UP, point));
	dialogs.Pump(manager, {800u, 600u}, true);
	EXPECT_EQ(0u, *cancel);
	EXPECT_FALSE(manager.IsOpen());

	auto unavailable = dialogs.Choose("Session asset unavailable", message, actions);
	dialogs.Pump(manager, {800u, 600u}, false);
	EXPECT_EQ(0u, *unavailable);
	EXPECT_EQ(0u, fallback);
}

TEST(RuntimeDialogs, FontMetricsAloneDoNotEstablishDrawReadiness)
{
    graphics::Font font({1,1,1,19.0f,0,0,graphics::FontOptions::FONT_SMALL},{8.0f},{});
    EXPECT_GT(font.Metrics().Height(),0.0f);
    EXPECT_FALSE(font.CanDraw());
}

TEST(GuiToggle, KeyboardActivatesWhenFocused) {
	GuiToggleParams p;
	p.Size = { 20, 20 };
	p.MinSize = { 20, 20 };
	auto toggle = std::make_shared<GuiToggle>(p);
	ASSERT_TRUE(toggle->RequestFocus());

	auto res = toggle->OnAction(MakeKey(13, KeyAction::KEY_UP));

	EXPECT_TRUE(res.IsEaten);
	EXPECT_EQ(actions::ACTIONRESULT_TOGGLE, res.ResultType);
}

TEST(GuiToggle, KeyboardIgnoredWithoutFocus) {
	GuiToggleParams p;
	p.Size = { 20, 20 };
	p.MinSize = { 20, 20 };
	auto toggle = std::make_shared<GuiToggle>(p);

	auto res = toggle->OnAction(MakeKey(13, KeyAction::KEY_UP));

	EXPECT_FALSE(res.IsEaten);
}

// GuiScrollBar range tests

TEST(GuiScrollBar, ThumbFractionClampsToOneWhenContentFits) {
	EXPECT_DOUBLE_EQ(1.0, GuiScrollBar::ThumbFraction(100, 100));
	EXPECT_DOUBLE_EQ(1.0, GuiScrollBar::ThumbFraction(120, 100));
	EXPECT_DOUBLE_EQ(0.5, GuiScrollBar::ThumbFraction(50, 100));
}

TEST(GuiScrollBar, ThumbLengthHonoursMinimum) {
	EXPECT_EQ(50u, GuiScrollBar::ThumbLength(100, 50, 100, 16));
	EXPECT_EQ(16u, GuiScrollBar::ThumbLength(200, 10, 1000, 16));
}

TEST(GuiScrollBar, OffsetAndValueRoundTrip) {
	EXPECT_EQ(0, GuiScrollBar::ThumbOffset(100, 50, 0.0));
	EXPECT_EQ(50, GuiScrollBar::ThumbOffset(100, 50, 1.0));

	const int offset = GuiScrollBar::ThumbOffset(100, 50, 0.5);
	EXPECT_DOUBLE_EQ(0.5, GuiScrollBar::ValueFromOffset(100, 50, offset));
}

TEST(GuiScrollBar, IsHiddenWhenContentFitsAndVisibleWhenItOverflows) {
	GuiScrollBarParams p;
	p.Size = { 18u, 100u };
	p.MinSize = p.Size;
	auto scrollBar = std::make_shared<GuiScrollBar>(p);

	scrollBar->SetMetrics(100.0, 100.0);
	EXPECT_FALSE(scrollBar->IsVisible());

	scrollBar->SetMetrics(100.0, 101.0);
	EXPECT_TRUE(scrollBar->IsVisible());
}

TEST(GuiScrollBar, ClearingPointerCancelsDrag) {
	GuiScrollBarParams p;
	p.Size = { 18u, 100u };
	auto scrollBar = std::make_shared<GuiScrollBar>(p);
	scrollBar->SetMetrics(50.0, 200.0);
	ASSERT_TRUE(scrollBar->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, { 9, 80 })).IsEaten);
	scrollBar->ClearPointerState();
	EXPECT_FALSE(scrollBar->OnAction(MakeTouchMove({ 9, 30 })).IsEaten);
	EXPECT_DOUBLE_EQ(0.0, scrollBar->Value());
}

TEST(GuiScrollBar, HorizontalDragMovesThumbToTheRight) {
	GuiScrollBarParams p;
	p.Orientation = GuiScrollOrientation::Horizontal;
	p.Size = { 100u, 18u };
	auto scrollBar = std::make_shared<GuiScrollBar>(p);
	scrollBar->SetMetrics(100.0, 200.0);
	ASSERT_TRUE(scrollBar->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, { 5, 9 })).IsEaten);
	EXPECT_TRUE(scrollBar->OnAction(MakeTouchMove({ 55, 9 })).IsEaten);
	EXPECT_DOUBLE_EQ(1.0, scrollBar->Value());
	EXPECT_TRUE(scrollBar->OnAction(MakeTouch(TouchAction::TOUCH_UP, { 55, 9 })).IsEaten);
}

// GuiScrollPanel offset tests
class GuiRetainedPageProbe : public base::GuiElement
{
public:
	GuiRetainedPageProbe() : GuiElement(base::GuiElementParams{}) {}
	int ReleaseCount = 0;
protected:
	void _InitResources(resources::ResourceLib&, bool) override {}
	void _ReleaseResources() override { ++ReleaseCount; }
};

TEST(GuiScrollPanel, SwitchingRetainedContentPreservesResourcesAndDescendantOwnership) {
	auto panel = std::make_shared<GuiScrollPanel>(GuiScrollPanelParams{});
	auto page = std::make_shared<GuiRetainedPageProbe>();
	auto child = std::make_shared<GuiRetainedPageProbe>();
	page->AddChild(child);
	resources::ResourceLib resources;
	page->InitResources(resources, false);
	panel->SetContent(page);
	std::weak_ptr<base::GuiElement> oldHost = page->Parent();
	panel->SetContent(nullptr);
	EXPECT_EQ(0, page->ReleaseCount);
	EXPECT_EQ(nullptr, page->Parent());
	EXPECT_EQ(page, child->Parent());
	EXPECT_TRUE(oldHost.expired());
	panel->SetContent(page);
	EXPECT_EQ(page, panel->Content());
	EXPECT_EQ(panel, page->Parent()->Parent());
	EXPECT_EQ(0, page->ReleaseCount);
}


TEST(GuiScrollPanel, OffsetClampsToContentRange) {
	GuiScrollPanelParams p;
	p.Size = { 100, 50 };
	p.MinSize = { 100, 50 };
	p.ScrollBarWidth = 12u;
	auto panel = std::make_shared<GuiScrollPanel>(p);
	panel->SetContent(std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 80, 200 })));

	EXPECT_EQ(150, panel->MaxScrollOffset());

	panel->SetScrollOffset(1000);
	EXPECT_EQ(150, panel->ScrollOffset());

	panel->SetScrollOffset(-10);
	EXPECT_EQ(0, panel->ScrollOffset());
}

TEST(GuiScrollPanel, GlobalAndLocalCoordinatesIncludeNonzeroScrollOffset) {
	GuiScrollPanelParams p;
	p.Position = { 30, 40 };
	p.Size = { 100, 50 };
	p.MinSize = { 100, 50 };
	auto panel = std::make_shared<GuiScrollPanel>(p);

	base::GuiElementParams contentParams;
	contentParams.Size = { 80, 200 };
	contentParams.MinSize = contentParams.Size;
	auto content = std::make_shared<base::GuiElement>(contentParams);
	auto button = std::make_shared<GuiButton>(MakeSizedButton({ 5, 120 }, { 40, 20 }));
	content->AddChild(button);

	panel->SetContent(content);
	panel->SetScrollOffset(60);

	const auto globalPoint = button->GlobalPosition() + utils::Position2d{ 7, 8 };
	const auto localPoint = button->GlobalToLocal(globalPoint);

	EXPECT_EQ(7, localPoint.X);
	EXPECT_EQ(8, localPoint.Y);
	EXPECT_EQ(globalPoint.X, button->GlobalPosition().X + localPoint.X);
	EXPECT_EQ(globalPoint.Y, button->GlobalPosition().Y + localPoint.Y);
	ASSERT_NE(nullptr, content->Parent());
	EXPECT_EQ(panel.get(), content->Parent()->Parent().get());
}

TEST(GuiScrollPanel, CapturedButtonReceivesReleaseInScrolledLocalCoordinates) {
	GuiScrollPanelParams p;
	p.Position = { 30, 40 };
	p.Size = { 100, 50 };
	p.MinSize = { 100, 50 };
	auto panel = std::make_shared<GuiScrollPanel>(p);

	base::GuiElementParams contentParams;
	contentParams.Size = { 80, 200 };
	contentParams.MinSize = contentParams.Size;
	auto content = std::make_shared<base::GuiElement>(contentParams);
	auto button = std::make_shared<GuiButton>(MakeSizedButton({ 5, 120 }, { 40, 20 }));
	content->AddChild(button);
	panel->SetContent(content);
	panel->SetScrollOffset(60);

	const auto globalPoint = button->GlobalPosition() + utils::Position2d{ 7, 8 };
	const auto panelPoint = globalPoint - panel->GlobalPosition();
	auto down = panel->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, panelPoint));

	ASSERT_TRUE(down.IsEaten);
	auto active = down.ActiveElement.lock();
	ASSERT_EQ(button.get(), active.get());

	auto release = MakeTouch(TouchAction::TOUCH_UP, globalPoint);
	const auto localRelease = active->GlobalToLocal(release);
	EXPECT_EQ(7, localRelease.Position.X);
	EXPECT_EQ(8, localRelease.Position.Y);

	const auto up = active->OnAction(localRelease);
	EXPECT_TRUE(up.IsEaten);
	EXPECT_EQ(base::GuiElement::STATE_OVER, button->GetState());
}

TEST(GuiScrollPanel, ScrollFractionMapsToOffset) {
	GuiScrollPanelParams p;
	p.Size = { 100, 50 };
	p.MinSize = { 100, 50 };
	auto panel = std::make_shared<GuiScrollPanel>(p);
	panel->SetContent(std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 80, 200 })));

	panel->SetScrollFraction(0.5);
	EXPECT_EQ(75, panel->ScrollOffset());
}

TEST(GuiScrollPanel, ScrollToVisibleKeepsUserOffsetUntilAContentRowLeavesTheViewport) {
    GuiScrollPanelParams p;
    p.Size = {100u, 50u};
    auto panel = std::make_shared<GuiScrollPanel>(p);
    panel->SetContent(std::make_shared<GuiButton>(MakeSizedButton({0,0}, {80u,200u})));
    panel->SetScrollOffset(30);
    panel->ScrollToVisible({0,125,80,145});
    EXPECT_EQ(30, panel->ScrollOffset());
    panel->ScrollToVisible({0,10,80,30});
    EXPECT_EQ(140, panel->ScrollOffset());
    panel->ScrollToVisible({0,175,80,195});
    EXPECT_EQ(5, panel->ScrollOffset());
}

TEST(GuiScrollPanel, ViewportExcludesScrollBar) {
	GuiScrollPanelParams p;
	p.Size = { 100, 50 };
	p.MinSize = { 100, 50 };
	p.ScrollBarWidth = 18u;
	auto panel = std::make_shared<GuiScrollPanel>(p);
	panel->SetContent(std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 80, 200 })));

	EXPECT_TRUE(panel->IsScrollBarVisible());
	EXPECT_EQ(82u, panel->ViewportWidth());
	EXPECT_EQ(50u, panel->ViewportHeight());
}

TEST(GuiScrollPanel, ClearingPointerRestoresContentMoveRouting) {
	GuiScrollPanelParams p;
	p.Size = { 100u, 50u };
	p.ScrollBarWidth = 12u;
	auto panel = std::make_shared<GuiScrollPanel>(p);
	panel->SetContent(std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 80, 200 })));
	ASSERT_TRUE(panel->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, { 94, 30 })).IsEaten);
	panel->ClearPointerState();
	EXPECT_FALSE(panel->OnAction(MakeTouchMove({ 94, 0 })).IsEaten);
	EXPECT_EQ(0, panel->ScrollOffset());
}

TEST(GuiScrollPanel, HidesScrollBarAndUsesFullWidthWhenContentFits) {
	GuiScrollPanelParams p;
	p.Size = { 100, 50 };
	p.MinSize = { 100, 50 };
	auto panel = std::make_shared<GuiScrollPanel>(p);
	panel->SetContent(std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 80, 50 })));

	EXPECT_FALSE(panel->IsScrollBarVisible());
	EXPECT_EQ(100u, panel->ViewportWidth());
}

TEST(GuiScrollPanel, ContentIsTopAlignedAtTheStartOfTheScrollRange) {
	GuiScrollPanelParams p;
	p.Size = { 100, 100 };
	p.MinSize = { 100, 100 };
	auto panel = std::make_shared<GuiScrollPanel>(p);
	auto content = std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 80, 30 }));
	panel->SetContent(content);

	EXPECT_EQ(70, content->GlobalPosition().Y);

	panel->SetSize({ 100, 20 });
	EXPECT_TRUE(panel->IsScrollBarVisible());
	EXPECT_EQ(-10, content->GlobalPosition().Y);

	panel->SetScrollOffset(10);
	EXPECT_EQ(0, content->GlobalPosition().Y);
}

TEST(GuiScrollPanel, HorizontalViewportAndOffsetFollowContentWidth) {
	GuiScrollPanelParams p;
	p.Orientation = GuiScrollOrientation::Horizontal;
	p.Size = { 100u, 60u };
	p.ScrollBarWidth = 18u;
	auto panel = std::make_shared<GuiScrollPanel>(p);
	auto content = std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 250u, 42u }));
	panel->SetContent(content);

	EXPECT_TRUE(panel->IsScrollBarVisible());
	EXPECT_EQ(100u, panel->ViewportWidth());
	EXPECT_EQ(42u, panel->ViewportHeight());
	EXPECT_EQ(150, panel->MaxScrollOffset());
	EXPECT_EQ(18, content->GlobalPosition().Y);

	panel->SetScrollOffset(1000);
	EXPECT_EQ(150, panel->ScrollOffset());
	EXPECT_EQ(-150, content->GlobalPosition().X);
	panel->SetScrollOffset(-1);
	EXPECT_EQ(0, panel->ScrollOffset());
}

TEST(GuiScrollPanel, HorizontalWheelAndBottomBarDragScrollContent) {
	GuiScrollPanelParams p;
	p.Orientation = GuiScrollOrientation::Horizontal;
	p.Size = { 100u, 60u };
	p.ScrollBarWidth = 18u;
	p.WheelStep = 24u;
	auto panel = std::make_shared<GuiScrollPanel>(p);
	panel->SetContent(std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 200u, 42u })));

	auto wheel = MakeTouch(TouchAction::TOUCH_DOWN, { 50, 40 });
	wheel.Index = 4;
	wheel.Value = -1;
	EXPECT_TRUE(panel->OnAction(wheel).IsEaten);
	EXPECT_EQ(24, panel->ScrollOffset());

	panel->SetScrollOffset(0);
	ASSERT_TRUE(panel->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, { 5, 9 })).IsEaten);
	EXPECT_TRUE(panel->OnAction(MakeTouchMove({ 55, 9 })).IsEaten);
	EXPECT_EQ(100, panel->ScrollOffset());
	EXPECT_TRUE(panel->OnAction(MakeTouch(TouchAction::TOUCH_UP, { 55, 9 })).IsEaten);
}

TEST(GuiScrollPanel, HorizontalBarHidesWhenContentFits) {
	GuiScrollPanelParams p;
	p.Orientation = GuiScrollOrientation::Horizontal;
	p.Size = { 100u, 60u };
	p.ScrollBarWidth = 18u;
	auto panel = std::make_shared<GuiScrollPanel>(p);
	panel->SetContent(std::make_shared<GuiButton>(MakeSizedButton({ 0, 0 }, { 80u, 60u })));

	EXPECT_FALSE(panel->IsScrollBarVisible());
	EXPECT_EQ(100u, panel->ViewportWidth());
	EXPECT_EQ(60u, panel->ViewportHeight());
	EXPECT_EQ(0, panel->MaxScrollOffset());
}

// GuiTextBox editing tests

TEST(GuiTextBox, VkToCharMapping) {
	EXPECT_EQ('a', GuiTextBox::VkToChar('A', false).value());
	EXPECT_EQ('A', GuiTextBox::VkToChar('A', true).value());
	EXPECT_EQ('5', GuiTextBox::VkToChar('5', false).value());
	EXPECT_EQ('%', GuiTextBox::VkToChar('5', true).value());
	EXPECT_EQ(' ', GuiTextBox::VkToChar(0x20, false).value());
	EXPECT_EQ('.', GuiTextBox::VkToChar(0xBE, false).value());
	EXPECT_FALSE(GuiTextBox::VkToChar(0x70, false).has_value()); // VK_F1
}

TEST(GuiTextBox, TypingInsertsCharacters) {
	GuiTextBoxParams tp;
	tp.Size = { 80, 24 };
	tp.MinSize = { 80, 24 };
	auto tb = std::make_shared<GuiTextBox>(tp);
	ASSERT_TRUE(tb->RequestFocus());

	TypeChars(tb, "ABC");

	EXPECT_EQ("abc", tb->Text());
	EXPECT_EQ(3u, tb->CaretIndex());
}

TEST(GuiTextBox, SelectedLoadedUtf8EditsOnlyAtCodePointBoundaries) {
	GuiTextBoxParams p; p.Text = "A\xc3\xa9\xe6\x97\xa5Z";
	auto text = std::make_shared<GuiTextBox>(p);
	ASSERT_TRUE(text->RequestFocus());
	text->BeginEditing();
	EXPECT_EQ(p.Text, text->SelectedText());
	text->OnAction(MakeKey(0x23)); // End, clear selection.
	text->OnAction(MakeKey(0x25)); // Before Z.
	text->OnAction(MakeKey(0x25)); // Before whole three-byte character.
	EXPECT_EQ(3u, text->CaretIndex());
	text->OnAction(MakeKey(0x08)); // Delete whole two-byte character.
	EXPECT_EQ("A\xe6\x97\xa5Z", text->Text());
	text->OnAction(MakeKey(0x2e));
	EXPECT_EQ("AZ", text->Text());

	// The station presenter disarms acceptance before focus finalization.
	GuiFocusManager focus;
	auto label = std::make_shared<gui::GuiStationLabel>();
	label->SetVisible(true); label->Layout({0, 0}, 80u);
	label->Update("Keys", 7u, true, true, false);
	label->Init();
	const auto pencil = label->TryGetChild(3), cancel = label->TryGetChild(4);
	ASSERT_TRUE(pencil); ASSERT_TRUE(cancel);
	EXPECT_EQ(pencil->Position().X, cancel->Position().X); EXPECT_EQ(pencil->Position().Y, cancel->Position().Y);
	EXPECT_EQ(pencil->GetSize().Width, cancel->GetSize().Width); EXPECT_EQ(pencil->GetSize().Height, cancel->GetSize().Height);
	const utils::Position2d editPoint{static_cast<int>(gui::GuiStationLabel::LabelWidth + 10u), 10};
	const auto editButton = label->FindTopmostDescendant(editPoint);
	ASSERT_TRUE(editButton);
	EXPECT_TRUE(label->Move(MakeTouchMove(editPoint)));
	EXPECT_EQ(base::GuiElement::STATE_OVER, editButton->GetState());
	EXPECT_FALSE(label->Move(MakeTouchMove({-100, -100})));
	EXPECT_EQ(base::GuiElement::STATE_NORMAL, editButton->GetState());
	unsigned int submissions = 0u;
	label->Focus = [&](const auto& editor) { if (editor) focus.RequestFocus(editor); else focus.ClearFocus(); };
	label->Submit = [&](const auto&, auto) { ++submissions; return std::string{}; };
	ASSERT_TRUE(label->Touch(MakeTouch(TouchAction::TOUCH_DOWN, {static_cast<int>(gui::GuiStationLabel::LabelWidth + 10u), 10})));
	ASSERT_TRUE(label->Active());
	ASSERT_TRUE(focus.IsEditingText());
	ASSERT_TRUE(label->Touch(MakeTouch(TouchAction::TOUCH_UP, {static_cast<int>(gui::GuiStationLabel::LabelWidth + 10u), 10})));
	ASSERT_TRUE(label->Touch(MakeTouch(TouchAction::TOUCH_DOWN, {static_cast<int>(gui::GuiStationLabel::LabelWidth + 10u), 10})));
	EXPECT_FALSE(label->Active());
	EXPECT_FALSE(focus.IsEditingText());
	EXPECT_EQ(0u, submissions);
	ASSERT_TRUE(label->Touch(MakeTouch(TouchAction::TOUCH_UP, editPoint)));

	label->Update("Keys", 7u, false, true, false);
	const utils::Position2d backgroundPoint{2, 2};
	ASSERT_TRUE(label->Touch(MakeTouch(TouchAction::TOUCH_DOWN, backgroundPoint)));
	EXPECT_FALSE(label->Active());
	auto drag = MakeTouchMove({30, 2}); drag.MouseButtonsDown = 1u;
	label->Move(drag);
	ASSERT_TRUE(label->Touch(MakeTouch(TouchAction::TOUCH_UP, backgroundPoint)));
	EXPECT_FALSE(label->Active()); // Returning to the press point cannot turn a drag into a click.
	ASSERT_TRUE(label->Touch(MakeTouch(TouchAction::TOUCH_DOWN, backgroundPoint)));
	ASSERT_TRUE(label->Touch(MakeTouch(TouchAction::TOUCH_UP, backgroundPoint)));
	ASSERT_TRUE(label->Active());
	auto editor = std::dynamic_pointer_cast<GuiTextBox>(focus.CurrentFocus());
	ASSERT_TRUE(editor);
	EXPECT_EQ("Keys", editor->SelectedText());
	editor->SetText("Piano");
	label->Submit = [&](const auto&, auto) { return ++submissions == 1u ? std::string{"Busy; retry"} : std::string{}; };
	editor->OnAction(MakeKey(0x0d));
	EXPECT_TRUE(label->Active()); EXPECT_EQ("Piano", editor->Text());
	editor->OnAction(MakeKey(0x0d));
	editor->OnAction(MakeKey(0x0d));
	EXPECT_EQ(2u, submissions); // Pending acceptance cannot be submitted again by key repeat or blur.
	label->Update("Piano", 8u, false, true, false);
	EXPECT_FALSE(label->Active());
	EXPECT_FALSE(focus.IsEditingText());
}

TEST(GuiTriggerRename, AttachedEditorRetainsDraftAndHonoursSubmitAndCancel) {
	auto card = std::make_shared<base::GuiElement>(base::GuiElementParams{});
	card->SetPosition({300, 200});
	auto rename = std::make_shared<gui::GuiTriggerRename>();
	card->AddChild(rename);
	const auto label = rename->TryGetChild(1);
	const auto editor = std::dynamic_pointer_cast<GuiTextBox>(rename->TryGetChild(2));
	ASSERT_TRUE(editor); ASSERT_TRUE(label);
	EXPECT_EQ(rename, label->Parent()); EXPECT_EQ(rename, editor->Parent());
	GuiFocusManager focus;
	rename->Focus = [&](const auto& control, bool acquire) {
		if (acquire) focus.RequestFocus(control);
		else if (focus.CurrentFocus() == control) focus.ClearFocus();
	};
	unsigned int submissions = 0;
	rename->Submit = [&](const auto& name, const auto& id, auto revision) {
		++submissions; EXPECT_EQ("Piano", name); EXPECT_EQ("trigger-id", id); EXPECT_EQ(7u, revision);
		return submissions == 1u ? std::string{"Busy; retry"} : std::string{};
	};
	rename->SetDisplay("Keys [unbound]"); rename->Begin("trigger-id", "Keys", 7u);
	EXPECT_EQ("Keys", editor->SelectedText());
	editor->SetText("Piano");
	EXPECT_TRUE(rename->Touch(MakeTouch(TouchAction::TOUCH_DOWN, {-20, -20}), false));
	EXPECT_EQ(1u, submissions); EXPECT_TRUE(rename->Active()); EXPECT_EQ("Piano", editor->Text());
	EXPECT_TRUE(rename->Touch(MakeTouch(TouchAction::TOUCH_UP, {-20, -20}), false));
	editor->OnAction(MakeKey(13u)); editor->OnAction(MakeKey(13u));
	EXPECT_EQ(2u, submissions);
	rename->Update(false); // Acknowledgement rejection restores the same draft.
	EXPECT_EQ("Piano", editor->Text()); EXPECT_TRUE(rename->Active());
	editor->OnAction(MakeKey(27u));
	EXPECT_FALSE(rename->Active()); EXPECT_FALSE(focus.IsEditingText()); EXPECT_EQ(2u, submissions);
	rename->Begin("trigger-id", "Keys", 7u);
	editor->SetText("Piano"); focus.ClearFocus(); // Blur shares Enter acceptance.
	EXPECT_EQ(3u, submissions);
	rename->Cancel(); EXPECT_EQ(3u, submissions);
	rename->Begin("trigger-id", "Keys", 7u);
	const auto cancel = rename->TryGetChild(3);
	ASSERT_TRUE(cancel); EXPECT_TRUE(cancel->IsVisible());
	EXPECT_TRUE(rename->Touch(MakeTouch(TouchAction::TOUCH_DOWN,
		{cancel->Position().X + 14, cancel->Position().Y + 14}), true));
	EXPECT_FALSE(rename->Active()); EXPECT_FALSE(cancel->IsVisible()); EXPECT_TRUE(label->IsVisible());
	EXPECT_EQ(3u, submissions);
	EXPECT_TRUE(rename->Touch(MakeTouch(TouchAction::TOUCH_UP, {-20, -20}), false));
	EXPECT_FALSE(rename->OwnsPointer());
}

TEST(GuiTextBox, BackspaceAndDeleteEditText) {
	GuiTextBoxParams tp;
	tp.Text = "abc";
	tp.Size = { 80, 24 };
	tp.MinSize = { 80, 24 };
	auto tb = std::make_shared<GuiTextBox>(tp);
	ASSERT_TRUE(tb->RequestFocus());

	tb->OnAction(MakeKey(0x08)); // backspace at end -> "ab"
	EXPECT_EQ("ab", tb->Text());

	tb->OnAction(MakeKey(0x24)); // Home -> caret 0
	tb->OnAction(MakeKey(0x2E)); // delete -> "b"
	EXPECT_EQ("b", tb->Text());
}

TEST(GuiTextBox, ShiftSelectionThenBackspaceDeletesRange) {
	GuiTextBoxParams tp;
	tp.Text = "abcd";
	tp.Size = { 80, 24 };
	tp.MinSize = { 80, 24 };
	auto tb = std::make_shared<GuiTextBox>(tp);
	ASSERT_TRUE(tb->RequestFocus());

	// Caret starts at end (4). Shift+Home selects the whole string.
	tb->OnAction(MakeKey(0x24, KeyAction::KEY_DOWN, Action::MODIFIER_SHIFT));
	EXPECT_TRUE(tb->HasSelection());
	EXPECT_EQ(4u, tb->SelectionLength());

	tb->OnAction(MakeKey(0x08)); // backspace removes selection
	EXPECT_EQ("", tb->Text());
}

TEST(GuiTextBox, UnfocusedIgnoresKeys) {
	GuiTextBoxParams tp;
	tp.Size = { 80, 24 };
	tp.MinSize = { 80, 24 };
	auto tb = std::make_shared<GuiTextBox>(tp);

	auto res = tb->OnAction(MakeKey('A'));

	EXPECT_FALSE(res.IsEaten);
	EXPECT_EQ("", tb->Text());
}

TEST(GuiTextBox, LateBoundReceiverGetsNotifications) {
	GuiTextBoxParams tp;
	tp.Size = { 80, 24 };
	tp.MinSize = { 80, 24 };
	tp.Index = 17u;
	auto tb = std::make_shared<GuiTextBox>(tp);
	auto receiver = std::make_shared<GuiRecordingActionReceiver>();
	tb->SetReceiver(receiver);

	tb->SetText("23", true);

	ASSERT_EQ(1, receiver->ActionCount);
	ASSERT_TRUE(receiver->LastAction.has_value());
	EXPECT_EQ(17u, receiver->LastAction->Index);
	EXPECT_EQ(GuiAction::ACTIONELEMENT_RACK, receiver->LastAction->ElementType);
	EXPECT_EQ("23", std::get<GuiAction::GuiString>(receiver->LastAction->Data).Value);
}

// GuiNumericInput tests

TEST(GuiNumericInput, LeftAlignedControlsShareHorizontalInset)
{
	class NumericInput final : public GuiNumericInput
	{
	public:
		using GuiNumericInput::GuiNumericInput;
		utils::Position2d TextPosition() const { return _label->Position(); }
	};

	NumericInput number(GuiNumericInputParams::PanelInput(100u));
	auto params = GuiButtonParams::PanelButton(100u);
	params.Text = "Value";
	auto centered = std::make_shared<GuiButton>(params);
	params.CenterText = false;
	auto leftAligned = std::make_shared<GuiButton>(params);
	const auto centeredLabel = centered->TryGetChild(0u);
	const auto leftLabel = leftAligned->TryGetChild(0u);
	ASSERT_TRUE(centeredLabel && leftLabel);

	for (const auto width : {100u, 180u})
	{
		const utils::Size2d size{width, GuiButtonParams::DefaultHeight};
		number.SetSize(size);
		centered->SetSize(size);
		leftAligned->SetSize(size);
		EXPECT_EQ(12, number.TextPosition().X);
		EXPECT_EQ(number.TextPosition(), leftLabel->Position());
		EXPECT_EQ(8, centeredLabel->Position().X);
		EXPECT_EQ(centeredLabel->Position().Y, leftLabel->Position().Y);
	}
}

TEST(GuiNumericInput, SeedsFormattedInitialValue) {
	GuiNumericInputParams np;
	np.Min = 0.0; np.Max = 100.0; np.Step = 1.0;
	np.InitValue = 42.0; np.Decimals = 1;
	np.Size = { 100, 24 }; np.MinSize = { 100, 24 };
	auto ni = std::make_shared<GuiNumericInput>(np);

	EXPECT_DOUBLE_EQ(42.0, ni->Value());
	EXPECT_EQ("42.0", ni->Text());
}

TEST(GuiNumericInput, CommitParsesAndClamps) {
	GuiNumericInputParams np;
	np.Min = 0.0; np.Max = 100.0; np.Step = 1.0;
	np.InitValue = 50.0; np.Decimals = 0;
	np.Size = { 100, 24 }; np.MinSize = { 100, 24 };
	auto ni = std::make_shared<GuiNumericInput>(np);
	ASSERT_TRUE(ni->RequestFocus());

	// Text is "50"; append "9" -> "509", then Enter to commit (clamps to 100).
	ni->OnAction(MakeKey('9'));
	ni->OnAction(MakeKey(0x0D));

	EXPECT_DOUBLE_EQ(100.0, ni->Value());
	EXPECT_EQ("100", ni->Text());
	EXPECT_FALSE(ni->HasFocus());
	ni->OnAction(MakeKey('7'));
	ni->OnAction(MakeKey(0x08));
	ni->OnAction(MakeKey(0x25));
	EXPECT_EQ("100", ni->Text());
}

TEST(GuiNumericInput, EnterReleasesFocusAndManagerCanReacquireInput)
{
	GuiNumericInputParams params;
	params.Min = 0.0; params.Max = 100.0; params.Step = 1.0;
	params.InitValue = 5.0; params.Decimals = 0;
	params.Size = { 100, 24 }; params.MinSize = { 100, 24 };
	auto receiver = std::make_shared<GuiRecordingActionReceiver>();
	params.Receiver = receiver;
	auto input = std::make_shared<GuiNumericInput>(params);
	GuiFocusManager focus;

	ASSERT_TRUE(focus.RequestFocus(input));
	ASSERT_EQ(input, focus.CurrentFocus());
	input->OnAction(MakeKey('7'));
	auto commitsBeforeEnter = receiver->ActionCount;
	input->OnAction(MakeKey(0x0D));
	EXPECT_EQ(commitsBeforeEnter + 1, receiver->ActionCount);
	EXPECT_FALSE(input->HasFocus());
	EXPECT_FALSE(focus.HasFocus(input));
	EXPECT_EQ(nullptr, focus.CurrentFocus());
	EXPECT_FALSE(focus.IsEditingText());

	const auto committedText = input->Text();
	input->OnAction(MakeKey('8'));
	input->OnAction(MakeKey(0x08));
	input->OnAction(MakeKey(0x25));
	EXPECT_EQ(committedText, input->Text());

	ASSERT_TRUE(focus.RequestFocus(input));
	EXPECT_TRUE(input->HasFocus());
	EXPECT_TRUE(focus.HasFocus(input));
	EXPECT_EQ(input, focus.CurrentFocus());
	commitsBeforeEnter = receiver->ActionCount;
	input->OnAction(MakeKey(0x0D));
	EXPECT_EQ(commitsBeforeEnter + 1, receiver->ActionCount);
	EXPECT_FALSE(input->HasFocus());
	EXPECT_EQ(nullptr, focus.CurrentFocus());
}

TEST(GuiNumericInput, RejectsNonNumericCharacters) {
	GuiNumericInputParams np;
	np.Min = 0.0; np.Max = 100.0; np.Step = 1.0;
	np.InitValue = 1.0; np.Decimals = 0;
	np.Size = { 100, 24 }; np.MinSize = { 100, 24 };
	auto ni = std::make_shared<GuiNumericInput>(np);
	ASSERT_TRUE(ni->RequestFocus());

	ni->OnAction(MakeKey('A')); // letter rejected
	ni->OnAction(MakeKey(0xBE)); // decimal point rejected
	ni->OnAction(MakeKey(0xBD)); // minus sign rejected
	ni->OnAction(MakeKey('1', KeyAction::KEY_DOWN, Action::MODIFIER_SHIFT)); // shifted digit rejected
	EXPECT_EQ("1", ni->Text());
}

TEST(GuiNumericInput, OrdinaryDragSelectsTextForReplacementWithoutChangingTheValue)
{
	GuiNumericInputParams params;
	params.Min = 0; params.Max = 100; params.InitValue = 50;
	params.Decimals = 0;
	params.Size = { 100, 40 };
	auto input = std::make_shared<GuiNumericInput>(params);
	ASSERT_TRUE(input->RequestFocus());
	input->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, { 90, 10 }));
	auto move = MakeTouchMove({ -1, 20 });
	EXPECT_TRUE(input->OnAction(move).IsEaten);
	EXPECT_DOUBLE_EQ(50, input->Value());
	input->OnAction(MakeTouch(TouchAction::TOUCH_UP, { -1, 20 }));
	ASSERT_TRUE(input->HasSelection());
	input->OnAction(MakeKey('7'));
	EXPECT_EQ("7", input->Text());
	input->OnAction(MakeKey(0x0D));
	EXPECT_DOUBLE_EQ(7, input->Value());
}

TEST(GuiNumericInput, WheelDoesNotStartDragOrRequestFocus) {
	GuiNumericInputParams params;
	params.Min = 0.0; params.Max = 100.0; params.Step = 1.0;
	params.InitValue = 50.0;
	params.Size = { 100, 24 }; params.MinSize = { 100, 24 };
	auto input = std::make_shared<GuiNumericInput>(params);
	auto wheel = MakeTouch(TouchAction::TOUCH_DOWN, { 10, 10 });
	wheel.Touch = TouchAction::TOUCH_MOUSE;
	wheel.Index = 4;
	EXPECT_FALSE(input->OnAction(wheel).IsEaten);
	EXPECT_FALSE(input->HasFocus());
	input->OnAction(MakeTouchMove({ 10, 20 }));
	EXPECT_DOUBLE_EQ(50.0, input->Value());
	auto sliderDown = MakeTouch(TouchAction::TOUCH_DOWN, { 10, 10 });
	sliderDown.Modifiers = Action::MODIFIER_ALT;
	input->OnAction(sliderDown);
	input->OnAction(MakeTouchMove({ 10, 20 }));
	EXPECT_DOUBLE_EQ(60.0, input->Value());
}

TEST(GuiNumericInput, VerticalDragAdjustsValue) {
	GuiNumericInputParams np;
	np.Min = 0.0; np.Max = 100.0; np.Step = 1.0;
	np.InitValue = 50.0; np.Decimals = 0;
	np.Size = { 100, 24 }; np.MinSize = { 100, 24 };
	auto ni = std::make_shared<GuiNumericInput>(np);

	auto down = MakeTouch(TouchAction::TOUCH_DOWN, { 10, 10 });
	down.Modifiers = Action::MODIFIER_ALT;
	ni->OnAction(down);
	ni->OnAction(MakeTouchMove({ 10, 20 })); // dy = +10 -> +10 * step

	EXPECT_DOUBLE_EQ(60.0, ni->Value());
}

TEST(GuiNumericInput, AltDragUsesConfiguredPixelsPerStep)
{
	GuiNumericInputParams params;
	params.Min = 0; params.Max = 100; params.InitValue = 50; params.Step = 2.0;
	params.PixelsPerStep = 3;
	params.Decimals = 0; params.Size = { 100, 40 };
	auto input = std::make_shared<GuiNumericInput>(params);
	auto down = MakeTouch(TouchAction::TOUCH_DOWN, { 10, 10 });
	down.Modifiers = Action::MODIFIER_ALT;
	input->OnAction(down);
	input->OnAction(MakeTouchMove({ 10, 12 }));
	EXPECT_DOUBLE_EQ(50, input->Value());
	input->OnAction(MakeTouchMove({ 10, 13 }));
	EXPECT_DOUBLE_EQ(52, input->Value());
	input->OnAction(MakeTouchMove({ 10, 15 }));
	EXPECT_DOUBLE_EQ(52, input->Value());
	input->OnAction(MakeTouchMove({ 10, 16 }));
	EXPECT_DOUBLE_EQ(54, input->Value());
	input->OnAction(MakeTouchMove({ 10, 8 }));
	EXPECT_DOUBLE_EQ(50, input->Value());
	input->OnAction(MakeTouchMove({ 10, 7 }));
	EXPECT_DOUBLE_EQ(48, input->Value());
}

// GuiDropDown selection tests

TEST(GuiDropDown, ClickThenOpenSelectsItem) {
	GuiPopupManager host;
	GuiDropDownParams dp;
	dp.Items = { "Sine", "Square", "Saw" };
	dp.InitIndex = 0u;
	dp.RowHeight = 20u;
	dp.Size = { 120, 24 };
	dp.MinSize = { 120, 24 };
	auto dd = std::make_shared<GuiDropDown>(dp);
	dd->SetPopupManager(&host);

	EXPECT_EQ(0, dd->SelectedIndex());

	// Press + release opens the list popup.
	dd->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, { 10, 10 }));
	dd->OnAction(MakeTouch(TouchAction::TOUCH_UP, { 10, 10 }));
	ASSERT_TRUE(dd->IsOpen());
	ASSERT_TRUE(host.IsOpen());

	// Click the second row inside the popup (rows are RowHeight tall).
	auto top = host.Top();
	ASSERT_NE(nullptr, top);
	auto rowLocal = top->ParentToLocal(MakeTouch(TouchAction::TOUCH_UP, { top->Position().X + 5, top->Position().Y + 25 }));
	top->OnAction(rowLocal);

	EXPECT_EQ(1, dd->SelectedIndex());
	EXPECT_EQ("Square", dd->SelectedText());
	EXPECT_FALSE(dd->IsOpen());
}

TEST(GuiDropDown, SetSelectedIndexClamps) {
	GuiDropDownParams dp;
	dp.Items = { "A", "B", "C" };
	dp.Size = { 120, 24 };
	dp.MinSize = { 120, 24 };
	auto dd = std::make_shared<GuiDropDown>(dp);

	dd->SetSelectedIndex(99);
	EXPECT_EQ(2, dd->SelectedIndex());

	dd->SetSelectedIndex(-5);
	EXPECT_EQ(0, dd->SelectedIndex());
}

TEST(GuiNumericInput, FinalizeValidatesEntireFiniteTextThroughScrollContent) {
	GuiNumericInputParams params;
	params.Min = -1.0; params.Max = 1.0; params.InitValue = 0.25; params.Decimals = 3;
	params.Size = { 100, 40 };
	auto input = std::make_shared<GuiNumericInput>(params);
	auto scroll = std::make_shared<GuiScrollPanel>(GuiScrollPanelParams{});
	scroll->SetContent(input);
	for (const std::string invalid : { "nan", "inf", "0.5garbage", "-" }) {
		input->SetText(invalid, false);
		ASSERT_TRUE(input->RequestFocus());
		scroll->FinalizeEdits();
		EXPECT_EQ("0.250", input->Text());
		EXPECT_FALSE(input->HasFocus());
	}
	input->SetText("5", false);
	input->RequestFocus();
	scroll->FinalizeEdits();
	EXPECT_DOUBLE_EQ(1.0, input->Value());
	EXPECT_EQ("1.000", input->Text());
}

TEST(GuiNumericInput, CancelStopsDragAndHiddenInputCannotRestartIt) {
	GuiNumericInputParams params;
	params.Min = 0; params.Max = 100; params.InitValue = 50; params.Step = 1;
	params.Size = { 100, 40 };
	auto input = std::make_shared<GuiNumericInput>(params);
	input->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, { 10, 10 }));
	input->ClearPointerState();
	input->OnAction(MakeTouchMove({ 10, 30 }));
	EXPECT_DOUBLE_EQ(50, input->Value());
	input->SetVisible(false);
	input->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, { 10, 10 }));
	input->SetVisible(true);
	input->OnAction(MakeTouchMove({ 10, 30 }));
	EXPECT_DOUBLE_EQ(50, input->Value());
}

TEST(GuiTextBox, ReplacingReceiverSupersedesCachedReceiver) {
	auto oldOwner = std::make_shared<GuiRecordingActionReceiver>();
	auto newOwner = std::make_shared<GuiRecordingActionReceiver>();
	GuiTextBoxParams params;
	params.Receiver = oldOwner;
	auto input = std::make_shared<GuiTextBox>(params);
	input->SetText("first", true);
	const auto previousCount = oldOwner->ActionCount;
	input->SetReceiver(newOwner);
	input->SetText("second", true);
	EXPECT_EQ(previousCount, oldOwner->ActionCount);
	EXPECT_EQ(1, newOwner->ActionCount);
}

TEST(GuiMainPanel, RetainedPagesKeepCommandIdentityAfterTreeInitialization) {
	auto owner = std::make_shared<GuiRecordingActionReceiver>();
	GuiNumericInputParams numericParams;
	numericParams.Size = { 96, 44 };
	auto numeric = std::make_shared<GuiNumericInput>(numericParams);
	gui::GuiRadioParams radioParams;
	radioParams.Size = { 228, 40 };
	radioParams.ToggleParams.resize(3);
	auto radio = std::make_shared<gui::GuiRadio>(radioParams);
	auto click = std::make_shared<GuiToggle>(GuiToggleParams::PanelPrimary());
	gui::GuiMainPanelParams params;
	params.Size = { 800, 600 };
	params.Settings = {
		{ gui::SettingsPage::Midi, "Quantisation", radio, 101u },
		{ gui::SettingsPage::Timing, "Offset", numeric, 7002u },
		{ gui::SettingsPage::Timing, "", click, 7003u }
	};
	auto panel = std::make_shared<gui::GuiMainPanel>(params);
	panel->Init();
	panel->SetCommandOwner(owner);
	panel->Init();
	EXPECT_EQ(gui::SettingsPage::Timing, panel->Page());
	numeric->SetValue(0.5, true);
	ASSERT_TRUE(owner->LastAction);
	EXPECT_EQ(7002u, owner->LastAction->Index);
	click->SetToggleState(GuiToggleParams::TOGGLE_ON, false);
	EXPECT_EQ(7003u, owner->LastAction->Index);
	panel->SetPage(gui::SettingsPage::Midi);
	radio->SetCurrentValue(2u, false);
	EXPECT_EQ(101u, owner->LastAction->Index);
	EXPECT_EQ(2, std::get<GuiAction::GuiInt>(owner->LastAction->Data).Value);
	panel->SetPage(gui::SettingsPage::Timing);
	EXPECT_EQ(numeric, numeric->Parent()->TryGetChild(1));
	const auto previousActionCount = owner->ActionCount;
	numeric->SetValue(0.6, true);
	EXPECT_EQ(previousActionCount + 1, owner->ActionCount);
	EXPECT_EQ(7002u, owner->LastAction->Index);
	owner.reset();
	EXPECT_NO_THROW(numeric->SetValue(0.6, true));
}

TEST(GuiMainPanel, SessionResetAndReaperButtonsAreAttachedAndDispatchTheirOwnCommand) {
    gui::SceneSettingsControls controls(0u, 0.0, io::JamFile::GlobalMidiQuantState::Mixed);
    gui::GuiMainPanelParams params;
    params.Size = {1200u, 900u};
    params.Settings = controls.SettingsEntries();
    auto panel = std::make_shared<gui::GuiMainPanel>(params);
    auto owner = std::make_shared<GuiRecordingActionReceiver>();
    panel->Init();
    panel->SetCommandOwner(owner);
    panel->SetPage(gui::SettingsPage::Session);
    for (const auto command : {7214u, 7215u, 7216u}) {
        SCOPED_TRACE(command);
        const auto entry = std::find_if(params.Settings.begin(), params.Settings.end(),
            [command](const auto& value) { return value.Command == command; });
        ASSERT_NE(params.Settings.end(), entry);
        const auto button = std::dynamic_pointer_cast<GuiButton>(entry->Control);
        ASSERT_TRUE(button);
        auto ancestor = button->Parent();
        while (ancestor && ancestor != panel) ancestor = ancestor->Parent();
        ASSERT_EQ(panel, ancestor); // A detached control cannot be reached on the Session page.
        const auto before = owner->ActionCount;
        EXPECT_TRUE(button->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, {3,3})).IsEaten);
        EXPECT_TRUE(button->OnAction(MakeTouch(TouchAction::TOUCH_UP, {3,3})).IsEaten);
        ASSERT_EQ(before + 1, owner->ActionCount);
        ASSERT_TRUE(owner->LastAction);
        EXPECT_EQ(command, owner->LastAction->Index);
        if (command == 7216u)
        {
            const auto change = controls.DecodeDeviceChange(*owner->LastAction);
            ASSERT_TRUE(change);
            EXPECT_TRUE(std::holds_alternative<gui::SceneSettingsControls::ExportReaper>(*change));
            continue;
        }
        const auto decoded = controls.Decode(*owner->LastAction, 0.0);
        ASSERT_TRUE(decoded);
        const auto* reset = std::get_if<gui::SceneSettingsControls::ResetAll>(&*decoded);
        ASSERT_NE(nullptr, reset);
        EXPECT_EQ(command == 7214u ? engine::SessionResetMode::PreserveStationVsts
            : engine::SessionResetMode::RemoveStationVsts, reset->Mode);
    }
}

TEST(GuiMainPanel, SwitchAndCollapseFinalizeEditsAndOnlyCloseOwnedPopup) {
	GuiNumericInputParams numericParams;
	numericParams.Min = -1; numericParams.Max = 1; numericParams.InitValue = 0;
	numericParams.Size = { 96, 44 };
	auto numeric = std::make_shared<GuiNumericInput>(numericParams);
	GuiPopupManager popups;
	int hideCalls = 0;
	gui::GuiMainPanelParams params;
	params.Size = { 800, 600 }; params.PopupManager = &popups;
	params.BeforeHide = [&hideCalls](const auto&) { ++hideCalls; };
	params.Settings = { { gui::SettingsPage::Timing, "Offset", numeric, 7002u } };
	auto panel = std::make_shared<gui::GuiMainPanel>(params);
	panel->Init();
	auto unrelated = std::make_shared<base::GuiElement>(base::GuiElementParams{});
	auto owned = std::make_shared<base::GuiElement>(base::GuiElementParams{});
	popups.Open(unrelated);
	popups.Open(owned, numeric);
	numeric->SetText("9", false); numeric->RequestFocus();
	panel->SetPage(gui::SettingsPage::Midi);
	EXPECT_DOUBLE_EQ(1, numeric->Value());
	EXPECT_FALSE(numeric->HasFocus());
	EXPECT_EQ(unrelated, popups.Top());
	EXPECT_EQ(1, hideCalls);
	panel->SetExpanded(false);
	EXPECT_EQ(2, hideCalls);
	EXPECT_EQ(unrelated, popups.Top());
	auto handle = panel->TryGetChild(1);
	ASSERT_TRUE(handle);
	const auto handlePoint = handle->Position() + utils::Position2d{ 1, 1 };
	EXPECT_TRUE(panel->RouteHitTest(handlePoint));
	EXPECT_TRUE(panel->RouteHitTest({ 25, 100 })); // Sliding body still blocks the scene.
	for (int frame = 0; frame < 5; ++frame) panel->AdvanceAnimation(0.05f);
	EXPECT_TRUE(panel->RouteHitTest(handlePoint));
	EXPECT_FALSE(panel->RouteHitTest({ 25, 100 }));
}

TEST(GuiMainPanel, ControlsRecoverTheirWidthsAfterTinyAndZeroViewport) {
	GuiNumericInputParams numericParams;
	numericParams.Size = { 96, 44 };
	auto numeric = std::make_shared<GuiNumericInput>(numericParams);
	gui::GuiMainPanelParams params;
	params.Size = { 800, 600 };
	params.Settings = { { gui::SettingsPage::Timing, "Offset", numeric, 7002u } };
	auto panel = std::make_shared<gui::GuiMainPanel>(params);
	panel->Init();
	const auto label = numeric->Parent()->TryGetChild(0);
	const auto page = numeric->Parent();
	const auto leftMargin = label->GlobalPosition().X - page->GlobalPosition().X;
	const auto rightMargin = static_cast<int>(page->GetSize().Width - label->GetSize().Width) - leftMargin;
	EXPECT_EQ(leftMargin, rightMargin);
	const auto originalWidth = numeric->GetSize().Width;
	// Layout must retain the natural control width while shrinking its presentation.
	panel->SetViewportSize({ 40, 40 });
	EXPECT_LT(numeric->GetSize().Width, originalWidth);
	panel->SetViewportSize({ 0, 0 });
	EXPECT_FALSE(panel->RouteHitTest({ 0, 0 }));
	panel->SetViewportSize({ 800, 600 });
	EXPECT_EQ(originalWidth, numeric->GetSize().Width);
}

TEST(GuiMainPanel, MidiDeviceStackFillsPageAfterReplacementAndResize) {
	gui::GuiMainPanelParams params;
	params.Size = { 1200u, 900u };
	auto panel = std::make_shared<gui::GuiMainPanel>(params);
	panel->Init();
	panel->SetPage(gui::SettingsPage::Midi);
	const auto replaceDevices = [&]() {
		gui::GuiStackPanelParams stackParams;
		stackParams.Size = { 300u, GuiToggleParams::DefaultHeight };
		auto devices = std::make_shared<gui::GuiStackPanel>(stackParams);
		auto toggleParams = GuiToggleParams::PanelPrimary();
		toggleParams.Size.Width = 300u;
		toggleParams.HorizSizing = base::LayoutSizing::Fill;
		auto toggle = std::make_shared<GuiToggle>(toggleParams);
		devices->AddChild(toggle);
		auto refresh = std::make_shared<GuiButton>(GuiButtonParams::PanelButton(240u));
		panel->ReplacePageSettings(gui::SettingsPage::Midi, {
			{ gui::SettingsPage::Midi, "MIDI inputs", devices, 0u },
			{ gui::SettingsPage::Midi, "", refresh, 7206u } });
		EXPECT_EQ(refresh->GetSize().Width, toggle->GetSize().Width);
		EXPECT_EQ(refresh->GlobalPosition().X, toggle->GlobalPosition().X);
		EXPECT_GT(toggle->GetSize().Width, 300u);
		return toggle;
	};
	auto toggle = replaceDevices();
	const auto width = toggle->GetSize().Width;
	panel->SetViewportSize({ 40u, 40u });
	panel->SetViewportSize({ 1200u, 900u });
	EXPECT_EQ(width, toggle->GetSize().Width);
	toggle = replaceDevices();
	EXPECT_EQ(width, toggle->GetSize().Width);
}

TEST(GuiMainPanel, AudioParametersShareInlineRowsAndRetainCommandsAfterReplacement) {
	gui::SceneSettingsControls controls(0u, 0.0, io::JamFile::GlobalMidiQuantState::Mixed);
	gui::GuiPopupManager popups;
	auto owner = std::make_shared<GuiRecordingActionReceiver>();
	io::UserConfig::AudioSettings draft;
	draft.Name = "Test ASIO";
	draft.SampleRate = 44100u;
	draft.NumChannelsIn = 2u;
	draft.NumChannelsOut = 2u;
	controls.SetAudioDraft(draft);
	audio::AsioInventory inventory;
	const auto pages = controls.BuildDevicePages(inventory, draft, {}, {}, {}, popups, owner);
	ASSERT_FALSE(pages.Audio.empty());
	EXPECT_EQ(controls.AudioApplyButton(), pages.Audio.front().Control);
	EXPECT_FALSE(controls.AudioApplyButton()->IsEnabled());
	EXPECT_EQ("Apply", controls.AudioApplyButton()->Text());
	gui::GuiMainPanelParams params;
	params.Size = { 1200u, 900u };
	params.Settings = pages.Audio;
	auto panel = std::make_shared<gui::GuiMainPanel>(params);
	panel->Init();
	panel->SetCommandOwner(owner);
	panel->SetPage(gui::SettingsPage::Audio);
	const auto checkRows = [&]() {
		const auto device = controls.AudioDevice();
		for (const auto& entry : pages.Audio)
		{
			if (!entry.InlineLabel) continue;
			const auto row = entry.Control->Parent();
			ASSERT_TRUE(row);
			EXPECT_EQ(device->Parent(), row->Parent());
			EXPECT_EQ(device->GetSize().Width, row->GetSize().Width);
			EXPECT_EQ(gui::GuiStyle::ControlHeight, row->GetSize().Height);
			EXPECT_NEAR(row->GetSize().Width * 0.65, entry.Control->GetSize().Width, 5.0);
			EXPECT_EQ(row->TryGetChild(0)->GlobalPosition().Y, entry.Control->GlobalPosition().Y);
		}
	};
	checkRows();
	panel->SetViewportSize({ 40u, 40u });
	panel->SetViewportSize({ 1200u, 900u });
	checkRows();
	panel->ReplacePageSettings(gui::SettingsPage::Audio, pages.Audio);
	checkRows();
	const auto page = controls.AudioDevice()->Parent();
	controls.SetDeviceStatus("");
	const auto collapsedHeight = page->GetSize().Height;
	controls.SetDeviceStatus("Audio device could not be opened; choose another device or format");
	EXPECT_EQ(collapsedHeight + 66u, page->GetSize().Height);
	controls.SetDeviceStatus("");
	EXPECT_EQ(collapsedHeight, page->GetSize().Height);
	// Invalid numeric input also restores space immediately, before publication.
	controls.AudioInput(3)->RequestFocus();
	controls.AudioInput(3)->SetText("invalid", false);
	controls.AudioInput(3)->FinalizeEdits();
	EXPECT_EQ(collapsedHeight + 66u, page->GetSize().Height);
	controls.AudioInput(0)->SetValue(1.0, true);
	ASSERT_TRUE(owner->LastAction);
	EXPECT_EQ(7201u, owner->LastAction->Index);
	const auto decoded = controls.DecodeDeviceChange(*owner->LastAction);
	ASSERT_TRUE(decoded);
	EXPECT_TRUE(std::holds_alternative<gui::SceneSettingsControls::AudioValueChange>(*decoded));

	const auto inputLatency = std::ranges::find(pages.Audio, "Input latency (samples)", &gui::GuiSettingEntry::Label);
	ASSERT_NE(pages.Audio.end(), inputLatency);
	const auto mode = std::dynamic_pointer_cast<gui::GuiDropDown>(inputLatency->Control->TryGetChild(0u));
	const auto samples = std::dynamic_pointer_cast<gui::GuiNumericInput>(inputLatency->Control->TryGetChild(1u));
	ASSERT_TRUE(mode);
	ASSERT_TRUE(samples);
	const auto edit = [&]() {
		const auto change = controls.DecodeDeviceChange(*owner->LastAction);
		return change ? controls.EditDeviceDraft(*change, inventory, {}, true, 44100u)
			: gui::SceneSettingsControls::DraftChange::None;
	};
	using DraftChange = gui::SceneSettingsControls::DraftChange;
	mode->SetSelectedIndex(1, true);
	EXPECT_EQ(DraftChange::Latency, edit());
	EXPECT_FALSE(controls.AudioDraftComplete());
	EXPECT_TRUE(samples->Text().empty());

	owner->LastAction.reset();
	samples->RequestFocus();
	samples->OnAction(MakeKey('Z'));
	samples->OnAction(MakeKey(0xBE));
	EXPECT_TRUE(samples->Text().empty());
	EXPECT_FALSE(owner->LastAction);
	samples->SetText("2147483648", true);
	samples->FinalizeEdits();
	ASSERT_TRUE(owner->LastAction);
	EXPECT_EQ(DraftChange::None, edit());
	EXPECT_FALSE(controls.AudioDraft().ManualInputLatency);

	samples->RequestFocus();
	samples->SetText("0");
	samples->FinalizeEdits();
	EXPECT_EQ(DraftChange::Latency, edit());
	EXPECT_TRUE(controls.AudioDraftComplete());
	EXPECT_EQ(0, controls.AudioDraft().ManualInputLatency);
	EXPECT_FALSE(controls.AudioDraft().ManualOutputLatency);
	controls.RefreshAudioApply(false);
	EXPECT_TRUE(controls.AudioApplyButton()->IsEnabled());
	EXPECT_EQ("Apply changes", controls.AudioApplyButton()->Text());
	controls.RefreshAudioApply(true);
	EXPECT_FALSE(controls.AudioApplyButton()->IsEnabled());
	EXPECT_EQ("Applying...", controls.AudioApplyButton()->Text());
	controls.RefreshAudioApply(false);
	EXPECT_TRUE(controls.AudioApplyButton()->IsEnabled());
	EXPECT_EQ("Apply changes", controls.AudioApplyButton()->Text());

	mode->SetSelectedIndex(0, true);
	EXPECT_EQ(DraftChange::Latency, edit());
	controls.RefreshAudioApply(false);
	EXPECT_FALSE(controls.AudioApplyButton()->IsEnabled());
	EXPECT_EQ("Apply", controls.AudioApplyButton()->Text());
	audio::AudioStreamParams active{};
	active.SampleRate = 44100u;
	active.LatencyReport.InputSamples = 321u;
	controls.SetActiveAudio(active);
	mode->SetSelectedIndex(1, true);
	EXPECT_EQ(DraftChange::Latency, edit());
	EXPECT_EQ(321, controls.AudioDraft().ManualInputLatency);
	EXPECT_DOUBLE_EQ(321, samples->Value());
}

TEST(GuiFocusManager, MovingOrClearingFocusFinalizesNumericEdits) {
	GuiNumericInputParams params;
	params.Min = 0; params.Max = 16; params.InitValue = 3; params.Decimals = 0;
	auto input = std::make_shared<GuiNumericInput>(params);
	auto other = std::make_shared<GuiNumericInput>(params);
	GuiFocusManager focus;
	focus.RequestFocus(input);
	input->SetText("50", false);
	focus.RequestFocus(other);
	EXPECT_DOUBLE_EQ(16, input->Value());
	EXPECT_EQ("16", input->Text());
	other->SetText("junk", false);
	focus.ClearFocus();
	EXPECT_EQ("3", other->Text());
	EXPECT_EQ(nullptr, focus.CurrentFocus());
}

TEST(GuiNumericInput, OwnerValueSynchronizationPreservesPendingEditUntilFinalization) {
	GuiNumericInputParams params;
	params.Min = -1; params.Max = 1; params.InitValue = 0; params.Decimals = 3;
	auto input = std::make_shared<GuiNumericInput>(params);
	input->RequestFocus();
	input->SetText("-0.", false);
	input->SynchronizeValueFromOwner(0.25);
	EXPECT_EQ("-0.", input->Text());
	EXPECT_DOUBLE_EQ(0.25, input->Value());
	input->SetText("-", false);
	input->FinalizeEdits();
	EXPECT_EQ("0.250", input->Text());
	input->SynchronizeValueFromOwner(0.5);
	EXPECT_EQ("0.500", input->Text());
}

TEST(GuiMainPanel, HandlesAndTabsUseStableInternalCommands) {
	gui::GuiMainPanelParams params;
	params.Size = { 800, 600 };
	auto panel = std::make_shared<gui::GuiMainPanel>(params);
	panel->Init();
	auto frame = panel->TryGetChild(0);
	auto tabs = std::dynamic_pointer_cast<GuiScrollPanel>(frame->TryGetChild(2));
	ASSERT_NE(nullptr, tabs);
	auto radio = std::dynamic_pointer_cast<gui::GuiRadio>(tabs->Content());
	ASSERT_NE(nullptr, radio);
	radio->SetCurrentValue(static_cast<unsigned int>(gui::SettingsPage::Midi), false);
	EXPECT_EQ(gui::SettingsPage::Midi, panel->Page());
	auto handle = std::dynamic_pointer_cast<GuiToggle>(panel->TryGetChild(1));
	ASSERT_NE(nullptr, handle);
	handle->SetToggleState(GuiToggleParams::TOGGLE_OFF, false);
	EXPECT_FALSE(panel->IsExpanded());
	handle->SetToggleState(GuiToggleParams::TOGGLE_ON, false);
	EXPECT_TRUE(panel->IsExpanded());
	EXPECT_EQ(gui::SettingsPage::Midi, panel->Page());
}

TEST(GuiMainPanel, MotionReversalStartsAtCurrentValueAndIdleDoesNoWork) {
	gui::GuiMainPanelParams params;
	params.Size = { 800, 600 };
	auto panel = std::make_shared<gui::GuiMainPanel>(params);
	panel->Init();
	EXPECT_FALSE(panel->AdvanceAnimation(0.016f));
	panel->SetExpanded(false);
	EXPECT_FLOAT_EQ(1.0f, panel->TransitionValue());
	EXPECT_TRUE(panel->AdvanceAnimation(0.05f));
	const auto value = panel->TransitionValue();
	const auto position = panel->TryGetChild(0)->Position();
	const auto opacity = panel->PresentedOpacity();
	EXPECT_GT(value, 0.0f); EXPECT_LT(value, 1.0f);
	EXPECT_GT(opacity, 0.0f); EXPECT_LT(opacity, 1.0f);
	panel->SetExpanded(true);
	EXPECT_FLOAT_EQ(value, panel->TransitionValue());
	EXPECT_EQ(position.X, panel->TryGetChild(0)->Position().X);
	EXPECT_FLOAT_EQ(opacity, panel->PresentedOpacity());
	EXPECT_TRUE(panel->AdvanceAnimation(0.05f));
	EXPECT_FLOAT_EQ(1.0f, panel->TransitionValue());
	EXPECT_FALSE(panel->AdvanceAnimation(0.05f));
}

TEST(GuiMainPanel, MotionClampsResumeIntervalAndResizePreservesProgress) {
	gui::GuiMainPanelParams params;
	params.Size = { 800, 600 }; params.SelectionOnly = true;
	auto panel = std::make_shared<gui::GuiMainPanel>(params);
	panel->Init(); panel->SetExpanded(false);
	panel->AdvanceAnimation(100.0f);
	const auto value = panel->TransitionValue();
	EXPECT_NEAR(1.0f - 0.05f / gui::GuiStyle::PanelTransitionSeconds, value, 0.0001f);
	const auto oldY = panel->TryGetChild(0)->Position().Y;
	panel->SetViewportSize({ 800, 900 });
	EXPECT_FLOAT_EQ(value, panel->TransitionValue());
	EXPECT_EQ(oldY + 300, panel->TryGetChild(0)->Position().Y);
	EXPECT_TRUE(panel->RouteHitTest({ 25, 890 }));
	panel->SetViewportSize({ 10, 10 });
	EXPECT_FLOAT_EQ(value, panel->TransitionValue());
	const auto handle = panel->TryGetChild(1);
	EXPECT_GE(handle->Position().Y, 0);
	EXPECT_LE(handle->Position().Y + static_cast<int>(handle->GetSize().Height), 10);
	panel->SetViewportSize({ 0, 0 });
	EXPECT_FALSE(panel->RouteHitTest({ 0, 0 }));
	EXPECT_FALSE(panel->RouteHitTest({ -1, -1 }));
}

TEST(GuiMainPanel, ClosingImmediatelyGatesControlsWhileRetainingBodyBlocker) {
	GuiNumericInputParams numericParams;
	numericParams.Size = { 96, 44 }; numericParams.Min = -1; numericParams.Max = 1;
	auto input = std::make_shared<GuiNumericInput>(numericParams);
	gui::GuiMainPanelParams params;
	params.Size = { 800, 600 };
	params.Settings = { { gui::SettingsPage::Timing, "Offset", input, 7002u } };
	auto panel = std::make_shared<gui::GuiMainPanel>(params);
	panel->Init();
	const auto position = input->GlobalPosition() + utils::Position2d{ 10, 10 };
	ASSERT_EQ(input, panel->FindTopmostDescendant(position));
	panel->SetExpanded(false);
	EXPECT_TRUE(panel->RouteHitTest(position));
	EXPECT_NE(input, panel->FindTopmostDescendant(position));
	EXPECT_TRUE(panel->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, position)).IsEaten);
	panel->OnAction(MakeTouchMove(position + utils::Position2d{ 0, 10 }));
	EXPECT_DOUBLE_EQ(0, input->Value());
}

TEST(GuiOpacity, NestedScopesMultiplyAndRestoreOnEarlyExit) {
	base::DrawContext context({ 100, 100 }, base::DrawContext::SCREEN);
	EXPECT_FLOAT_EQ(1.0f, context.Opacity());
	{
		auto parent = context.WithOpacity(0.5f);
		EXPECT_FLOAT_EQ(0.5f, context.Opacity());
		{
			auto child = context.WithOpacity(0.4f);
			EXPECT_FLOAT_EQ(0.2f, context.Opacity());
		}
		EXPECT_FLOAT_EQ(0.5f, context.Opacity());
		try {
			auto child = context.WithOpacity(0.25f);
			throw 1;
		} catch (int) {}
		EXPECT_FLOAT_EQ(0.5f, context.Opacity());
	}
	EXPECT_FLOAT_EQ(1.0f, context.Opacity());
	{
		auto clamped = context.WithOpacity(100.0f);
		EXPECT_FLOAT_EQ(1.0f, context.Opacity());
	}
	{
		auto clamped = context.WithOpacity(-1.0f);
		EXPECT_FLOAT_EQ(0.0f, context.Opacity());
	}
	EXPECT_FLOAT_EQ(1.0f, context.Opacity());
}

TEST(GuiOpacity, GlUniformAlwaysHasEffectiveValueIncludingOrdinaryDraws) {
	graphics::GlDrawContext context({ 100, 100 }, base::DrawContext::SCREEN);
	ASSERT_TRUE(context.GetUniform("Opacity"));
	EXPECT_FLOAT_EQ(1.0f, std::any_cast<float>(*context.GetUniform("Opacity")));
	{
		auto scope = context.WithOpacity(0.25f);
		EXPECT_FLOAT_EQ(0.25f, std::any_cast<float>(*context.GetUniform("Opacity")));
	}
	EXPECT_FLOAT_EQ(1.0f, std::any_cast<float>(*context.GetUniform("Opacity")));
}

TEST(GuiTextGeometry, FontMetricsPlaceBaselineAndDescendersInsideStableFrame) {
	const graphics::Font::VerticalMetrics metrics{ 13.0f, -4.0f, 2.0f };
	EXPECT_FLOAT_EQ(17.0f, metrics.Height());
	EXPECT_FLOAT_EQ(19.0f, metrics.LineStep());
	const auto centered = gui::GuiLabel::ResolveLineFrame(24.0f, metrics, gui::GuiTextVerticalAlign::Center);
	EXPECT_FLOAT_EQ(7.5f, centered.BaselineY);
	EXPECT_FLOAT_EQ(3.5f, centered.Bottom);
	EXPECT_FLOAT_EQ(20.5f, centered.Top);
	EXPECT_FLOAT_EQ(12.0f, (centered.Bottom + centered.Top) * 0.5f);
	const auto top = gui::GuiLabel::ResolveLineFrame(24.0f, metrics, gui::GuiTextVerticalAlign::Top);
	EXPECT_FLOAT_EQ(24.0f, top.Top);
	EXPECT_FLOAT_EQ(7.0f, top.Bottom);
	const auto bottom = gui::GuiLabel::ResolveLineFrame(24.0f, metrics, gui::GuiTextVerticalAlign::Bottom);
	EXPECT_FLOAT_EQ(0.0f, bottom.Bottom);
	EXPECT_FLOAT_EQ(17.0f, bottom.Top);
	const auto baseline = gui::GuiLabel::ResolveLineFrame(24.0f, metrics, gui::GuiTextVerticalAlign::Baseline);
	EXPECT_FLOAT_EQ(0.0f, baseline.BaselineY);
	EXPECT_FLOAT_EQ(-4.0f, baseline.Bottom);
}

TEST(GuiTextGeometry, CompactRowsReserveAvailableFontHeightAndZeroFramesStayEmpty) {
	const auto row = gui::GuiLabelParams::ResolveTextFrame(100u, 22u, 10u, 10u, true);
	EXPECT_EQ(3u, row.PaddingY);
	EXPECT_EQ(16u, row.TextHeight);
	EXPECT_EQ(3, row.OffsetY);
	const auto odd = gui::GuiLabelParams::ResolveTextFrame(101u, 37u, 8u, 8u, true);
	EXPECT_EQ(21u, odd.TextHeight);
	EXPECT_EQ(8, odd.OffsetY);
	const auto empty = gui::GuiLabelParams::ResolveTextFrame(0u, 0u, 10u, 10u, true);
	EXPECT_EQ(0u, empty.ContentWidth);
	EXPECT_EQ(0u, empty.TextHeight);
	EXPECT_EQ(0, empty.OffsetY);
	const auto tiny = gui::GuiLabelParams::ResolveTextFrame(3u, 1u, 10u, 10u, true);
	EXPECT_EQ(1u, tiny.PaddingX);
	EXPECT_EQ(1u, tiny.ContentWidth);
	EXPECT_EQ(1u, tiny.TextHeight);
	EXPECT_EQ(0u, tiny.PaddingY);
}

TEST(GuiTextGeometry, CaretAndSelectionBandsUseFontLineAndClampedLabelFrame) {
	const utils::Rect2d frame{ 8, 8, 108, 28 };
	const auto line = gui::GuiLabel::ResolveLineFrame(20.0f, { 13.0f, -4.0f, 0.0f }, gui::GuiTextVerticalAlign::Center);
	const auto caret = GuiTextBox::ResolveTextBand(frame, line, 12.0f, 14.0f);
	EXPECT_EQ(20, caret.Left); EXPECT_EQ(22, caret.Right);
	EXPECT_EQ(9, caret.Bottom); EXPECT_EQ(27, caret.Top);
	const auto selection = GuiTextBox::ResolveTextBand(frame, line, 5.0f, 20.0f);
	EXPECT_EQ(caret.Bottom, selection.Bottom);
	EXPECT_EQ(caret.Top, selection.Top);
	const auto clipped = GuiTextBox::ResolveTextBand(frame, line, -500.0f, 500.0f);
	EXPECT_EQ(frame.Left, clipped.Left); EXPECT_EQ(frame.Right, clipped.Right);
	const auto tall = gui::GuiLabel::ResolveLineFrame(1.0f, { 13.0f, -4.0f, 0.0f }, gui::GuiTextVerticalAlign::Center);
	const auto tiny = GuiTextBox::ResolveTextBand({ 1, 0, 2, 1 }, tall, 0.0f, 2.0f);
	EXPECT_EQ(1, tiny.Left); EXPECT_EQ(2, tiny.Right);
	EXPECT_EQ(0, tiny.Bottom); EXPECT_EQ(1, tiny.Top);
	EXPECT_TRUE(GuiTextBox::ResolveTextBand({}, line, 0.0f, 2.0f).IsEmpty());
	EXPECT_TRUE(GuiTextBox::ResolveTextBand(frame, line, std::numeric_limits<float>::infinity(), 2.0f).IsEmpty());
}

TEST(GuiTextGeometry, LabelDefaultsAndExplicitWrapWidth) {
	EXPECT_EQ(gui::GuiTextVerticalAlign::Baseline, gui::GuiLabelParams{}.VerticalAlign);
	EXPECT_EQ(0u, gui::GuiLabelParams{}.Size.Width);
	EXPECT_EQ(gui::GuiLabelParams::DefaultHeight, gui::GuiLabelParams{}.Size.Height);
	EXPECT_EQ(0, gui::GuiLabelParams::PanelHeader("dynamic", 0).WrapWidth);
	EXPECT_EQ(120, gui::GuiLabelParams::PanelHeader("wrapped", 120, 44u).WrapWidth);
}

TEST(GuiTextGeometry, ExplicitWidthWrapsWordsAndRespectsAvailableLines) {
	const auto measure = [](const std::string& text) { return static_cast<float>(text.size()); };
	EXPECT_EQ((std::vector<std::string>{ "alpha", "beta", "gamma" }),
		gui::GuiLabel::WrapText("alpha beta gamma", 6.0f, 3u, measure));
	EXPECT_EQ((std::vector<std::string>{ "abcde", "fghij" }),
		gui::GuiLabel::WrapText("abcdefghij", 5.0f, 2u, measure));
	EXPECT_EQ((std::vector<std::string>{ "alpha", "be..." }),
		gui::GuiLabel::WrapText("alpha beta gamma", 5.0f, 2u, measure));
	EXPECT_EQ((std::vector<std::string>{ "alpha beta" }),
		gui::GuiLabel::WrapText("alpha beta", 0.0f, 2u, measure));
	EXPECT_EQ((std::vector<std::string>{ "alpha", "", "beta", "gamma" }),
		gui::GuiLabel::WrapText("alpha\n\nbeta gamma", 6.0f, 4u, measure));
}

TEST(GuiTextGeometry, LegacyWidthTableFontHasExplicitFallbackLineMetrics) {
	graphics::Font font({ 1, 1, 1, 19.0f, 0, 0, graphics::FontOptions::FONT_LARGE },
		std::vector<float>(graphics::Font::MaxChars, 8.0f), {});
	EXPECT_FLOAT_EQ(19.0f, font.Metrics().Ascent);
	EXPECT_FLOAT_EQ(0.0f, font.Metrics().Descent);
	EXPECT_FLOAT_EQ(19.0f, font.Metrics().Height());
}

class GuiSettingsOwnerScene final : public engine::Scene
{
public:
	GuiSettingsOwnerScene() : Scene(engine::SceneParams({ "" }, {}, { 800u, 600u }), io::UserConfig{}) {}
	std::shared_ptr<gui::GuiMainPanel> Settings() const { return _workspace->MainPanel(); }
	std::shared_ptr<gui::GuiMainPanel> Selection() const { return _workspace->SelectionPanel(); }
	std::shared_ptr<gui::GuiMidiChannelOverride> Channel() const { return _workspace->Settings().Channel(); }
	std::shared_ptr<gui::GuiSlider> Phase() const { return _workspace->Settings().Offset(); }
	std::shared_ptr<gui::GuiToggle> Click() const { return _workspace->Settings().Metronome(); }
	std::shared_ptr<gui::GuiRadio> Quantisation() const { return _workspace->Settings().GlobalQuantisation(); }
	std::shared_ptr<gui::GuiRadio> Depth() const { return _workspace->Settings().Mode(); }
	std::shared_ptr<gui::GuiRadio> Subdivision() const { return _workspace->Settings().Subdivision(); }
	using engine::Scene::OnAction;
	actions::ActionResult OnAction(GuiAction action) override
	{
		if (action.ElementType == GuiAction::ACTIONELEMENT_SLIDER && action.Index == 7002u) ++PhaseActions;
		return engine::Scene::OnAction(action);
	}
	unsigned int PhaseActions = 0u;
	void RestorePhase(double value) { _SetTransportOffsetLoopFrac(value); }
	void SetFrozenTapClock()
	{
		auto clock = std::make_shared<utils::Timer>();
		_quantisation.SetClock(clock);
		_quantisation.Set(_CurrentSampleRate() / 2u, utils::Timer::QUANTISE_MULTIPLE);
		clock->SetSeedSourceLength(_CurrentSampleRate() * 2ul);
	}
	bool TapAt(Time time) { return _HandleTapTempo(time); }
	unsigned int ForcedChannel() const { return _inputSubsystem->ForcedChannelOverride(); }
	double PhaseFraction() const { return _transportOffsetLoopFrac; }
	void NinjamSession(bool connected) { _SetNinjamMetronomeSession(connected); }
	std::shared_ptr<gui::GuiSlider> ClickLevel() const { return _workspace->Settings().MetronomeLevel(); }
	float ClickGain() const { return _audioEngine->MetronomeLevel(); }
	bool ClickEnabled() const { return _audioEngine->NinjamMetronomeEnabled(); }
	io::JamFile::GlobalMidiQuantState QuantisationState() const { return _globalMidiQuantState; }
	unsigned int SelectionDepth() const { return static_cast<unsigned int>(_workspace->PresentationMode()); }
	std::shared_ptr<engine::Station> AddStation()
	{
		engine::StationParams params; params.Name = "Settings owner station"; params.Size = { 100, 100 };
		audio::MergeMixBehaviourParams merge;
		auto station = std::make_shared<engine::Station>(params, engine::Station::GetMixerParams(params.Size, merge));
		_AddStation(station); return station;
	}
};

class GuiSceneSettingsTests : public ::testing::Test
{
protected:
	void SetUp() override
	{
		Scene = std::make_shared<GuiSettingsOwnerScene>(); Scene->InitReceivers();
		Station = Scene->AddStation(); ASSERT_TRUE(Station);
		// Production receivers must survive subsequent Init/tree renumbering.
		Scene->Settings()->AddChild(std::make_shared<base::GuiElement>(base::GuiElementParams{}));
		Scene->Selection()->Init();
	}
	void TearDown() override { Scene->Shutdown(); }
	std::shared_ptr<GuiSettingsOwnerScene> Scene;
	std::shared_ptr<engine::Station> Station;
};

class GuiTapCompletedTake final : public engine::LoopTake
{
public:
	GuiTapCompletedTake(engine::LoopTakeParams params) :
		LoopTake(params, LoopTake::GetMixerParams(params.Size, audio::MergeMixBehaviourParams{}))
	{
		_midiVisualLoopLength.store(96000ul, std::memory_order_release);
		_state.store(STATE_PLAYING, std::memory_order_release);
	}
};

TEST_F(GuiSceneSettingsTests, FrozenTapSelectsSubdivisionRadio)
{
	for (const auto id : { "tap-one", "tap-two" })
	{
		engine::LoopTakeParams params; params.Id = id; params.Size = { 100, 100 };
		Station->AddTake(std::make_shared<GuiTapCompletedTake>(params));
	}
	Scene->SetFrozenTapClock();
	const auto initialSubdivision = Scene->Subdivision()->CurrentValue();
	EXPECT_FALSE(Scene->TapAt(Time{}));
	EXPECT_EQ(initialSubdivision, Scene->Subdivision()->CurrentValue());
	EXPECT_TRUE(Scene->TapAt(Time{} + std::chrono::microseconds(166667)));
	const auto expected = midi::MidiQuantisationFraction::Third;
	EXPECT_EQ(midi::MidiQuantisation::FractionDisplayIndex(expected), Scene->Subdivision()->CurrentValue());
	for (const auto& take : Station->GetLoopTakes())
		EXPECT_EQ(expected, take->MidiQuantisation().Fraction);
	EXPECT_FALSE(Scene->TapAt(Time{} + std::chrono::seconds(3)));
	EXPECT_EQ(midi::MidiQuantisation::FractionDisplayIndex(expected), Scene->Subdivision()->CurrentValue());
	for (const auto& take : Station->GetLoopTakes())
		EXPECT_EQ(expected, take->MidiQuantisation().Fraction);
	EXPECT_TRUE(Scene->TapAt(Time{} + std::chrono::milliseconds(3500)));
	EXPECT_EQ(midi::MidiQuantisation::FractionDisplayIndex(midi::MidiQuantisationFraction::Whole),
		Scene->Subdivision()->CurrentValue());
}

TEST_F(GuiSceneSettingsTests, ChannelLimitsAndShortcutFeedbackReachRouterAfterTreeChanges)
{
	Station->SetAllowedMidiChannels({ 2, 5, 11 });
	Scene->Settings()->SetPage(gui::SettingsPage::Midi);
	const auto expectChannel = [&](unsigned int expected) {
		EXPECT_EQ(expected, Scene->ForcedChannel());
		EXPECT_EQ(expected, Scene->Channel()->Channel());
		for (unsigned int index = 0u; index < 16u; ++index)
		{
			auto toggle = std::dynamic_pointer_cast<GuiToggle>(Scene->Channel()->TryGetChild(static_cast<unsigned char>(index)));
			ASSERT_TRUE(toggle);
			EXPECT_EQ(expected == index + 1u ? GuiToggleParams::TOGGLE_ON : GuiToggleParams::TOGGLE_OFF,
				toggle->GetToggleState());
		}
	};
	for (unsigned int channel = 1u; channel <= 16u; ++channel) {
		auto toggle = std::dynamic_pointer_cast<GuiToggle>(Scene->Channel()->TryGetChild(static_cast<unsigned char>(channel - 1u)));
		toggle->SetToggleState(GuiToggleParams::TOGGLE_ON, false);
		expectChannel(channel);
	}
	// Active click clears the override; it does not select another channel.
	auto active = std::dynamic_pointer_cast<GuiToggle>(Scene->Channel()->TryGetChild(15));
	active->SetToggleState(GuiToggleParams::TOGGLE_OFF, false);
	expectChannel(0u);
	Scene->Settings()->SetPage(gui::SettingsPage::Timing);
	Scene->Settings()->SetExpanded(false);
	KeyAction key; key.KeyChar = 0x21u; key.KeyActionType = KeyAction::KEY_DOWN;
	EXPECT_TRUE(Scene->OnAction(key).IsEaten);
	expectChannel(1u);
	Scene->OnAction(key); expectChannel(1u); // Key repeat remains suppressed while held.
	key.KeyChar = 0x22u; Scene->OnAction(key); expectChannel(0u); // Both keys reset.
	key.KeyActionType = KeyAction::KEY_UP; Scene->OnAction(key);
	key.KeyChar = 0x21u; Scene->OnAction(key);
	Scene->Settings()->SetExpanded(true);
	Scene->Settings()->SetPage(gui::SettingsPage::Midi);
	for (unsigned int channel = 1u; channel <= 18u; ++channel)
	{
		key.KeyActionType = KeyAction::KEY_DOWN; Scene->OnAction(key);
		expectChannel(std::min(channel, 16u));
		key.KeyActionType = KeyAction::KEY_UP; Scene->OnAction(key);
	}
	key.KeyChar = 0x22u;
	for (int channel = 15; channel >= -1; --channel)
	{
		key.KeyActionType = KeyAction::KEY_DOWN; Scene->OnAction(key);
		expectChannel(static_cast<unsigned int>(std::max(channel, 0)));
		key.KeyActionType = KeyAction::KEY_UP; Scene->OnAction(key);
	}
	key.KeyChar = 0x21u; key.KeyActionType = KeyAction::KEY_DOWN; Scene->OnAction(key);
	expectChannel(1u);
	key.KeyActionType = KeyAction::KEY_UP; EXPECT_TRUE(Scene->OnAction(key).IsEaten);
	key.KeyChar = 0x22u; key.KeyActionType = KeyAction::KEY_DOWN; EXPECT_TRUE(Scene->OnAction(key).IsEaten);
	expectChannel(0u);
	key.KeyActionType = KeyAction::KEY_UP; Scene->OnAction(key);
	EXPECT_EQ((std::vector<int>{ 2, 5, 11 }), Station->AllowedMidiChannels());
}

TEST(GuiMidiChannelOverride, PresentationRefreshDoesNotDispatchActions)
{
	gui::SceneSettingsControls controls(0u, 0.0, io::JamFile::GlobalMidiQuantState::Mixed);
	const auto receiver = std::make_shared<GuiRecordingActionReceiver>();
	controls.Channel()->SetReceiver(receiver);
	controls.Channel()->Init();
	for (const auto channel : { 1u, 16u, 0u, 0u })
	{
		controls.RefreshChannelPresentation(static_cast<std::uint8_t>(channel));
		EXPECT_EQ(channel, controls.Channel()->Channel());
	}
	EXPECT_EQ(0, receiver->ActionCount);
}

TEST_F(GuiSceneSettingsTests, PhaseOffsetUsesLoopFractionsAndPropagatesToStation)
{
	for (const auto value : { -2.0, -1.0, -0.005, 0.0, 0.005, 0.5, 1.0, 2.0 }) {
		const auto before = Scene->PhaseActions;
		Scene->Phase()->SetValue(value, false);
		const auto expected = std::clamp(value, -1.0, 1.0);
		EXPECT_DOUBLE_EQ(expected, Scene->PhaseFraction());
		EXPECT_DOUBLE_EQ(expected, Station->TransportOffsetLoopFrac());
		EXPECT_DOUBLE_EQ(expected, Scene->Phase()->Value());
		EXPECT_EQ(before + 1u, Scene->PhaseActions);
	}
	GuiAction invalid; invalid.ElementType = GuiAction::ACTIONELEMENT_SLIDER; invalid.Index = 7002u;
	invalid.Data = GuiAction::GuiDouble(std::numeric_limits<double>::quiet_NaN()); Scene->OnAction(invalid);
	EXPECT_DOUBLE_EQ(1.0, Scene->PhaseFraction()); EXPECT_DOUBLE_EQ(1.0, Scene->Phase()->Value());
	const auto laterStation = Scene->AddStation();
	EXPECT_DOUBLE_EQ(1.0, laterStation->TransportOffsetLoopFrac());
	const auto before = Scene->PhaseActions;
	Scene->RestorePhase(-0.125);
	EXPECT_EQ(before, Scene->PhaseActions);
	EXPECT_DOUBLE_EQ(-0.125, Scene->Phase()->Value());
	EXPECT_DOUBLE_EQ(-0.125, Station->TransportOffsetLoopFrac());
}

TEST_F(GuiSceneSettingsTests, PhaseSliderDragsInFiveThousandthStepsAndDoubleClickResets)
{
	const auto slider = Scene->Phase();
	slider->SetSize({410u, 34u}); // 400 pixels of travel for 400 intervals.
	TouchAction press; press.Position = {200, 10}; press.State = TouchAction::TOUCH_DOWN;
	press.SetActionTime(Time{});
	ASSERT_TRUE(slider->OnAction(press).IsEaten);
	TouchMoveAction move; move.Position = {201, 10};
	const auto before = Scene->PhaseActions;
	slider->OnAction(move);
	EXPECT_NEAR(0.005, Scene->PhaseFraction(), 1e-12);
	EXPECT_NEAR(0.005, slider->Value(), 1e-12); EXPECT_EQ(before + 1u, Scene->PhaseActions);
	press.State = TouchAction::TOUCH_UP; press.Position = move.Position;
	press.SetActionTime(Time{} + std::chrono::milliseconds(10));
	const auto release = slider->OnAction(press); ASSERT_TRUE(release.Undo);
	for (const auto milliseconds : {100, 200})
	{
		press.State = TouchAction::TOUCH_DOWN;
		press.SetActionTime(Time{} + std::chrono::milliseconds(milliseconds)); slider->OnAction(press);
		press.State = TouchAction::TOUCH_UP;
		press.SetActionTime(Time{} + std::chrono::milliseconds(milliseconds + 10)); slider->OnAction(press);
	}
	EXPECT_DOUBLE_EQ(0.0, Scene->PhaseFraction()); EXPECT_DOUBLE_EQ(0.0, Station->TransportOffsetLoopFrac());
	EXPECT_DOUBLE_EQ(0.0, slider->Value()); EXPECT_EQ(before + 2u, Scene->PhaseActions);
	press.State = TouchAction::TOUCH_DOWN; press.Position = {200, 10};
	press.SetActionTime(Time{} + std::chrono::milliseconds(1000)); slider->OnAction(press);
	move.Position = {-1000, 10}; slider->OnAction(move);
	EXPECT_DOUBLE_EQ(-1.0, Scene->PhaseFraction());
	move.Position = {1000, 10}; slider->OnAction(move);
	EXPECT_DOUBLE_EQ(1.0, Scene->PhaseFraction());
	press.State = TouchAction::TOUCH_UP; press.Position = move.Position;
	press.SetActionTime(Time{} + std::chrono::milliseconds(1010)); slider->OnAction(press);
	EXPECT_DOUBLE_EQ(1.0, Station->TransportOffsetLoopFrac());
}

TEST(SceneSettingsControls, PhaseDecodeRequiresSliderNumberAndSignedFeedbackIsExplicit)
{
	gui::SceneSettingsControls controls(0u, -0.125, io::JamFile::GlobalMidiQuantState::Mixed);
	EXPECT_DOUBLE_EQ(-0.125, controls.Offset()->Value());
	GuiAction action; action.Index = 7002u; action.ElementType = GuiAction::ACTIONELEMENT_RACK;
	action.Data = GuiAction::GuiDouble(0.5); EXPECT_FALSE(controls.Decode(action, 0.25));
	action.ElementType = GuiAction::ACTIONELEMENT_SLIDER;
	action.Data = GuiAction::GuiString("0.5"); EXPECT_FALSE(controls.Decode(action, 0.25));
	action.Data = GuiAction::GuiDouble(0.5);
	const auto decoded = controls.Decode(action, 0.25); ASSERT_TRUE(decoded);
	EXPECT_DOUBLE_EQ(0.5, std::get<gui::SceneSettingsControls::OffsetChange>(*decoded).Value);
	EXPECT_EQ("-1.000 loops", gui::SceneSettingsControls::FormatOffset(-1.0));
	EXPECT_EQ("+0.000 loops", gui::SceneSettingsControls::FormatOffset(-0.0));
	EXPECT_EQ("+1.000 loops", gui::SceneSettingsControls::FormatOffset(1.0));
	EXPECT_EQ("-0.005 loops", gui::SceneSettingsControls::FormatOffset(-0.005));
	EXPECT_EQ("+0.005 loops", gui::SceneSettingsControls::FormatOffset(0.005));
}

TEST_F(GuiSceneSettingsTests, ClickToggleReachesExistingAudioHostOwner)
{
	Scene->Click()->SetToggleState(GuiToggleParams::TOGGLE_ON, false);
	EXPECT_TRUE(Scene->ClickEnabled());
	Scene->Click()->SetToggleState(GuiToggleParams::TOGGLE_OFF, false);
	EXPECT_FALSE(Scene->ClickEnabled());
	Scene->Click()->SetToggleState(GuiToggleParams::TOGGLE_ON, false);
	EXPECT_TRUE(Scene->ClickEnabled());
}

TEST_F(GuiSceneSettingsTests, GlobalQuantisationPreservesLocalGridsAndLocalEditUpdatesRadio)
{
	const auto first = Station->AddTake(), second = Station->AddTake();
	ASSERT_TRUE(first); ASSERT_TRUE(second);
	const auto configure = [](const auto& take, bool enabled, midi::MidiQuantisationFraction fraction) {
		auto settings = take->MidiQuantisation(); settings.Enabled = enabled; settings.Fraction = fraction;
		take->SetMidiQuantisation(settings);
	};
	configure(first, true, midi::MidiQuantisationFraction::Quarter);
	configure(second, false, midi::MidiQuantisationFraction::Eighth);
	const auto firstGrid = first->MidiQuantisation(), secondGrid = second->MidiQuantisation();
	for (const auto state : { io::JamFile::GlobalMidiQuantState::All, io::JamFile::GlobalMidiQuantState::Mixed,
		io::JamFile::GlobalMidiQuantState::Off }) {
		Scene->Quantisation()->SetCurrentValue(static_cast<unsigned int>(state), false);
		EXPECT_EQ(state, Scene->QuantisationState());
		EXPECT_EQ(firstGrid, first->MidiQuantisation()); EXPECT_EQ(secondGrid, second->MidiQuantisation());
		EXPECT_EQ(state != io::JamFile::GlobalMidiQuantState::Off, first->ResolvedMidiQuantisation().Enabled);
		EXPECT_EQ(state == io::JamFile::GlobalMidiQuantState::All, second->ResolvedMidiQuantisation().Enabled);
	}
	Scene->Quantisation()->SetCurrentValue(static_cast<unsigned int>(io::JamFile::GlobalMidiQuantState::All), false);
	first->SetMidiQuantisationFromUserEdit(firstGrid);
	EXPECT_EQ(io::JamFile::GlobalMidiQuantState::Mixed, Scene->QuantisationState());
	EXPECT_EQ(static_cast<unsigned int>(io::JamFile::GlobalMidiQuantState::Mixed), Scene->Quantisation()->CurrentValue());
}

TEST_F(GuiSceneSettingsTests, SelectionDepthReachesSceneFromTopPanel)
{
	for (const auto depth : { engine::Scene::VIEW_LOOP, engine::Scene::VIEW_LOOPTAKE, engine::Scene::VIEW_STATION }) {
		Scene->Depth()->SetCurrentValue(static_cast<unsigned int>(depth), false);
		EXPECT_EQ(static_cast<unsigned int>(depth), Scene->SelectionDepth());
	}
}

TEST(GuiNumericInput, HardwareInputsRejectFractionAndOverflowRatherThanCoerce)
{
	GuiNumericInputParams params;
	params.Min = 1.0; params.Max = 4294967295.0; params.InitValue = 256.0; params.Decimals = 0;
	params.IntegerOnly = true; params.RejectOutOfRange = true;
	int invalid = 0; params.OnInvalidValue = [&] { ++invalid; };
	auto input = std::make_shared<GuiNumericInput>(params);
	ASSERT_TRUE(input->RequestFocus());
	input->SetText("4294967296", false); input->OnAction(MakeKey(0x0D));
	EXPECT_DOUBLE_EQ(input->Value(), 256.0);
	ASSERT_TRUE(input->RequestFocus());
	input->SetText("64.5", false); input->OnAction(MakeKey(0x0D));
	EXPECT_DOUBLE_EQ(input->Value(), 256.0);
	ASSERT_TRUE(input->RequestFocus());
	input->SetText("512", false); input->OnAction(MakeKey(0x0D));
	EXPECT_DOUBLE_EQ(input->Value(), 512.0);
	EXPECT_EQ(invalid, 2);
}


TEST(TriggerLearnController, AtomicDraftPreservesImportedRowsRestoresAttemptsAndFiltersEmptyRows)
{
    using Draft = gui::TriggerLearnController::Draft;
    for (const auto count : {0u, 1u, 4u, 6u})
    {
        std::vector<io::RigFile::Binding> imported;
        for (auto i = 0u; i < count; ++i) imported.push_back(io::TriggerBindingLearn::Keyboard(65u + i));
        Draft draft(imported);
        EXPECT_EQ(count < 4u ? count + 1u : count, draft.Rows.size());
        EXPECT_EQ(count < 4u, draft.Learning.has_value());
        EXPECT_EQ(imported, draft.Bindings()); EXPECT_FALSE(draft.Changed());
        draft.Stop(); EXPECT_FALSE(draft.Changed());
        if (draft.Rows.empty()) draft.Add();
        draft.Learn(0u); const auto old = draft.Attempt;
        draft.Learn(draft.Rows.size() - 1u);
        EXPECT_FALSE(draft.Accept(old, io::TriggerBindingLearn::Keyboard(75u)));
        draft.Stop(); EXPECT_EQ(imported, draft.Bindings());
        draft.Learn(0u); const auto current = draft.Attempt;
        EXPECT_TRUE(draft.Accept(current, io::TriggerBindingLearn::Keyboard(75u)));
        EXPECT_FALSE(draft.Accept(current, io::TriggerBindingLearn::Keyboard(76u))); // Paired release cannot replace it.
        EXPECT_TRUE(draft.Changed());
        draft.Learn(0u); draft.CancelDelete(0u);
        EXPECT_EQ(75u, draft.Rows[0]->Press.Code); // Cancel restores the pre-learn binding.
        while (!draft.Rows.empty()) draft.CancelDelete(0u);
        EXPECT_TRUE(draft.Bindings().empty()); EXPECT_EQ(count != 0u, draft.Changed());
        draft.Add(); EXPECT_EQ(1u, draft.Rows.size()); draft.Stop();
        EXPECT_TRUE(draft.Bindings().empty());
        Draft cancelled(imported); EXPECT_EQ(imported, cancelled.Bindings()); // Outer Cancel discards the entire draft owner.
    }
    for (const auto key : {8u,9u,13u,16u,17u,18u,27u,32u,33u,34u,45u,69u,112u,120u,121u,122u,123u,192u,219u})
        EXPECT_FALSE(io::TriggerBindingLearn::KeyboardAllowed(key));
    EXPECT_TRUE(io::TriggerBindingLearn::KeyboardAllowed(65u));
    auto rig = io::RigFile::FromStream(std::stringstream(io::RigFile::DefaultJson)).value();
    auto controller = std::make_shared<gui::TriggerLearnController>();
    controller->Init(rig,rig.Triggers[0].Id,io::RigFile::Control::Activate,1u,1u,{200u,200u},false,{});
    EXPECT_EQ(200u,controller->Popup()->GetSize().Width);
    EXPECT_EQ(200u,controller->Popup()->GetSize().Height);
    controller->Popup()->ReleaseResources(); controller->Popup()->DetachGuiOwnershipForRetirement();
}

TEST(GuiPopup, RowRevealPreservesUserScrollUntilExplicitlyRequested)
{
    auto params = gui::GuiPopupParams::PanelDefault();
    params.Size = {640u,384u}; params.MinSize = {1u,1u};
    auto popup = std::make_shared<gui::GuiPopup>(params);
    popup->SetTitle("Bindings"); popup->FitToViewport({200u,200u});
    std::vector<gui::GuiPopupRow> rows(6u);
    for (auto& row : rows) { row.Detail = "Binding"; row.PrimaryAction = "Learn"; }
    popup->SetRows(rows,{}, {},5u);
    EXPECT_GT(popup->RowScrollOffset(),0);
    const int scrolled = popup->RowScrollOffset();
    popup->SetRows(rows,{},{});
    EXPECT_EQ(scrolled,popup->RowScrollOffset());
    popup->SetRows(rows,{}, {},0u);
    EXPECT_EQ(0,popup->RowScrollOffset());
}

TEST(GuiPopup, NarrowRowsKeepDetailsAndActionsWithinContent)
{
    auto params = gui::GuiPopupParams::PanelDefault();
    params.Size = {640u,384u}; params.MinSize = {1u,1u};
    auto popup = std::make_shared<gui::GuiPopup>(params);
    popup->FitToViewport({120u,200u});
    popup->SetRows({{"1. MIDI binding", "Learn"}}, {}, {});
    auto scroll = std::dynamic_pointer_cast<GuiScrollPanel>(popup->TryGetChild(6u)); ASSERT_TRUE(scroll);
    auto content = scroll->Content(); ASSERT_TRUE(content);
    // Inactive rows contain only their texture, label and two actions.
    EXPECT_FALSE(content->TryGetChild(4u));
    for (unsigned char index = 0; index < 4; ++index)
    {
        auto child = content->TryGetChild(index); ASSERT_TRUE(child);
        EXPECT_GE(child->Position().X,0);
        EXPECT_LE(child->Position().X + static_cast<int>(child->GetSize().Width),static_cast<int>(content->GetSize().Width));
    }
}

TEST(GuiPopup, LearnActionSpansNormalAndCompactRowsWithoutOverlappingOtherActions)
{
    for (const auto width : {640u, 200u, 120u, 48u, 47u})
    {
        SCOPED_TRACE(width);
        auto params = gui::GuiPopupParams::PanelDefault();
        params.Size = {640u,384u}; params.MinSize = {1u,1u};
        auto popup = std::make_shared<GuiPopup>(params);
        popup->FitToViewport({width,384u});
        unsigned int learned = 0u, removed = 0u;
        popup->SetRows({{"MIDI binding details", "Learn"}},
            [&](std::size_t) { ++learned; }, [&](std::size_t) { ++removed; });
        auto scroll = std::dynamic_pointer_cast<GuiScrollPanel>(popup->TryGetChild(6u)); ASSERT_TRUE(scroll);
        auto content = scroll->Content(); ASSERT_TRUE(content);
        const auto detail = content->TryGetChild(1u);
        const auto learn = content->TryGetChild(2u), remove = content->TryGetChild(3u);
        ASSERT_TRUE(detail); ASSERT_TRUE(learn); ASSERT_TRUE(remove);
        if (width == 47u)
        {
            EXPECT_EQ(0u,detail->GetSize().Width);
            EXPECT_FALSE(detail->IsVisible());
        }
        EXPECT_GT(learn->GetSize().Width,0u); EXPECT_GT(remove->GetSize().Width,0u);
        for (const auto& child : {detail, learn, remove})
        {
            EXPECT_GE(child->Position().X,0);
            EXPECT_LE(child->Position().X + static_cast<int>(child->GetSize().Width), static_cast<int>(content->GetSize().Width));
        }
        const auto rect = [](const auto& child) {
            const auto p = child->Position(); const auto s = child->GetSize();
            return utils::Rect2d{p.X,p.Y,p.X + static_cast<int>(s.Width),p.Y + static_cast<int>(s.Height)};
        };
        EXPECT_TRUE(rect(learn).Intersected(rect(detail)).IsEmpty());
        EXPECT_TRUE(rect(learn).Intersected(rect(remove)).IsEmpty());
        for (const auto y : {1, static_cast<int>(learn->GetSize().Height) - 2})
        {
            const utils::Position2d point{static_cast<int>(learn->GetSize().Width / 2u),y};
            learn->OnAction(MakeTouch(TouchAction::TOUCH_DOWN,point));
            learn->OnAction(MakeTouch(TouchAction::TOUCH_UP,point));
        }
        EXPECT_EQ(2u,learned); EXPECT_EQ(0u,removed);
        popup->DetachGuiOwnershipForRetirement();
    }
}


TEST(GuiPopup, OptionalKeyHandlerCanDeclineAndAllowNormalDispatch)
{
    auto popup = std::make_shared<GuiPopup>();
    actions::KeyAction key; key.KeyChar = 65u; key.KeyActionType = actions::KeyAction::KEY_DOWN;
    bool called = false;
    popup->SetKeyAction([&](actions::KeyAction) { called = true; return false; });
    EXPECT_FALSE(popup->OnAction(key).IsEaten); EXPECT_TRUE(called);
    popup->SetKeyAction([](actions::KeyAction) { return true; });
    EXPECT_TRUE(popup->OnAction(key).IsEaten);
}

TEST(TriggerLearnController, ArmAdmitsFreshKeyboardAfterAltReleaseWithoutOwningPopupCycle)
{
    auto rig = io::RigFile::FromStream(std::stringstream(io::RigFile::DefaultJson)).value();
    auto controller = std::make_shared<gui::TriggerLearnController>();
    controller->Init(rig,rig.Triggers[0].Id,io::RigFile::Control::Activate,1u,1u,{640u,384u},true,{});
    const auto request = controller->TakeRequest(); ASSERT_TRUE(request);
    auto observation = std::make_shared<io::TriggerBindingLearn::Observation>();
    observation->Identity = *request; observation->Armed = true;
    controller->Observe(observation);
    actions::KeyAction key; key.KeyChar = 65u; key.KeyActionType = actions::KeyAction::KEY_DOWN;
    EXPECT_FALSE(controller->AdmitKeyboard(key,true));
    key.KeyChar = VK_MENU; key.KeyActionType = actions::KeyAction::KEY_UP;
    EXPECT_FALSE(controller->AdmitKeyboard(key,true));
    key.KeyChar = 65u; key.KeyActionType = actions::KeyAction::KEY_DOWN;
    EXPECT_TRUE(controller->AdmitKeyboard(key,true));
    EXPECT_FALSE(controller->AdmitKeyboard(key,false));
    observation->Binding = io::TriggerBindingLearn::Keyboard(65u);
    controller->Observe(observation); controller->Refresh();
    EXPECT_FALSE(controller->Bindings().empty());
    auto popup = controller->Popup();
    std::weak_ptr<gui::TriggerLearnController> weak = controller;
    controller.reset();
    EXPECT_TRUE(weak.expired());
    popup->ReleaseResources(); popup->DetachGuiOwnershipForRetirement();
}

TEST(TriggerLearnController, RearmedDraftUsesExactObservationAndAcknowledgedRigOutcome)
{
    using Controller = gui::TriggerLearnController;
    for (const bool accepted : {false, true})
    {
        SCOPED_TRACE(accepted);
        auto rig = io::RigFile::FromStream(std::stringstream(io::RigFile::DefaultJson)).value();
        rig.Triggers.resize(1u); rig.Triggers.front().ControlBindings.Activate.clear();
        auto controller = std::make_shared<Controller>();
        controller->Init(rig, rig.Triggers.front().Id, io::RigFile::Control::Activate, 4u, 7u, {640u,384u}, false, {});
        std::vector<io::TriggerBindingLearn::Request> requests;
        unsigned int cancellations = 0u, submissions = 0u;
        auto observation = std::shared_ptr<io::TriggerBindingLearn::Observation>{};
        const Controller::InputExchange input = [&](auto request) {
            if (request) { if (request->Session) requests.push_back(*request); else ++cancellations; }
            return observation;
        };
        bool admit = false, applying = true;
        std::uint64_t revision = 4u;
        std::optional<io::RigFile> submitted;
        const auto update = [&] {
            return controller->Update(rig, revision, {640u,384u}, input,
                [&](const auto& candidate, std::size_t index) { EXPECT_EQ(0u,index); ++submissions; submitted = candidate; return admit; },
                [&] { return applying; });
        };
        EXPECT_EQ(Controller::UpdateResult::Active, update()); ASSERT_EQ(1u,requests.size());
        observation = std::make_shared<io::TriggerBindingLearn::Observation>();
        observation->Identity = requests.front(); observation->Armed = true;
        observation->Binding = io::TriggerBindingLearn::Keyboard(65u);
        actions::GuiAction add; add.Index = 0u; controller->OnAction(add); // Rearm before the old observation arrives.
        update(); ASSERT_EQ(2u,requests.size()); EXPECT_NE(requests.front(),requests.back());
        EXPECT_TRUE(controller->Bindings().empty());
        observation->Identity = requests.back(); ++observation->Identity.Revision;
        update(); EXPECT_TRUE(controller->Bindings().empty()); // The full request identity includes its rig revision.
        observation->Identity = requests.back(); update();
        const auto draft = controller->Bindings(); ASSERT_EQ(1u,draft.size());
        actions::GuiAction ok; ok.Index = 1u; controller->OnAction(ok); update();
        EXPECT_FALSE(controller->Applying); EXPECT_EQ(draft,controller->Bindings());
        admit = true; controller->OnAction(ok); update();
        EXPECT_TRUE(controller->Applying); EXPECT_EQ(1u,cancellations);
        applying = false; update(); // Runtime rejection preserves the same retryable draft.
        EXPECT_FALSE(controller->Applying); EXPECT_EQ(draft,controller->Bindings());
        controller->OnAction(ok); update(); EXPECT_TRUE(controller->Applying);
        EXPECT_EQ(3u,submissions); EXPECT_EQ(2u,cancellations);
        ASSERT_TRUE(submitted);
        if (accepted) rig = *submitted;
        else rig.Triggers.front().Name = "Unrelated edit";
        ++revision;
        EXPECT_EQ(accepted ? Controller::UpdateResult::Applied : Controller::UpdateResult::Active, update());
        EXPECT_EQ(!accepted,controller->Invalidated);
        if (!accepted)
        {
            EXPECT_EQ(3u,cancellations);
            actions::GuiAction cancel; cancel.Index = 2u; controller->OnAction(cancel);
            EXPECT_EQ(Controller::UpdateResult::Close,update());
        }
        auto popup = controller->Popup();
        std::weak_ptr<Controller> lifetime = controller; controller.reset(); EXPECT_TRUE(lifetime.expired());
        popup->ReleaseResources(); popup->DetachGuiOwnershipForRetirement();
    }
}

TEST_F(GuiSceneSettingsTests, SubdivisionCommandUpdatesExistingAndFutureAudioAndMidiTakes)
{
	const auto existing = Station->AddTake();
	Station->CommitChanges();
	for (const auto fraction : { midi::MidiQuantisationFraction::Sixth, midi::MidiQuantisationFraction::Eighth })
	{
		Scene->Subdivision()->SetCurrentValue(midi::MidiQuantisation::FractionDisplayIndex(fraction), false);
		EXPECT_EQ(fraction, existing->MidiQuantisation().Fraction);
		const auto audio = Station->AddTake();
		audio->Record({0u}, "subdivision-audio");
		const auto midi = Station->AddTake();
		midi->Record({}, "subdivision-midi", {0u});
		Station->CommitChanges();
		EXPECT_EQ(fraction, audio->MidiQuantisation().Fraction);
		EXPECT_EQ(fraction, midi->MidiQuantisation().Fraction);
		// Tree/selection refresh must retain the chosen creation default.
		Scene->Depth()->SetCurrentValue(1u, false);
		EXPECT_EQ(midi::MidiQuantisation::FractionDisplayIndex(fraction), Scene->Subdivision()->CurrentValue());
		const auto laterStation = Scene->AddStation();
		EXPECT_EQ(fraction, laterStation->AddTake()->MidiQuantisation().Fraction);
	}
}

TEST(GuiSubdivisionRestore, SavedEmptySessionRetainsCreationDefaultForAudioAndMidi)
{
	io::JamFile jam; jam.Name = "saved-subdivision"; jam.DefaultMidiQuantFraction = midi::MidiQuantisationFraction::Sixth;
	io::JamFile::Station descriptor; descriptor.Name = "restored"; descriptor.StationType = 0u; jam.Stations.push_back(descriptor);
	std::stringstream output; ASSERT_TRUE(io::JamFile::ToStream(jam,output));
	auto parsed = io::JamFile::FromStream(std::move(output)); ASSERT_TRUE(parsed);
	auto rig = io::RigFile::FromStream(std::stringstream(io::RigFile::DefaultJson)); ASSERT_TRUE(rig);
	rig->Triggers.clear(); rig->User.Midi.Devices.clear();
	auto restored = engine::Scene::FromFile(engine::SceneParams({""},{},{640u,480u}),*parsed,*rig,L""); ASSERT_TRUE(restored);
	const auto stations = (*restored)->SnapshotStations(); ASSERT_EQ(1u,stations.size());
	const auto audio = stations[0]->AddTake(); audio->Record({0u},"restored-audio");
	const auto midi = stations[0]->AddTake(); midi->Record({},"restored-midi",{0u});
	EXPECT_EQ(midi::MidiQuantisationFraction::Sixth,audio->MidiQuantisation().Fraction);
	EXPECT_EQ(midi::MidiQuantisationFraction::Sixth,midi->MidiQuantisation().Fraction);
	(*restored)->Shutdown();
}

TEST_F(GuiSceneSettingsTests, MetronomeSessionEdgesRestoreLocalChoiceWithoutRepeatedAutoEnable)
{
	EXPECT_FALSE(Scene->ClickEnabled());
	EXPECT_EQ(GuiToggleParams::TOGGLE_OFF, Scene->Click()->GetToggleState());
	Scene->NinjamSession(true);
	EXPECT_TRUE(Scene->ClickEnabled());
	Scene->Click()->SetToggleState(GuiToggleParams::TOGGLE_OFF, false);
	Scene->NinjamSession(true);
	EXPECT_FALSE(Scene->ClickEnabled());
	Scene->NinjamSession(false);
	EXPECT_FALSE(Scene->ClickEnabled());
	Scene->Click()->SetToggleState(GuiToggleParams::TOGGLE_ON, false);
	Scene->NinjamSession(true);
	Scene->Click()->SetToggleState(GuiToggleParams::TOGGLE_OFF, false);
	Scene->NinjamSession(false);
	EXPECT_TRUE(Scene->ClickEnabled());
	EXPECT_EQ(GuiToggleParams::TOGGLE_ON, Scene->Click()->GetToggleState());
	Scene->NinjamSession(false);
	EXPECT_TRUE(Scene->ClickEnabled());
}

TEST_F(GuiSceneSettingsTests, MetronomeLevelReachesAudioOwnerAfterTreeRenumbering)
{
	EXPECT_FLOAT_EQ(1.0f, Scene->ClickGain());
	Scene->ClickLevel()->SetValue(0.25, false);
	EXPECT_FLOAT_EQ(0.25f, Scene->ClickGain());
	Scene->ClickLevel()->SetValue(0.0, false);
	EXPECT_FLOAT_EQ(0.0f, Scene->ClickGain());
}

TEST(SceneSettingsControls, PauseButtonIsAttachedDecodesAndReflectsRuntimeState) {
	gui::SceneSettingsControls controls(0u, 0.0, io::JamFile::GlobalMidiQuantState::Mixed);
	gui::GuiMainPanelParams params;
	params.Size = {1200u, 900u};
	params.Settings = controls.SettingsEntries();
	const auto entry = std::find_if(params.Settings.begin(), params.Settings.end(),
		[](const auto& value) { return value.Command == 7013u; });
	ASSERT_NE(params.Settings.end(), entry);
	EXPECT_EQ(gui::SettingsPage::Timing, entry->Page);
	const auto button = std::dynamic_pointer_cast<GuiButton>(entry->Control);
	ASSERT_TRUE(button);
	EXPECT_EQ("Pause", button->Text());
	auto panel = std::make_shared<gui::GuiMainPanel>(params);
	auto owner = std::make_shared<GuiRecordingActionReceiver>();
	panel->Init();
	panel->SetCommandOwner(owner);
	EXPECT_EQ(gui::SettingsPage::Timing, panel->Page());
	auto ancestor = button->Parent();
	while (ancestor && ancestor != panel) ancestor = ancestor->Parent();
	ASSERT_EQ(panel, ancestor);
	EXPECT_TRUE(button->OnAction(MakeTouch(TouchAction::TOUCH_DOWN, {3,3})).IsEaten);
	EXPECT_TRUE(button->OnAction(MakeTouch(TouchAction::TOUCH_UP, {3,3})).IsEaten);
	ASSERT_TRUE(owner->LastAction);
	const auto decoded = controls.Decode(*owner->LastAction, 0.0);
	ASSERT_TRUE(decoded);
	EXPECT_TRUE(std::holds_alternative<gui::SceneSettingsControls::ToggleAudioPause>(*decoded));
	auto invalid = *owner->LastAction;
	invalid.ElementType = actions::GuiAction::ACTIONELEMENT_SLIDER;
	EXPECT_FALSE(controls.Decode(invalid, 0.0));
	controls.RefreshAudioPause(true, true);
	EXPECT_EQ("Resume", button->Text());
	EXPECT_TRUE(button->IsEnabled());
	controls.RefreshAudioPause(false, false);
	EXPECT_EQ("Pause", button->Text());
	EXPECT_FALSE(button->IsEnabled());
	// Reconstructed controls start running regardless of the previous UI state.
	controls.RefreshAudioPause(true, true);
	gui::SceneSettingsControls reloaded(0u, 0.0, io::JamFile::GlobalMidiQuantState::Mixed);
	for (const auto& setting : reloaded.SettingsEntries())
		if (setting.Command == 7013u)
			EXPECT_EQ("Pause", std::dynamic_pointer_cast<GuiButton>(setting.Control)->Text());
}
