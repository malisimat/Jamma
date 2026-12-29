#include "gui/GuiPanelHeader.h"
#include "gtest/gtest.h"
#include "base/DrawContext.h"
#include "gui/CableInteraction.h"
#include <limits>
#include "gui/GuiHud.h"
#include "gui/GuiHudControls.h"
#include "graphics/GlDrawContext.h"
#include "gui/GuiMainPanel.h"
#include "gui/GuiButton.h"
#include "gui/GuiScrollPanel.h"
#include "gui/GuiPopupManager.h"
#include "gui/GuiTriggerRename.h"
#include "engine/RigSnapshot.h"
#include "engine/Trigger.h"

using gui::CableInteraction;

#include "GuiHudTestAccess.h"
#include "../engine/SceneTestFixture.h"

TEST(CableGeometry, BoundaryResolutionKeepsVisiblePointsAndClampsEveryEdge)
{
	const utils::Rect2d bounds{ 10, 20, 100, 200 };
	const auto visible = CableInteraction::ResolveBoundary({ 40, 50 }, bounds);
	ASSERT_TRUE(visible);
	EXPECT_EQ((utils::Position2d{ 40, 50 }), visible->Position);
	EXPECT_FALSE(visible->Clipped);
	for (const auto& point : { glm::dvec2{ -1e100, 50 }, { 1e100, 50 }, { 40, -1e100 }, { 40, 1e100 },
		{ -1e100, -1e100 }, { -1e100, 1e100 }, { 1e100, -1e100 }, { 1e100, 1e100 } })
	{
		const auto endpoint = CableInteraction::ResolveBoundary(point, bounds);
		ASSERT_TRUE(endpoint);
		EXPECT_TRUE(endpoint->Clipped);
		EXPECT_TRUE(bounds.Contains(endpoint->Position));
	}
	EXPECT_EQ(10, CableInteraction::ResolveBoundary({ -1e100, 50 }, bounds)->Position.X);
	EXPECT_EQ(99, CableInteraction::ResolveBoundary({ 1e100, 50 }, bounds)->Position.X);
	EXPECT_EQ(20, CableInteraction::ResolveBoundary({ 40, -1e100 }, bounds)->Position.Y);
	EXPECT_EQ(199, CableInteraction::ResolveBoundary({ 40, 1e100 }, bounds)->Position.Y);
	EXPECT_FALSE(CableInteraction::ResolveBoundary({ 10, 50 }, bounds)->Clipped);
	EXPECT_EQ(10, CableInteraction::ResolveBoundary({ 9.99, 50 }, bounds)->Position.X);
	EXPECT_FALSE(CableInteraction::ResolveBoundary({ 50, 50 }, {}));
	EXPECT_FALSE(CableInteraction::ResolveBoundary({ std::numeric_limits<double>::infinity(), 0 }, bounds));
	EXPECT_FALSE(CableInteraction::ResolveBoundary({ 0, std::numeric_limits<double>::quiet_NaN() }, bounds));
}

TEST(CableGeometry, ProjectionAcceptsOffscreenAnchorsButRejectsInvalidDepth)
{
	const utils::Size2d window{ 100u, 200u };
	const auto center = CableInteraction::ProjectAnchor({ 0, 0, 0, 1 }, window);
	ASSERT_TRUE(center);
	EXPECT_DOUBLE_EQ(50.0, center->x);
	EXPECT_DOUBLE_EQ(100.0, center->y);
	const auto distant = CableInteraction::ProjectAnchor({ -1e30f, 1e30f, 0, 1 }, window);
	ASSERT_TRUE(distant);
	EXPECT_LT(distant->x, -1e30);
	EXPECT_GT(distant->y, 1e30);
	EXPECT_TRUE(CableInteraction::ResolveBoundary(*distant, { 0, 0, 100, 200 }));
	EXPECT_FALSE(CableInteraction::ProjectAnchor({ 0, 0, 0, -1 }, window));
	EXPECT_FALSE(CableInteraction::ProjectAnchor({ 0, 0, 0, 0 }, window));
	EXPECT_FALSE(CableInteraction::ProjectAnchor({ 0, 0, -1.01f, 1 }, window));
	EXPECT_FALSE(CableInteraction::ProjectAnchor({ 0, 0, 1.01f, 1 }, window));
	EXPECT_FALSE(CableInteraction::ProjectAnchor({ 0, 0, 0, 1 }, {}));
	const float invalid = std::numeric_limits<float>::quiet_NaN();
	for (const auto& clip : { glm::vec4{ invalid, 0, 0, 1 }, { 0, invalid, 0, 1 },
		{ 0, 0, invalid, 1 }, { 0, 0, 0, invalid } })
		EXPECT_FALSE(CableInteraction::ProjectAnchor(clip, window));
}

TEST(CableGeometry, ClippedFansSeparateAlongEdgesAndApproachVisibleSocketsContinuously)
{
	const utils::Rect2d bounds{ 0, 0, 100, 100 };
	const auto low = CableInteraction::ResolveBoundary(CableInteraction::FannedPoint({ -1000, 50 }, -7, true, bounds), bounds);
	const auto high = CableInteraction::ResolveBoundary(CableInteraction::FannedPoint({ -1000, 50 }, 7, true, bounds), bounds);
	ASSERT_TRUE(low);
	ASSERT_TRUE(high);
	EXPECT_EQ(0, low->Position.X);
	EXPECT_EQ(0, high->Position.X);
	EXPECT_EQ(43, low->Position.Y);
	EXPECT_EQ(57, high->Position.Y);
	const auto above = CableInteraction::ResolveBoundary(CableInteraction::FannedPoint({ 50, 1000 }, 7, false, bounds), bounds);
	EXPECT_EQ(57, above->Position.X);
	EXPECT_EQ(99, above->Position.Y);
	const auto entering = CableInteraction::FannedPoint({ -0.00001, 50 }, 7, true, bounds);
	const auto visible = CableInteraction::FannedPoint({ 0, 50 }, 7, true, bounds);
	EXPECT_NEAR(visible.x, entering.x, 0.0001);
	EXPECT_NEAR(visible.y, entering.y, 0.0001);
	for (const auto offset : { -7.0, 7.0 })
	{
		const auto nearRight = CableInteraction::ResolveBoundary(CableInteraction::FannedPoint({ 95, 50 }, offset, true, bounds), bounds);
		ASSERT_TRUE(nearRight);
		EXPECT_FALSE(nearRight->Clipped);
		EXPECT_GE(nearRight->Position.X, 91);
		EXPECT_LE(nearRight->Position.X, 99);
		const auto nearTop = CableInteraction::ResolveBoundary(CableInteraction::FannedPoint({ 50, 95 }, offset, false, bounds), bounds);
		ASSERT_TRUE(nearTop);
		EXPECT_FALSE(nearTop->Clipped);
	}
}

class HudCableGeometryTests : public ::testing::Test
{
protected:
	static void Layout(const std::shared_ptr<base::GuiElement>& element,
		std::vector<std::shared_ptr<gui::GuiScrollPanel>>& scrolls)
	{
		if (auto stack = std::dynamic_pointer_cast<gui::GuiStackPanel>(element))
			stack->ComputeLayout();
		if (auto scroll = std::dynamic_pointer_cast<gui::GuiScrollPanel>(element))
		{
			scrolls.push_back(scroll);
			if (scroll->Content()) Layout(scroll->Content(), scrolls);
		}
		for (unsigned int index = 0; index < 256; ++index)
		{
			const auto child = element->TryGetChild(static_cast<unsigned char>(index));
			if (!child) break;
			Layout(child, scrolls);
		}
	}
};

TEST_F(HudCableGeometryTests, StationPassDrawsSocketAndItsPlugWithoutPanelPlugs)
{
	struct SocketProbe final : gui::GuiHudSocket
	{
		SocketProbe() : GuiHudSocket({}, 10u, glm::vec3(1.0f)) {}
		void Draw(base::DrawContext&) override { ++Draws; }
		int Draws = 0;
	};
	gui::GuiHudParams params;
	params.Size = {1200u, 800u};
	auto hud = std::make_shared<gui::GuiHud>(params);
	engine::RigSnapshot snapshot;
	io::RigFileRouting::TriggerResolution trigger;
	trigger.TriggerIndex = 0u;
	trigger.StationIndex = 0u;
	trigger.Sources.push_back({io::RigFileRouting::SourceKind::Adc, 0u, {}, true});
	snapshot.Graph.Triggers.push_back(trigger);
	hud->SetRoutingConfig(1u, {}, snapshot);
	hud->SetStationAnchors({{0u, "A", glm::dvec2{600, 400}, glm::vec4{1.0f}}});
	auto socket = std::make_shared<SocketProbe>();
	auto plug = std::make_shared<SocketProbe>();
	gui::GuiHudTestAccess::SetSocketIcons(*hud, socket, plug);
	graphics::GlDrawContext context(params.Size, base::DrawContext::SCREEN);
	hud->DrawStationSockets(context);
	EXPECT_EQ(1, socket->Draws);
	EXPECT_EQ(1, plug->Draws);
}

TEST_F(HudCableGeometryTests, BothScrolledEndsAndStationBoundaryRetainOriginalRouteIdentity)
{
	gui::GuiHudParams params;
	params.Size = { 1200u, 800u };
	auto hud = std::make_shared<gui::GuiHud>(params);
	engine::RigSnapshot snapshot;
	snapshot.Revision = 42u;
	for (size_t index = 0; index < 12; ++index)
	{
		io::RigFileRouting::TriggerResolution trigger;
		trigger.TriggerIndex = index;
		trigger.TriggerName = "Trigger " + std::to_string(index);
		if (index == 0) trigger.StationIndex = 0u;
		if (index == 11) trigger.Sources.push_back({ io::RigFileRouting::SourceKind::Adc, 19u, {}, true });
		snapshot.Graph.Triggers.push_back(trigger);
	}
	hud->SetRoutingConfig(20u, {}, snapshot);
	hud->SetStationAnchors({ { 0u, "A", glm::dvec2{ -1e30, 400 }, glm::vec4{ 1.0f } } });
	std::vector<std::shared_ptr<gui::GuiScrollPanel>> scrolls;
	Layout(hud, scrolls);
	std::vector<CableInteraction::Endpoint> endpoints;
	std::vector<CableInteraction::Cable> cables;
	gui::GuiHudTestAccess::ReadCableGeometry(*hud, endpoints, cables);
	ASSERT_EQ(2u, cables.size());
	const auto capture = std::find_if(cables.begin(), cables.end(), [](const auto& cable) { return cable.Route.Kind == CableInteraction::RouteKind::Capture; });
	ASSERT_NE(cables.end(), capture);
	EXPECT_TRUE(capture->Start.Continuation);
	EXPECT_TRUE(capture->Finish.Continuation);
	EXPECT_EQ(42u, capture->Route.Revision);
	EXPECT_EQ(11u, capture->Route.TriggerIndex);
	EXPECT_EQ(19u, capture->Start.Source->AdcChannel);
	EXPECT_TRUE(cables.front().Finish.Continuation);
	EXPECT_EQ(0, cables.front().Finish.Position.X);
	for (const auto& endpoint : endpoints) EXPECT_FALSE(endpoint.Continuation);
	for (const auto& scroll : scrolls) scroll->SetScrollOffset(scroll->MaxScrollOffset());
	hud->SetStationAnchors({ { 0u, "A", glm::dvec2{ 400, 400 }, glm::vec4{ 1.0f } } });
	gui::GuiHudTestAccess::ReadCableGeometry(*hud, endpoints, cables);
	ASSERT_EQ(2u, cables.size());
	EXPECT_FALSE(cables.back().Start.Continuation);
	EXPECT_FALSE(cables.back().Finish.Continuation);
	EXPECT_EQ(42u, cables.back().Route.Revision);
	EXPECT_EQ(11u, cables.back().Route.TriggerIndex);
	hud->SetStationAnchors({ { 0u, "A", std::nullopt, glm::vec4{ 1.0f } } });
	gui::GuiHudTestAccess::ReadCableGeometry(*hud, endpoints, cables);
	ASSERT_EQ(1u, cables.size());
	EXPECT_EQ(CableInteraction::RouteKind::Capture, cables.front().Route.Kind);
	hud->SetSize({ 0u, 0u });
	gui::GuiHudTestAccess::ReadCableGeometry(*hud, endpoints, cables);
	EXPECT_TRUE(cables.empty());
	EXPECT_TRUE(endpoints.empty());
	hud->SetSize({ 1200u, 800u });
	gui::GuiHudTestAccess::ReadCableGeometry(*hud, endpoints, cables);
	ASSERT_EQ(1u, cables.size());
	EXPECT_EQ(CableInteraction::RouteKind::Capture, cables.front().Route.Kind);
	EXPECT_EQ(11u, cables.front().Route.TriggerIndex);
	EXPECT_EQ(42u, cables.front().Route.Revision);
}

TEST_F(HudCableGeometryTests, SettledCableCacheStillFadesAfterRevealAndIdle)
{
	gui::GuiHudParams params;
	params.Size = {1200u, 800u};
	auto hud = std::make_shared<gui::GuiHud>(params);
	engine::RigSnapshot snapshot;
	snapshot.Revision = 42u;
	io::RigFileRouting::TriggerResolution trigger;
	trigger.TriggerIndex = 0u; trigger.TriggerName = "Trigger"; trigger.StationIndex = 0u;
	snapshot.Graph.Triggers.push_back(trigger);
	hud->SetRoutingConfig(0u, {}, snapshot);
	hud->SetStationAnchors({{0u, "A", glm::dvec2{400, 400}, glm::vec4{1.0f}}});
	std::vector<std::shared_ptr<gui::GuiScrollPanel>> scrolls;
	Layout(hud, scrolls);
	gui::GuiHudTestAccess::CableFrame(*hud);
	EXPECT_TRUE(gui::GuiHudTestAccess::CableStrokes(*hud).empty());
	const auto geometry = gui::GuiHudTestAccess::CableGeometryGeneration(*hud);
	gui::GuiHudTestAccess::MarkCableCache(*hud);
	hud->SetStationAnchors({{0u, "A", glm::dvec2{400, 400}, glm::vec4{1.0f}}});
	gui::GuiHudTestAccess::CableFrame(*hud);
	ASSERT_EQ(1u, gui::GuiHudTestAccess::CableStrokes(*hud).size());
	EXPECT_FLOAT_EQ(9.0f, gui::GuiHudTestAccess::CableStrokes(*hud).front().Inner.r);
	hud->SetCableRevealHeld(true);
	gui::GuiHudTestAccess::SetCableElapsed(*hud, std::chrono::milliseconds(50));
	gui::GuiHudTestAccess::CableFrame(*hud);
	ASSERT_FALSE(gui::GuiHudTestAccess::CableStrokes(*hud).empty());
	const float rising = gui::GuiHudTestAccess::CableStrokes(*hud).front().Inner.a;
	EXPECT_GT(rising, 0.0f);
	gui::GuiHudTestAccess::SetCableElapsed(*hud, std::chrono::milliseconds(250));
	gui::GuiHudTestAccess::CableFrame(*hud);
	const float full = gui::GuiHudTestAccess::CableStrokes(*hud).front().Inner.a;
	EXPECT_GT(full, rising);
	gui::GuiHudTestAccess::EditedCableReveal(*hud, std::chrono::steady_clock::now() + std::chrono::seconds(1));
	hud->SetCableRevealHeld(false);
	gui::GuiHudTestAccess::SetCableElapsed(*hud, std::chrono::milliseconds(100));
	gui::GuiHudTestAccess::CableFrame(*hud);
	ASSERT_FALSE(gui::GuiHudTestAccess::CableStrokes(*hud).empty());
	EXPECT_FLOAT_EQ(full, gui::GuiHudTestAccess::CableStrokes(*hud).front().Inner.a);
	gui::GuiHudTestAccess::EditedCableReveal(*hud, std::chrono::steady_clock::now() - std::chrono::milliseconds(1));
	gui::GuiHudTestAccess::SetCableElapsed(*hud, std::chrono::milliseconds(100));
	gui::GuiHudTestAccess::CableFrame(*hud);
	EXPECT_LT(gui::GuiHudTestAccess::CableStrokes(*hud).front().Inner.a, full);
	// Edited routes take one second to disappear, even after reveal expires.
	gui::GuiHudTestAccess::SetCableElapsed(*hud, std::chrono::milliseconds(1100));
	gui::GuiHudTestAccess::CableFrame(*hud);
	EXPECT_TRUE(gui::GuiHudTestAccess::CableStrokes(*hud).empty());
	gui::GuiHudTestAccess::SetCableElapsed(*hud, std::chrono::seconds(5));
	gui::GuiHudTestAccess::CableFrame(*hud);
	EXPECT_LT(std::chrono::steady_clock::now() - gui::GuiHudTestAccess::LastCableFrame(*hud), std::chrono::seconds(1));
	hud->SetCableRevealHeld(true);
	gui::GuiHudTestAccess::SetCableElapsed(*hud, std::chrono::milliseconds(50));
	gui::GuiHudTestAccess::CableFrame(*hud);
	ASSERT_FALSE(gui::GuiHudTestAccess::CableStrokes(*hud).empty());
	EXPECT_LT(gui::GuiHudTestAccess::CableStrokes(*hud).front().Inner.a, full);
	EXPECT_EQ(geometry, gui::GuiHudTestAccess::CableGeometryGeneration(*hud));
}

TEST_F(HudCableGeometryTests, PopulatedRoutesAndUnavailableInputsSurviveClippingWithBoundedFans)
{
	gui::GuiHudParams params;
	params.Size = { 1200u, 800u };
	auto hud = std::make_shared<gui::GuiHud>(params);
	engine::RigSnapshot snapshot;
	snapshot.Revision = 43u;
	for (size_t index = 0; index < 20; ++index)
	{
		io::RigFileRouting::TriggerResolution trigger;
		trigger.TriggerIndex = index;
		trigger.TriggerName = "Trigger " + std::to_string(index);
		trigger.StationIndex = 0u;
		trigger.Sources.push_back({ io::RigFileRouting::SourceKind::Adc, static_cast<unsigned int>(index), {}, true });
		if (index == 19) trigger.Sources.push_back({ io::RigFileRouting::SourceKind::Midi, 0u, "Missing", false });
		snapshot.Graph.Triggers.push_back(trigger);
	}
	hud->SetRoutingConfig(20u, {}, snapshot);
	hud->SetStationAnchors({ { 0u, "A", glm::dvec2{ -1e30, 400 }, glm::vec4{ 1.0f } } });
	std::vector<std::shared_ptr<gui::GuiScrollPanel>> scrolls;
	Layout(hud, scrolls);
	std::vector<CableInteraction::Endpoint> endpoints;
	std::vector<CableInteraction::Cable> cables;
	gui::GuiHudTestAccess::ReadCableGeometry(*hud, endpoints, cables);
	ASSERT_EQ(41u, cables.size());
	int firstY = 1000;
	int lastY = 0;
	bool unavailable = false;
	for (const auto& cable : cables)
	{
		EXPECT_EQ(43u, cable.Route.Revision);
		if (cable.Route.Kind == CableInteraction::RouteKind::Station)
		{
			EXPECT_TRUE(cable.Finish.Continuation);
			EXPECT_EQ(0, cable.Finish.Position.X);
			EXPECT_GE(cable.Finish.Position.Y, 393);
			EXPECT_LE(cable.Finish.Position.Y, 407);
			firstY = std::min(firstY, cable.Finish.Position.Y);
			lastY = std::max(lastY, cable.Finish.Position.Y);
		}
		else if (cable.Start.Source->MidiDevice == "Missing")
		{
			unavailable = true;
			EXPECT_FALSE(cable.Start.Available);
			EXPECT_EQ(19u, cable.Route.TriggerIndex);
			EXPECT_EQ(1u, cable.Route.RouteIndex);
		}
	}
	EXPECT_LT(firstY, lastY);
	EXPECT_TRUE(unavailable);
}

class HudCableInteractionTests : public HudCableGeometryTests
{
protected:
	void SetUp() override
	{
		auto routing = std::make_shared<engine::RigSnapshot>(); routing->Revision = 42u;
		routing->Rig = io::RigFile::FromStream(std::stringstream(io::RigFile::DefaultJson)).value();
		routing->Rig.Triggers.clear();
		for (unsigned int index = 0; index < 12; ++index) {
			io::RigFile::Trigger trigger{}; trigger.Id = "trigger-" + std::to_string(index);
			trigger.Name = trigger.Id; if (index == 11) trigger.CaptureInputs.Audio = { {19u} };
			routing->Rig.Triggers.push_back(trigger);
			engine::RigSnapshotTrigger runtime{}; runtime.Id = trigger.Id; runtime.RigTriggerIndex = index;
			runtime.Instance = std::make_shared<engine::Trigger>(engine::TriggerParams{});
			routing->Triggers.push_back(runtime);
			io::RigFileRouting::TriggerResolution resolved{};
			resolved.TriggerIndex = index; resolved.TriggerName = trigger.Name;
			if (index == 11) resolved.Sources.push_back({ io::RigFileRouting::SourceKind::Adc, 19u, {}, true });
			routing->Graph.Triggers.push_back(resolved);
		}
		Routing = routing;
		gui::GuiHudParams params; params.Size = { 1200u, 800u }; params.PopupManager = &Popups;
		params.SubmitRigEdit = [this](const io::RigFile& candidate) { Submissions.push_back(candidate); return true; };
		Hud = std::make_shared<gui::GuiHud>(params); Hud->SetRoutingConfig(20u, {}, *Routing);
		Hud->SetCableRevealHeld(true); Hud->Init();
		std::vector<std::shared_ptr<gui::GuiScrollPanel>> scrolls; Layout(Hud, scrolls);
		gui::GuiHudTestAccess::ReadCableGeometry(*Hud, Endpoints, Cables); ASSERT_EQ(1u, Cables.size());
		ASSERT_TRUE(Cables.front().Start.Continuation); ASSERT_TRUE(Cables.front().Finish.Continuation);
		const auto target = std::find_if(Endpoints.begin(), Endpoints.end(), [](const auto& endpoint) {
			return endpoint.Source && endpoint.Source->AdcChannel == 1u;
		});
		ASSERT_NE(Endpoints.end(), target); ReplacementSocket = target->Position;
	}
	void BeginBodyDrag()
	{
		const auto curve = CableInteraction::CurveControls(Cables.front().Route.Kind,
			Cables.front().Start.Position, Cables.front().Finish.Position);
		// Inputs now sits above the rail. Find a visible body point in the gap
		// using the current curve, rather than a fixed parameter behind a pedal.
		std::optional<utils::Position2d> point;
		for (unsigned int sample = 1u; sample <= 96u; ++sample)
		{
			const auto onCurve = CableInteraction::EvaluateCurve(curve, static_cast<float>(sample) / 200.0f);
			const utils::Position2d candidate{static_cast<int>(onCurve.x), static_cast<int>(onCurve.y)};
			if (!Hud->CapturesPointer(candidate) && CableInteraction::HitCable(Cables, candidate, 6.0f))
			{ point = candidate; break; }
		}
		ASSERT_TRUE(point);
		actions::TouchAction down; down.Touch = actions::TouchAction::TOUCH_MOUSE;
		down.Index = 0; down.State = actions::TouchAction::TOUCH_DOWN;
		down.Position = *point;
		ASSERT_TRUE(CableInteraction::HitCable(Cables, down.Position, 6.0f));
		ASSERT_TRUE(Hud->OnAction(down).IsEaten); ASSERT_TRUE(Hud->HasCableDrag());
	}
	void MoveToReplacement(unsigned int buttons)
	{
		actions::TouchMoveAction move; move.Touch = actions::TouchAction::TOUCH_MOUSE;
		move.MouseButtonsDown = buttons; move.Position = ReplacementSocket;
		EXPECT_TRUE(Hud->OnAction(move).IsEaten);
	}
	void Release()
	{
		actions::TouchAction up; up.Touch = actions::TouchAction::TOUCH_MOUSE;
		up.Index = 0; up.State = actions::TouchAction::TOUCH_UP; up.Position = ReplacementSocket;
		Hud->OnAction(up);
	}
	std::shared_ptr<gui::GuiScrollPanel> TriggerScroll() const
	{
		return std::dynamic_pointer_cast<gui::GuiScrollPanel>(Hud->TryGetChild(1)->TryGetChild(1));
	}
	void Click(const std::shared_ptr<base::GuiElement>& control, bool popup = false)
	{
		ASSERT_TRUE(control); ASSERT_TRUE(control->IsVisible());
		const auto pos = control->GlobalPosition(); const auto size = control->GetSize();
		actions::TouchAction touch; touch.Touch = actions::TouchAction::TOUCH_MOUSE; touch.Index = 0;
		touch.Position = { pos.X + static_cast<int>(size.Width / 2), pos.Y + static_cast<int>(size.Height / 2) };
		for (const auto state : { actions::TouchAction::TOUCH_DOWN, actions::TouchAction::TOUCH_UP }) {
			touch.State = state;
			EXPECT_TRUE(popup ? Popups.OnAction(touch).IsEaten : Hud->OnAction(touch).IsEaten);
		}
	}
	void ClickPopupButton(const std::string& text)
	{
		ASSERT_TRUE(Popups.IsOpen());
		const auto popup = Popups.Top();
		for (unsigned int index = 0; index < 256u; ++index)
		{
			const auto child = popup->TryGetChild(static_cast<unsigned char>(index));
			if (!child) break;
			const auto button = std::dynamic_pointer_cast<gui::GuiButton>(child);
			if (button && button->Text() == text)
			{
				Click(button, true);
				return;
			}
		}
		FAIL() << "Popup button not found: " << text;
	}
	void PublishRig(const io::RigFile& rig)
	{
		auto next = std::make_shared<engine::RigSnapshot>(); next->Revision = Routing->Revision + 1; next->Rig = rig;
		for (size_t index = 0; index < rig.Triggers.size(); ++index) {
			const auto& saved = rig.Triggers[index];
			engine::RigSnapshotTrigger runtime{}; runtime.Id = saved.Id; runtime.RigTriggerIndex = index;
			runtime.Instance = std::make_shared<engine::Trigger>(engine::TriggerParams{});
			next->Triggers.push_back(runtime);
			io::RigFileRouting::TriggerResolution resolved{}; resolved.TriggerIndex = index; resolved.TriggerName = saved.Name;
			for (const auto& input : saved.CaptureInputs.Audio)
				resolved.Sources.push_back({ io::RigFileRouting::SourceKind::Adc, input.Channel, {}, true, input.Monitor });
			next->Graph.Triggers.push_back(resolved);
		}
		Routing = next; Hud->SetRoutingConfig(20u, {}, *Routing);
	}
	std::shared_ptr<const engine::RigSnapshot> Routing;
	std::vector<io::RigFile> Submissions;
	gui::GuiPopupManager Popups;
	std::shared_ptr<gui::GuiHud> Hud;
	std::vector<CableInteraction::Endpoint> Endpoints;
	std::vector<CableInteraction::Cable> Cables;
	utils::Position2d ReplacementSocket{};
};

TEST_F(HudCableInteractionTests, TriggerGripYieldsToOverlappingSettingsAndClearsPressedArtworkOnCancel)
{
	class GripScene : public test::TestScene
	{
	public:
		gui::Workspace& Workspace() { return *_workspace; }
	};
	GripScene scene;
	scene.PauseJobForTest();
	auto& workspace = scene.Workspace();
	gui::WorkspaceTestAccess::ReplaceHud(workspace, Hud);
	Hud->ShowMoveGrips(true);

	std::shared_ptr<gui::GuiMoveGrip> grip;
	utils::Position2d point{};
	for (size_t index = 0; index < Routing->Triggers.size(); ++index)
	{
		const auto candidate = Hud->TriggerGrip(index);
		ASSERT_TRUE(candidate);
		point = candidate->GlobalPosition() + utils::Position2d{ 11, 11 };
		if (Hud->TriggerGripAt(point) == static_cast<int>(index)) { grip = candidate; break; }
	}
	ASSERT_TRUE(grip);
	const auto panel = workspace.MainPanel();
	const auto handle = panel->TryGetChild(1u);
	ASSERT_TRUE(handle);
	panel->SetPosition(panel->Position() + point - (handle->GlobalPosition() + utils::Position2d{ 5, 5 }));
	ASSERT_TRUE(panel->RouteHitTest(panel->GlobalToLocal(point)));
	EXPECT_FALSE(gui::WorkspaceTestAccess::HitMoveGrip(workspace, point));
	panel->SetVisible(false);
	EXPECT_EQ(grip, gui::WorkspaceTestAccess::HitMoveGrip(workspace, point));

	gui::MoveGesture move;
	auto press = test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN, point, 0, test::LeftMouseButtonMask);
	ASSERT_TRUE(move.Press(press, base::DEPTH_STATION, {}, gui::WorkspaceTestAccess::StationControls(workspace), *Hud));
	ASSERT_TRUE(move.Captured());
	EXPECT_EQ(gui::GuiMoveGrip::STATE_DOWN, grip->GestureState());
	move.Cancel();
	EXPECT_EQ(gui::GuiMoveGrip::STATE_NORMAL, grip->GestureState());
}

TEST_F(HudCableInteractionTests, GapButtonSubmitsOnlyTheAcceptedRigAndUnlinksOnNextClick)
{
	std::vector<std::shared_ptr<gui::GuiScrollPanel>> scrolls;
	Layout(Hud, scrolls);
	ASSERT_FALSE(scrolls.empty());
	const auto link = scrolls[0]->Content()->TryGetChild(1);
	ASSERT_TRUE(link);
	EXPECT_EQ(link->GetSize(), (utils::Size2d{20u, 14u}));
	const auto centre = link->GlobalPosition() + utils::Position2d{10, 7};
	EXPECT_EQ(Hud->StereoFeedback(centre), "Link Audio 1/2 as L/R");
	EXPECT_TRUE(Hud->StereoFeedback({-1, -1}).empty());
	Click(link);
	ASSERT_EQ(Submissions.size(), 1u);
	EXPECT_EQ(Submissions[0].StereoLinks, std::vector<unsigned>{0});
	EXPECT_TRUE(Routing->Rig.StereoLinks.empty());
	PublishRig(Submissions[0]);
	scrolls.clear();
	Layout(Hud, scrolls);
	ASSERT_FALSE(scrolls.empty());
	Click(scrolls[0]->Content()->TryGetChild(1));
	ASSERT_EQ(Submissions.size(), 2u);
	EXPECT_TRUE(Submissions.back().StereoLinks.empty());
}

TEST_F(HudCableInteractionTests, AdcCardMonitorTogglesAllBindingsForItsOwnInput)
{
	auto rig = Routing->Rig;
	rig.Triggers[0].CaptureInputs.Audio = {{19u, false}, {1u, true}};
	PublishRig(rig);
	Hud->SetCableRevealHeld(false);
	std::vector<std::shared_ptr<gui::GuiScrollPanel>> scrolls;
	Layout(Hud, scrolls);
	ASSERT_FALSE(scrolls.empty());
	EXPECT_FALSE(gui::GuiHudTestAccess::CableMonitorCenter(*Hud, 19u));
	scrolls[0]->SetScrollOffset(scrolls[0]->MaxScrollOffset());
	const auto card = scrolls[0]->Content()->TryGetChild(2u * 19u);
	ASSERT_TRUE(card);
	const auto button = gui::GuiHudTestAccess::CableMonitorCenter(*Hud, 19u);
	ASSERT_TRUE(button);
	const auto cardPos = card->GlobalPosition() - Hud->GlobalPosition();
	EXPECT_GE(button->X, cardPos.X);
	EXPECT_LT(button->X, cardPos.X + static_cast<int>(card->GetSize().Width / 2u));
	const auto label = card->TryGetChild(0u);
	const auto socket = card->TryGetChild(1u);
	ASSERT_TRUE(label && socket);
	EXPECT_LT(button->Y, cardPos.Y + label->Position().Y);
	EXPECT_EQ(card->GetSize().Width - 8u, label->GetSize().Width);
	EXPECT_EQ(gui::GuiStyle::ControlHeight, card->GetSize().Height);
	EXPECT_EQ(cardPos.Y + socket->Position().Y + static_cast<int>(socket->GetSize().Height / 2u), button->Y);
	EXPECT_TRUE(Hud->CapturesPointer(*button));
	actions::TouchAction touch;
	touch.Touch = actions::TouchAction::TOUCH_MOUSE;
	touch.Index = 0;
	touch.Position = *button;
	touch.State = actions::TouchAction::TOUCH_DOWN;
	EXPECT_TRUE(Hud->OnAction(touch).IsEaten);
	EXPECT_FALSE(Hud->HasCableDrag());
	EXPECT_TRUE(Submissions.empty());
	touch.State = actions::TouchAction::TOUCH_UP;
	EXPECT_TRUE(Hud->OnAction(touch).IsEaten);
	ASSERT_EQ(1u, Submissions.size());
	const std::vector<io::RigFile::AudioInput> expected{{19u, true}};
	EXPECT_EQ(expected, Submissions.front().Triggers[11].CaptureInputs.Audio);
	const std::vector<io::RigFile::AudioInput> shared{{19u, true}, {1u, true}};
	EXPECT_EQ(shared, Submissions.front().Triggers[0].CaptureInputs.Audio);
	EXPECT_FALSE(Routing->Rig.Triggers[11].CaptureInputs.Audio.front().Monitor);

	PublishRig(Submissions.front());
	touch.State = actions::TouchAction::TOUCH_DOWN;
	EXPECT_TRUE(Hud->OnAction(touch).IsEaten);
	touch.State = actions::TouchAction::TOUCH_UP;
	EXPECT_TRUE(Hud->OnAction(touch).IsEaten);
	ASSERT_EQ(2u, Submissions.size());
	EXPECT_EQ(rig.Triggers[0].CaptureInputs.Audio, Submissions.back().Triggers[0].CaptureInputs.Audio);
	EXPECT_EQ(rig.Triggers[11].CaptureInputs.Audio, Submissions.back().Triggers[11].CaptureInputs.Audio);

	Hud->SetSize({2600u, 800u});
	scrolls.clear();
	Layout(Hud, scrolls);
	ASSERT_FALSE(scrolls.empty());
	ASSERT_EQ(0, scrolls[0]->MaxScrollOffset());
	EXPECT_TRUE(gui::GuiHudTestAccess::CableMonitorCenter(*Hud, 19u));
}

TEST_F(HudCableInteractionTests, ActiveCableDragUsesMovedInputSocketsThroughCollapseAndResize)
{
	gui::GuiMainPanelParams params; params.SelectionOnly = true; params.Size = {1200u, 800u};
	auto selection = std::make_shared<gui::GuiMainPanel>(params); selection->Init();
	Hud->SetTopPanelLayout(selection->TopPanelLayout());
	std::vector<std::shared_ptr<gui::GuiScrollPanel>> scrolls; Layout(Hud, scrolls);
	ASSERT_EQ(2u, scrolls.size());
	const auto sourceCard = scrolls[0]->Content()->TryGetChild(2u * 19u); ASSERT_TRUE(sourceCard);
	scrolls[0]->SetScrollOffset(scrolls[0]->MaxScrollOffset());
	gui::GuiHudTestAccess::ReadCableGeometry(*Hud, Endpoints, Cables); ASSERT_EQ(1u, Cables.size());
	const auto oldSource = Cables.front().Start.Position;
	BeginBodyDrag(); ASSERT_TRUE(Hud->HasCableDrag());
	selection->SetViewportSize({640u, 800u});
	Hud->SetTopPanelLayout(selection->TopPanelLayout()); Hud->SetSize({640u, 800u});
	selection->SetExpanded(false);
	for (int frame = 0; frame < 12; ++frame)
	{
		selection->AdvanceAnimation(0.01f); Hud->SetTopPanelLayout(selection->TopPanelLayout());
		scrolls[0]->SetScrollOffset(scrolls[0]->MaxScrollOffset());
		gui::GuiHudTestAccess::ReadCableGeometry(*Hud, Endpoints, Cables);
		EXPECT_TRUE(Hud->HasCableDrag());
		EXPECT_EQ(sourceCard, scrolls[0]->Content()->TryGetChild(2u * 19u));
		ASSERT_EQ(1u, Cables.size());
		EXPECT_EQ(42u, Cables.front().Route.Revision);
		EXPECT_EQ(11u, Cables.front().Route.TriggerIndex);
		EXPECT_EQ(19u, Cables.front().Start.Source->AdcChannel);
		for (const auto& endpoint : Endpoints)
			if (endpoint.Source)
			{
				ASSERT_TRUE(endpoint.HitBounds);
				EXPECT_TRUE(endpoint.HitBounds->Contains(endpoint.Position));
			}
	}
	const auto replacement = std::find_if(Endpoints.begin(), Endpoints.end(), [](const auto& endpoint) {
		return endpoint.Source && endpoint.Source->AdcChannel == 18u;
	});
	ASSERT_NE(Endpoints.end(), replacement);
	EXPECT_FALSE(oldSource == Cables.front().Start.Position);
	const auto oldHit = CableInteraction::HitEndpoint(Endpoints, oldSource, 14.0f);
	EXPECT_FALSE(oldHit.has_value()); // The former socket location is outside the resized window.
	ReplacementSocket = replacement->Position;
	MoveToReplacement(1u); Release();
	ASSERT_EQ(1u, Submissions.size());
	EXPECT_EQ((std::vector<unsigned int>{18u}), Submissions.back().Triggers[11].CaptureInputs.AudioChannels());
	EXPECT_FALSE(Hud->HasCableDrag());
}

TEST(GuiMainPanel, PageGuardCanVetoUserNavigationAndProgrammaticNavigationBypassesIt)
{
	gui::GuiMainPanelParams params;
	params.Size = {800u, 600u};
	auto panel = std::make_shared<gui::GuiMainPanel>(params);
	panel->Init();
	unsigned int requests = 0u;
	panel->SetPageChangeGuard([&](gui::SettingsPage current, gui::SettingsPage requested) {
		++requests;
		EXPECT_EQ(gui::SettingsPage::Timing, current);
		EXPECT_EQ(gui::SettingsPage::Audio, requested);
		return false;
	});

	actions::GuiAction request;
	request.Index = 1u;
	request.ElementType = actions::GuiAction::ACTIONELEMENT_RADIO;
	request.Data = actions::GuiAction::GuiInt{static_cast<int>(gui::SettingsPage::Audio)};
	EXPECT_TRUE(panel->OnAction(request).IsEaten);
	EXPECT_EQ(1u, requests);
	EXPECT_EQ(gui::SettingsPage::Timing, panel->Page());

	panel->SetPage(gui::SettingsPage::Midi);
	EXPECT_EQ(gui::SettingsPage::Midi, panel->Page());
	EXPECT_EQ(1u, requests);
}

TEST_F(HudCableInteractionTests, PointerClearingCancelsClippedBodyDragWithoutSubmittingEdit)
{
	BeginBodyDrag(); ASSERT_TRUE(Hud->HasCableDrag());
	MoveToReplacement(1u); EXPECT_TRUE(Hud->HasCableDrag());
	Hud->ClearPointerState(); EXPECT_FALSE(Hud->HasCableDrag());
	Release(); EXPECT_TRUE(Submissions.empty());
}

TEST_F(HudCableInteractionTests, ZeroButtonMoveCancelsClippedBodyDragInEditorHudPath)
{
	Hud->SetLoopEditorMode(true);
	BeginBodyDrag(); ASSERT_TRUE(Hud->HasCableDrag());
	MoveToReplacement(0u); EXPECT_FALSE(Hud->HasCableDrag());
	Release(); EXPECT_TRUE(Submissions.empty());
}

TEST_F(HudCableInteractionTests, PedalPressWinsOverSocketRadiusWhileSocketCentreRemainsDraggable)
{
	unsigned int admittedEdges = 0u;
	gui::GuiHudParams params; params.Size = { 1200u, 800u };
	params.AcceptTriggerInput = [&](std::uint64_t revision) {
		EXPECT_EQ(Routing->Revision, revision); ++admittedEdges; return true;
	};
	Hud = std::make_shared<gui::GuiHud>(params);
	Hud->SetRoutingConfig(20u, {}, *Routing); Hud->Init();
	std::vector<std::shared_ptr<gui::GuiScrollPanel>> scrolls; Layout(Hud, scrolls);
	for (const bool editorMode : { false, true })
	{
		// Each mode gets an idle runtime: queued pedal edges correctly block
		// routing edits until the audio boundary consumes them.
		const unsigned char triggerIndex = editorMode ? 1u : 0u;
		const auto card = TriggerScroll()->Content()->TryGetChild(triggerIndex);
		ASSERT_TRUE(card);
		const auto pedal = card->TryGetChild(2);
		ASSERT_TRUE(pedal);
		Hud->SetLoopEditorMode(editorMode);
		gui::GuiHudTestAccess::ReadCableGeometry(*Hud, Endpoints, Cables);
		const auto output = std::find_if(Endpoints.begin(), Endpoints.end(), [triggerIndex](const auto& endpoint) {
			return endpoint.Kind == CableInteraction::EndpointKind::TriggerOutput && endpoint.TriggerIndex == triggerIndex;
		});
		ASSERT_NE(Endpoints.end(), output);
		actions::TouchAction touch; touch.Touch = actions::TouchAction::TOUCH_MOUSE; touch.Index = 0u;
		touch.Position = output->Position; touch.State = actions::TouchAction::TOUCH_DOWN;
		ASSERT_TRUE(Routing->Triggers[triggerIndex].Instance->CanApplyCaptureRouting());
		EXPECT_TRUE(Hud->OnAction(touch).IsEaten); EXPECT_TRUE(Hud->HasCableDrag());
		Hud->ClearPointerState(); EXPECT_FALSE(Hud->HasCableDrag());
		// Deliberately overlap the socket radius, independently of the visual layout.
		pedal->SetPosition({output->Position.X - card->GlobalPosition().X + 8, pedal->Position().Y});
		touch.Position = pedal->GlobalPosition() + utils::Position2d{2, 4};
		ASSERT_TRUE(CableInteraction::HitTest(*output, touch.Position, 14.0f));
		touch.State = actions::TouchAction::TOUCH_DOWN;
		const auto result = Hud->OnAction(touch);
		EXPECT_TRUE(result.IsEaten); EXPECT_EQ(pedal, result.ActiveElement.lock());
		EXPECT_FALSE(Hud->HasCableDrag());
		touch.State = actions::TouchAction::TOUCH_UP;
		EXPECT_TRUE(Hud->OnAction(touch).IsEaten); EXPECT_FALSE(Hud->HasCableDrag());
		EXPECT_FALSE(Routing->Triggers[triggerIndex].Instance->CanApplyCaptureRouting());
	}
	EXPECT_EQ(4u, admittedEdges);
}

TEST_F(HudCableInteractionTests, LabelClickOpensRawDraftOnReleaseAndOwnsBusyOrMovedGestures)
{
	const auto card = TriggerScroll()->Content()->TryGetChild(0);
	const auto rename = std::dynamic_pointer_cast<gui::GuiTriggerRename>(card->TryGetChild(4));
	ASSERT_TRUE(rename);
	const auto label = rename->TryGetChild(1);
	const auto editor = std::dynamic_pointer_cast<gui::GuiTextBox>(rename->TryGetChild(2));
	ASSERT_TRUE(label); ASSERT_TRUE(editor);
	actions::TouchAction touch; touch.Touch = actions::TouchAction::TOUCH_MOUSE; touch.Index = 0u;
	touch.Position = label->GlobalPosition() + utils::Position2d{10, 10};
	const auto press = [&]() { touch.State = actions::TouchAction::TOUCH_DOWN; return Hud->OnAction(touch); };
	const auto release = [&]() { touch.State = actions::TouchAction::TOUCH_UP; return Hud->OnAction(touch); };
	EXPECT_EQ(Hud, press().ActiveElement.lock()); EXPECT_FALSE(rename->Active());
	EXPECT_TRUE(release().IsEaten); EXPECT_TRUE(rename->Active());
	EXPECT_EQ(Routing->Rig.Triggers[0].Name, editor->Text());
	rename->Cancel();
	EXPECT_TRUE(press().IsEaten);
	actions::TouchMoveAction move; move.Touch = actions::TouchAction::TOUCH_MOUSE; move.MouseButtonsDown = 1u;
	move.Position = touch.Position + utils::Position2d{10, 0}; EXPECT_TRUE(Hud->OnAction(move).IsEaten);
	move.Position = touch.Position; Hud->OnAction(move);
	EXPECT_TRUE(release().IsEaten); EXPECT_FALSE(rename->Active());
	Routing->Triggers[0].Instance->QueueExternalControlAction(true, true, touch, Routing->Revision);
	EXPECT_TRUE(press().IsEaten); EXPECT_TRUE(release().IsEaten); EXPECT_FALSE(rename->Active());
	EXPECT_FALSE(Hud->HasCableDrag());
	EXPECT_TRUE(press().IsEaten); Hud->ClearPointerState();
	EXPECT_TRUE(release().IsEaten); EXPECT_FALSE(rename->Active());
	Hud->SetVisible(false); EXPECT_FALSE(press().IsEaten); EXPECT_FALSE(rename->Active());
}

TEST_F(HudCableInteractionTests, ClippedBodyReconnectPreservesOriginalTriggerAndStaleRevisionCancels)
{
	BeginBodyDrag(); ASSERT_TRUE(Hud->HasCableDrag()); MoveToReplacement(1u); Release();
	ASSERT_EQ(1u, Submissions.size());
	EXPECT_EQ((std::vector<unsigned int>{ 1u }), Submissions.front().Triggers[11].CaptureInputs.AudioChannels());
	EXPECT_EQ(Routing->Rig.Triggers[11].Id, Submissions.front().Triggers[11].Id);
	for (size_t index = 0; index < 11; ++index) EXPECT_TRUE(Submissions.front().Triggers[index].CaptureInputs.Audio.empty());
	Submissions.clear(); BeginBodyDrag(); ASSERT_TRUE(Hud->HasCableDrag());
	auto replacement = *Routing; ++replacement.Revision;
	replacement.Rig.Triggers[11].Id = "replacement-trigger";
	Hud->SetRoutingConfig(20u, {}, replacement); EXPECT_FALSE(Hud->HasCableDrag());
	Release(); EXPECT_TRUE(Submissions.empty());
}

TEST_F(HudCableInteractionTests, AddTriggerRevealsPublishedCardAfterResizeAndSupportsEmptyList)
{
	Hud->SetSize({ 640, 320 }); auto scroll = TriggerScroll(); ASSERT_TRUE(scroll);
	scroll->SetScrollOffset(scroll->MaxScrollOffset());
	Click(Hud->TryGetChild(1)->TryGetChild(2));
	ASSERT_EQ(1u, Submissions.size()); ASSERT_EQ(13u, Submissions.back().Triggers.size());
	EXPECT_FALSE(Submissions.back().Triggers.back().Id.empty());
	const auto added = Submissions.back(); PublishRig(added); scroll = TriggerScroll();
	ASSERT_TRUE(scroll->Content()->TryGetChild(12)); EXPECT_FALSE(scroll->Content()->TryGetChild(13));
	EXPECT_EQ(scroll->MaxScrollOffset(), scroll->ScrollOffset());
	const auto beforeExpand = scroll->ScrollOffset();
	Hud->SetSize({ 1200, 800 });
	EXPECT_EQ((std::min)(beforeExpand, scroll->MaxScrollOffset()), scroll->ScrollOffset());
	io::RigFile empty = added; empty.Triggers.clear(); PublishRig(empty); Submissions.clear();
	EXPECT_FALSE(TriggerScroll()->Content()->TryGetChild(0));
	Click(Hud->TryGetChild(1)->TryGetChild(2)); ASSERT_EQ(1u, Submissions.size());
	ASSERT_EQ(1u, Submissions.back().Triggers.size()); const auto first = Submissions.back(); PublishRig(first);
	EXPECT_TRUE(TriggerScroll()->Content()->TryGetChild(0));
}

TEST_F(HudCableInteractionTests, SupportedCompactProfileKeepsSourcesAndTriggerActionsReachable)
{
	Hud->SetRoutingConfig(1u, { "Agjpq long MIDI device" }, *Routing);
	Hud->SetSize({ 400u, 240u });
	std::vector<std::shared_ptr<gui::GuiScrollPanel>> scrolls; Layout(Hud, scrolls);
	auto scroll = TriggerScroll(); ASSERT_TRUE(scroll);
	unsigned int sourceRows = 0;
	for (const auto& sourceScroll : scrolls) {
		const auto card = sourceScroll->Content() ? sourceScroll->Content()->TryGetChild(0) : nullptr;
		if (!card || sourceScroll == scroll) continue;
		++sourceRows;
		EXPECT_GE(sourceScroll->GetSize().Width, 80u);
		EXPECT_GE(card->GetSize().Width, 80u);
		EXPECT_GE(card->GlobalPosition().X, sourceScroll->GlobalPosition().X);
		EXPECT_LE(card->GlobalPosition().X + static_cast<int>(card->GetSize().Width),
			sourceScroll->GlobalPosition().X + static_cast<int>(sourceScroll->GetSize().Width));
	}
	EXPECT_EQ(2u, sourceRows);
	EXPECT_GE(scroll->GetSize().Height, 64u); // Compact rail yields its header to the pedal viewport below Inputs.
	scroll->SetScrollOffset(0);
	const auto first = scroll->Content()->TryGetChild(0); ASSERT_TRUE(first);
	// The taller name row can clip a card in this compact viewport; scrolling
	// still exposes its controls. Verify the first card intersects the viewport.
	EXPECT_LE(first->GlobalPosition().Y, scroll->GlobalPosition().Y + static_cast<int>(scroll->GetSize().Height));
	EXPECT_GE(first->GlobalPosition().Y + static_cast<int>(first->GetSize().Height), scroll->GlobalPosition().Y);
	EXPECT_TRUE(Hud->TryGetChild(1)->TryGetChild(2)->IsVisible());
	const auto close = gui::GuiHudTestAccess::TriggerClose(*Hud, 0u);
	Click(close); ASSERT_TRUE(Popups.IsOpen());
	const auto popup = Popups.Top();
	EXPECT_GE(popup->Position().X, 0); EXPECT_GE(popup->Position().Y, 0);
	EXPECT_LE(popup->Position().X + static_cast<int>(popup->GetSize().Width), 400);
	EXPECT_LE(popup->Position().Y + static_cast<int>(popup->GetSize().Height), 240);
	ClickPopupButton("Cancel"); EXPECT_FALSE(Popups.IsOpen()); EXPECT_TRUE(Submissions.empty());
	Click(close); ASSERT_TRUE(Popups.IsOpen()); ClickPopupButton("Delete");
	ASSERT_EQ(1u, Submissions.size()); EXPECT_EQ(11u, Submissions.back().Triggers.size());
	const auto removed = Submissions.back(); PublishRig(removed); Submissions.clear();
	Click(Hud->TryGetChild(1)->TryGetChild(2));
	ASSERT_EQ(1u, Submissions.size()); EXPECT_EQ(12u, Submissions.back().Triggers.size());
	const auto appended = Submissions.back(); PublishRig(appended); scroll = TriggerScroll();
	EXPECT_EQ(scroll->MaxScrollOffset(), scroll->ScrollOffset());
}

TEST_F(HudCableInteractionTests, DeleteConfirmationSubmitsOnlySelectedTriggerAndClampsPublishedList)
{
	Hud->SetSize({ 640, 320 }); auto scroll = TriggerScroll(); ASSERT_TRUE(scroll);
	scroll->SetScrollOffset(0);
	const auto close = gui::GuiHudTestAccess::TriggerClose(*Hud, 0u);
	Click(close); ASSERT_TRUE(Popups.IsOpen()); EXPECT_EQ(Hud, Popups.OwnerOfTop());
	ClickPopupButton("Cancel"); EXPECT_FALSE(Popups.IsOpen()); EXPECT_TRUE(Submissions.empty());
	Click(close); ASSERT_TRUE(Popups.IsOpen()); scroll->SetScrollOffset(scroll->MaxScrollOffset());
	ClickPopupButton("Delete"); EXPECT_FALSE(Popups.IsOpen());
	ASSERT_EQ(1u, Submissions.size()); ASSERT_EQ(11u, Submissions.back().Triggers.size());
	EXPECT_EQ(Routing->Rig.Triggers[1].Id, Submissions.back().Triggers.front().Id);
	EXPECT_EQ((std::vector<unsigned int>{ 19u }), Submissions.back().Triggers.back().CaptureInputs.AudioChannels());
	const auto removed = Submissions.back(); PublishRig(removed); scroll = TriggerScroll();
	EXPECT_EQ(scroll->MaxScrollOffset(), scroll->ScrollOffset());
	EXPECT_FALSE(scroll->Content()->TryGetChild(11));
	const auto beforeShrink = scroll->ScrollOffset();
	Hud->SetSize({ 320, 180 }); EXPECT_EQ(beforeShrink, scroll->ScrollOffset());
}

class CableInteractionTests : public ::testing::Test
{
protected:
	static io::RigFile Rig()
	{
		auto rig = io::RigFile::FromStream(std::stringstream(io::RigFile::DefaultJson)).value();
		rig.Triggers.clear();
		rig.Triggers.resize(2u);
		rig.Triggers[0].Id = "trigger-1-id";
		rig.Triggers[0].Name = "Trigger-1";
		rig.Triggers[0].CaptureInputs.Audio = { {1u} };
		rig.User.Midi.Devices = { { "Keys", true, "Keys" } };
		rig.Triggers[0].CaptureInputs.Midi = { "Keys" };
		rig.Triggers[0].StationTarget = "A";
		rig.Triggers[1].Name = "Trigger-2";
		rig.Triggers[1].Id = "trigger-2-id";
		rig.Triggers[1].StationTarget.reset();
		return rig;
	}

	static CableInteraction::Endpoint Adc(unsigned int channel, int x, int y, bool available = true)
	{
		return { CableInteraction::EndpointKind::AdcSource, { x, y }, {}, {}, {},
			io::RigFileRouting::Source{ io::RigFileRouting::SourceKind::Adc, channel, {}, available }, available };
	}

	static CableInteraction::Endpoint Input(size_t trigger, int x, int y)
	{
		return { CableInteraction::EndpointKind::TriggerInput, { x, y }, trigger };
	}

	static CableInteraction::Endpoint Midi(std::string device, int x, int y, bool available = true)
	{
		return { CableInteraction::EndpointKind::MidiSource, { x, y }, {}, {}, {},
			io::RigFileRouting::Source{ io::RigFileRouting::SourceKind::Midi, 0u, std::move(device), available }, available };
	}
};

TEST_F(CableInteractionTests, LinkedAdcDragMovesAndDetachesTheWholePairInBothDirections)
{
	auto rig = Rig();
	rig.Triggers[0].CaptureInputs.Audio = { {0u, true}, {1u, false} };
	rig.StereoLinks = { 0u, 2u };
	auto normalized = io::RigFile::Normalize(rig);
	ASSERT_TRUE(normalized);

	for (const auto side : { 0u, 1u })
	{
		CableInteraction::Drag drag;
		drag.Route = { 7u, 0u, CableInteraction::RouteKind::Capture, side };
		drag.MovingEnd = CableInteraction::End::Start;
		drag.Fixed = Input(0u, 10, 10);
		drag.OriginalSource = io::RigFileRouting::Source{ io::RigFileRouting::SourceKind::Adc, side, {}, true };
		drag.Snap = Adc(2u + side, 20, 20);
		const auto moved = CableInteraction::ReleaseToCandidate(drag, *normalized);
		ASSERT_TRUE(moved.Changed);
		ASSERT_TRUE(moved.Candidate);
		EXPECT_EQ((std::vector<unsigned int>{2u, 3u}), moved.Candidate->Triggers[0].CaptureInputs.AudioChannels());
		EXPECT_TRUE(moved.Candidate->Triggers[0].CaptureInputs.Audio[0].Monitor);
	}

	CableInteraction::Drag reverse;
	reverse.Route = { 7u, 0u, CableInteraction::RouteKind::Capture, 0u };
	reverse.Fixed = Input(0u, 10, 10);
	reverse.MovingEnd = CableInteraction::End::Start;
	reverse.Snap = CableInteraction::Endpoint{};
	reverse.Snap->Source = io::RigFileRouting::Source{io::RigFileRouting::SourceKind::Adc, 3u, {}, true};
	const auto added = CableInteraction::ReleaseToCandidate(reverse, *normalized);
	ASSERT_TRUE(added.Candidate);
	EXPECT_EQ(added.Candidate->Triggers[0].CaptureInputs.AudioChannels(), (std::vector<unsigned>{0, 1, 2, 3}));

	CableInteraction::Drag detach;
	detach.Route = { 7u, 0u, CableInteraction::RouteKind::Capture, 1u };
	detach.MovingEnd = CableInteraction::End::Finish;
	detach.Fixed.Source = io::RigFileRouting::Source{ io::RigFileRouting::SourceKind::Adc, 1u, {}, true };
	detach.OriginalSource = detach.Fixed.Source;
	const auto removed = CableInteraction::ReleaseToCandidate(detach, *normalized);
	ASSERT_TRUE(removed.Changed);
	ASSERT_TRUE(removed.Candidate);
	EXPECT_TRUE(removed.Candidate->Triggers[0].CaptureInputs.Audio.empty());
}

TEST_F(CableInteractionTests, SpreadPlacesSingleAtCentreAndManyAtInclusiveEnds)
{
	EXPECT_TRUE(CableInteraction::Spread(10, 30, 0u).empty());
	EXPECT_EQ((std::vector<int>{ 20 }), CableInteraction::Spread(10, 30, 1u));
	EXPECT_EQ((std::vector<int>{ 10, 20, 30 }), CableInteraction::Spread(10, 30, 3u));
}

TEST_F(CableInteractionTests, EndpointHitTestingUsesLargerCircularTargetAndNearestWins)
{
	const std::vector<CableInteraction::Endpoint> endpoints{ Adc(0u, 0, 0), Adc(1u, 8, 0) };
	EXPECT_TRUE(CableInteraction::HitTest(endpoints[0], { 3, 4 }, 5.0f));
	EXPECT_FALSE(CableInteraction::HitTest(endpoints[0], { 6, 0 }, 5.0f));
	EXPECT_EQ(1u, CableInteraction::HitEndpoint(endpoints, { 7, 0 }, 10.0f).value());
}

TEST_F(CableInteractionTests, CableBodyHitAndClosestEndUseScreenSpace)
{
	CableInteraction::Cable cable{ {}, Adc(0u, 0, 0), Input(0u, 100, 0) };
	EXPECT_EQ(0u, CableInteraction::HitCable(std::span(&cable, 1u), { 31, 19 }, 2.0f).value());
	EXPECT_FALSE(CableInteraction::HitCable(std::span(&cable, 1u), { 50, 0 }, 5.0f).has_value());
	EXPECT_EQ(CableInteraction::End::Start, CableInteraction::ClosestEnd(cable, { 20, 0 }));
	EXPECT_EQ(CableInteraction::End::Finish, CableInteraction::ClosestEnd(cable, { 80, 0 }));
}

TEST_F(CableInteractionTests, ContinuationMarkersAreDecorativeAndCannotSnap)
{
	auto source = Adc(2u, 10, 10);
	source.Continuation = true;
	EXPECT_FALSE(CableInteraction::HitTest(source, { 10, 10 }, 14.0f));
	EXPECT_FALSE(CableInteraction::HitEndpoint(std::span(&source, 1u), { 10, 10 }, 14.0f));
	const CableInteraction::Cable cable{ {}, source, Input(0u, 100, 100) };
	EXPECT_FALSE(CableInteraction::HitCableEnd(std::span(&cable, 1u), { 10, 10 }, 14.0f));
	CableInteraction::Drag drag{ { 4u, 0u, CableInteraction::RouteKind::Capture },
		CableInteraction::End::Start, Input(0u, 100, 100), {}, { 10, 10 }, {} };
	EXPECT_FALSE(CableInteraction::Compatible(drag, source, Rig()));
	EXPECT_FALSE(CableInteraction::NearestViable(drag, { source }, Rig(), 14.0f));
}

TEST_F(CableInteractionTests, CurveControlsPreserveCaptureAndStationTangents)
{
	const auto capture = CableInteraction::CurveControls(CableInteraction::RouteKind::Capture, { 0, 0 }, { 100, 0 });
	EXPECT_FLOAT_EQ(0.0f, capture[1].x);
	EXPECT_FLOAT_EQ(50.0f, capture[1].y);
	EXPECT_FLOAT_EQ(50.0f, capture[2].x);
	EXPECT_FLOAT_EQ(0.0f, capture[2].y);
	const auto midpoint = CableInteraction::EvaluateCurve(capture, 0.5f);
	EXPECT_FLOAT_EQ(31.25f, midpoint.x);
	EXPECT_FLOAT_EQ(18.75f, midpoint.y);
	const auto station = CableInteraction::CurveControls(CableInteraction::RouteKind::Station, { 100, 0 }, { 0, 100 });
	EXPECT_FLOAT_EQ(50.0f, station[1].x);
	EXPECT_FLOAT_EQ(0.0f, station[1].y);
	EXPECT_FLOAT_EQ(0.0f, station[2].x);
	EXPECT_FLOAT_EQ(50.0f, station[2].y);
	CableInteraction::Cable cable{ { 0, 0, CableInteraction::RouteKind::Station },
		{ CableInteraction::EndpointKind::TriggerOutput, { 100, 0 } },
		{ CableInteraction::EndpointKind::Station, { 0, 100 } } };
	EXPECT_TRUE(CableInteraction::HitCable(std::span(&cable, 1u), { 31, 31 }, 2.0f));
	EXPECT_FALSE(CableInteraction::HitCable(std::span(&cable, 1u), { 50, 50 }, 5.0f));
}

TEST_F(CableInteractionTests, SocketHitAndSnapRadiusCannotEscapeContentClip)
{
	auto source = Adc(2u, 10, 10);
	source.HitBounds = utils::Rect2d{ 2, 8, 100, 100 };
	EXPECT_FALSE(CableInteraction::HitTest(source, { 10, 7 }, 14.0f));
	EXPECT_TRUE(CableInteraction::HitTest(source, { 10, 8 }, 14.0f));
	EXPECT_FALSE(CableInteraction::HitEndpoint(std::span(&source, 1u), { 10, 7 }, 14.0f));
	const CableInteraction::Cable cable{ {}, source, Input(0u, 100, 100) };
	EXPECT_FALSE(CableInteraction::HitCableEnd(std::span(&cable, 1u), { 10, 7 }, 14.0f));
	CableInteraction::Drag drag{ { 4u, 0u, CableInteraction::RouteKind::Capture, 0u },
		CableInteraction::End::Start, Input(0u, 100, 100), {}, { 10, 7 }, {} };
	EXPECT_FALSE(CableInteraction::NearestViable(drag, { source }, Rig(), 14.0f));
	CableInteraction::Update(drag, { 10, 8 }, { source }, Rig(), 14.0f, 5.0f);
	ASSERT_TRUE(drag.Snap);
	CableInteraction::Update(drag, { 10, 7 }, { source }, Rig(), 14.0f, 5.0f);
	EXPECT_FALSE(drag.Snap);
	source.HitBounds = utils::Rect2d{};
	EXPECT_FALSE(CableInteraction::HitTest(source, source.Position, 14.0f));
}

TEST_F(CableInteractionTests, RelatedFindsOnlyCablesAttachedToTheHoveredEndpoint)
{
	CableInteraction::Cable capture{ {}, Adc(1u, 0, 0), Input(0u, 100, 0) };
	CableInteraction::Cable station{ { 0u, 0u, CableInteraction::RouteKind::Station, 0u },
		{ CableInteraction::EndpointKind::TriggerOutput, { 0, 0 }, 0u },
		{ CableInteraction::EndpointKind::Station, { 100, 0 }, {}, 1u, "B" } };

	EXPECT_TRUE(CableInteraction::Related(capture, Adc(1u, 0, 0)));
	EXPECT_FALSE(CableInteraction::Related(capture, Adc(2u, 0, 0)));
	EXPECT_TRUE(CableInteraction::Related(capture, Input(0u, 100, 0)));
	EXPECT_FALSE(CableInteraction::Related(capture, Input(1u, 100, 0)));
	EXPECT_TRUE(CableInteraction::Related(station,
		{ CableInteraction::EndpointKind::TriggerOutput, { 0, 0 }, 0u }));
	EXPECT_TRUE(CableInteraction::Related(station,
		{ CableInteraction::EndpointKind::Station, { 100, 0 }, {}, 1u, "B" }));
}

TEST_F(CableInteractionTests, CompatibilityIsDirectionalAvailableAndExcludesDuplicateCapture)
{
	auto rig = Rig();
	CableInteraction::Drag drag{ { 4u, 0u, CableInteraction::RouteKind::Capture, 0u },
		CableInteraction::End::Start, Input(0u, 100, 0), {}, { 0, 0 }, {} };
	EXPECT_FALSE(CableInteraction::Compatible(drag, Adc(1u, 0, 0), rig));
	EXPECT_TRUE(CableInteraction::Compatible(drag, Adc(2u, 0, 0), rig));
	EXPECT_FALSE(CableInteraction::Compatible(drag, Adc(2u, 0, 0, false), rig));
	EXPECT_FALSE(CableInteraction::Compatible(drag, Input(0u, 0, 0), rig));
	drag.OriginalSource = Adc(1u, 0, 0).Source;
	EXPECT_TRUE(CableInteraction::Compatible(drag, Adc(1u, 0, 0), rig));
}

TEST_F(CableInteractionTests, NearestSnapChoosesOnlyViableEndpoint)
{
	auto rig = Rig();
	CableInteraction::Drag drag{ { 4u, 0u, CableInteraction::RouteKind::Capture, 0u },
		CableInteraction::End::Start, Input(0u, 100, 0), {}, { 3, 0 }, {} };
	const std::vector<CableInteraction::Endpoint> endpoints{ Adc(1u, 2, 0), Adc(2u, 8, 0), Adc(3u, 12, 0) };
	EXPECT_EQ(1u, CableInteraction::NearestViable(drag, endpoints, rig, 20.0f).value());
}

TEST_F(CableInteractionTests, HysteresisRetainsSnapUntilOuterRadiusIsExceeded)
{
	auto rig = Rig();
	CableInteraction::Drag drag{ { 4u, 0u, CableInteraction::RouteKind::Capture, 0u },
		CableInteraction::End::Start, Input(0u, 100, 0), {}, { 0, 0 }, {} };
	const std::vector<CableInteraction::Endpoint> endpoints{ Adc(2u, 10, 0), Adc(3u, 35, 0) };
	CableInteraction::Update(drag, { 10, 0 }, endpoints, rig, 10.0f, 5.0f);
	ASSERT_TRUE(drag.Snap.has_value());
	CableInteraction::Update(drag, { 24, 0 }, endpoints, rig, 10.0f, 5.0f);
	EXPECT_EQ(10, drag.Snap->Position.X);
	CableInteraction::Update(drag, { 35, 0 }, endpoints, rig, 10.0f, 5.0f);
	EXPECT_EQ(35, drag.Snap->Position.X);
}

TEST_F(CableInteractionTests, HysteresisUsesCurrentSocketGeometryAndDropsHiddenSockets)
{
	CableInteraction::Drag drag{ { 4u, 0u, CableInteraction::RouteKind::Capture, 0u },
		CableInteraction::End::Start, Input(0u, 100, 100), {}, { 10, 10 }, {} };
	auto source = Adc(2u, 10, 10);
	CableInteraction::Update(drag, { 10, 10 }, { source }, Rig(), 14.0f, 5.0f);
	ASSERT_TRUE(drag.Snap);
	source.Position = { 20, 10 };
	CableInteraction::Update(drag, { 10, 10 }, { source }, Rig(), 14.0f, 5.0f);
	ASSERT_TRUE(drag.Snap);
	EXPECT_EQ(20, drag.Snap->Position.X);
	source.HitBounds = utils::Rect2d{ 15, 0, 100, 100 };
	CableInteraction::Update(drag, { 10, 10 }, { source }, Rig(), 14.0f, 5.0f);
	EXPECT_FALSE(drag.Snap);
	CableInteraction::Update(drag, { 20, 10 }, { source }, Rig(), 14.0f, 5.0f);
	ASSERT_TRUE(drag.Snap);
	CableInteraction::Update(drag, { 20, 10 }, {}, Rig(), 14.0f, 5.0f);
	EXPECT_FALSE(drag.Snap);
}

TEST_F(CableInteractionTests, PreviewLeavesOriginalCableUntouchedAndCancelClearsOnlyDrag)
{
	CableInteraction::Drag drag{ {}, CableInteraction::End::Start, Input(0u, 100, 20), {}, { 30, 40 }, {} };
	const auto preview = CableInteraction::Preview(drag);
	EXPECT_EQ(30, preview.first.X);
	EXPECT_EQ(100, preview.second.X);
	std::optional<CableInteraction::Drag> state = drag;
	CableInteraction::Cancel(state);
	EXPECT_FALSE(state.has_value());
}

TEST_F(CableInteractionTests, ReleaseEmptySpaceRemovesCaptureAndSnapReplacesIt)
{
	auto rig = Rig();
	CableInteraction::Drag drag{ { 4u, 0u, CableInteraction::RouteKind::Capture, 0u },
		CableInteraction::End::Start, Input(0u, 100, 0), Adc(1u, 0, 0).Source, { 0, 0 }, {} };
	auto removed = CableInteraction::ReleaseToCandidate(drag, rig);
	ASSERT_TRUE(removed.Candidate.has_value());
	EXPECT_TRUE(removed.Candidate->Triggers[0].CaptureInputs.Audio.empty());
	EXPECT_EQ("trigger-1-id", removed.Candidate->Triggers[0].Id);
	drag.Snap = Adc(2u, 0, 0);
	auto replaced = CableInteraction::ReleaseToCandidate(drag, rig);
	ASSERT_TRUE(replaced.Candidate.has_value());
	EXPECT_EQ((std::vector<unsigned int>{ 2u }), replaced.Candidate->Triggers[0].CaptureInputs.AudioChannels());
	EXPECT_EQ("trigger-1-id", replaced.Candidate->Triggers[0].Id);
}

TEST_F(CableInteractionTests, ReleaseSourceToTriggerCreatesCaptureRoute)
{
	auto rig = Rig();
	CableInteraction::Drag drag{ { 4u, static_cast<size_t>(-1), CableInteraction::RouteKind::Capture, 0u },
		CableInteraction::End::Finish, Adc(3u, 0, 0), {}, { 100, 0 }, Input(1u, 100, 0) };
	auto release = CableInteraction::ReleaseToCandidate(drag, rig);
	ASSERT_TRUE(release.Candidate.has_value());
	EXPECT_EQ((std::vector<unsigned int>{ 3u }), release.Candidate->Triggers[1].CaptureInputs.AudioChannels());
}

TEST_F(CableInteractionTests, ReleaseTriggerInputEndUnplugsOrMovesExistingCaptureRoute)
{
	auto rig = Rig();
	CableInteraction::Drag drag{ { 4u, 0u, CableInteraction::RouteKind::Capture, 0u },
		CableInteraction::End::Finish, Adc(1u, 0, 0), Adc(1u, 0, 0).Source, { 100, 0 }, {} };
	const auto unplugged = CableInteraction::ReleaseToCandidate(drag, rig);
	ASSERT_TRUE(unplugged.Candidate.has_value());
	EXPECT_TRUE(unplugged.Candidate->Triggers[0].CaptureInputs.Audio.empty());

	drag.Snap = Input(1u, 100, 0);
	const auto moved = CableInteraction::ReleaseToCandidate(drag, rig);
	ASSERT_TRUE(moved.Candidate.has_value());
	EXPECT_TRUE(moved.Candidate->Triggers[0].CaptureInputs.Audio.empty());
	EXPECT_EQ((std::vector<unsigned int>{ 1u }), moved.Candidate->Triggers[1].CaptureInputs.AudioChannels());
	EXPECT_EQ("trigger-1-id", moved.Candidate->Triggers[0].Id);
	EXPECT_EQ("trigger-2-id", moved.Candidate->Triggers[1].Id);
}

TEST_F(CableInteractionTests, UnavailableFixedSourceCannotCreateCaptureRoute)
{
	auto rig = Rig();
	CableInteraction::Drag drag{ { 4u, static_cast<size_t>(-1), CableInteraction::RouteKind::Capture, 0u },
		CableInteraction::End::Finish, Adc(3u, 0, 0, false), {}, { 100, 0 }, Input(1u, 100, 0) };

	EXPECT_FALSE(CableInteraction::Compatible(drag, Input(1u, 100, 0), rig));
	const auto release = CableInteraction::ReleaseToCandidate(drag, rig);
	EXPECT_FALSE(release.Candidate.has_value());
	EXPECT_FALSE(release.Changed);
}

TEST_F(CableInteractionTests, ExplicitMidiDeviceCanBeCreatedAndRemoved)
{
	auto rig = Rig();
	auto keys = Midi("Keys", 0, 0);
	CableInteraction::Drag create{ { 4u, static_cast<size_t>(-1), CableInteraction::RouteKind::Capture, 0u },
		CableInteraction::End::Finish, keys, {}, { 100, 0 }, Input(1u, 100, 0) };
	auto created = CableInteraction::ReleaseToCandidate(create, rig);
	ASSERT_TRUE(created.Candidate.has_value());
	EXPECT_EQ((std::vector<std::string>{ "Keys" }), created.Candidate->Triggers[1].CaptureInputs.Midi);

	CableInteraction::Drag remove{ { 5u, 1u, CableInteraction::RouteKind::Capture, 0u },
		CableInteraction::End::Start, Input(1u, 100, 0), keys.Source, { 0, 0 }, {} };
	auto removed = CableInteraction::ReleaseToCandidate(remove, created.Candidate.value());
	ASSERT_TRUE(removed.Candidate.has_value());
	EXPECT_TRUE(removed.Candidate->Triggers[1].CaptureInputs.Midi.empty());
}

TEST_F(CableInteractionTests, StationCompatibilityAcceptsOnlyCorrectDirection)
{
	auto rig = Rig();
	CableInteraction::Endpoint output{ CableInteraction::EndpointKind::TriggerOutput, { 0, 0 }, 0u };
	CableInteraction::Endpoint station{ CableInteraction::EndpointKind::Station, { 100, 0 }, {}, 1u, "B" };
	CableInteraction::Drag targetDrag{ { 4u, 0u, CableInteraction::RouteKind::Station, 0u },
		CableInteraction::End::Finish, output, {}, { 0, 0 }, {} };
	EXPECT_TRUE(CableInteraction::Compatible(targetDrag, station, rig));
	EXPECT_FALSE(CableInteraction::Compatible(targetDrag, Input(0u, 100, 0), rig));
	targetDrag.MovingEnd = CableInteraction::End::Start;
	EXPECT_TRUE(CableInteraction::Compatible(targetDrag, output, rig));
	EXPECT_FALSE(CableInteraction::Compatible(targetDrag, station, rig));
}

TEST_F(CableInteractionTests, StationReleaseMovesOrUnplugsSingleTarget)
{
	auto rig = Rig();
	CableInteraction::Endpoint output{ CableInteraction::EndpointKind::TriggerOutput, { 0, 0 }, 0u };
	CableInteraction::Drag drag{ { 4u, 0u, CableInteraction::RouteKind::Station, 0u },
		CableInteraction::End::Finish, output, {}, { 100, 0 }, {} };
	auto unplugged = CableInteraction::ReleaseToCandidate(drag, rig);
	ASSERT_TRUE(unplugged.Candidate.has_value());
	EXPECT_FALSE(unplugged.Candidate->Triggers[0].StationTarget.has_value());
	drag.Snap = CableInteraction::Endpoint{ CableInteraction::EndpointKind::Station,
		{ 100, 0 }, {}, 1u, "B" };
	auto moved = CableInteraction::ReleaseToCandidate(drag, rig);
	ASSERT_TRUE(moved.Candidate.has_value());
	EXPECT_EQ("B", moved.Candidate->Triggers[0].StationTarget.value());
	EXPECT_EQ("trigger-1-id", moved.Candidate->Triggers[0].Id);
}

TEST_F(CableInteractionTests, HiddenRoutesDoNotBecomeRevealedWithoutASocketOrExplicitReveal)
{
	CableInteraction::Cable cable;
	cable.Finish = Input(0u, 20, 20);
	EXPECT_FALSE(CableInteraction::Revealed(cable, false, false, std::nullopt));
	EXPECT_TRUE(CableInteraction::Revealed(cable, true, false, std::nullopt));
	EXPECT_TRUE(CableInteraction::Revealed(cable, false, true, std::nullopt));
	EXPECT_TRUE(CableInteraction::Revealed(cable, false, false, cable.Finish));
	EXPECT_FALSE(CableInteraction::Revealed(cable, false, false, Input(1u, 20, 20)));
	// Releasing the key and leaving the socket immediately revokes interaction.
	EXPECT_FALSE(CableInteraction::Revealed(cable, false, false, std::nullopt));
}

TEST_F(CableInteractionTests, EditorStationRoutesRequireExplicitRevealAtTheStationEnd)
{
	CableInteraction::Cable cable;
	cable.Route.Kind = CableInteraction::RouteKind::Station;
	EXPECT_TRUE(CableInteraction::CanGrabEnd(cable, CableInteraction::End::Start, true, false));
	EXPECT_FALSE(CableInteraction::CanGrabEnd(cable, CableInteraction::End::Finish, true, false));
	EXPECT_TRUE(CableInteraction::CanGrabEnd(cable, CableInteraction::End::Finish, true, true));
	EXPECT_TRUE(CableInteraction::CanGrabEnd(cable, CableInteraction::End::Finish, false, false));
	cable.Route.Kind = CableInteraction::RouteKind::Capture;
	EXPECT_TRUE(CableInteraction::CanGrabEnd(cable, CableInteraction::End::Finish, true, false));
}


TEST_F(HudCableInteractionTests, AltPedalOpensLearningOnMatchedReleaseWithoutLeakingOrSwallowingNextClick)
{
    gui::GuiPopupManager popups; unsigned int admittedEdges = 0u;
    gui::GuiHudParams params; params.Size = {1200u,800u}; params.PopupManager = &popups;
    params.AcceptTriggerInput = [&](std::uint64_t) { ++admittedEdges; return true; };
    params.TriggerLearnInput = [](auto) { return std::shared_ptr<const io::TriggerBindingLearn::Observation>{}; };
    Hud = std::make_shared<gui::GuiHud>(params); Hud->SetRoutingConfig(20u,{},*Routing); Hud->Init();
    std::vector<std::shared_ptr<gui::GuiScrollPanel>> scrolls; Layout(Hud,scrolls);
    const auto card = TriggerScroll()->Content()->TryGetChild(0u); const auto pedal = card->TryGetChild(2u); ASSERT_TRUE(pedal);
    actions::TouchAction action; action.Touch = actions::TouchAction::TOUCH_MOUSE; action.Index = 0u;
    action.Position = {2,2}; action.Modifiers = base::Action::MODIFIER_ALT; action.State = actions::TouchAction::TOUCH_DOWN;
    EXPECT_TRUE(pedal->OnAction(action).IsEaten); EXPECT_FALSE(popups.IsOpen()); EXPECT_EQ(0u,admittedEdges);
    action.State = actions::TouchAction::TOUCH_UP; action.Modifiers = base::Action::MODIFIER_NONE;
    EXPECT_TRUE(pedal->OnAction(action).IsEaten); EXPECT_TRUE(popups.IsOpen()); EXPECT_EQ(0u,admittedEdges);
    const auto dialog = std::dynamic_pointer_cast<gui::GuiPopup>(popups.Top()); ASSERT_TRUE(dialog);
    auto stale = *Routing; ++stale.Revision; Hud->SetRoutingConfig(20u,{},stale); Hud->UpdateTriggerLearn();
    EXPECT_TRUE(popups.IsOpen()); EXPECT_TRUE(Submissions.empty());
    popups.Close(); Hud->UpdateTriggerLearn(); EXPECT_FALSE(Hud->HasTriggerLearn());
    action.State = actions::TouchAction::TOUCH_DOWN; EXPECT_TRUE(pedal->OnAction(action).IsEaten);
    action.State = actions::TouchAction::TOUCH_UP; EXPECT_TRUE(pedal->OnAction(action).IsEaten); EXPECT_EQ(2u,admittedEdges);
}

TEST_F(HudCableInteractionTests, BothPedalsAltClickLearnWithoutSendingInput)
{
    gui::GuiPopupManager popups; unsigned int admittedEdges = 0u;
    gui::GuiHudParams params; params.Size = {1200u,800u}; params.PopupManager = &popups;
    params.AcceptTriggerInput = [&](std::uint64_t) { ++admittedEdges; return true; };
    params.TriggerLearnInput = [](auto) { return std::shared_ptr<const io::TriggerBindingLearn::Observation>{}; };
    Hud = std::make_shared<gui::GuiHud>(params); Hud->SetRoutingConfig(20u,{},*Routing); Hud->Init();
    std::vector<std::shared_ptr<gui::GuiScrollPanel>> scrolls; Layout(Hud,scrolls);
    const auto card = TriggerScroll()->Content()->TryGetChild(0u);
    for (const auto index : {0u,1u})
    {
        SCOPED_TRACE(index);
        const auto pedal = card->TryGetChild(static_cast<unsigned char>(index + 2u)); ASSERT_TRUE(pedal);
        actions::TouchAction action; action.Touch = actions::TouchAction::TOUCH_MOUSE; action.Index = 0;
        action.Position = {2,2}; action.Modifiers = base::Action::MODIFIER_ALT;
        action.State = actions::TouchAction::TOUCH_DOWN;
        EXPECT_TRUE(pedal->OnAction(action).IsEaten); EXPECT_FALSE(popups.IsOpen());
        action.Modifiers = base::Action::MODIFIER_NONE; action.State = actions::TouchAction::TOUCH_UP;
        EXPECT_TRUE(pedal->OnAction(action).IsEaten); EXPECT_TRUE(popups.IsOpen());
        EXPECT_EQ(0u,admittedEdges); EXPECT_TRUE(Submissions.empty());
        popups.Close(); Hud->UpdateTriggerLearn(); EXPECT_FALSE(Hud->HasTriggerLearn());
    }
}

TEST_F(HudCableInteractionTests, VisiblePedalLearnControlOpensDialogWithoutSendingPedalInput)
{
    gui::GuiPopupManager popups; unsigned int admittedEdges = 0u;
    gui::GuiHudParams params; params.Size = {1200u,800u}; params.PopupManager = &popups;
    params.AcceptTriggerInput = [&](std::uint64_t) { ++admittedEdges; return true; };
    params.TriggerLearnInput = [](auto) { return std::shared_ptr<const io::TriggerBindingLearn::Observation>{}; };
    Hud = std::make_shared<gui::GuiHud>(params); Hud->SetRoutingConfig(20u,{},*Routing); Hud->Init();
    std::vector<std::shared_ptr<gui::GuiScrollPanel>> scrolls; Layout(Hud,scrolls);
    const auto card = TriggerScroll()->Content()->TryGetChild(0u);
    const auto learn = card->TryGetChild(0u); ASSERT_TRUE(learn);
    const auto pedal = card->TryGetChild(2u); ASSERT_TRUE(pedal);
    Hud->SetAltLearnHeld(true);
    EXPECT_FALSE(learn->IsVisible());
    EXPECT_FALSE(learn->IsEnabled());
    actions::TouchAction hiddenClick; hiddenClick.Position = {2,2};
    hiddenClick.State = actions::TouchAction::TOUCH_DOWN;
    EXPECT_FALSE(learn->OnAction(hiddenClick).IsEaten);
    hiddenClick.State = actions::TouchAction::TOUCH_UP;
    EXPECT_FALSE(learn->OnAction(hiddenClick).IsEaten);
    EXPECT_FALSE(popups.IsOpen());
    for (const auto index : {0u,1u})
    {
        const auto triggerPedal = card->TryGetChild(static_cast<unsigned char>(index + 2u)); ASSERT_TRUE(triggerPedal);
        EXPECT_FALSE(triggerPedal->TryGetChild(0u)->IsVisible());
        EXPECT_TRUE(triggerPedal->TryGetChild(1u)->IsVisible());
        EXPECT_TRUE(triggerPedal->TryGetChild(2u)->IsVisible());
        EXPECT_EQ(triggerPedal->GetSize().Width, triggerPedal->TryGetChild(2u)->GetSize().Width);
        EXPECT_EQ(triggerPedal->GetSize().Height, triggerPedal->TryGetChild(2u)->GetSize().Height);
    }
    Hud->SetAltLearnHeld(false);
    EXPECT_TRUE(learn->IsVisible());
    EXPECT_TRUE(learn->IsEnabled());
    EXPECT_TRUE(pedal->TryGetChild(0u)->IsVisible());
    EXPECT_FALSE(pedal->TryGetChild(1u)->IsVisible());
    EXPECT_FALSE(pedal->TryGetChild(2u)->IsVisible());
    actions::TouchMoveAction hover;
    hover.Position = learn->GlobalPosition() + utils::Position2d{2,2};
    EXPECT_EQ(0u,admittedEdges);
    Hud->OnAction(hover);
    EXPECT_EQ(0u,admittedEdges); // Geometry/status hover must never admit a trigger edge.
    EXPECT_EQ(base::GuiElement::STATE_OVER,learn->GetState());
    actions::TouchAction action; action.Touch = actions::TouchAction::TOUCH_MOUSE; action.Index = 0u;
    action.Position = learn->GlobalPosition() + utils::Position2d{2,2}; action.State = actions::TouchAction::TOUCH_DOWN;
    const auto down = Hud->OnAction(action);
    EXPECT_TRUE(down.IsEaten); EXPECT_EQ(learn,down.ActiveElement.lock());
    EXPECT_FALSE(popups.IsOpen()); EXPECT_FALSE(Hud->HasCableDrag());
    action.State = actions::TouchAction::TOUCH_UP;
    // Scene/Window send captured releases directly to the pressed control.
    EXPECT_TRUE(learn->OnAction(learn->GlobalToLocal(action)).IsEaten);
    EXPECT_TRUE(popups.IsOpen()); EXPECT_EQ(0u,admittedEdges);
}

TEST_F(CableInteractionTests, FadeRetainsVisibilityAfterRevealEndsAndEditsFadeSlower)
{
    const auto visible = gui::CableInteraction::FadeAlpha(0.0f, true, 0.2f, false);
    EXPECT_FLOAT_EQ(1.0f, visible);
    const auto normal = gui::CableInteraction::FadeAlpha(visible, false, 0.175f, false);
    const auto edited = gui::CableInteraction::FadeAlpha(visible, false, 0.175f, true);
    EXPECT_NEAR(0.5f, normal, 0.0001f);
    EXPECT_GT(edited, normal);
    EXPECT_FLOAT_EQ(0.0f, gui::CableInteraction::FadeAlpha(normal, false, 1.0f, false));
    EXPECT_FLOAT_EQ(0.0f, gui::CableInteraction::FadeAlpha(edited, false, 1.0f, true));
    EXPECT_GT(gui::CableInteraction::FadeAlpha(normal, true, 0.05f, false), normal);
}

TEST_F(CableInteractionTests, FadeTimingDoesNotDependOnFrameRate)
{
    for (const auto frames : {30, 60, 144})
    {
        float alpha = 1.0f;
        for (int frame = 0; frame < frames; ++frame)
            alpha = gui::CableInteraction::FadeAlpha(alpha, false, 0.5f / frames, true);
        EXPECT_NEAR(0.5f, alpha, 0.0001f);
    }
}

TEST_F(HudCableInteractionTests, OverdubOutputIdentityUsesClippedSocketAndSurvivesBusyTriggerWithoutEnablingCableEdit)
{
	const auto endpoint = std::find_if(Endpoints.begin(), Endpoints.end(), [](const auto& value) {
		return value.Kind == CableInteraction::EndpointKind::TriggerOutput && value.TriggerIndex == 0u;
	});
	ASSERT_NE(Endpoints.end(), endpoint);
	const auto beforeOutputHit = gui::GuiHudTestAccess::CableGeometryGeneration(*Hud);
	const auto hit = Hud->OverdubOutputAt(endpoint->Position); ASSERT_TRUE(hit);
	EXPECT_EQ(beforeOutputHit, gui::GuiHudTestAccess::CableGeometryGeneration(*Hud));
	EXPECT_EQ(Routing->Triggers[0].Instance, hit->Trigger.lock()); EXPECT_EQ(42u, hit->Revision);
	EXPECT_TRUE(Hud->IsCurrentOverdubOutput(*hit));
	base::Action action;
	Routing->Triggers[0].Instance->QueueExternalControlAction(true, true, action, Routing->Revision);
	ASSERT_FALSE(Routing->Triggers[0].Instance->CanEditRouting());
	EXPECT_TRUE(Hud->OverdubOutputAt(endpoint->Position));
	ASSERT_TRUE(endpoint->HitBounds);
	EXPECT_FALSE(Hud->OverdubOutputAt({endpoint->Position.X, endpoint->HitBounds->Bottom - 1}));
	TriggerScroll()->SetScrollOffset(TriggerScroll()->MaxScrollOffset());
	const auto movedHit = Hud->OverdubOutputAt(endpoint->Position);
	EXPECT_TRUE(!movedHit || movedHit->TriggerId != hit->TriggerId);
	EXPECT_EQ(beforeOutputHit, gui::GuiHudTestAccess::CableGeometryGeneration(*Hud));
	actions::TouchMoveAction hover;
	hover.Position = endpoint->Position;
	Hud->OnAction(hover);
	EXPECT_EQ(beforeOutputHit + 1u, gui::GuiHudTestAccess::CableGeometryGeneration(*Hud));
	Hud->OnAction(hover);
	gui::GuiHudTestAccess::CableFrame(*Hud);
	EXPECT_EQ(beforeOutputHit + 1u, gui::GuiHudTestAccess::CableGeometryGeneration(*Hud));
	std::vector<CableInteraction::Endpoint> visible; std::vector<CableInteraction::Cable> cables;
	gui::GuiHudTestAccess::ReadCableGeometry(*Hud, visible, cables);
	EXPECT_TRUE(std::none_of(visible.begin(), visible.end(), [](const auto& value) {
		return value.Kind == CableInteraction::EndpointKind::TriggerOutput && value.TriggerIndex == 0u;
	}));
	auto changed = *Routing; changed.Revision += 1u;
	Hud->SetRoutingConfig(20u, {}, changed);
	EXPECT_FALSE(Hud->IsCurrentOverdubOutput(*hit)); EXPECT_TRUE(Submissions.empty());
}

TEST_F(HudCableInteractionTests, OverdubOutputRejectsStaleAcceptedRevisionWithoutAdmittingPedalEdges)
{
	unsigned int admitted = 0u;
	std::uint64_t accepted = Routing->Revision;
	gui::GuiHudParams params; params.Size = {1200u, 800u};
	params.CurrentRigRevision = [&] { return accepted; };
	params.AcceptTriggerInput = [&](std::uint64_t) { ++admitted; return true; };
	auto hud = std::make_shared<gui::GuiHud>(params); hud->SetRoutingConfig(20u, {}, *Routing); hud->Init();
	std::vector<std::shared_ptr<gui::GuiScrollPanel>> scrolls; Layout(hud, scrolls);
	std::vector<CableInteraction::Endpoint> endpoints; std::vector<CableInteraction::Cable> cables;
	gui::GuiHudTestAccess::ReadCableGeometry(*hud, endpoints, cables);
	const auto endpoint = std::find_if(endpoints.begin(), endpoints.end(), [](const auto& value) {
		return value.Kind == CableInteraction::EndpointKind::TriggerOutput;
	}); ASSERT_NE(endpoints.end(), endpoint);
	const auto hit = hud->OverdubOutputAt(endpoint->Position); ASSERT_TRUE(hit);
	actions::TouchMoveAction hover; hover.Position = endpoint->Position; hud->OnAction(hover);
	EXPECT_EQ(0u, admitted); EXPECT_TRUE(hud->IsCurrentOverdubOutput(*hit));
	++accepted; // Accepted owner advanced before the UI applies its pending routing presentation.
	EXPECT_FALSE(hud->OverdubOutputAt(endpoint->Position)); EXPECT_FALSE(hud->IsCurrentOverdubOutput(*hit));
	hud->OnAction(hover); EXPECT_EQ(0u, admitted);
}
