#include "GuiHud.h"
#include "GuiPanelHeader.h"

#include <array>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <memory>
#include "GuiButton.h"
#include "GuiLabel.h"
#include "GuiPopup.h"
#include "GuiPopupManager.h"
#include "GuiTriggerRename.h"
#include "GuiToggle.h"
#include "GuiScrollPanel.h"
#include "GlUtils.h"
#include "../engine/Trigger.h"
#include "../engine/Station.h"
#include "../engine/RigSnapshot.h"
#include "../graphics/GlDeleteQueue.h"
#include "../graphics/GlDrawContext.h"
#include "../resources/ResourceLib.h"
#include "../resources/ShaderResource.h"

using namespace base;
using namespace gui;
using namespace utils;
using namespace graphics;
using namespace resources;

namespace gui
{
	class GuiHudSocket : public base::GuiElement
	{
	public:
		GuiHudSocket(utils::Position2d position, unsigned int size, const glm::vec3& tint) :
			GuiElement(_Params(position, size, tint)), _tint(tint)
		{
		}

		void SetHighlighted(bool highlighted)
		{
			_highlighted = highlighted;
		}

		void SetTint(const glm::vec3& tint)
		{
			_tint = tint;
			_guiParams.TintColor = tint;
		}

		void Draw(base::DrawContext& ctx) override
		{
			const auto previousTint = _guiParams.TintColor;
			if (_highlighted)
				_guiParams.TintColor = glm::min(_tint * 1.35f + glm::vec3(0.08f), glm::vec3(1.0f));
			GuiElement::Draw(ctx);
			_guiParams.TintColor = previousTint;
		}

	private:
		static base::GuiElementParams _Params(utils::Position2d position, unsigned int size, const glm::vec3& tint)
		{
			base::GuiElementParams params;
			params.Position = position;
			params.Size = { size, size };
			params.MinSize = params.Size;
			params.Texture = size <= 10u ? "hud_socket_cable" : "hud_socket_fat";
			params.TextureShader = "texture_tinted";
			params.TintColor = tint;
			params.GuiPassThrough = true;
			return params;
		}

		glm::vec3 _tint;
		bool _highlighted = false;
	};
	class GuiHudManualToggle : public GuiToggle
	{
	public:
		explicit GuiHudManualToggle(std::function<void()> request) : GuiToggle(_Params()), _request(std::move(request)) {}
		using GuiToggle::OnAction;

		actions::ActionResult OnAction(actions::TouchAction action) override
		{
			if (action.Touch != actions::TouchAction::TOUCH_MOUSE || action.Index != 0)
				return actions::ActionResult::NoAction();
			auto result = GuiElement::OnAction(action);
			if (action.State == actions::TouchAction::TOUCH_DOWN)
			{
				_pressed = result.IsEaten;
				if (_pressed) result.ActiveElement = shared_from_this();
			}
			else
			{
				const bool fire = _pressed && result.IsEaten && HitTest(action.Position);
				_pressed = false;
				if (fire) _request();
			}
			return result;
		}

		actions::ActionResult OnAction(actions::KeyAction) override { return actions::ActionResult::NoAction(); }
		void ClearPointerState() override { _pressed = false; GuiToggle::ClearPointerState(); }

	private:
		static GuiToggleParams _Params()
		{
			GuiToggleParams params;
			params.Position = {0, GuiTriggerRename::RowY};
			params.Size = {GuiTriggerRename::ManualCellSize, GuiTriggerRename::ManualCellSize};
			params.MinSize = params.Size;
			params.TextureShader = "texture";
			params.Texture = "trigger_manual";
			params.OverTexture = "trigger_manual_over";
			params.DownTexture = "trigger_manual_down";
			params.ToggledTexture = "trigger_manual_toggled";
			params.ToggledOverTexture = "trigger_manual_toggled_over";
			params.ToggledDownTexture = "trigger_manual_toggled_down";
			return params;
		}

		std::function<void()> _request;
		bool _pressed = false;
	};

	class GuiHudActionButton : public GuiButton
	{
	public:
		GuiHudActionButton(GuiButtonParams params, std::function<void()> callback) :
			GuiButton(_Params(std::move(params))), _callback(std::move(callback)) {}
		void ClearPointerState() override
		{
			GuiButton::ClearPointerState();
			_pressed = false;
		}

		void Draw(base::DrawContext& ctx) override
		{
			const auto previousTint = _guiParams.TintColor;
			_guiParams.TintColor = IsEnabled() ? previousTint : previousTint * 0.38f;
			GuiButton::Draw(ctx);
			_guiParams.TintColor = previousTint;
		}

		actions::ActionResult OnAction(actions::TouchAction action) override
		{
			if (!IsEnabled() || !IsVisible())
			{
				_pressed = false;
				return actions::ActionResult::NoAction();
			}
			auto result = GuiButton::OnAction(action);
			if (action.State == actions::TouchAction::TOUCH_DOWN && result.IsEaten)
			{
				_pressed = true;
				result.ActiveElement = std::static_pointer_cast<base::GuiElement>(shared_from_this());
			}
			else if (action.State == actions::TouchAction::TOUCH_UP)
			{
				const bool invoke = _pressed && result.IsEaten && HitTest(action.Position);
				_pressed = false;
				if (invoke && _callback)
					_callback();
			}
			return result;
		}

	private:
		static GuiButtonParams _Params(GuiButtonParams params)
		{
			if (params.TextureShader != "colour") params.TextureShader = "texture_tinted";
			return params;
		}

		std::function<void()> _callback;
		bool _pressed = false;
	};

	class GuiHudLearnButton : public GuiHudActionButton
	{
	public:
		GuiHudLearnButton(GuiButtonParams params, std::function<void()> callback) :
			GuiHudActionButton(params, std::move(callback)) {}

		void Draw(base::DrawContext& ctx) override
		{
			const bool highlighted = IsEnabled() && (_state == STATE_OVER || _state == STATE_DOWN);
			_guiParams.TintColor = highlighted ? glm::vec3{1.0f,0.96f,0.72f} : glm::vec3{0.18f,0.19f,0.20f};
			GuiHudActionButton::Draw(ctx);
		}
	};

	class GuiHudPopupReceiver : public base::ActionReceiver
	{
	public:
		explicit GuiHudPopupReceiver(std::function<void(unsigned int)> callback) : _callback(std::move(callback)) {}
		actions::ActionResult OnAction(actions::GuiAction action) override
		{
			if (_callback) _callback(action.Index);
			return { true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, {} };
		}
	private:
		std::function<void(unsigned int)> _callback;
	};

	class GuiHudTriggerBack : public GuiButton
	{
	public:
		GuiHudTriggerBack(GuiButtonParams params, std::weak_ptr<engine::Trigger> trigger) :
			GuiButton(params),
			_trigger(std::move(trigger))
		{
		}

		virtual void Draw(base::DrawContext& ctx) override
		{
			const auto previousTint = _guiParams.TintColor;
			_guiParams.TintColor = _TriggerTint();
			GuiButton::Draw(ctx);
			_guiParams.TintColor = previousTint;
		}

	private:
		glm::vec3 _TriggerTint() const
		{
			const auto trigger = _trigger.lock();
			if (!trigger)
				return { 0.92f, 0.92f, 0.92f };
			if (trigger->IsDitchDown())
				return { 0.24f, 0.68f, 0.98f };

			switch (trigger->GetState())
			{
			case engine::TRIGSTATE_RECORDING: return { 0.94f, 0.20f, 0.22f };
			case engine::TRIGSTATE_OVERDUBBING: return { 0.95f, 0.94f, 0.07f };
			case engine::TRIGSTATE_PUNCHEDIN: return { 0.70f, 0.30f, 0.92f };
			default: return { 0.92f, 0.92f, 0.92f };
			}
		}

		std::weak_ptr<engine::Trigger> _trigger;
	};

	class GuiHudPedalArt : public base::GuiElement
	{
	public:
		explicit GuiHudPedalArt(base::GuiElementParams params) : GuiElement(params) {}
		void SetVisualState(GuiElementState state) { _state = state; }
	};

	class GuiHudTriggerPedal : public base::GuiElement
	{
	public:
		GuiHudTriggerPedal(base::GuiElementParams params,
			std::weak_ptr<engine::Trigger> trigger,
			bool isActivate,
			std::uint64_t rigRevision,
			std::function<bool(std::uint64_t)> acceptInput,
			decltype(GuiHudParams::DirectTriggerInput) directInput,
			std::function<void(bool)> learn = {}) :
			GuiElement(_ControlParams(params)),
			_trigger(std::move(trigger)),
			_isActivate(isActivate),
			_rigRevision(rigRevision),
			_acceptInput(std::move(acceptInput)), _directInput(std::move(directInput)), _learn(std::move(learn))
		{
			params.Position = {0,0}; params.GuiPassThrough = true;
			_normalArt = std::make_shared<GuiHudPedalArt>(params);
			AddChild(_normalArt);
			const auto stem = _isActivate ? "trigger_activate_learn" : "trigger_ditch_learn";
			params.Texture = stem; params.OverTexture = std::string(stem) + "_over";
			params.DownTexture = std::string(stem) + "_down";
			params.OutTexture = std::string(stem) + "_down_out";
			_learnArt = std::make_shared<GuiHudPedalArt>(params);
			_learnArt->SetVisible(false); AddChild(_learnArt);
			GuiLabelParams overlay(GuiPopupParams::FlatRect(params.Size.Width, params.Size.Height,
				{0.5f, 0.5f, 0.5f}, 0.20f), "LEARN");
			overlay.FontSize = graphics::FontOptions::FONT_SMALL;
			overlay.VerticalAlign = GuiTextVerticalAlign::Center;
			overlay.CenterHorizontally = true;
			_altLabel = std::make_shared<GuiLabel>(overlay);
			_altLabel->SetVisible(false);
			AddChild(_altLabel);
		}
		void SetAltOverlay(bool visible)
		{
			_normalArt->SetVisible(!visible); _learnArt->SetVisible(visible); _altLabel->SetVisible(visible);
		}

		virtual void Draw(base::DrawContext& ctx) override
		{
			const auto trigger = _trigger.lock();
			const bool inputDown = trigger && (_isActivate ? trigger->IsActivateInputDown() : trigger->IsDitchInputDown());
			const auto pointerState = _state;
			_state = inputDown || pointerState == STATE_DOWN ? STATE_DOWN : pointerState;
			(_learnArt->IsVisible() ? _learnArt : _normalArt)->SetVisualState(_state);
			GuiElement::Draw(ctx);
			_state = pointerState;
		}

		virtual actions::ActionResult OnAction(actions::TouchAction action) override
		{
			if (!_isEnabled || !_isVisible)
				return actions::ActionResult::NoAction();
			if (_learnGesture)
			{
				if (action.Touch == _learnSource && action.Index == _learnIndex && action.State == actions::TouchAction::TOUCH_UP)
				{ _learnGesture = false; if (HitTest(action.Position)) _learn((action.Modifiers & base::Action::MODIFIER_ALT) != 0); }
				return {true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, shared_from_this()};
			}
			if (action.State == actions::TouchAction::TOUCH_DOWN && HitTest(action.Position) &&
				(action.Modifiers & base::Action::MODIFIER_ALT) && _learn)
			{
				_learnGesture = true; _learnSource = action.Touch; _learnIndex = action.Index;
				return {true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, shared_from_this()};
			}

			if ((actions::TouchAction::TOUCH_DOWN == action.State) && HitTest(action.Position))
			{
				_state = STATE_DOWN;
				return _Dispatch(action);
			}

			if (actions::TouchAction::TOUCH_UP == action.State)
			{
				_state = HitTest(action.Position) ? STATE_OVER : STATE_NORMAL;
				return _Dispatch(action);
			}

			return actions::ActionResult::NoAction();
		}

		void ClearPointerState() override { _learnGesture = false; GuiElement::ClearPointerState(); }
	private:
		static base::GuiElementParams _ControlParams(base::GuiElementParams params)
		{
			params.Texture.clear(); params.OverTexture.clear(); params.DownTexture.clear(); params.OutTexture.clear();
			return params;
		}
		actions::ActionResult _Dispatch(const actions::TouchAction& action)
		{
			if (auto trigger = _trigger.lock())
			{
				actions::ActionResult result;
				if (_directInput) result = _directInput(trigger, _isActivate, _rigRevision, action);
				else
				{
					if (!_acceptInput || !_acceptInput(_rigRevision)) return actions::ActionResult::NoAction();
					result = trigger->QueueExternalControlAction(_isActivate,
						action.State == actions::TouchAction::TOUCH_DOWN, action, _rigRevision);
				}
				result.ActiveElement = std::static_pointer_cast<base::GuiElement>(shared_from_this());
				return result;
			}

			return actions::ActionResult::NoAction();
		}

		std::weak_ptr<engine::Trigger> _trigger;
		bool _isActivate;
		std::uint64_t _rigRevision;
		std::function<bool(std::uint64_t)> _acceptInput;
		decltype(GuiHudParams::DirectTriggerInput) _directInput;
		std::function<void(bool)> _learn;
		std::shared_ptr<GuiHudPedalArt> _normalArt, _learnArt;
		std::shared_ptr<GuiLabel> _altLabel;
		bool _learnGesture = false;
		actions::TouchAction::TouchType _learnSource = actions::TouchAction::TOUCH_MOUSE;
		int _learnIndex = 0;
	};
}

GuiHud::GuiHud(GuiHudParams params) :
	GuiPanel(params),
	_submitRigEdit(std::move(params.SubmitRigEdit)),
	_submitTriggerRename(std::move(params.SubmitTriggerRename)),
	_triggerLearnAdmission(std::move(params.TriggerLearnAdmission)),
	_triggerLearnDevices(std::move(params.TriggerLearnDevices)),
	_triggerLearnInput(std::move(params.TriggerLearnInput)),
	_focusEditor(std::move(params.FocusEditor)),
	_routingEditAvailability(std::move(params.RoutingEditAvailabilityState)),
	_currentRigRevision(std::move(params.CurrentRigRevision)),
	_acceptTriggerInput(std::move(params.AcceptTriggerInput)),
	_manualSelection(std::move(params.ManualSelection)),
	_toggleManual(std::move(params.ToggleManual)),
	_directTriggerInput(std::move(params.DirectTriggerInput)),
	_popupManager(params.PopupManager)
{
	_cableEndIcon = std::make_shared<GuiHudSocket>(utils::Position2d{}, _CableEndSize, glm::vec3(1.0f));
	_stationSocketIcon = std::make_shared<GuiHudSocket>(utils::Position2d{}, _SocketSize, glm::vec3(0.92f, 0.79f, 0.20f));
	_guiParams.Texture = "";
	_guiParams.OverTexture = "";
	_guiParams.DownTexture = "";
	_guiParams.GuiPassThrough = true;
	SetPosition({ 0, 0 });
	_cableControlPoints.reserve((12u + 8u) * 4u);
	_cableColors.reserve(12u + 8u);
	_cableRenderColors.reserve(12u + 8u);
	_deletePopup = std::make_shared<GuiPopup>(GuiPopupParams::PanelDefault());
	GuiPopupButtonConfig deleteConfig;
	deleteConfig.Actions = { { "Cancel", 2u }, { "Delete", 1u } };
	_deletePopup->ConfigureButtons(deleteConfig);
	_deletePopupReceiver = std::make_shared<GuiHudPopupReceiver>([this](unsigned int index)
	{
		if (index == 1u) _ConfirmDelete();
		else { _deleteTriggerIndex.reset(); if (_popupManager) _popupManager->Close(); }
	});
	_deletePopup->SetButtonReceiver(_deletePopupReceiver);
	GuiElementParams infoParams;
	infoParams.Texture = "rounded_but_on";
	infoParams.TextureShader = "texture_tinted";
	infoParams.TintColor = GuiStyle::Graphite();
	infoParams.TextureOpacity = GuiStyle::PanelFillOpacity;
	infoParams.GuiPassThrough = false;
	_sourceInfoPanel = std::make_shared<GuiPanel>(infoParams);
	auto infoHeader = GuiLabelParams::PanelHeader("Input identity (scroll to read; Esc closes)", 420u);
	infoHeader.Ellipsize = true;
	_sourceInfoPanel->AddChild(std::make_shared<GuiLabel>(infoHeader));
	GuiScrollPanelParams infoScroll;
	infoScroll.Orientation = GuiScrollOrientation::Horizontal;
	infoScroll.ScrollBarWidth = 12u;
	_sourceInfoScroll = std::make_shared<GuiScrollPanel>(infoScroll);
	GuiLabelParams identityParams;
	identityParams.Size = { 1u, 28u };
	identityParams.TextInsetX = 2;
	identityParams.TextInsetY = 2;
	_sourceInfoLabel = std::make_shared<GuiLabel>(identityParams);
	_sourceInfoScroll->SetContent(_sourceInfoLabel);
	_sourceInfoPanel->AddChild(_sourceInfoScroll);
	_BuildPanels();
	SetSize(params.Size);
}

void GuiHud::Draw(base::DrawContext& ctx)
{
	if (!_isVisible)
		return;

	if (_topSourceRow)
		_topSourceRow->ComputeLayout();
	if (_topInputRow)
		_topInputRow->ComputeLayout();
	if (_topMidiRow)
		_topMidiRow->ComputeLayout();
	if (_triggerList)
		_triggerList->ComputeLayout();
	const int audioOffset = _topAudioScroll ? _topAudioScroll->ScrollOffset() : 0;
	const int midiOffset = _topMidiScroll ? _topMidiScroll->ScrollOffset() : 0;
	if (_lastAudioScrollOffset != audioOffset || _lastMidiScrollOffset != midiOffset)
	{
		_lastAudioScrollOffset = audioOffset;
		_lastMidiScrollOffset = midiOffset;
		_cablesDirty = true;
	}
	if (_triggerScroll && _lastTriggerScrollOffset != _triggerScroll->ScrollOffset())
	{
		_lastTriggerScrollOffset = _triggerScroll->ScrollOffset();
		_cablesDirty = true;
	}
	_UpdateRoutingEditPresentation();

	for (std::size_t i = 0u; i < _inputVus.size() && i < _sourceWidgets.size(); ++i)
	{
		const auto buttonPos = _sourceWidgets[i].Button->GlobalPosition();
		const auto buttonSize = _sourceWidgets[i].Button->GetSize();
		const auto rootPos = GlobalPosition();
		_inputVus[i]->SetPosition({ buttonPos.X - rootPos.X + static_cast<int>(buttonSize.Width) - 13,
			buttonPos.Y - rootPos.Y + 4 });
		_inputVus[i]->SetSize({ 7u, _SourceButtonHeight - 8u });
	}

	auto& glCtx = dynamic_cast<GlDrawContext&>(ctx);
	auto pos = Position();
	glCtx.PushMvp(glm::translate(glm::mat4(1.0f), glm::vec3((float)pos.X, (float)pos.Y, 0.0f)));

	{
		auto controlsOpacity = ctx.WithOpacity(1.0f - _editModeAlpha);
		for (auto& child : _children)
			if (child != _statusPanel) child->Draw(ctx);

		_DrawCables(ctx);

		const auto drawSourceOverlays = [this, &ctx, &glCtx](const std::shared_ptr<GuiScrollPanel>& scroll,
			io::RigFileRouting::SourceKind kind)
		{
			if (!scroll)
				return;
			const auto clip = _SourceSocketClip(scroll);
			glCtx.PushScissorRect({ clip.Left, clip.Bottom }, {
				static_cast<unsigned int>(clip.Right - clip.Left), static_cast<unsigned int>(clip.Top - clip.Bottom) });
			for (size_t i = 0u; i < _sourceWidgets.size(); ++i)
			{
				if (_sourceEndpoints[i].Kind != kind)
					continue;
				_inputVus[i]->Draw(ctx);
				_DrawOverlayElement(ctx, _sourceWidgets[i].Socket);
			}
			glCtx.PopScissorRect();
		};
		drawSourceOverlays(_topAudioScroll, io::RigFileRouting::SourceKind::Adc);
		drawSourceOverlays(_topMidiScroll, io::RigFileRouting::SourceKind::Midi);
		if (_triggerScroll)
		{
			const auto clip = _ContentClip(_triggerScroll);
			glCtx.PushScissorRect({ clip.Left, clip.Bottom }, {
				static_cast<unsigned int>(clip.Right - clip.Left), static_cast<unsigned int>(clip.Top - clip.Bottom) });
			for (const auto& widgets : _triggerWidgets)
			{
				_DrawOverlayElement(ctx, widgets.Close);
				_DrawOverlayElement(ctx, widgets.Edit);
				_DrawOverlayElement(ctx, widgets.InputSocket);
				_DrawOverlayElement(ctx, widgets.OutputSocket);
			}
			glCtx.PopScissorRect();
		}
		_DrawCableSockets(ctx);
		_LayoutCableMonitors();
		_cableMonitors.Draw(ctx);
	}
	// The status bar keeps its incoming opacity while the surrounding controls fade.
	if (_statusPanel) _statusPanel->Draw(ctx);

	glCtx.PopMvp();
}

void GuiHud::SetSize(Size2d size)
{
	if (size != GetSize() && _topPanelLayout && _topStrip &&
		_topPanelLayout->Progress > 0.0f && _topPanelLayout->Progress < 1.0f)
	{
		const int oldTop = static_cast<int>(GetSize().Height) - std::min(_TopPosY, static_cast<int>(GetSize().Height) / 2);
		_stripRetargetOffset = static_cast<float>(oldTop - (_topStrip->Position().Y + static_cast<int>(_topStrip->GetSize().Height)));
		_stripRetargetLeft = _topStrip->Position().X;
		_retargetStrip = true;
	}
	GuiPanel::SetSize(size);
	if (_deletePopup) _deletePopup->FitToViewport(size);
	_LayoutPanels();
	if (_popupManager && _popupManager->Top() == _sourceInfoPanel)
		_LayoutSourceIdentity();
}

void GuiHud::SetTopPanelLayout(GuiTopPanelLayout layout)
{
	const auto sameRect = [](const Rect2d& a, const Rect2d& b) {
		return a.Left == b.Left && a.Bottom == b.Bottom && a.Right == b.Right && a.Top == b.Top;
	};
	if (_topPanelLayout && _topPanelLayout->Viewport == layout.Viewport &&
		_topPanelLayout->Expanded == layout.Expanded && _topPanelLayout->Progress == layout.Progress &&
		sameRect(_topPanelLayout->PresentedBounds, layout.PresentedBounds) &&
		sameRect(_topPanelLayout->ExpandedBounds, layout.ExpandedBounds) &&
		sameRect(_topPanelLayout->CollapsedBounds, layout.CollapsedBounds)) return;
	if (_stripRetargetActive && _topPanelLayout && _topPanelLayout->Expanded != layout.Expanded)
	{
		const int top = static_cast<int>(GetSize().Height) - std::min(_TopPosY, static_cast<int>(GetSize().Height) / 2);
		_stripRetargetOffset = static_cast<float>(top - (_topStrip->Position().Y + static_cast<int>(_topStrip->GetSize().Height)));
		_stripRetargetLeft = _topStrip->Position().X;
		_retargetStrip = true;
	}
	_topPanelLayout = layout;
	// Resize supplies context before SetSize, avoiding an intermediate layout
	// against a new viewport and an old panel presentation.
	if (layout.Viewport == GetSize()) _LayoutPanels();
}

Rect2d GuiHud::OccupiedRightRailBounds() const
{
	if (!_triggerRail || !_triggerRail->IsVisible()) return {};
	const auto position = _triggerRail->GlobalPosition(); const auto size = _triggerRail->GetSize();
	return {position.X, position.Y, position.X + static_cast<int>(size.Width), position.Y + static_cast<int>(size.Height)};
}

Rect2d GuiHud::OccupiedTopStripBounds() const
{
	if (!_topStrip || !_topStrip->IsVisible()) return {};
	const auto position = _topStrip->GlobalPosition();
	const auto size = _topStrip->GetSize();
	return { position.X, position.Y, position.X + static_cast<int>(size.Width), position.Y + static_cast<int>(size.Height) };
}

void GuiHud::InitResources(ResourceLib& resourceLib, bool forceInit)
{
	GuiPanel::InitResources(resourceLib, forceInit);
	if (_triggerLearn) _triggerLearn->Popup()->InitResources(resourceLib, forceInit);
	_LayoutPanels(); // Compact header width uses the resolved label font.
}

void GuiHud::_InitResources(ResourceLib& resourceLib, bool forceInit)
{
	auto valid = _InitCableShader(resourceLib);
	if (valid)
		valid = _InitCableVertexArray();
	for (auto& vu : _inputVus)
		vu->InitResources(resourceLib, forceInit);
	if (_deletePopup)
		_deletePopup->InitResources(resourceLib, forceInit);
	_sourceInfoPanel->InitResources(resourceLib, forceInit);
	_LayoutSourceIdentity();
	_cableEndIcon->InitResources(resourceLib, forceInit);
	_stationSocketIcon->InitResources(resourceLib, forceInit);
	_cableMonitors.InitResources(resourceLib, forceInit);

	GlUtils::CheckError("GuiHud::_InitResources()");
}

void GuiHud::_ReleaseResources()
{
	CancelTriggerLearn();
	CancelTriggerRenames();
	GuiPanel::_ReleaseResources();
	graphics::GlDeleteQueue::DeleteBuffers(1, &_cableVertexBuffer);
	_cableVertexBuffer = 0;

	graphics::GlDeleteQueue::DeleteVertexArrays(1, &_cableVertexArray);
	_cableVertexArray = 0;

	for (auto& vu : _inputVus)
		vu->ReleaseResources();
	if (_deletePopup)
		_deletePopup->ReleaseResources();
	_sourceInfoPanel->ReleaseResources();
	_cableEndIcon->ReleaseResources();
	_stationSocketIcon->ReleaseResources();
	_cableMonitors.ReleaseResources();
}

void GuiHud::_BuildPanels()
{
	GuiElementParams topParams;
	topParams.Size = { _TopStripWidth, _TopStripHeight };
	topParams.MinSize = { _TopStripMinWidth, _TopStripHeight };
	topParams.Texture = "panel_fill_flat";
	topParams.OverTexture = "panel_fill_flat_over";
	topParams.TextureShader = "texture_tinted";
	topParams.TintColor = glm::vec3(1.0f);
	topParams.TextureOpacity = 1.0f;
	_topStrip = std::make_shared<GuiPanel>(topParams);
	_topStrip->SetHoverWithDescendants(true);
	AddChild(_topStrip);

	base::GuiElementParams railParams;
	railParams.Size = { _RightRailWidth, _RightRailHeight };
	railParams.MinSize = { _RightRailWidth, _RightRailMinHeight };
	railParams.TextureShader = "texture_tinted";
	railParams.Texture = "panel_fill_flat";
	railParams.OverTexture = "panel_fill_flat_over";
	railParams.TintColor = glm::vec3(1.0f);
	railParams.TextureOpacity = 1.0f;
	_triggerRail = std::make_shared<GuiPanel>(railParams);
	_triggerRail->SetHoverWithDescendants(true);
	AddChild(_triggerRail);

	_BuildTopStrip();
	_BuildTriggerRail();
}

void GuiHud::_BuildTopStrip()
{
	_topStrip->AddChild(std::make_shared<GuiPanelHeader>("Inputs"));

	const auto audioCount = static_cast<unsigned int>(std::count_if(_sourceEndpoints.begin(), _sourceEndpoints.end(),
		[](const auto& source) { return source.Kind == io::RigFileRouting::SourceKind::Adc; }));
	const auto midiCount = static_cast<unsigned int>(_sourceEndpoints.size()) - audioCount;
	const auto contentWidth = [](unsigned int count) {
		return count == 0u ? 0u : count * _SourceButtonWidth +
			(count - 1u) * GuiStackPanelParams::PanelRowSpacing;
	};
	const unsigned int innerWidth = _TopStripWidth - (_TopStripPadding * 2u);
	GuiStackPanelParams sourceRowParams = GuiStackPanelParams::PanelHorizontalRow(innerWidth, _SourceViewportHeight);
	sourceRowParams.Spacing = GuiStackPanelParams::PanelRowSpacing - 4u;
	_topSourceRow = std::make_shared<GuiStackPanel>(sourceRowParams);
	if (audioCount > 0u)
	{
		auto rowParams = GuiStackPanelParams::PanelHorizontalRow(contentWidth(audioCount), _SourceButtonHeight);
		_topInputRow = std::make_shared<GuiStackPanel>(rowParams);
	}
	if (midiCount > 0u)
	{
		auto rowParams = GuiStackPanelParams::PanelHorizontalRow(contentWidth(midiCount), _SourceButtonHeight);
		_topMidiRow = std::make_shared<GuiStackPanel>(rowParams);
	}

	for (const auto& source : _sourceEndpoints)
	{
		const auto isAdc = source.Kind == io::RigFileRouting::SourceKind::Adc;
		auto label = isAdc ? "Audio " + std::to_string(source.AdcChannel + 1u) : source.MidiDevice;
		if (!isAdc)
		{
			const auto& devices = _displayedRig.User.Midi.Devices;
			const auto device = std::find_if(devices.begin(), devices.end(), [&source](const auto& entry) {
				return entry.Id == source.MidiDevice;
			});
			if (device != devices.end() && !device->Name.empty())
				label = device->Name;
		}
		if (!source.Available)
			label += " (unavailable)";
		auto button = _MakeSourceButton(label,
			source.Available ? (isAdc ? glm::vec3(0.92f, 0.52f, 0.24f) : glm::vec3(0.22f, 0.72f, 0.66f)) : glm::vec3(0.50f),
			_SourceButtonWidth);
		auto socket = std::make_shared<GuiHudSocket>(
			utils::Position2d{ static_cast<int>(_SourceButtonWidth / 2u - _SocketSize / 2u), _SourceSocketY - (isAdc ? 2 : 0) },
			_SocketSize,
			source.Available
			? (isAdc ? glm::vec3(0.92f, 0.52f, 0.24f) : glm::vec3(0.22f, 0.72f, 0.66f))
			: glm::vec3(0.35f));
		button->AddChild(socket);
		_sourceWidgets.push_back({ button, socket });
		(isAdc ? _topInputRow : _topMidiRow)->AddChild(button);
		GuiVuParams vuParams;
		if (isAdc)
			vuParams.HoldSamps = _AudioInputPeakHoldSamps;
		else
		{
			vuParams.FallRate = _MidiInputFallRate;
			vuParams.HoldFallRate = _MidiInputHoldFallRate;
			vuParams.HoldSamps = _MidiInputPeakHoldSamps;
			vuParams.UseDecibelScale = false;
		}
		_inputVus.push_back(std::make_unique<GuiVu>(vuParams));
	}
	const auto makeScroll = [](const std::shared_ptr<GuiStackPanel>& row) {
		GuiScrollPanelParams params;
		params.Orientation = GuiScrollOrientation::Horizontal;
		params.ScrollBarWidth = _SourceScrollBarHeight;
		params.WheelStep = _SourceButtonWidth;
		params.Size = { row->GetSize().Width, _SourceViewportHeight };
		params.MinSize = { 60u, _SourceViewportHeight };
		params.Texture = "";
		params.ScrollBarTexture = "rounded_but";
		auto scroll = std::make_shared<GuiScrollPanel>(params);
		scroll->SetContent(row);
		return scroll;
	};
	if (_topInputRow)
	{
		_topAudioScroll = makeScroll(_topInputRow);
		_topSourceRow->AddChild(_topAudioScroll);
	}
	if (_topMidiRow)
	{
		_topMidiScroll = makeScroll(_topMidiRow);
		_topSourceRow->AddChild(_topMidiScroll);
	}
	_topStrip->AddChild(_topSourceRow);
}

void GuiHud::_BuildTriggerRail()
{
	auto header = std::make_shared<GuiPanelHeader>("Triggers");
	header->SetPosition({ 0, 0 });
	_triggerRail->AddChild(header);

	GuiStackPanelParams listParams;
	listParams.Direction = StackDirection::Vertical;
	listParams.Spacing = _RightRailSpacing;
	listParams.PaddingH = 0u;
	listParams.PaddingV = 0u;
	listParams.Size = { _TriggerButtonWidth, 1u };
	listParams.MinSize = { _TriggerButtonWidth, 1u };
	_triggerList = std::make_shared<GuiStackPanel>(listParams);

	for (std::size_t i = 0u; i < _triggerNames.size(); ++i)
	{
		const auto id = i < _displayedRig.Triggers.size() ? _displayedRig.Triggers[i].Id : std::string{};
		auto button = _MakeTriggerButton(_triggerNames[i],
			i < _triggers.size() ? _triggers[i] : std::weak_ptr<engine::Trigger>(), id);
		auto rename = std::make_shared<GuiTriggerRename>();
		rename->Focus = _focusEditor;
		rename->Submit = [this](const auto& name, const auto& id, auto revision) { return _SubmitRename(name, id, revision); };
		rename->Feedback = [this](const auto& message) { SetQuantisationFeedback(message); };
		rename->SetDisplay(_triggerNames[i]);
		button->AddChild(rename); // Init relinks descendants after shared ownership exists.
		auto manual = std::make_shared<GuiHudManualToggle>([this, id, revision = _displayedRevision]
		{
			if (_toggleManual) SetQuantisationFeedback(_toggleManual(revision, id));
		});
		button->AddChild(manual);
		GuiButtonParams closeParams;
		closeParams.Texture = "trigger_close";
		closeParams.OverTexture = "trigger_close_over";
		closeParams.DownTexture = "trigger_close_down";
		closeParams.Size = { _TriggerCloseSize, _TriggerCloseSize };
		closeParams.MinSize = closeParams.Size;
		closeParams.Position = { static_cast<int>(_TriggerButtonWidth - _TriggerCloseSize),
			static_cast<int>(_TriggerButtonHeight) - _TriggerInputPinTopOffset - static_cast<int>(_TriggerCloseSize / 2u) };
		closeParams.TextPadding = 0u;
		closeParams.TintColor = glm::vec3(1.0f);
		auto close = std::make_shared<GuiHudActionButton>(closeParams, [this, i]() { _OpenDeleteConfirmation(i); });
		button->AddChild(close);
		auto editParams = GuiButtonParams::PanelButton(GuiTriggerRename::ActionSize);
		editParams.Texture = "rename_pencil"; editParams.OverTexture = "rename_pencil_over"; editParams.DownTexture = "rename_pencil_down";
		editParams.TintColor = glm::vec3(1.0f);
		editParams.Size = {GuiTriggerRename::ActionSize, GuiTriggerRename::ActionSize}; editParams.MinSize = editParams.Size;
		editParams.Position = {GuiTriggerRename::ActionX, GuiTriggerRename::RowY + GuiTriggerRename::ActionYInset};
		auto edit = std::make_shared<GuiHudActionButton>(editParams, [this, i]() { _OpenRename(i); });
		button->AddChild(edit);
		auto inputSocket = std::make_shared<GuiHudSocket>(
			utils::Position2d{ 0, static_cast<int>(_TriggerButtonHeight) -
				_TriggerInputPinTopOffset - static_cast<int>(_SocketSize / 2u) },
			_SocketSize,
			glm::vec3(0.86f, 0.24f, 0.26f));
		button->AddChild(inputSocket);

		auto outputSocket = std::make_shared<GuiHudSocket>(
			utils::Position2d{ 0, _TriggerOutputPinBottomOffset - static_cast<int>(_SocketSize / 2u) },
			_SocketSize,
			glm::vec3(0.92f, 0.79f, 0.20f));
		button->AddChild(outputSocket);
		GuiLabelParams sourceParams;
		sourceParams.Position = {16, 3}; sourceParams.Size = {100u, 18u};
		sourceParams.MinSize = sourceParams.Size; sourceParams.String = "";
		sourceParams.ClipText = true; sourceParams.Ellipsize = true; sourceParams.GuiPassThrough = true;
		auto sourceLabel = std::make_shared<GuiLabel>(sourceParams);
		button->AddChild(sourceLabel);
		_triggerWidgets.push_back({ button, close, edit, rename, inputSocket, outputSocket, sourceLabel, manual });
		_triggerList->AddChild(button);
	}
	const auto logicalHeight = _triggerNames.empty() ? 1u :
		static_cast<unsigned int>(_triggerNames.size()) * _TriggerButtonHeight +
		static_cast<unsigned int>(_triggerNames.size() - 1u) * _RightRailSpacing;
	_triggerList->SetSize({ _TriggerButtonWidth, logicalHeight });

	GuiScrollPanelParams scrollParams = GuiScrollPanelParams::PanelScroll(_TriggerButtonWidth, 1u);
	scrollParams.ScrollBarWidth = 8u;
	scrollParams.Texture = "";
	scrollParams.OverTexture = "";
	scrollParams.DownTexture = "";
	_triggerScroll = std::make_shared<GuiScrollPanel>(scrollParams);
	_triggerScroll->SetContent(_triggerList);
	_triggerRail->AddChild(_triggerScroll);

	GuiButtonParams addParams;
	addParams.Texture = "trigger_add";
	addParams.OverTexture = "trigger_add_over";
	addParams.DownTexture = "trigger_add_down";
	addParams.Size = { _TriggerControlSize, _TriggerControlSize };
	addParams.MinSize = addParams.Size;
	addParams.TextPadding = 0u;
	addParams.TintColor = glm::vec3(1.0f);
	_addTriggerButton = std::make_shared<GuiHudActionButton>(addParams, [this]() { _AddTrigger(); });
	_triggerRail->AddChild(_addTriggerButton);

	GuiLabelParams statusParams = GuiLabelParams::PanelScrollRow(
		_performanceGroupFeedback.empty() ? (_quantisationFeedback.empty() ? _clockStatusText : _quantisationFeedback) : _performanceGroupFeedback, 0u);
	statusParams.Ellipsize = true;
	statusParams.Size = { 300u, GuiLabelParams::RowHeight };
	statusParams.MinSize = { 160u, GuiLabelParams::RowHeight };
	_routingStatusLabel = std::make_shared<GuiLabel>(statusParams);
	GuiElementParams statusPanelParams;
	statusPanelParams.Texture = "status_bar_background";
	statusPanelParams.TextureShader = "texture_tinted";
	statusPanelParams.TintColor = glm::vec3(1.0f);
	statusPanelParams.TextureOpacity = 1.0f;
	_statusPanel = std::make_shared<GuiPanel>(statusPanelParams);
	_statusPanel->AddChild(_routingStatusLabel);
	AddChild(_statusPanel);
}

void GuiHud::_RebuildPanels()
{
	CancelTriggerRenames();
	const int previousScrollOffset = _triggerScroll ? _triggerScroll->ScrollOffset() : 0;
	const int previousAudioOffset = _topAudioScroll ? _topAudioScroll->ScrollOffset() : 0;
	const int previousMidiOffset = _topMidiScroll ? _topMidiScroll->ScrollOffset() : 0;
	const bool revealNewest = _revealNewestTrigger;
	_sourceWidgets.clear();
	_triggerWidgets.clear();
	_inputVus.clear();
	_topStrip.reset();
	_topSourceRow.reset();
	_topInputRow.reset();
	_topMidiRow.reset();
	_topAudioScroll.reset();
	_topMidiScroll.reset();
	_triggerRail.reset();
	_triggerScroll.reset();
	_triggerList.reset();
	_addTriggerButton.reset();
	_routingStatusLabel.reset();
	_lastRoutingEditAvailability.reset();
	_children.clear();

	_BuildPanels();
	_LayoutPanels();
	// The rebuilt controls and VU meters need GL resources on the render thread.
	_resourcesNeedInitialising.store(true, std::memory_order_release);
	if (_triggerScroll && !revealNewest)
		_triggerScroll->SetScrollOffset(previousScrollOffset);
	if (_topAudioScroll)
		_topAudioScroll->SetScrollOffset(previousAudioOffset);
	if (_topMidiScroll)
		_topMidiScroll->SetScrollOffset(previousMidiOffset);
	_lastTriggerScrollOffset = _triggerScroll ? _triggerScroll->ScrollOffset() : 0;
	_lastAudioScrollOffset = _topAudioScroll ? _topAudioScroll->ScrollOffset() : 0;
	_lastMidiScrollOffset = _topMidiScroll ? _topMidiScroll->ScrollOffset() : 0;
	_hoveredCableEndpoint.reset();
	_hoveredCableRoute.reset();
	_hoveredCableEnd.reset();
	_cablesDirty = true;
}

void GuiHud::SetCableRevealHeld(bool held)
{
	if (_cableRevealHeld == held) return;
	_cableRevealHeld = held;
	_cablesDirty = true;
	_hoveredCableRoute.reset();
	_hoveredCableEnd.reset();
	_hoveredCableEndpoint.reset();
	if (_cableHoverPoint) _UpdateCableHover(*_cableHoverPoint);
}

void GuiHud::SetAudioInputPeak(unsigned int channel, float peak, unsigned int numSamps)
{
	if (channel < _inputVus.size())
		_inputVus[channel]->SetPeak(peak, numSamps);
}

void GuiHud::SetMidiInputPeak(unsigned int input, float peak, unsigned int numSamps)
{
	const auto vuIndex = _audioInputCount + input;
	if (vuIndex < _inputVus.size())
		_inputVus[vuIndex]->SetPeak(peak, numSamps);
}

void GuiHud::PublishRoutingConfig(unsigned int audioInputCount,
	std::vector<std::string> midiInputNames,
	std::shared_ptr<const engine::RigSnapshot> routing)
{
	_pendingRoutingPresentation.store(std::make_shared<const RoutingPresentation>(
		RoutingPresentation{ audioInputCount, std::move(midiInputNames), std::move(routing) }),
		std::memory_order_release);
}

bool GuiHud::ApplyPendingRoutingConfig()
{
	const auto pending = _pendingRoutingPresentation.exchange({}, std::memory_order_acquire);
	if (!pending) return false;
	SetRoutingConfig(pending->AudioInputCount, pending->MidiInputNames, *pending->Routing);
	return true;
}

void GuiHud::SetRoutingConfig(unsigned int audioInputCount,
	std::vector<std::string> midiInputNames,
	const engine::RigSnapshot& routing)
{
	if (_displayedRevision != 0u && _displayedRevision != routing.Revision)
	{
		_CancelCableDrag();
		_deleteTriggerIndex.reset();
		if (_popupManager)
		{
			_popupManager->Close(_deletePopup);
		}
	}
	_displayedRevision = routing.Revision;
	_displayedRig = routing.Rig;
	_audioInputCount = audioInputCount;
	_midiInputNames.clear();
	for (auto& name : midiInputNames)
		if (!name.empty())
			_midiInputNames.push_back(std::move(name));

	_routingGraph = routing.Graph.Triggers;
	_cableMonitors.SetRouting(_routingGraph);
	_sourceEndpoints.clear();
	for (unsigned int channel = 0u; channel < _audioInputCount; ++channel)
		_sourceEndpoints.push_back({ io::RigFileRouting::SourceKind::Adc, channel, {}, true });
	for (const auto& name : _midiInputNames)
		_sourceEndpoints.push_back({ io::RigFileRouting::SourceKind::Midi, 0u, name, true });
	for (const auto& resolvedTrigger : _routingGraph)
	{
		for (const auto& source : resolvedTrigger.Sources)
		{
			const auto exists = std::find_if(_sourceEndpoints.begin(), _sourceEndpoints.end(), [&source](const auto& endpoint)
			{
				return endpoint.Kind == source.Kind && endpoint.AdcChannel == source.AdcChannel &&
					endpoint.MidiDevice == source.MidiDevice;
			});
			if (exists == _sourceEndpoints.end())
				_sourceEndpoints.push_back(source);
		}
	}

	_triggers.assign(_routingGraph.size(), {});
	_triggerNames.clear();
	for (const auto& resolvedTrigger : _routingGraph)
	{
		auto label = resolvedTrigger.TriggerName;
		if (resolvedTrigger.Reason == io::RigFileRouting::Warning::TargetMissing)
			label += " [target missing]";
		else if (resolvedTrigger.Reason == io::RigFileRouting::Warning::TargetAmbiguous)
			label += " [target ambiguous]";
		else if (!resolvedTrigger.StationIndex.has_value())
			label += " [unbound]";
		if (std::any_of(resolvedTrigger.ControlSources.begin(), resolvedTrigger.ControlSources.end(),
			[](const io::RigFileRouting::ControlSource& source) { return source.Available && !*source.Available; }))
			label += " [control device unavailable]";
		_triggerNames.push_back(std::move(label));
	}
	for (const auto& runtimeTrigger : routing.Triggers)
	{
		if (runtimeTrigger.RigTriggerIndex < _triggers.size())
			_triggers[runtimeTrigger.RigTriggerIndex] = runtimeTrigger.Instance;
	}
	_RebuildPanels();
}

unsigned int GuiHud::SourceCardWidth(unsigned int viewportWidth, unsigned int count)
{
	if (count == 0u) return 0u;
	const auto gaps = static_cast<unsigned long long>(count - 1u) * GuiStackPanelParams::PanelRowSpacing + 4u;
	const auto usable = viewportWidth > gaps ? viewportWidth - gaps : 0u;
	return static_cast<unsigned int>(std::clamp(usable / count, 80ull, 160ull));
}

Rect2d GuiHud::_TopStripLayout(int preferredHeight)
{
	const int width = static_cast<int>(GetSize().Width), height = static_cast<int>(GetSize().Height);
	const int marginX = std::min(_OuterMargin, width / 2), marginY = std::min(_TopPosY, height / 2);
	const int left = marginX, right = width - marginX, top = height - marginY;
	const int floor = std::min(top, GuiStyle::StatusBarHeight + marginY);
	const int available = std::max(0, right - left);
	int stripWidth = available;
	float stripTop = static_cast<float>(top);
	bool retargeting = false;
	if (_topPanelLayout && !_topPanelLayout->PresentedBounds.IsEmpty())
	{
		const auto& panel = *_topPanelLayout;
		const auto sideSpan = [&](const Rect2d& bounds) { return std::max(0, right - std::max(left, bounds.Right + _SourcePanelGap)); };
		const int span = sideSpan(panel.PresentedBounds);
		const int expandedSpan = sideSpan(panel.ExpandedBounds), collapsedSpan = sideSpan(panel.CollapsedBounds);
		const int minimum = static_cast<int>(_TopStripMinWidth);
		if (expandedSpan >= minimum) stripWidth = span;
		else
		{
			stripTop = static_cast<float>(std::min(top, panel.PresentedBounds.Bottom - _SourcePanelGap));
			if (collapsedSpan >= minimum)
			{
				// Contract the stacked rectangle along the same body progress. Using
				// the tiny deficit at the 320px threshold would snap its width near
				// that breakpoint. Rise only after horizontal body retraction.
				const float body = std::clamp((panel.Progress - GuiTopPanelLayout::DockingPhase) /
					(1.0f - GuiTopPanelLayout::DockingPhase), 0.0f, 1.0f);
				stripWidth = static_cast<int>(std::lround(std::lerp(static_cast<float>(collapsedSpan), static_cast<float>(available), body)));
				const float dock = std::clamp(panel.Progress / GuiTopPanelLayout::DockingPhase, 0.0f, 1.0f);
				stripTop = std::lerp(static_cast<float>(top), stripTop, dock);
			}
		}
		if (_retargetStrip)
		{
			retargeting = true;
			if (!_stripRetargetActive || _stripTargetExpanded != panel.Expanded)
			{
				_stripRetargetProgress = panel.Progress;
				_stripTargetExpanded = panel.Expanded;
			}
			_stripRetargetActive = true;
			_retargetStrip = false;
		}
		if (_stripRetargetActive)
		{
			const float target = _stripTargetExpanded ? 1.0f : 0.0f;
			const float fraction = _stripRetargetProgress == target ? 1.0f :
				std::clamp((panel.Progress - _stripRetargetProgress) / (target - _stripRetargetProgress), 0.0f, 1.0f);
			const bool targetStacked = (_stripTargetExpanded ? expandedSpan : collapsedSpan) < minimum;
			const float first = std::min(1.0f, fraction * 2.0f), second = std::max(0.0f, fraction * 2.0f - 1.0f);
			const float widthPhase = targetStacked ? second : first;
			// Expanding starts revealing the body at DockingPhase. A resize from
			// the docked side must finish lowering Inputs before that first pixel,
			// rather than use half of the remaining whole-panel animation.
			const bool clearBeforeBody = targetStacked && _stripTargetExpanded &&
				_stripRetargetProgress < GuiTopPanelLayout::DockingPhase;
			const float topPhase = clearBeforeBody
				? std::clamp((panel.Progress - _stripRetargetProgress) /
					(GuiTopPanelLayout::DockingPhase - _stripRetargetProgress), 0.0f, 1.0f)
				: (targetStacked ? first : second);
			if (retargeting)
			{
				_stripWidthAnchorPhase = widthPhase;
				_stripTopAnchorPhase = topPhase;
			}
			const auto remainingFraction = [](float phase, float anchor) {
				return anchor == 1.0f ? 1.0f : std::clamp((phase - anchor) / (1.0f - anchor), 0.0f, 1.0f);
			};
			// Repeated resize events retain the original phase deadline. Reanchor
			// geometry without restarting the horizontal/vertical sequence.
			stripWidth = static_cast<int>(std::lround(std::lerp(static_cast<float>(right - _stripRetargetLeft),
				static_cast<float>(stripWidth), remainingFraction(widthPhase, _stripWidthAnchorPhase))));
			const float offset = std::lerp(_stripRetargetOffset, static_cast<float>(top) - stripTop,
				remainingFraction(topPhase, _stripTopAnchorPhase));
			stripTop = static_cast<float>(top) - offset;
			if (fraction == 1.0f) _stripRetargetActive = false;
		}
		stripWidth = std::clamp(stripWidth, std::min(minimum, available), available);
		// A resize can remove actual space. Clamp that unavoidable collision;
		// otherwise the retained presentation reaches its target with panel motion.
		if (right - stripWidth < panel.PresentedBounds.Right + _SourcePanelGap)
			stripTop = std::min(stripTop, static_cast<float>(panel.PresentedBounds.Bottom - _SourcePanelGap));
	}
	stripWidth = std::clamp(stripWidth, std::min(static_cast<int>(_TopStripMinWidth), available), available);
	const int upper = std::clamp(static_cast<int>(std::lround(stripTop)), floor, top);
	if (retargeting)
	{
		// Continue from the feasible presentation after any viewport clamp.
		_stripRetargetOffset = static_cast<float>(top - upper);
		_stripRetargetLeft = right - stripWidth;
	}
	const int stripHeight = std::min(std::max(0, preferredHeight), upper - floor);
	return { right - stripWidth, upper - stripHeight, right, upper };
}

void GuiHud::_LayoutPanels()
{
	const int width = static_cast<int>(GetSize().Width);
	const int height = static_cast<int>(GetSize().Height);
	const int marginX = std::min(_OuterMargin, width / 2);
	const int marginY = std::min(_TopPosY, height / 2);

	auto strip = _TopStripLayout(static_cast<int>(_TopStripHeight));
	int topWidth = strip.Right - strip.Left;
	int topHeight = strip.Top - strip.Bottom;
	const int padding = std::min(static_cast<int>(_TopStripPadding), std::min(topWidth, topHeight) / 2);
	const int innerWidth = std::max(0, topWidth - 2 * padding);
	int rowHeight = std::min(static_cast<int>(_SourceViewportHeight), std::max(0, topHeight - 2 * padding));
	_topSourceRow->SetVisible(innerWidth > 0 && rowHeight > 0);
	const auto audioCount = static_cast<unsigned int>(std::count_if(_sourceEndpoints.begin(), _sourceEndpoints.end(),
		[](const auto& source) { return source.Kind == io::RigFileRouting::SourceKind::Adc; }));
	const auto midiCount = static_cast<unsigned int>(_sourceEndpoints.size()) - audioCount;
	const int categoryGap = audioCount && midiCount ? std::min(static_cast<int>(GuiStackPanelParams::PanelRowSpacing - 4u), innerWidth) : 0;
	const int labelWidth = innerWidth >= static_cast<int>((audioCount + midiCount) * 84u) + 100 ? 100 : 0;
	const auto budget = static_cast<unsigned int>(std::max(0, innerWidth - labelWidth - categoryGap));
	auto audioWidth = audioCount + midiCount ? static_cast<unsigned int>(static_cast<unsigned long long>(budget) * audioCount / (audioCount + midiCount)) : 0u;
	// Keep a minority category usable too: one minimum-width card plus the
	// row's 2px padding on each side. Below this budget retain real clipping.
	constexpr unsigned int categoryMinimum = 84u;
	if (audioCount && midiCount && budget >= categoryMinimum * 2u)
		audioWidth = std::clamp(audioWidth, categoryMinimum, budget - categoryMinimum);
	auto midiWidth = midiCount ? budget - audioWidth : 0u;
	const auto audioCard = SourceCardWidth(audioWidth, audioCount);
	const auto midiCard = SourceCardWidth(midiWidth, midiCount);
	// Shrink category viewports to their occupied cards before right-aligning the group.
	const auto occupiedWidth = [](unsigned int count, unsigned int card) {
		return count ? count * card + (count - 1u) * GuiStackPanelParams::PanelRowSpacing + 4u : 0u;
	};
	audioWidth = std::min(audioWidth, occupiedWidth(audioCount, audioCard));
	midiWidth = std::min(midiWidth, occupiedWidth(midiCount, midiCard));
	const bool sourceScrolls = audioWidth < occupiedWidth(audioCount, audioCard) || midiWidth < occupiedWidth(midiCount, midiCard);
	const int desiredRowHeight = static_cast<int>(_SourceButtonHeight + 4u + (sourceScrolls ? _SourceScrollBarHeight : 0u));
	rowHeight = std::min(rowHeight, desiredRowHeight);
	// Keep the full decorative border and the shared header's vertical padding
	// even when the source cards need only one short row beside the title.
	topHeight = std::min(std::max(rowHeight + 2 * padding,
		2 * GuiPanelHeader::BorderInset + GuiPanelHeader::BandHeight),
		std::max(0, height - 2 * marginY - GuiStyle::StatusBarHeight));
	strip = _TopStripLayout(topHeight);
	topHeight = strip.Top - strip.Bottom;
	rowHeight = std::min(rowHeight, std::max(0, topHeight - 2 * padding));
	_topStrip->SetPosition({strip.Left, strip.Bottom});
	_topStrip->SetSize({static_cast<unsigned int>(topWidth), static_cast<unsigned int>(topHeight)});
	_topStrip->SetVisible(topWidth > 0 && topHeight > 0);
	_topSourceRow->SetVisible(innerWidth > 0 && rowHeight > 0);
	_topSourceRow->SetSize({ audioWidth + midiWidth + static_cast<unsigned int>(categoryGap), static_cast<unsigned int>(rowHeight) });

	for (size_t i = 0; i < _sourceWidgets.size(); ++i)
	{
		const auto cardWidth = _sourceEndpoints[i].Kind == io::RigFileRouting::SourceKind::Adc ? audioCard : midiCard;
		auto& widgets = _sourceWidgets[i];
		widgets.Button->SetSize({ cardWidth, _SourceButtonHeight });
		widgets.Socket->SetPosition({ static_cast<int>(cardWidth / 2u) - static_cast<int>(_SocketSize / 2u),
			_SourceSocketY - (_sourceEndpoints[i].Kind == io::RigFileRouting::SourceKind::Adc ? 2 : 0) });
		if (auto label = widgets.Button->TryGetChild(0u))
			label->SetSize({ cardWidth > 8u ? cardWidth - 8u : 0u, _SourceButtonHeight - 4u });
	}
	const auto layoutCategory = [rowHeight](const std::shared_ptr<GuiStackPanel>& row, const std::shared_ptr<GuiScrollPanel>& scroll,
		unsigned int count, unsigned int cardWidth, unsigned int viewportWidth)
	{
		if (!row || !scroll) return;
		const auto contentWidth = count ? count * cardWidth + (count - 1u) * GuiStackPanelParams::PanelRowSpacing + 4u : 0u;
		row->SetPadding(2u, 2u);
		row->SetSize({ contentWidth, _SourceButtonHeight + 4u });
		row->ComputeLayout();
		scroll->SetSize({ viewportWidth, static_cast<unsigned int>(rowHeight) });
		scroll->SetVisible(viewportWidth > 0 && rowHeight > 0);
	};
	layoutCategory(_topInputRow, _topAudioScroll, audioCount, audioCard, audioWidth);
	layoutCategory(_topMidiRow, _topMidiScroll, midiCount, midiCard, midiWidth);
	_topSourceRow->SetPosition({ topWidth - padding - static_cast<int>(_topSourceRow->GetSize().Width), (topHeight - rowHeight) / 2 });
	if (auto header = _topStrip->TryGetChild(0u))
	{
		std::static_pointer_cast<GuiPanelHeader>(header)->Layout(_topStrip->GetSize(), false);
		header->SetVisible(labelWidth > 0 && rowHeight >= 28);
	}
	_topSourceRow->ComputeLayout();
	const int railWidth = std::min(static_cast<int>(_RightRailWidth), std::max(0, width - 2 * marginX));
	const int railBottom = std::min(GuiStyle::StatusBarHeight + 8, height);
	const int railX = std::max(0, width - marginX - railWidth);
	int railTop = topWidth > 0 && topHeight > 0 ? std::max(railBottom, strip.Bottom - _SourcePanelGap) : height - marginY;
	if (_topPanelLayout && !_topPanelLayout->PresentedBounds.IsEmpty() &&
		railX < _topPanelLayout->PresentedBounds.Right + _SourcePanelGap)
		railTop = std::min(railTop, std::max(railBottom, _topPanelLayout->PresentedBounds.Bottom - _SourcePanelGap));
	const int railHeight = std::max(0, railTop - railBottom);
	_triggerRail->SetPosition({ railX, railBottom });
	_triggerRail->SetSize({ static_cast<unsigned int>(railWidth), static_cast<unsigned int>(railHeight) });
	_triggerRail->SetVisible(railWidth > 0 && railHeight > 0);
	// Keep trigger actions reachable in the supported compact profile.
	const int triggerHeader = std::min(GuiPanelHeader::ContentTopInset,
		std::max(0, railHeight - static_cast<int>(_TriggerControlSize) - 80));
	const int triggerRemaining = railHeight - triggerHeader;
	// Prefer a 100px pedal viewport by reducing spare footer padding first.
	// At smaller sizes retain the add button and scroll the remaining pedal area.
	const int triggerFooter = std::min(static_cast<int>(_TriggerFooterHeight),
		std::max(std::min(static_cast<int>(_TriggerControlSize), triggerRemaining), triggerRemaining - 100));
	const int triggerViewport = std::max(0, triggerRemaining - triggerFooter);
	_triggerScroll->SetPosition({ 0, triggerFooter });
	_triggerScroll->SetSize({ static_cast<unsigned int>(railWidth), static_cast<unsigned int>(triggerViewport) });
	_triggerScroll->SetVisible(railWidth > 0 && triggerViewport > 0);
	const int triggerSidePadding = std::max(0, (railWidth - static_cast<int>(_TriggerButtonWidth)) / 2);
	_triggerList->SetPadding(static_cast<unsigned int>(triggerSidePadding), 0u);
	_triggerList->SetSize({ static_cast<unsigned int>(railWidth), _triggerList->GetSize().Height });
	if (auto header = _triggerRail->TryGetChild(0u))
	{
		std::static_pointer_cast<GuiPanelHeader>(header)->Layout(_triggerRail->GetSize());
		header->SetVisible(railWidth >= 80 && triggerHeader == GuiPanelHeader::ContentTopInset);
	}
	_addTriggerButton->SetPosition({ std::max(0, (railWidth - static_cast<int>(_TriggerControlSize)) / 2),
		std::max(0, (triggerFooter - static_cast<int>(_TriggerControlSize)) / 2) });
	_addTriggerButton->SetVisible(railWidth >= static_cast<int>(_TriggerControlSize) && triggerFooter >= static_cast<int>(_TriggerControlSize));

	_triggerList->ComputeLayout();
	const int statusWidth = GuiStyle::StatusBarWidth(width);
	const int statusHeight = std::min(GuiStyle::StatusBarHeight, height);
	_statusPanel->SetPosition({ 0, 0 });
	_statusPanel->SetSize({ static_cast<unsigned int>(width), static_cast<unsigned int>(statusHeight) });
	_statusPanel->SetVisible(width > 0 && statusHeight > 0);
	_routingStatusLabel->SetPosition({ GuiStyle::TempoColumnWidth(statusWidth), std::max(0, (statusHeight - 22) / 2) });
	_routingStatusLabel->SetSize({ static_cast<unsigned int>(GuiStyle::StatusColumnWidth(statusWidth)), 22u });
	_routingStatusLabel->SetVisible(GuiStyle::StatusColumnWidth(statusWidth) > 0 && statusHeight >= 22);
	if (_revealNewestTrigger && !_triggerNames.empty())
	{
		_RevealTrigger(_triggerNames.size() - 1u);
		_revealNewestTrigger = false;
	}
	_cablesDirty = true;
}
bool GuiHud::_InitCableShader(ResourceLib& resourceLib)
{
	auto shaderOpt = resourceLib.GetResource("cable");
	if (!shaderOpt.has_value())
		return false;

	auto resource = shaderOpt.value().lock();
	if (!resource || (SHADER != resource->GetType()))
		return false;

	_cableShader = std::dynamic_pointer_cast<ShaderResource>(resource);
	return true;
}

bool GuiHud::_InitCableVertexArray()
{
	if (_cableVertexArray != 0)
		return true;

	glGenVertexArrays(1, &_cableVertexArray);
	glBindVertexArray(_cableVertexArray);

	glGenBuffers(1, &_cableVertexBuffer);
	glBindBuffer(GL_ARRAY_BUFFER, _cableVertexBuffer);
	glBufferData(GL_ARRAY_BUFFER, sizeof(float) * 2u, nullptr, GL_DYNAMIC_DRAW);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
	glEnableVertexAttribArray(0);

	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindVertexArray(0);

	GlUtils::CheckError("GuiHud::_InitCableVertexArray()");
	return true;
}

void GuiHud::_DrawOverlayElement(base::DrawContext& ctx,
	const std::shared_ptr<base::GuiElement>& element) const
{
	if (!element)
		return;
	const auto parent = element->Parent();
	if (!parent)
		return;
	const auto parentPosition = parent->GlobalPosition() - GlobalPosition();
	auto& glCtx = dynamic_cast<GlDrawContext&>(ctx);
	glCtx.PushMvp(glm::translate(glm::mat4(1.0f),
		glm::vec3(static_cast<float>(parentPosition.X), static_cast<float>(parentPosition.Y), 0.0f)));
	element->Draw(ctx);
	glCtx.PopMvp();
}

void GuiHud::_DrawCables(base::DrawContext& ctx)
{
	if (_editedCableTrigger && std::chrono::steady_clock::now() >= _cableEditRevealUntil)
	{
		_editedCableTrigger.reset();
		_cablesDirty = true;
	}
	// Geometry changes and active fades need a new frame; settled hidden cables do not.
	const bool fading = std::any_of(_cableFades.begin(), _cableFades.end(), [](const CableFade& fade) {
		return fade.Alpha > 0.0f && fade.Alpha < 1.0f;
	});
	if (_cablesDirty || fading) _RebuildCableVertices();
	else _lastCableFrame = std::chrono::steady_clock::now();

	auto shader = _cableShader.lock();
	if (!shader || (_cableVertexArray == 0) || (_cableVertexBuffer == 0))
		return;

	if (_cableColors.empty())
		return;

	_cableRenderColors = _cableColors;

	auto& glCtx = dynamic_cast<GlDrawContext&>(ctx);
	const auto program = shader->GetId();
	glUseProgram(program);
	shader->SetUniforms(glCtx);
	const auto pointsUniform = glGetUniformLocation(program, "CableControlPoints");
	const auto countUniform = glGetUniformLocation(program, "CableCount");
	glUniform1i(glGetUniformLocation(program, "SegmentCount"), _CableSegments);
	glBindVertexArray(_cableVertexArray);

	const auto colorUniform = glGetUniformLocation(program, "CableColors");
	const auto drawPass = [&](float width, float brightness, float alphaMultiplier)
	{
		for (std::size_t i = 0u; i < _cableColors.size(); ++i)
		{
			const auto& color = _cableColors[i];
			_cableRenderColors[i] = glm::vec4(
				std::clamp(color.r * brightness, 0.0f, 1.0f),
				std::clamp(color.g * brightness, 0.0f, 1.0f),
				std::clamp(color.b * brightness, 0.0f, 1.0f),
				std::clamp(color.a * alphaMultiplier, 0.0f, 1.0f));
		}

		glLineWidth(width);
		// cable.vert has 64 control points: four per curve. Retaining clipped
		// connections must not overflow that uniform array in populated scenes.
		for (size_t first = 0; first < _cableRenderColors.size(); first += _CableBatchSize)
		{
			const auto count = static_cast<GLsizei>(std::min(_CableBatchSize, _cableRenderColors.size() - first));
			glUniform4fv(pointsUniform, count * 4,
				reinterpret_cast<const GLfloat*>(_cableControlPoints.data() + first * 4));
			glUniform4fv(colorUniform, count,
				reinterpret_cast<const GLfloat*>(_cableRenderColors.data() + first));
			glUniform1i(countUniform, count);
			glDrawArraysInstanced(GL_LINE_STRIP, 0, _CableSegments, count);
		}
	};

	drawPass(6.5f, 0.52f, 0.95f);
	drawPass(3.2f, 1.08f, 1.00f);

	glBindVertexArray(0);
	glUseProgram(0);
}

void GuiHud::SetStationAnchors(std::vector<StationAnchor> anchors)
{
	const auto same = [](const StationAnchor& a, const StationAnchor& b) {
		const bool sameScreen = a.ScreenPosition.has_value() == b.ScreenPosition.has_value()
			&& (!a.ScreenPosition || (a.ScreenPosition->x == b.ScreenPosition->x
				&& a.ScreenPosition->y == b.ScreenPosition->y));
		return a.StationIndex == b.StationIndex && a.StationName == b.StationName
			&& sameScreen && a.color.r == b.color.r && a.color.g == b.color.g
			&& a.color.b == b.color.b && a.color.a == b.color.a;
	};
	if (anchors.size() == _stationAnchors.size()
		&& std::equal(anchors.begin(), anchors.end(), _stationAnchors.begin(), same)) return;
	_stationAnchors = std::move(anchors);
	_cablesDirty = true;
}

std::optional<GuiHud::OverdubOutput> GuiHud::OverdubOutputAt(Position2d point) const
{
	if (!IsVisible() || !IsEnabled() || _RoutingEditAvailability() == RoutingEditAvailability::Applying ||
		(_currentRigRevision && _currentRigRevision() != _displayedRevision)) return std::nullopt;
	std::vector<CableInteraction::Endpoint> endpoints;
	std::vector<CableInteraction::Cable> cables;
	BuildInteractionGeometry(endpoints, cables);
	_FilterCableHits(endpoints, cables, point);
	for (const auto& endpoint : endpoints)
		if (endpoint.Kind == CableInteraction::EndpointKind::TriggerOutput && !endpoint.Continuation &&
			endpoint.TriggerIndex && CableInteraction::HitTest(endpoint, point, 10.0f))
		{
			const auto i = *endpoint.TriggerIndex;
			if (i < _triggers.size() && i < _displayedRig.Triggers.size() && !_triggers[i].expired())
				return OverdubOutput{_triggers[i], _displayedRig.Triggers[i].Id,
					_displayedRig.Triggers[i].StationTarget, i < _routingGraph.size() ? _routingGraph[i].StationIndex : std::nullopt, _displayedRevision};
		}
	return std::nullopt;
}

bool GuiHud::IsCurrentOverdubOutput(const OverdubOutput& output) const
{
	if (output.Revision != _displayedRevision || !IsVisible() || !IsEnabled() ||
		_RoutingEditAvailability() == RoutingEditAvailability::Applying ||
		(_currentRigRevision && _currentRigRevision() != output.Revision)) return false;
	const auto trigger = output.Trigger.lock();
	for (std::size_t i = 0u; trigger && i < _triggers.size() && i < _displayedRig.Triggers.size(); ++i)
		if (_triggers[i].lock() == trigger && _displayedRig.Triggers[i].Id == output.TriggerId &&
			_displayedRig.Triggers[i].StationTarget == output.StationTarget) return true;
	return false;
}

void GuiHud::PrepareOverdubSourcesLocked(const std::shared_ptr<engine::Trigger>& dragging)
{
	_overdubSourceHints.resize(_triggerWidgets.size());
	for (std::size_t i = 0u; i < _triggerWidgets.size(); ++i)
	{
		const auto trigger = i < _triggers.size() ? _triggers[i].lock() : nullptr;
		const auto source = trigger ? trigger->NextOverdubSource() : nullptr;
		const bool explicitChoice = trigger && trigger->HasExplicitNextOverdubSource();
		const bool invalid = explicitChoice && trigger->NextOverdubSourceInvalid();
		std::string label = invalid ? "Next invalid" : source ? "Next source" : "";
		if (source)
			if (const auto station = std::dynamic_pointer_cast<engine::Station>(source->Parent()))
			{
				const auto& takes = station->GetLoopTakes();
				const auto found = std::find(takes.begin(), takes.end(), source);
				if (found != takes.end()) label = "Next take " + std::to_string(std::distance(takes.begin(), found) + 1);
			}
		_triggerWidgets[i].SourceLabel->SetString(label);
		_triggerWidgets[i].SourceLabel->SetTextColor(invalid ? glm::vec3(1.0f, 0.35f, 0.25f) : glm::vec3(0.25f, 0.95f, 0.85f));
		if (auto socket = std::dynamic_pointer_cast<GuiHudSocket>(_triggerWidgets[i].OutputSocket))
			socket->SetTint(trigger == dragging ? glm::vec3(0.95f, 0.35f, 1.0f) : invalid ? glm::vec3(1.0f, 0.3f, 0.2f)
				: explicitChoice ? glm::vec3(0.2f, 0.95f, 0.8f) : glm::vec3(0.92f, 0.79f, 0.20f));
		_overdubSourceHints[i] = (explicitChoice ? trigger->NextOverdubSourceStatus() + ". " : "")
			+ "Shift-drag output to choose next overdub source. Shift-right-click output clears to latest.";
	}
}

void GuiHud::SetOverdubSourceFeedback(std::string text)
{
	if (_overdubSourceFeedback == text) return;
	_overdubSourceFeedback = std::move(text);
	if (_routingStatusLabel && !_overdubSourceFeedback.empty()) _routingStatusLabel->SetString(_overdubSourceFeedback);
	else _lastRoutingEditAvailability.reset();
}

actions::ActionResult GuiHud::_BeginCableDrag(Position2d point)
{
	if (_RoutingEditAvailability() != RoutingEditAvailability::Ready)
		return actions::ActionResult::NoAction();
	_UpdateCableHover(point);
	std::vector<CableInteraction::Endpoint> endpoints;
	std::vector<CableInteraction::Cable> cables;
	BuildInteractionGeometry(endpoints, cables);
	_FilterCableHits(endpoints, cables, point);
	const auto canEditTrigger = [this](size_t triggerIndex) { return _CanEditTrigger(triggerIndex); };

	const auto cableEnd = CableInteraction::HitCableEnd(cables, point, _CableEndSize);
	const auto cableIndex = cableEnd.has_value()
		? std::optional<size_t>(cableEnd->first)
		: CableInteraction::HitCable(cables, point, _CableHitRadius);
	if (cableIndex.has_value())
	{
		const auto& cable = cables[cableIndex.value()];
		if (!canEditTrigger(cable.Route.TriggerIndex))
			return actions::ActionResult::NoAction();
		const auto movingEnd = _loopEditorMode && !_cableRevealHeld && cable.Route.Kind == CableInteraction::RouteKind::Station
			? CableInteraction::End::Start
			: cableEnd.has_value() ? cableEnd->second : CableInteraction::ClosestEnd(cable, point);
		const auto& fixed = movingEnd == CableInteraction::End::Start ? cable.Finish : cable.Start;
		if (!fixed.Available || (fixed.Source.has_value() && !fixed.Source->Available))
			return actions::ActionResult::NoAction();
		_cableDrag = CableInteraction::Drag{ cable.Route,
			movingEnd,
			fixed,
			cable.Route.Kind == CableInteraction::RouteKind::Capture ? cable.Start.Source : std::nullopt,
			point,
			std::nullopt };
		_cableDrag->FromCable = true;
	}
	else if (const auto endpointIndex = CableInteraction::HitEndpoint(endpoints, point, _SocketHitRadius); endpointIndex.has_value())
	{
		const auto& endpoint = endpoints[endpointIndex.value()];
		if (!endpoint.Available || (endpoint.Source.has_value() && !endpoint.Source->Available))
			return actions::ActionResult::NoAction();

		CableInteraction::Handle handle{ _displayedRevision, endpoint.TriggerIndex.value_or(static_cast<size_t>(-1)),
			CableInteraction::RouteKind::Capture, 0u };
		CableInteraction::End movingEnd = CableInteraction::End::Finish;
		if (endpoint.Kind == CableInteraction::EndpointKind::AdcSource || endpoint.Kind == CableInteraction::EndpointKind::MidiSource)
		{
			handle.TriggerIndex = static_cast<size_t>(-1);
		}
		else if (endpoint.Kind == CableInteraction::EndpointKind::TriggerInput)
		{
			if (!endpoint.TriggerIndex.has_value() || !canEditTrigger(endpoint.TriggerIndex.value()))
				return actions::ActionResult::NoAction();
			movingEnd = CableInteraction::End::Start;
		}
		else if (endpoint.Kind == CableInteraction::EndpointKind::TriggerOutput)
		{
			if (!endpoint.TriggerIndex.has_value() || !canEditTrigger(endpoint.TriggerIndex.value()))
				return actions::ActionResult::NoAction();
			handle.Kind = CableInteraction::RouteKind::Station;
		}
		else
		{
			if (!endpoint.TriggerIndex.has_value() || !canEditTrigger(endpoint.TriggerIndex.value()))
				return actions::ActionResult::NoAction();
			handle.Kind = CableInteraction::RouteKind::Station;
			movingEnd = CableInteraction::End::Start;
		}
		_cableDrag = CableInteraction::Drag{ handle, movingEnd, endpoint, std::nullopt, point, std::nullopt };
	}
	else if (const auto sourceIndex = _SourceControlAt(point); sourceIndex.has_value())
	{
		const auto& source = _sourceEndpoints[sourceIndex.value()];
		if (!source.Available)
			return actions::ActionResult::NoAction();

		const auto rootPos = GlobalPosition();
		const auto socketPos = _sourceWidgets[sourceIndex.value()].Socket->GlobalPosition();
		const CableInteraction::Endpoint endpoint{
			source.Kind == io::RigFileRouting::SourceKind::Adc
				? CableInteraction::EndpointKind::AdcSource : CableInteraction::EndpointKind::MidiSource,
			{ socketPos.X - rootPos.X + static_cast<int>(_SocketSize / 2u),
				socketPos.Y - rootPos.Y + static_cast<int>(_SocketSize / 2u) },
			std::nullopt, std::nullopt, {}, source, source.Available };

		_cableDrag = CableInteraction::Drag{
			{ _displayedRevision, static_cast<size_t>(-1), CableInteraction::RouteKind::Capture, 0u },
			CableInteraction::End::Finish, endpoint, std::nullopt, point, std::nullopt };
	}

	if (!_cableDrag.has_value())
		return actions::ActionResult::NoAction();
	_cablesDirty = true;
	return { true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr,
		std::static_pointer_cast<base::GuiElement>(shared_from_this()) };
}

void GuiHud::_CancelCableDrag()
{
	CableInteraction::Cancel(_cableDrag);
	_UpdateSocketHighlights();
	_cablesDirty = true;
}

void GuiHud::ClearPointerState()
{
    // Exclusive visual hover also calls this; semantic hint lifetime belongs to Workspace.
	_labelPress.reset();
	_cableMonitors.CancelPress();
	GuiPanel::ClearPointerState();
	if (_cableDrag) _CancelCableDrag();
}

void GuiHud::CancelTriggerRenames()
{
	_labelPress.reset();
	for (auto& widgets : _triggerWidgets) widgets.Rename->Cancel();
}

bool GuiHud::CapturesPointer(Position2d point) const
{
	if (!IsVisible() || !IsEnabled()) return false;
	for (const auto& panel : {_topStrip, _triggerRail, _statusPanel})
		if (panel && panel->IsVisible() && Size2d::RectTest(panel->GetSize(), panel->ParentToLocal(point))) return true;
	return false;
}

bool GuiHud::RouteRenameTouch(actions::TouchAction action)
{
	// Starting a draft acquires text focus; run this release outside Scene's
	// serialized routing dispatch, just like acceptance through blur/Enter.
	if (_labelPress && action.State == actions::TouchAction::TOUCH_UP)
		return OnAction(action).IsEaten;
	const auto global = action.Position + GlobalPosition();
	action.Position = global;
	const bool inViewport = _ContentClip(_triggerScroll).Contains(global);
	for (auto& widgets : _triggerWidgets)
		if (widgets.Rename->OwnsPointer() && widgets.Rename->Touch(widgets.Rename->GlobalToLocal(action), inViewport))
			return true;
	return false;
}

void GuiHud::SetLoopEditorMode(bool enabled)
{
	if (_loopEditorMode == enabled) return;
	_loopEditorMode = enabled;
	_hoveredCableEndpoint.reset();
	_hoveredCableRoute.reset();
	_hoveredCableEnd.reset();
	_CancelCableDrag();
}

bool GuiHud::_CableVisible(const CableInteraction::Cable& cable) const
{
	return CableInteraction::Revealed(cable, _cableRevealHeld, _cableDrag.has_value(), _hoveredCableEndpoint);
}

void GuiHud::_FilterCableHits(std::vector<CableInteraction::Endpoint>& endpoints,
	std::vector<CableInteraction::Cable>& cables, Position2d point) const
{
	const auto global = point + GlobalPosition();
	if (_ContentClip(_triggerScroll).Contains(global))
		for (const auto& widgets : _triggerWidgets)
		{
			// A socket's generous hit radius must not steal a pedal press.
			const auto control = widgets.Card->FindTopmostDescendant(widgets.Card->GlobalToLocal(global));
			if (widgets.Edit->HitTest(widgets.Edit->GlobalToLocal(global)) ||
				widgets.Close->HitTest(widgets.Close->GlobalToLocal(global)) ||
				widgets.Manual->HitTest(widgets.Manual->GlobalToLocal(global)) ||
				std::dynamic_pointer_cast<GuiHudTriggerPedal>(control) ||
				std::dynamic_pointer_cast<GuiHudActionButton>(control) ||
				widgets.Rename->HitLabel(widgets.Rename->GlobalToLocal(global)))
			{ endpoints.clear(); cables.clear(); return; }
		}
	std::erase_if(endpoints, [this](const auto& endpoint) {
		return _loopEditorMode && endpoint.Kind == CableInteraction::EndpointKind::Station;
	});
	std::erase_if(cables, [this, point](const auto& cable) {
		return !_CableVisible(cable) || (!CableInteraction::CanGrabEnd(cable, CableInteraction::End::Finish, _loopEditorMode, _cableRevealHeld) &&
			!CableInteraction::HitTest(cable.Start, point, _CableEndSize));
	});
}

void GuiHud::_DrawCableSockets(base::DrawContext& ctx)
{
	std::vector<CableInteraction::Endpoint> endpoints;
	std::vector<CableInteraction::Cable> cables;
	BuildInteractionGeometry(endpoints, cables);
	for (const auto& anchor : _stationAnchors)
	{
		if (!anchor.ScreenPosition)
			continue;
		const auto root = GlobalPosition();
		const auto point = CableInteraction::ResolveBoundary(*anchor.ScreenPosition - glm::dvec2{ root.X, root.Y },
			{ 0, 0, static_cast<int>(GetSize().Width), static_cast<int>(GetSize().Height) });
		if (!point || point->Clipped)
			continue;
		const bool revealed = _cableRevealHeld || std::any_of(cables.begin(), cables.end(),
			[this, &anchor](const auto& cable) {
				return cable.Finish.Kind == CableInteraction::EndpointKind::Station &&
					cable.Finish.StationIndex == anchor.StationIndex && _CableVisible(cable);
			});
		_stationSocketIcon->SetVisible(!_loopEditorMode || revealed);
		_stationSocketIcon->SetPosition({ point->Position.X - static_cast<int>(_SocketSize / 2u),
			point->Position.Y - static_cast<int>(_SocketSize / 2u) });
		const auto highlighted = _hoveredCableEndpoint.has_value() && !_hoveredCableRoute.has_value() &&
			_hoveredCableEndpoint->Kind == CableInteraction::EndpointKind::Station &&
			_hoveredCableEndpoint->StationIndex == anchor.StationIndex;
		const auto snapped = _cableDrag.has_value() && _cableDrag->Snap.has_value() &&
			_cableDrag->Snap->Kind == CableInteraction::EndpointKind::Station &&
			_cableDrag->Snap->StationIndex == anchor.StationIndex;
		_stationSocketIcon->SetHighlighted(highlighted || snapped);
		_stationSocketIcon->Draw(ctx);
	}

	const auto drawEnd = [this, &ctx](const CableInteraction::Cable& cable, CableInteraction::End end)
	{
		const auto& endpoint = end == CableInteraction::End::Start ? cable.Start : cable.Finish;
		const auto selected = _hoveredCableRoute.has_value() && _hoveredCableEnd == end &&
			_hoveredCableRoute->Revision == cable.Route.Revision &&
			_hoveredCableRoute->TriggerIndex == cable.Route.TriggerIndex &&
			_hoveredCableRoute->Kind == cable.Route.Kind &&
			_hoveredCableRoute->RouteIndex == cable.Route.RouteIndex;
		_cableEndIcon->SetSize(endpoint.Continuation ? Size2d{ 8u, 3u } : Size2d{ _CableEndSize, _CableEndSize });
		_cableEndIcon->SetTint(endpoint.Continuation ? glm::vec3(0.55f, 0.60f, 0.65f) : cable.Route.Kind == CableInteraction::RouteKind::Capture
			? glm::vec3(0.86f, 0.24f, 0.26f) : glm::vec3(0.92f, 0.79f, 0.20f));
		_cableEndIcon->SetHighlighted(selected && !endpoint.Continuation);
		const auto iconSize = _cableEndIcon->GetSize();
		auto iconPos = Position2d{ endpoint.Position.X - static_cast<int>(iconSize.Width / 2u),
			endpoint.Position.Y - static_cast<int>(iconSize.Height / 2u) };
		if (endpoint.Continuation && endpoint.HitBounds)
		{
			const auto bounds = *endpoint.HitBounds;
			iconPos.X = std::clamp(iconPos.X, bounds.Left, std::max(bounds.Left, bounds.Right - static_cast<int>(iconSize.Width)));
			iconPos.Y = std::clamp(iconPos.Y, bounds.Bottom, std::max(bounds.Bottom, bounds.Top - static_cast<int>(iconSize.Height)));
		}
		_cableEndIcon->SetPosition(iconPos);
		_cableEndIcon->Draw(ctx);
	};
	for (const auto& cable : cables)
	{
		// Plugs indicate connections even when curves cannot be edited.
		if ((!_loopEditorMode || _CableVisible(cable)) &&
			cable.Finish.Kind != CableInteraction::EndpointKind::TriggerInput &&
			cable.Finish.Kind != CableInteraction::EndpointKind::TriggerOutput)
			drawEnd(cable, CableInteraction::End::Finish);
	}
	const auto drawSourceEnds = [this, &ctx, &cables, &drawEnd](const std::shared_ptr<GuiScrollPanel>& scroll,
		CableInteraction::EndpointKind kind)
	{
		if (!scroll)
			return;
		const auto clip = _SourceSocketClip(scroll);
		auto& glCtx = dynamic_cast<GlDrawContext&>(ctx);
		glCtx.PushScissorRect({ clip.Left, clip.Bottom }, {
			static_cast<unsigned int>(clip.Right - clip.Left), static_cast<unsigned int>(clip.Top - clip.Bottom) });
		for (const auto& cable : cables)
			if (cable.Start.Kind == kind)
				drawEnd(cable, CableInteraction::End::Start);
		glCtx.PopScissorRect();
	};
	drawSourceEnds(_topAudioScroll, CableInteraction::EndpointKind::AdcSource);
	drawSourceEnds(_topMidiScroll, CableInteraction::EndpointKind::MidiSource);
	if (_triggerScroll)
	{
		auto& glCtx = dynamic_cast<GlDrawContext&>(ctx);
		const auto clip = _ContentClip(_triggerScroll);
		glCtx.PushScissorRect({ clip.Left, clip.Bottom }, {
			static_cast<unsigned int>(clip.Right - clip.Left), static_cast<unsigned int>(clip.Top - clip.Bottom) });
		for (const auto& cable : cables)
		{
			if (cable.Start.Kind == CableInteraction::EndpointKind::TriggerInput ||
				cable.Start.Kind == CableInteraction::EndpointKind::TriggerOutput)
				drawEnd(cable, CableInteraction::End::Start);
			if (cable.Finish.Kind == CableInteraction::EndpointKind::TriggerInput ||
				cable.Finish.Kind == CableInteraction::EndpointKind::TriggerOutput)
				drawEnd(cable, CableInteraction::End::Finish);
		}
		glCtx.PopScissorRect();
	}
}

void GuiHud::_LayoutCableMonitors()
{
	_cableMonitors.BeginLayout();
	const auto clip = _SourceSocketClip(_topAudioScroll);
	if (clip.IsEmpty()) return;
	const auto origin = GlobalPosition();
	const auto localClip = clip.Translated({-origin.X, -origin.Y});
	for (size_t i = 0u; i < _sourceWidgets.size(); ++i)
	{
		const auto& source = _sourceEndpoints[i];
		const auto& card = _sourceWidgets[i].Button;
		if (source.Kind != io::RigFileRouting::SourceKind::Adc || !card->IsVisible()) continue;
		_cableMonitors.Place(source.AdcChannel, source.Available,
			{card->GlobalPosition().X - origin.X, _ElementCenter(_sourceWidgets[i].Socket).Y}, localClip);
	}
}

int GuiHud::RevealScrollOffset(int currentOffset, int viewportHeight,
	int contentHeight, int itemTop, int itemBottom)
{
	const auto maxOffset = std::max(0, contentHeight - viewportHeight);
	auto offset = std::clamp(currentOffset, 0, maxOffset);
	if (itemTop < offset)
		offset = itemTop;
	else if (itemBottom > offset + viewportHeight)
		offset = itemBottom - viewportHeight;
	return std::clamp(offset, 0, maxOffset);
}

bool GuiHud::_CanEditTrigger(size_t triggerIndex) const
{
	if (_RoutingEditAvailability() != RoutingEditAvailability::Ready || triggerIndex >= _triggers.size())
		return false;
	const auto trigger = _triggers[triggerIndex].lock();
	return trigger && trigger->CanApplyCaptureRouting();
}

bool GuiHud::_SubmitCandidate(const io::RigFile& candidate)
{
	if (!_submitRigEdit || _RoutingEditAvailability() != RoutingEditAvailability::Ready)
		return false;
	_CancelCableDrag();
	return _submitRigEdit(candidate);
}

void GuiHud::_AddTrigger()
{
	if (_RoutingEditAvailability() != RoutingEditAvailability::Ready)
		return;
	io::RigFile::Diagnostics diagnostics;
	const auto candidate = io::RigFileRouting::WithUnboundTrigger(_displayedRig, &diagnostics);
	if (candidate.Triggers.size() != _displayedRig.Triggers.size() + 1u)
	{
		SetQuantisationFeedback(diagnostics.empty() ? "Could not create trigger" : diagnostics.front().Message);
		return;
	}
	_revealNewestTrigger = _SubmitCandidate(candidate);
}

RoutingEditAvailability GuiHud::_RoutingEditAvailability() const
{
	return _routingEditAvailability ? _routingEditAvailability() : RoutingEditAvailability::Ready;
}

void GuiHud::_UpdateRoutingEditPresentation()
{
	const auto availability = _RoutingEditAvailability();
	const bool ready = availability == RoutingEditAvailability::Ready;
	if (_addTriggerButton)
		_addTriggerButton->SetEnabled(ready);
	const auto manual = _manualSelection ? _manualSelection() : nullptr;
	const bool manualActive = manual && manual->RigRevision == _displayedRevision && !manual->Selected.empty();
	for (size_t i = 0u; i < _triggerWidgets.size(); ++i)
	{
		const auto trigger = i < _triggers.size() ? _triggers[i].lock() : nullptr;
		_triggerWidgets[i].Close->SetEnabled(ready && trigger && trigger->CanEditRouting());
		_triggerWidgets[i].Edit->SetEnabled(_CanEditTrigger(i));
		_triggerWidgets[i].Edit->SetVisible(!_triggerWidgets[i].Rename->Active());
		_triggerWidgets[i].Rename->Update(availability == RoutingEditAvailability::Applying);
		const bool selected = manualActive && i < _displayedRig.Triggers.size() &&
			std::find(manual->Selected.begin(), manual->Selected.end(), _displayedRig.Triggers[i].Id) != manual->Selected.end();
		_triggerWidgets[i].Manual->SetToggleState(selected ? GuiToggleParams::TOGGLE_ON : GuiToggleParams::TOGGLE_OFF, true);
		_triggerWidgets[i].Rename->SetManualAppearance(manualActive, selected);
	}

	if (!_routingStatusLabel || !_overdubSourceFeedback.empty() || !_performanceGroupFeedback.empty() || !_quantisationFeedback.empty() || _lastRoutingEditAvailability == availability)
		return;
	_lastRoutingEditAvailability = availability;
	switch (availability)
	{
	case RoutingEditAvailability::Ready: _routingStatusLabel->SetString(_clockStatusText); break;
	case RoutingEditAvailability::Applying: _routingStatusLabel->SetString("Applying trigger routing..."); break;
	case RoutingEditAvailability::AudioCallbackInactive: _routingStatusLabel->SetString("Start audio to edit trigger routing"); break;
	case RoutingEditAvailability::TriggerBusy: _routingStatusLabel->SetString("Finish trigger action to edit routing"); break;
	}
}

void GuiHud::_OpenRename(size_t triggerIndex)
{
	if (!_CanEditTrigger(triggerIndex) || triggerIndex >= _displayedRig.Triggers.size() || triggerIndex >= _triggerWidgets.size()) return;
	_CancelCableDrag();
	const auto& trigger = _displayedRig.Triggers[triggerIndex];
	_triggerWidgets[triggerIndex].Rename->Begin(trigger.Id, trigger.Name, _displayedRevision);
	_triggerWidgets[triggerIndex].Edit->SetVisible(false);
}

void GuiHud::_OpenTriggerLearn(const std::string& id, bool activate, bool altHeld)
{
	if (!_popupManager || _popupManager->IsOpen() || !_triggerLearnInput) return;
	const auto target = std::find_if(_displayedRig.Triggers.begin(), _displayedRig.Triggers.end(), [&](const auto& item) { return item.Id == id; });
	if (target == _displayedRig.Triggers.end()) return;
	if (!_CanEditTrigger(static_cast<std::size_t>(target - _displayedRig.Triggers.begin())))
	{ SetQuantisationFeedback("Finish trigger action before learning bindings"); return; }
	const auto admission = _triggerLearnAdmission ? _triggerLearnAdmission() : std::string{};
	if (!admission.empty()) { SetQuantisationFeedback(admission); return; }
	SetAltLearnHeld(false);
	CancelTriggerLearn();
	CancelTriggerRenames(); _CancelCableDrag();
	_triggerLearn = std::make_shared<TriggerLearnController>();
	_triggerLearn->Init(_displayedRig, id, activate ? io::RigFile::Control::Activate : io::RigFile::Control::Ditch,
		_displayedRevision, ++_nextTriggerLearnSession, GetSize(), altHeld, _triggerLearnDevices ? _triggerLearnDevices() : std::vector<io::TriggerBindingLearn::Device>{});
	auto weak = std::weak_ptr<TriggerLearnController>(_triggerLearn);
	_popupManager->Open(_triggerLearn->Popup(), shared_from_this(), {}, [weak] { const auto controller = weak.lock(); return !controller || !controller->Applying; });
}
void GuiHud::CancelTriggerLearn()
{
	if (!_triggerLearn) return;
	if (_popupManager) _popupManager->Close(_triggerLearn->Popup());
	_triggerLearn->Popup()->ReleaseResources(); _triggerLearn->Popup()->DetachGuiOwnershipForRetirement();
	_triggerLearn.reset(); _learnEndPending = true;
}
bool GuiHud::TriggerLearnKeyboard(const actions::KeyAction& action, bool fresh)
{
	return _triggerLearn && _popupManager && _popupManager->Contains(_triggerLearn->Popup()) && _triggerLearn->AdmitKeyboard(action, fresh);
}
void GuiHud::UpdateTriggerLearn()
{
	if (_learnEndPending && _triggerLearnInput) { _triggerLearnInput(io::TriggerBindingLearn::Request{}); _learnEndPending = false; }
	if (!_triggerLearn) return;
	if (!_popupManager || !_popupManager->Contains(_triggerLearn->Popup()))
	{ CancelTriggerLearn(); return; }
	const auto result = _triggerLearn->Update(_displayedRig, _displayedRevision, GetSize(), _triggerLearnInput,
		[this](const auto& candidate, std::size_t index) { return _CanEditTrigger(index) && _SubmitCandidate(candidate); },
		[this] { return _RoutingEditAvailability() == RoutingEditAvailability::Applying; });
	if (result != TriggerLearnController::UpdateResult::Active)
	{
		CancelTriggerLearn();
		if (result == TriggerLearnController::UpdateResult::Applied)
			SetQuantisationFeedback("Bindings applied; explicitly save the rig to keep them");
	}
}

std::string GuiHud::_SubmitRename(const std::string& name, const std::string& id, std::uint64_t revision)
{
	if (revision != _displayedRevision) return "Trigger changed; cancel and reopen";
	auto candidate = _displayedRig;
	const auto target = std::find_if(candidate.Triggers.begin(), candidate.Triggers.end(), [&id](const auto& trigger) { return trigger.Id == id; });
	if (target == candidate.Triggers.end()) return "Trigger no longer exists";
	const auto index = static_cast<size_t>(target - candidate.Triggers.begin());
	if (!_CanEditTrigger(index)) return "Finish trigger action and retry";
	target->Name = name;
	io::RigFile::Diagnostics diagnostics;
	const auto normalized = io::RigFile::Normalize(candidate, &diagnostics);
	if (!normalized) return diagnostics.empty() ? "Invalid trigger name" : diagnostics.front().Message;
	const auto& submit = _submitTriggerRename ? _submitTriggerRename : _submitRigEdit;
	return submit && submit(*normalized) ? "" : "Rename unavailable; retry";
}

void GuiHud::_OpenDeleteConfirmation(size_t triggerIndex)
{
	const auto trigger = triggerIndex < _triggers.size() ? _triggers[triggerIndex].lock() : nullptr;
	if (_RoutingEditAvailability() != RoutingEditAvailability::Ready || !trigger || !trigger->CanEditRouting() ||
		triggerIndex >= _displayedRig.Triggers.size() || !_popupManager)
		return;
	_CancelCableDrag();
	_deleteTriggerIndex = triggerIndex;
	const auto& name = _displayedRig.Triggers[triggerIndex].Name;
	_deletePopup->SetTitle("Delete trigger?");
	_deletePopup->SetBodyLines({ "Delete " + name + " and all of its routes?" });
	_deletePopup->FitToViewport(GetSize());
	_popupManager->Open(_deletePopup, shared_from_this());
}

void GuiHud::_ConfirmDelete()
{
	const auto index = _deleteTriggerIndex;
	_deleteTriggerIndex.reset();
	if (_popupManager) _popupManager->Close();
	const auto trigger = index.has_value() && index.value() < _triggers.size() ? _triggers[index.value()].lock() : nullptr;
	if (!index.has_value() || _RoutingEditAvailability() != RoutingEditAvailability::Ready || !trigger || !trigger->CanEditRouting())
		return;
	const auto candidate = io::RigFileRouting::WithoutTrigger(_displayedRig, index.value());
	if (candidate.has_value())
		_SubmitCandidate(candidate.value());
}

void GuiHud::_RevealTrigger(size_t triggerIndex)
{
	if (!_triggerScroll || triggerIndex >= _triggerWidgets.size())
		return;
	const int contentHeight = _triggerList ? static_cast<int>(_triggerList->GetSize().Height) :
		static_cast<int>((triggerIndex + 1u) * _TriggerButtonHeight + triggerIndex * _RightRailSpacing);
	const int itemTop = static_cast<int>(triggerIndex * (_TriggerButtonHeight + _RightRailSpacing));
	const int itemBottom = itemTop + static_cast<int>(_TriggerButtonHeight);
	_triggerScroll->SetScrollOffset(RevealScrollOffset(_triggerScroll->ScrollOffset(),
		static_cast<int>(_triggerScroll->ViewportHeight()), contentHeight, itemTop, itemBottom));
}

actions::ActionResult GuiHud::OnAction(actions::TouchAction action)
{
	if (!IsVisible() || !IsEnabled()) return actions::ActionResult::NoAction();
	_LayoutCableMonitors();
	const auto monitor = _cableMonitors.Touch(action, [this] {
		return !_cableDrag && _RoutingEditAvailability() == RoutingEditAvailability::Ready;
	});
	if (monitor.Consumed)
	{
		if (const auto& edit = monitor.Request; edit && CurrentRigRevision() == _displayedRevision)
			if (const auto candidate = io::RigFileRouting::WithAdcChannelMonitor(_displayedRig, edit->Channel, edit->Enabled))
				_SubmitCandidate(*candidate);
		return {true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, shared_from_this()};
	}
	if (_labelPress)
	{
		if (action.State == actions::TouchAction::TOUCH_UP &&
			action.Index == _labelPress->Index && action.Touch == _labelPress->Source)
		{
			const auto press = *_labelPress; _labelPress.reset();
			const auto global = action.Position + GlobalPosition();
			if (!press.Moved && std::abs(action.Position.X - press.Position.X) <= 4 &&
				std::abs(action.Position.Y - press.Position.Y) <= 4 && press.Revision == _displayedRevision &&
				press.TriggerIndex < _displayedRig.Triggers.size() && _displayedRig.Triggers[press.TriggerIndex].Id == press.Id &&
				_ContentClip(_triggerScroll).Contains(global) &&
				_triggerWidgets[press.TriggerIndex].Rename->HitLabel(_triggerWidgets[press.TriggerIndex].Rename->GlobalToLocal(global)))
				_OpenRename(press.TriggerIndex);
		}
		return {true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, shared_from_this()};
	}
	if (action.State == actions::TouchAction::TOUCH_DOWN &&
		(action.Touch == actions::TouchAction::TOUCH_FINGER || action.Index == 0) &&
		_ContentClip(_triggerScroll).Contains(action.Position + GlobalPosition()))
		for (size_t i = 0; i < _triggerWidgets.size(); ++i)
			if (_triggerWidgets[i].Rename->HitLabel(_triggerWidgets[i].Rename->GlobalToLocal(action.Position + GlobalPosition())))
			{
				if (i < _displayedRig.Triggers.size()) _labelPress = LabelPress{i, _displayedRig.Triggers[i].Id,
					_displayedRevision, action.Position, action.Touch, action.Index};
				return {true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, shared_from_this()};
			}
	if (action.Index == 2 && action.State == actions::TouchAction::TOUCH_DOWN && _cableDrag.has_value())
	{
		_CancelCableDrag();
		return { true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, {} };
	}
	if (action.Index != 0)
	{
		auto result = GuiPanel::OnAction(action);
		if (!result.IsEaten && CapturesPointer(action.Position)) return {true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, shared_from_this()};
		return result;
	}
	if (action.State == actions::TouchAction::TOUCH_DOWN)
	{
		auto result = _BeginCableDrag(action.Position);
		if (result.IsEaten) return result;
		result = GuiPanel::OnAction(action);
		if (!result.IsEaten && CapturesPointer(action.Position)) return {true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, shared_from_this()};
		return result;
	}
	if (!_cableDrag.has_value())
		return GuiPanel::OnAction(action);

	const auto drag = _cableDrag.value();
	if (_RoutingEditAvailability() == RoutingEditAvailability::Ready &&
		(drag.Route.TriggerIndex >= _triggers.size() || _CanEditTrigger(drag.Route.TriggerIndex)) &&
		drag.Route.Revision == _displayedRevision)
	{
		const auto release = CableInteraction::ReleaseToCandidate(drag, _displayedRig);
		if (release.Changed && release.Candidate.has_value() && _SubmitCandidate(release.Candidate.value()))
		{
			_editedCableTrigger = drag.Route.TriggerIndex;
			_cableEditRevealUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
		}
	}
	_CancelCableDrag();
	_UpdateCableHover(action.Position);
	return { true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, {} };
}

actions::ActionResult GuiHud::OnAction(actions::TouchMoveAction action)
{
	if (_cableMonitors.Move(action))
		return {true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, shared_from_this()};
	if (_labelPress)
	{
		_labelPress->Moved |= std::abs(action.Position.X - _labelPress->Position.X) > 4 ||
			std::abs(action.Position.Y - _labelPress->Position.Y) > 4 ||
			(action.IsRelative && action.RelativeDelta != Position2d{});
		if (action.Touch == actions::TouchAction::TOUCH_MOUSE && action.MouseButtonsDown == 0u) _labelPress.reset();
		return {true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, shared_from_this()};
	}
	// The engaged editor forwards HUD moves before Scene's ordinary capture
	// routing. Handle native mouse capture loss here as well as via pointer clear.
	if (_cableDrag && action.Touch == actions::TouchAction::TOUCH_MOUSE && action.MouseButtonsDown == 0u)
	{
		ClearPointerState();
		return { true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, {} };
	}
	if (_cableDrag && (_RoutingEditAvailability() != RoutingEditAvailability::Ready ||
		(_cableDrag->Route.TriggerIndex < _triggers.size() && !_CanEditTrigger(_cableDrag->Route.TriggerIndex))))
		_CancelCableDrag();
	if (!_cableDrag.has_value())
	{
		_UpdateCableHover(action.Position);
		const auto output = OverdubOutputAt(action.Position);
		std::string hint;
		if (output)
			for (std::size_t i = 0u; i < _displayedRig.Triggers.size() && i < _overdubSourceHints.size(); ++i)
				if (_displayedRig.Triggers[i].Id == output->TriggerId) { hint = _overdubSourceHints[i]; break; }
		SetOverdubSourceFeedback(std::move(hint));
		// Resolve one leaf now for immediate feedback; drawing repeats the selection.
		ApplyExclusiveHoverPoint(action.Position);
		return actions::ActionResult::NoAction();
	}
	std::vector<CableInteraction::Endpoint> endpoints;
	std::vector<CableInteraction::Cable> cables;
	BuildInteractionGeometry(endpoints, cables);
	std::erase_if(endpoints, [this](const auto& endpoint) {
		return (endpoint.TriggerIndex && endpoint.Kind != CableInteraction::EndpointKind::Station &&
			!_CanEditTrigger(*endpoint.TriggerIndex)) ||
			(_loopEditorMode && !_cableRevealHeld && endpoint.Kind == CableInteraction::EndpointKind::Station);
	});
	CableInteraction::Update(_cableDrag.value(), action.Position, endpoints, _displayedRig,
		_SnapRadius, _SnapHysteresis);
	_UpdateSocketHighlights();
	_cablesDirty = true;
	return { true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr,
		std::static_pointer_cast<base::GuiElement>(shared_from_this()) };
}

void GuiHud::_UpdateCableHover(Position2d point)
{
	_cableHoverPoint = point;
	std::vector<CableInteraction::Endpoint> endpoints;
	std::vector<CableInteraction::Cable> cables;
	BuildInteractionGeometry(endpoints, cables);
	_FilterCableHits(endpoints, cables, point);
	// In the editor only sockets reveal cables; cable hover cannot sustain reveal.
	if (_loopEditorMode && !_cableRevealHeld) cables.clear();
	auto cableEnd = CableInteraction::HitCableEnd(cables, point, _CableEndSize);
	if (!cableEnd && !_loopEditorMode)
		if (const auto index = CableInteraction::HitCable(cables, point, _CableHitRadius))
			cableEnd = std::pair{ *index, CableInteraction::ClosestEnd(cables[*index], point) };
	const auto endpointIndex = cableEnd.has_value() ? std::nullopt :
		CableInteraction::HitEndpoint(endpoints, point, _SocketHitRadius);
	const auto sourceControlIndex = cableEnd.has_value() || endpointIndex.has_value()
		? std::nullopt : _SourceControlAt(point);
	const auto next = cableEnd.has_value()
		? std::optional<CableInteraction::Endpoint>(cableEnd->second == CableInteraction::End::Start
			? cables[cableEnd->first].Start : cables[cableEnd->first].Finish)
		: endpointIndex.has_value()
			? std::optional<CableInteraction::Endpoint>(endpoints[endpointIndex.value()])
			: sourceControlIndex.has_value()
				? std::optional<CableInteraction::Endpoint>(CableInteraction::Endpoint{
					_sourceEndpoints[sourceControlIndex.value()].Kind == io::RigFileRouting::SourceKind::Adc
						? CableInteraction::EndpointKind::AdcSource : CableInteraction::EndpointKind::MidiSource,
					_ElementCenter(_sourceWidgets[sourceControlIndex.value()].Socket), std::nullopt, std::nullopt, {},
					_sourceEndpoints[sourceControlIndex.value()], _sourceEndpoints[sourceControlIndex.value()].Available })
				: std::nullopt;
	auto revealEndpoint = next;
	if (revealEndpoint.has_value() && revealEndpoint->Kind == CableInteraction::EndpointKind::Station)
		revealEndpoint->TriggerIndex.reset();
	const auto nextRoute = cableEnd.has_value()
		? std::optional<CableInteraction::Handle>(cables[cableEnd->first].Route) : std::nullopt;
	const auto sameSource = [](const std::optional<io::RigFileRouting::Source>& lhs,
		const std::optional<io::RigFileRouting::Source>& rhs)
	{
		return lhs.has_value() == rhs.has_value() &&
			(!lhs.has_value() || (lhs->Kind == rhs->Kind && lhs->AdcChannel == rhs->AdcChannel &&
				lhs->MidiDevice == rhs->MidiDevice));
	};
	const auto sameRoute = _hoveredCableRoute.has_value() == nextRoute.has_value() &&
		(!_hoveredCableRoute.has_value() ||
			(_hoveredCableRoute->Revision == nextRoute->Revision &&
				_hoveredCableRoute->TriggerIndex == nextRoute->TriggerIndex &&
				_hoveredCableRoute->Kind == nextRoute->Kind &&
				_hoveredCableRoute->RouteIndex == nextRoute->RouteIndex));
	const auto changed = !sameRoute || _hoveredCableEnd != (cableEnd.has_value()
		? std::optional<CableInteraction::End>(cableEnd->second) : std::nullopt) ||
		_hoveredCableEndpoint.has_value() != revealEndpoint.has_value() ||
		(_hoveredCableEndpoint.has_value() && revealEndpoint.has_value() &&
			(_hoveredCableEndpoint->Kind != revealEndpoint->Kind ||
				_hoveredCableEndpoint->TriggerIndex != revealEndpoint->TriggerIndex ||
				_hoveredCableEndpoint->StationIndex != revealEndpoint->StationIndex ||
				!sameSource(_hoveredCableEndpoint->Source, revealEndpoint->Source)));
	if (!changed)
		return;

	_hoveredCableEndpoint = revealEndpoint;
	_hoveredCableRoute = nextRoute;
	_hoveredCableEnd = cableEnd.has_value()
		? std::optional<CableInteraction::End>(cableEnd->second) : std::nullopt;
	_UpdateSocketHighlights();
	_cablesDirty = true;
}

void GuiHud::_UpdateSocketHighlights()
{
	const auto isHighlighted = [this](const CableInteraction::Endpoint& endpoint)
	{
		const auto hovered = _cableDrag.has_value() ? _cableDrag->Snap :
			(_hoveredCableRoute.has_value() ? std::optional<CableInteraction::Endpoint>{} : _hoveredCableEndpoint);
		const auto sameEndpoint = [&endpoint](const CableInteraction::Endpoint& candidate)
		{
			return candidate.Kind == endpoint.Kind && candidate.TriggerIndex == endpoint.TriggerIndex &&
				(!candidate.Source.has_value() || (endpoint.Source.has_value() &&
					candidate.Source->Kind == endpoint.Source->Kind &&
					candidate.Source->AdcChannel == endpoint.Source->AdcChannel &&
					candidate.Source->MidiDevice == endpoint.Source->MidiDevice));
		};
		if (_cableDrag.has_value() && !_cableDrag->Snap.has_value() &&
			_cableDrag->MovingEnd == CableInteraction::End::Finish && sameEndpoint(_cableDrag->Fixed))
			return true;
		if (!hovered.has_value())
			return false;
		return sameEndpoint(*hovered);
	};

	for (size_t i = 0u; i < _sourceWidgets.size() && i < _sourceEndpoints.size(); ++i)
	{
		const CableInteraction::Endpoint endpoint{ _sourceEndpoints[i].Kind == io::RigFileRouting::SourceKind::Adc
			? CableInteraction::EndpointKind::AdcSource : CableInteraction::EndpointKind::MidiSource,
			{}, {}, {}, {}, _sourceEndpoints[i] };
		if (auto socket = std::dynamic_pointer_cast<GuiHudSocket>(_sourceWidgets[i].Socket))
			socket->SetHighlighted(isHighlighted(endpoint));
	}

	for (size_t i = 0u; i < _triggerWidgets.size(); ++i)
	{
		if (auto socket = std::dynamic_pointer_cast<GuiHudSocket>(_triggerWidgets[i].InputSocket))
			socket->SetHighlighted(isHighlighted({ CableInteraction::EndpointKind::TriggerInput, {}, i }));
		if (auto socket = std::dynamic_pointer_cast<GuiHudSocket>(_triggerWidgets[i].OutputSocket))
			socket->SetHighlighted(isHighlighted({ CableInteraction::EndpointKind::TriggerOutput, {}, i }));
	}
}

actions::ActionResult GuiHud::OnAction(actions::KeyAction action)
{
	if (action.KeyChar == VK_MENU || action.KeyChar == VK_LMENU || action.KeyChar == VK_RMENU)
		SetAltLearnHeld(action.KeyActionType == actions::KeyAction::KEY_DOWN);
	if (_cableDrag.has_value() && action.KeyChar == VK_ESCAPE && action.KeyActionType == actions::KeyAction::KEY_DOWN)
	{
		_CancelCableDrag();
		return { true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, {} };
	}
	return GuiPanel::OnAction(action);
}

void GuiHud::SetAltLearnHeld(bool held)
{
	_altLearnHeld = held;
	for (const auto& widgets : _triggerWidgets)
	{
		for (unsigned char index : {2u, 3u})
			if (auto pedal = std::dynamic_pointer_cast<GuiHudTriggerPedal>(widgets.Card->TryGetChild(index))) pedal->SetAltOverlay(held);
		for (unsigned int index = 0u; index < 256u; ++index)
		{
			const auto child = widgets.Card->TryGetChild(static_cast<unsigned char>(index));
			if (!child) break;
			if (auto learnButton = std::dynamic_pointer_cast<GuiHudLearnButton>(child))
			{
				if (held) learnButton->ClearPointerState();
				learnButton->SetVisible(!held);
				learnButton->SetEnabled(!held);
			}
		}
	}
}

std::vector<GuiHud::CableRoute> GuiHud::BuildCableRoutes(const engine::RoutingGraph& graph)
{
	std::vector<CableRoute> routes;
	for (const auto& trigger : graph.Triggers)
	{
		for (const auto& source : trigger.Sources)
			routes.push_back({ CableRoute::Kind::Capture, trigger.TriggerIndex, source, std::nullopt });
		if (trigger.StationIndex.has_value())
			routes.push_back({ CableRoute::Kind::Station, trigger.TriggerIndex, std::nullopt, trigger.StationIndex });
	}
	return routes;
}

Rect2d GuiHud::_ContentClip(const std::shared_ptr<GuiScrollPanel>& scroll) const
{
	return scroll ? scroll->EffectiveContentRect(Rect2d{ 0, 0,
		static_cast<int>(GetSize().Width), static_cast<int>(GetSize().Height) }.Translated(GlobalPosition())) : Rect2d{};
}

Rect2d GuiHud::_SourceSocketClip(const std::shared_ptr<GuiScrollPanel>& scroll) const
{
	auto clip = _ContentClip(scroll);
	// Sockets sit below their cards, over the parent border. Preserve the
	// horizontal viewport bounds so scrolled-out sources stay hidden.
	if (!clip.IsEmpty())
		clip.Bottom = std::max(_topStrip->GlobalPosition().Y,
			clip.Bottom + _SourceSocketY - (scroll == _topAudioScroll ? 2 : 0));
	return clip;
}

std::optional<size_t> GuiHud::_SourceControlAt(Position2d point) const
{
	const auto global = point + GlobalPosition();
	for (size_t i = 0u; i < _sourceWidgets.size() && i < _sourceEndpoints.size(); ++i)
	{
		const auto& scroll = _sourceEndpoints[i].Kind == io::RigFileRouting::SourceKind::Adc
			? _topAudioScroll : _topMidiScroll;
		if (!_sourceWidgets[i].Button->IsVisible() || !scroll ||
			!_ContentClip(scroll).Contains(global) ||
			!_sourceWidgets[i].Button->HitTest(_sourceWidgets[i].Button->GlobalToLocal(global)))
			continue;
		return i;
	}
	return std::nullopt;
}

bool GuiHud::_SourceVisible(size_t index) const
{
	if (index >= _sourceEndpoints.size() || index >= _sourceWidgets.size())
		return false;
	const auto& scroll = _sourceEndpoints[index].Kind == io::RigFileRouting::SourceKind::Adc
		? _topAudioScroll : _topMidiScroll;
	if (!scroll)
		return false;
	const auto center = _sourceWidgets[index].Socket->GlobalPosition() +
		Position2d{ static_cast<int>(_SocketSize / 2u), static_cast<int>(_SocketSize / 2u) };
	const auto clip = _SourceSocketClip(scroll);
	// Keep the whole hit target within its own viewport at the scroll edges.
	return clip.Contains(center) && center.X >= clip.Left + static_cast<int>(_SocketHitRadius) &&
		center.X < clip.Right - static_cast<int>(_SocketHitRadius);
}

void GuiHud::BuildInteractionGeometry(std::vector<CableInteraction::Endpoint>& endpoints,
	std::vector<CableInteraction::Cable>& cables) const
{
	endpoints.clear();
	cables.clear();
	const auto rootPos = GlobalPosition();
	std::vector<CableInteraction::Endpoint> sources;
	sources.reserve(_sourceWidgets.size());
	for (size_t i = 0u; i < _sourceWidgets.size() && i < _sourceEndpoints.size(); ++i)
	{
		const auto& source = _sourceEndpoints[i];
		sources.push_back({ source.Kind == io::RigFileRouting::SourceKind::Adc
			? CableInteraction::EndpointKind::AdcSource : CableInteraction::EndpointKind::MidiSource,
			_ElementCenter(_sourceWidgets[i].Socket),
			std::nullopt, std::nullopt, {}, source, source.Available,
			_SourceSocketClip(source.Kind == io::RigFileRouting::SourceKind::Adc ? _topAudioScroll : _topMidiScroll)
				.Translated({ -rootPos.X, -rootPos.Y }) });
		if (_SourceVisible(i))
			endpoints.push_back(sources.back());
	}

	std::vector<CableInteraction::Endpoint> triggerInputs(_triggerWidgets.size());
	std::vector<CableInteraction::Endpoint> triggerOutputs(_triggerWidgets.size());
	std::vector<bool> triggerInputVisible(_triggerWidgets.size(), true);
	std::vector<bool> triggerOutputVisible(_triggerWidgets.size(), true);
	const auto triggerClip = _ContentClip(_triggerScroll).Translated({ -rootPos.X, -rootPos.Y });
	for (size_t i = 0u; i < _triggerWidgets.size(); ++i)
	{
		triggerInputs[i] = { CableInteraction::EndpointKind::TriggerInput,
			_ElementCenter(_triggerWidgets[i].InputSocket), i };
		triggerOutputs[i] = { CableInteraction::EndpointKind::TriggerOutput,
			_ElementCenter(_triggerWidgets[i].OutputSocket), i };
		triggerInputs[i].HitBounds = triggerClip;
		triggerOutputs[i].HitBounds = triggerClip;
		triggerInputVisible[i] = triggerClip.Contains(triggerInputs[i].Position);
		triggerOutputVisible[i] = triggerClip.Contains(triggerOutputs[i].Position);
		if (triggerInputVisible[i])
			endpoints.push_back(triggerInputs[i]);
		if (triggerOutputVisible[i])
			endpoints.push_back(triggerOutputs[i]);
	}

	const auto stationEnds = _BuildStationEndpoints(endpoints);

	for (const auto& trigger : _routingGraph)
	{
		if (trigger.TriggerIndex >= triggerInputs.size())
			continue;
		// Connections come from routing identity, independent of socket visibility.
		{
			const auto pinY = triggerInputs[trigger.TriggerIndex].Position.Y;
			const auto ys = CableInteraction::Spread(pinY - _TriggerInputFanHalfHeight,
				pinY + _TriggerInputFanHalfHeight, trigger.Sources.size());
			for (size_t routeIndex = 0u; routeIndex < trigger.Sources.size(); ++routeIndex)
			{
				const auto& source = trigger.Sources[routeIndex];
				const auto sourceEndpoint = std::find_if(sources.begin(), sources.end(), [&source](const auto& endpoint)
				{
					return endpoint.Source.has_value() && endpoint.Source->Kind == source.Kind &&
						endpoint.Source->AdcChannel == source.AdcChannel && endpoint.Source->MidiDevice == source.MidiDevice;
				});
				if (sourceEndpoint == sources.end())
					continue;
				auto input = triggerInputs[trigger.TriggerIndex];
				input.ActualPosition = CableInteraction::FannedPoint(
					glm::dvec2{ input.Position.X, input.Position.Y }, ys[routeIndex] - pinY, false, triggerClip);
				input.Continuation = !triggerInputVisible[trigger.TriggerIndex];
				auto output = *sourceEndpoint;
				output.Source = source;
				cables.push_back({ { _displayedRevision, trigger.TriggerIndex,
					CableInteraction::RouteKind::Capture, routeIndex }, std::move(output), input });
			}
		}
		if (trigger.TriggerIndex < stationEnds.size() &&
			stationEnds[trigger.TriggerIndex].has_value())
			cables.push_back({ { _displayedRevision, trigger.TriggerIndex,
				CableInteraction::RouteKind::Station, 0u }, triggerOutputs[trigger.TriggerIndex],
				stationEnds[trigger.TriggerIndex].value() });
	}
	_FanSourceCableEnds(sources, cables);
	_PresentCableEnds(cables);
}

std::vector<std::optional<CableInteraction::Endpoint>> GuiHud::_BuildStationEndpoints(
	std::vector<CableInteraction::Endpoint>& endpoints) const
{
	std::vector<std::optional<CableInteraction::Endpoint>> stationEnds(_triggerWidgets.size());
	const auto rootPos = GlobalPosition();
	std::vector<std::vector<size_t>> stationTriggers(_stationAnchors.size());
	for (const auto& trigger : _routingGraph)
		if (trigger.TriggerIndex < _triggerWidgets.size() && trigger.StationIndex.has_value())
		{
			const auto anchor = std::find_if(_stationAnchors.begin(), _stationAnchors.end(), [&trigger](const auto& value)
			{
				return value.StationIndex == trigger.StationIndex.value();
			});
			if (anchor != _stationAnchors.end())
				stationTriggers[static_cast<size_t>(std::distance(_stationAnchors.begin(), anchor))].push_back(trigger.TriggerIndex);
		}

	for (size_t anchorIndex = 0u; anchorIndex < _stationAnchors.size(); ++anchorIndex)
	{
		const auto& anchor = _stationAnchors[anchorIndex];
		if (!anchor.ScreenPosition)
			continue;
		const auto offsets = CableInteraction::Spread(-7, 7,
			stationTriggers[anchorIndex].size());
		const Rect2d window{ 0, 0, static_cast<int>(GetSize().Width), static_cast<int>(GetSize().Height) };
		const auto actual = *anchor.ScreenPosition - glm::dvec2{ rootPos.X, rootPos.Y };
		const auto base = CableInteraction::ResolveBoundary(actual, window);
		if (!base)
			continue;
		for (size_t i = 0u; i < stationTriggers[anchorIndex].size(); ++i)
		{
			const auto fanned = CableInteraction::FannedPoint(actual, offsets[i], true, window);
			const auto point = CableInteraction::ResolveBoundary(fanned, window);
			if (!point)
				continue;
			CableInteraction::Endpoint endpoint{ CableInteraction::EndpointKind::Station,
				point->Position, stationTriggers[anchorIndex][i], anchor.StationIndex, anchor.StationName,
				{}, true, window, base->Clipped || point->Clipped, fanned };
			stationEnds[stationTriggers[anchorIndex][i]] = endpoint;
			if (!endpoint.Continuation)
				endpoints.push_back(endpoint);
		}
		const auto point = CableInteraction::ResolveBoundary(actual, window);
		if (point && !point->Clipped)
			endpoints.push_back({ CableInteraction::EndpointKind::Station,
				point->Position, std::nullopt, anchor.StationIndex, anchor.StationName, {}, true, window });
	}

	return stationEnds;
}

void GuiHud::_FanSourceCableEnds(const std::vector<CableInteraction::Endpoint>& sources,
	std::vector<CableInteraction::Cable>& cables)
{
	// Each source cable gets its own visible end within the parent socket.
	for (const auto& sourceEndpoint : sources)
	{
		if (!sourceEndpoint.Source.has_value())
			continue;
		std::vector<size_t> routeIndices;
		for (size_t i = 0u; i < cables.size(); ++i)
			if (cables[i].Route.Kind == CableInteraction::RouteKind::Capture &&
				cables[i].Start.Source.has_value() &&
				cables[i].Start.Source->Kind == sourceEndpoint.Source->Kind &&
				cables[i].Start.Source->AdcChannel == sourceEndpoint.Source->AdcChannel &&
				cables[i].Start.Source->MidiDevice == sourceEndpoint.Source->MidiDevice)
				routeIndices.push_back(i);
		const auto xs = CableInteraction::Spread(sourceEndpoint.Position.X - 7,
			sourceEndpoint.Position.X + 7, routeIndices.size());
		for (size_t i = 0u; i < routeIndices.size(); ++i)
		{
			auto& start = cables[routeIndices[i]].Start;
			start.ActualPosition = CableInteraction::FannedPoint(
				glm::dvec2{ sourceEndpoint.Position.X, sourceEndpoint.Position.Y },
				xs[i] - sourceEndpoint.Position.X, true, *sourceEndpoint.HitBounds);
			start.Continuation = !sourceEndpoint.HitBounds->Contains(sourceEndpoint.Position);
		}
	}
}

void GuiHud::_PresentCableEnds(std::vector<CableInteraction::Cable>& cables)
{
	const auto present = [](CableInteraction::Endpoint& endpoint)
	{
		const auto actual = endpoint.ActualPosition.value_or(glm::dvec2{ endpoint.Position.X, endpoint.Position.Y });
		const auto point = endpoint.HitBounds ? CableInteraction::ResolveBoundary(actual, *endpoint.HitBounds) : std::nullopt;
		if (!point)
			return false;
		endpoint.ActualPosition = actual;
		endpoint.Position = point->Position;
		endpoint.Continuation = endpoint.Continuation || point->Clipped;
		return true;
	};
	// An empty effective viewport has no presentation. The routing graph remains
	// authoritative and unchanged, and will produce curves when space returns.
	std::erase_if(cables, [&present](auto& cable) { return !present(cable.Start) || !present(cable.Finish); });
}

void GuiHud::_RebuildCableVertices()
{
	const auto now = std::chrono::steady_clock::now();
	const auto elapsed = std::chrono::duration<float>(now - _lastCableFrame).count();
	_lastCableFrame = now;
	_cableControlPoints.clear();
	_cableColors.clear();
	const glm::vec4 inputToTriggerColor(0.86f, 0.24f, 0.26f, 0.90f);
	const glm::vec4 triggerToStationColor(0.92f, 0.79f, 0.20f, 0.88f);
	std::vector<CableInteraction::Endpoint> endpoints;
	std::vector<CableInteraction::Cable> cables;
	BuildInteractionGeometry(endpoints, cables);
	const auto sameRoute = [](const auto& a, const auto& b) {
		return a.TriggerIndex == b.TriggerIndex && a.Kind == b.Kind && a.RouteIndex == b.RouteIndex;
	};
	std::erase_if(_cableFades, [&cables, &sameRoute](const auto& fade) {
		return std::none_of(cables.begin(), cables.end(), [&](const auto& cable) { return sameRoute(fade.Route, cable.Route); });
	});
	bool previewRenderable = true;
	bool retryBoundaryFade = false;
	if (_cableDrag && _cableDrag->FromCable)
	{
		const auto current = std::find_if(cables.begin(), cables.end(), [this](const auto& cable)
		{
			const auto& route = _cableDrag->Route;
			return cable.Route.Revision == route.Revision && cable.Route.TriggerIndex == route.TriggerIndex &&
				cable.Route.Kind == route.Kind && cable.Route.RouteIndex == route.RouteIndex;
		});
		previewRenderable = current != cables.end();
		if (previewRenderable)
			_cableDrag->Fixed = _cableDrag->MovingEnd == CableInteraction::End::Start ? current->Finish : current->Start;
	}
	for (const auto& cable : cables)
	{
		auto fade = std::find_if(_cableFades.begin(), _cableFades.end(), [&](const auto& value) { return sameRoute(value.Route, cable.Route); });
		if (fade == _cableFades.end())
			fade = _cableFades.insert(_cableFades.end(), { cable.Route });
		const bool edited = _editedCableTrigger == cable.Route.TriggerIndex && now < _cableEditRevealUntil;
		fade->Slow |= edited;
		const bool revealed = _CableVisible(cable) || edited;
		fade->Alpha = CableInteraction::FadeAlpha(fade->Alpha, revealed, elapsed, fade->Slow);
		// A zero-duration first frame must not leave the fade at a settled endpoint.
		retryBoundaryFade |= (revealed && fade->Alpha == 0.0f) || (!revealed && fade->Alpha == 1.0f);
		if (fade->Alpha <= 0.0f)
		{
			fade->Slow = false;
			continue;
		}
		const bool selected = _hoveredCableRoute.has_value() &&
			_hoveredCableRoute->Revision == cable.Route.Revision &&
			_hoveredCableRoute->TriggerIndex == cable.Route.TriggerIndex &&
			_hoveredCableRoute->Kind == cable.Route.Kind &&
			_hoveredCableRoute->RouteIndex == cable.Route.RouteIndex;
		const auto faded = [&fade](glm::vec4 color) { color.a *= fade->Alpha; return color; };
		if (cable.Route.Kind == CableInteraction::RouteKind::Capture)
		{
			const auto color = cable.Start.Available ? inputToTriggerColor : glm::vec4(0.55f, 0.55f, 0.55f, 0.78f);
			_AppendCurve(cable.Start.Position, cable.Finish.Position,
				faded(selected ? glm::vec4(glm::min(glm::vec3(color) * 1.35f, glm::vec3(1.0f)), 1.0f) : color));
			continue;
		}
		_AppendStationCurve(cable.Start.Position, cable.Finish.Position,
			faded(selected ? glm::vec4(glm::min(glm::vec3(triggerToStationColor) * 1.3f, glm::vec3(1.0f)), 1.0f)
			: triggerToStationColor));
	}
	if (_cableDrag.has_value() && previewRenderable)
	{
		const auto preview = CableInteraction::Preview(_cableDrag.value());
		if (_cableDrag->Route.Kind == CableInteraction::RouteKind::Station)
			_AppendStationCurve(preview.first, preview.second, glm::vec4(0.35f, 0.82f, 1.0f, 0.95f));
		else
			_AppendCurve(preview.first, preview.second, glm::vec4(0.35f, 0.82f, 1.0f, 0.95f));
	}

	_cablesDirty = retryBoundaryFade;
}

utils::Position2d GuiHud::_ElementCenter(const std::shared_ptr<base::GuiElement>& element) const
{
	const auto rootPos = GlobalPosition();
	const auto elementPos = element->GlobalPosition();
	const auto elementSize = element->GetSize();
	return {
		elementPos.X - rootPos.X + static_cast<int>(elementSize.Width / 2u),
		elementPos.Y - rootPos.Y + static_cast<int>(elementSize.Height / 2u)
	};
}



void GuiHud::_AppendCurve(const utils::Position2d& start,
	const utils::Position2d& end,
	const glm::vec4& color)
{
	for (const auto& point : CableInteraction::CurveControls(CableInteraction::RouteKind::Capture, start, end))
		_cableControlPoints.emplace_back(point.x, point.y, 0.0f, 0.0f);
	_cableColors.push_back(color);
}

void GuiHud::_AppendStationCurve(const utils::Position2d& start,
	const utils::Position2d& end,
	const glm::vec4& color)
{
	for (const auto& point : CableInteraction::CurveControls(CableInteraction::RouteKind::Station, start, end))
		_cableControlPoints.emplace_back(point.x, point.y, 0.0f, 0.0f);
	_cableColors.push_back(color);
}
std::shared_ptr<GuiLabel> GuiHud::_MakeHeader(const std::string& text,
	unsigned int width,
	unsigned int horizontalInset) const
{
	auto params = GuiLabelParams::PanelHeader(text, width);
	params.Ellipsize = true;
	params.TextInsetX = static_cast<int>(horizontalInset);
	return std::make_shared<GuiLabel>(params);
}

void GuiHud::_OpenSourceIdentity(const std::string& identity)
{
	if (!_popupManager || GetSize().Width == 0u || GetSize().Height == 0u) return;
	_sourceIdentity = identity;
	_sourceInfoLabel->SetString(identity);
	_LayoutSourceIdentity();
	_sourceInfoScroll->SetScrollOffset(0);
	_CancelCableDrag();
	_popupManager->Open(_sourceInfoPanel, shared_from_this());
}

void GuiHud::_LayoutSourceIdentity()
{
	const auto width = std::min(480u, GetSize().Width);
	const auto height = std::min(112u, GetSize().Height);
	_sourceInfoPanel->SetSize({ width, height });
	_sourceInfoPanel->SetPosition({ static_cast<int>((GetSize().Width - width) / 2u),
		static_cast<int>((GetSize().Height - height) / 2u) });
	const unsigned int padding = std::min(12u, std::min(width, height) / 2u);
	const unsigned int inner = width - 2u * padding;
	if (auto header = _sourceInfoPanel->TryGetChild(0u))
	{
		header->SetPosition({ static_cast<int>(padding), std::max(0, static_cast<int>(height) - static_cast<int>(padding) - 22) });
		header->SetSize({ inner, 22u });
		header->SetVisible(height >= 46u);
	}
	_sourceInfoScroll->SetPosition({ static_cast<int>(padding), static_cast<int>(padding) });
	_sourceInfoScroll->SetSize({ inner, height > 46u ? height - 46u : 0u });
	const auto measured = static_cast<unsigned int>(std::ceil(_sourceInfoLabel->MeasureText(_sourceIdentity).value_or(0.0f)));
	_sourceInfoLabel->SetSize({ std::max(inner, measured + 4u), 28u });
	// Content extents changed in place; refresh metrics without replacing the tree.
	_sourceInfoScroll->SetSize(_sourceInfoScroll->GetSize());
}

std::shared_ptr<GuiButton> GuiHud::_MakeSourceButton(const std::string& text,
	const glm::vec3& tint,
	unsigned int width)
{
	auto buttonParams = GuiButtonParams::PanelButton(width);
	buttonParams.Texture = "rounded_but";
	buttonParams.OverTexture = "rounded_but";
	buttonParams.DownTexture = "rounded_but";
	buttonParams.Size = { width, _SourceButtonHeight };
	buttonParams.MinSize = { 80u, _SourceButtonHeight };
	buttonParams.TintColor = GuiStyle::Graphite() * 0.5f + tint * 0.025f;
	auto button = std::make_shared<GuiHudActionButton>(buttonParams, [this, text]() { _OpenSourceIdentity(text); });
	auto labelParams = GuiLabelParams::PanelScrollRow(text, 0u);
	labelParams.FontSize = graphics::FontOptions::FONT_SMALL;
	labelParams.VerticalAlign = GuiTextVerticalAlign::Center;
	labelParams.CenterHorizontally = true;
	labelParams.WrapWidth = -1;
	labelParams.Position = { 4, 2 };
	labelParams.Size = { width > 8u ? width - 8u : 0u, _SourceButtonHeight - 4u };
	labelParams.Ellipsize = true;
	button->AddChild(std::make_shared<GuiLabel>(labelParams));
	return button;
}
std::shared_ptr<GuiButton> GuiHud::_MakeTriggerButton(const std::string& text,
	std::weak_ptr<engine::Trigger> trigger, std::string id)
{
	auto buttonParams = GuiButtonParams::PanelButton(_TriggerButtonWidth);
	buttonParams.Texture = "trigger_back";
	buttonParams.OverTexture = "trigger_back";
	buttonParams.DownTexture = "trigger_back";
	buttonParams.TextureShader = "texture_tinted";
	buttonParams.Size = { _TriggerButtonWidth, _TriggerButtonHeight };
	buttonParams.MinSize = { GuiButtonParams::DefaultMinWidth, _TriggerButtonHeight };
	auto button = std::make_shared<GuiHudTriggerBack>(buttonParams, trigger);

	const int pedalSpacing = 4;
	const int pedalSizeW = 46;
	const int pedalSizeH = 66;
	// trigger_back's fixed left band ends at x=13; centre in the orange area.
	const int orangeLeft = 13;
	const int pedalPosX = orangeLeft + (static_cast<int>(_TriggerButtonWidth) - orangeLeft - 2 * pedalSizeW - pedalSpacing + 1) / 2;
	// Balance the orange gap between the bottom socket bar and label band.
	const int pedalPosY = _TriggerOutputPinBottomOffset +
		(GuiTriggerRename::RowY - _TriggerOutputPinBottomOffset - pedalSizeH) / 2;
	const auto addLearn = [this, &button, id, pedalPosX, pedalPosY, pedalSpacing, pedalSizeW](bool activate)
	{
		auto learnParams = GuiButtonParams::PanelButton(static_cast<unsigned int>(pedalSizeW - 2));
		learnParams.Position = { pedalPosX + (activate ? 0 : pedalSizeW + pedalSpacing) + 1, pedalPosY - 11 };
		learnParams.Size = { static_cast<unsigned int>(pedalSizeW - 2), 18u };
		learnParams.MinSize = learnParams.Size;
		learnParams.Texture.clear(); learnParams.OverTexture.clear(); learnParams.DownTexture.clear();
		learnParams.TextureShader = "colour";
		learnParams.TextureOpacity = 0.70f * (4.0f / 3.0f);
		learnParams.TintColor = {0.27f, 0.29f, 0.31f};
		learnParams.Text = "Learn"; learnParams.TextFontSize = graphics::FontOptions::FONT_TINY;
		learnParams.OverTextColor = glm::vec3{0.08f,0.08f,0.07f};
		learnParams.TextPadding = 2u;
		auto learnButton = std::make_shared<GuiHudLearnButton>(learnParams,
			[this, id, activate]() { _OpenTriggerLearn(id, activate, false); });
		learnButton->SetVisible(!_altLearnHeld);
		learnButton->SetEnabled(!_altLearnHeld);
		button->AddChild(learnButton);
	};
	// Learn is below the pedals in draw and hit-test order, so the pedal owns
	// any overlapping area.
	addLearn(true);
	addLearn(false);

	base::GuiElementParams activateParams;
	activateParams.Position = { pedalPosX, pedalPosY };
	activateParams.Size = { static_cast<unsigned int>(pedalSizeW), static_cast<unsigned int>(pedalSizeH) };
	activateParams.TextureShader = "texture";
	activateParams.Texture = "trigger_activate";
	activateParams.OverTexture = "trigger_activate_over";
	activateParams.DownTexture = "trigger_activate_down";
	activateParams.OutTexture = "trigger_activate_down_out";
	activateParams.GuiPassThrough = false;
	auto activatePedal = std::make_shared<GuiHudTriggerPedal>(activateParams, trigger, true,
		_displayedRevision, _acceptTriggerInput, _directTriggerInput, [this, id](bool alt) { _OpenTriggerLearn(id, true, alt); });
	activatePedal->SetAltOverlay(_altLearnHeld); button->AddChild(activatePedal);

	base::GuiElementParams ditchParams;
	ditchParams.Position = { pedalPosX + pedalSizeW + pedalSpacing, pedalPosY };
	ditchParams.Size = { static_cast<unsigned int>(pedalSizeW), static_cast<unsigned int>(pedalSizeH) };
	ditchParams.TextureShader = "texture";
	ditchParams.Texture = "trigger_ditch";
	ditchParams.OverTexture = "trigger_ditch_over";
	ditchParams.DownTexture = "trigger_ditch_down";
	ditchParams.OutTexture = "trigger_ditch_down_out";
	ditchParams.GuiPassThrough = false;
	auto ditchPedal = std::make_shared<GuiHudTriggerPedal>(ditchParams, std::move(trigger), false,
		_displayedRevision, _acceptTriggerInput, _directTriggerInput, [this, id](bool alt) { _OpenTriggerLearn(id, false, alt); });
	ditchPedal->SetAltOverlay(_altLearnHeld); button->AddChild(ditchPedal);
	return button;
}

void gui::GuiHud::SetQuantisationFeedback(const std::string& text)
{
	if (_quantisationFeedback == text) return;
	_quantisationFeedback = text;
	if (!_routingStatusLabel) return;
	if (!text.empty() && _performanceGroupFeedback.empty() && _overdubSourceFeedback.empty()) _routingStatusLabel->SetString(text);
	else
	{
		// Force normal routing status to recover on the next HUD update.
		_lastRoutingEditAvailability.reset();
	}
}

void GuiHud::SetClockStatus(unsigned long masterLengthSamps, midi::MidiQuantisationFraction fraction)
{
	std::string status = "Clock OFF | Subdiv --";
	if (masterLengthSamps > 0ul)
		status = std::string("Clock ON | Subdiv ") + midi::MidiQuantisation::FractionLabel(fraction);
	if (_clockStatusText == status) return;
	_clockStatusText = std::move(status);
	if (_routingStatusLabel && _overdubSourceFeedback.empty() && _performanceGroupFeedback.empty() && _quantisationFeedback.empty()
		&& _lastRoutingEditAvailability == RoutingEditAvailability::Ready)
		_routingStatusLabel->SetString(_clockStatusText);
}

void GuiHud::SetPerformanceGroupFeedback(const std::string& text)
{
	if (_performanceGroupFeedback == text) return;
	_performanceGroupFeedback = text;
	if (!_routingStatusLabel) return;
	if (!_overdubSourceFeedback.empty()) _routingStatusLabel->SetString(_overdubSourceFeedback);
	else if (!text.empty()) _routingStatusLabel->SetString(text);
	else if (!_quantisationFeedback.empty()) _routingStatusLabel->SetString(_quantisationFeedback);
	else _lastRoutingEditAvailability.reset();
}
