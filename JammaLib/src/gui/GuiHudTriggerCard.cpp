#include "GuiHudTriggerCard.h"

#include "GuiHudControls.h"
#include "GuiLabel.h"
#include "GuiPopup.h"
#include "GuiToggle.h"
#include "GuiTriggerRename.h"
#include "../engine/Trigger.h"

using namespace base;
using namespace gui;
using namespace utils;

namespace gui
{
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

GuiButtonParams GuiHud::TriggerCard::_Params()
{
	auto params = GuiButtonParams::PanelButton(Width);
	params.Texture = "trigger_back";
	params.OverTexture = "trigger_back";
	params.DownTexture = "trigger_back";
	params.TextureShader = "texture_tinted";
	params.Size = { Width, Height };
	params.MinSize = { GuiButtonParams::DefaultMinWidth, Height };
	return params;
}

GuiHud::TriggerCard::TriggerCard(std::weak_ptr<engine::Trigger> trigger) :
	GuiButton(_Params()), _trigger(std::move(trigger))
{
}

std::shared_ptr<GuiHud::TriggerCard> GuiHud::TriggerCard::Build(GuiHud& hud, std::size_t index)
{
	const auto id = index < hud._displayedRig.Triggers.size() ? hud._displayedRig.Triggers[index].Id : std::string{};
	const auto trigger = index < hud._triggers.size() ? hud._triggers[index] : std::weak_ptr<engine::Trigger>{};
	auto card = std::make_shared<TriggerCard>(trigger);
	constexpr int pedalSpacing = 4;
	constexpr int pedalWidth = 46;
	constexpr int pedalHeight = 66;
	constexpr int orangeLeft = 13; // End of the fixed left band in trigger_back.
	constexpr int pinOffset = 12;
	constexpr int pedalX = orangeLeft + (static_cast<int>(Width) - orangeLeft - 2 * pedalWidth - pedalSpacing + 1) / 2;
	constexpr int pedalY = pinOffset + (GuiTriggerRename::RowY - pinOffset - pedalHeight) / 2;

	for (std::size_t slot = 0; slot < card->_pedals.size(); ++slot)
	{
		const bool activate = slot == 0;
		const int x = pedalX + (activate ? 0 : pedalWidth + pedalSpacing);
		const auto openLearn = [&hud, id, activate](bool alt) { hud._OpenTriggerLearn(id, activate, alt); };
		auto learnParams = GuiButtonParams::PanelButton(pedalWidth - 2);
		learnParams.Position = { x + 1, pedalY - 11 };
		learnParams.Size = { pedalWidth - 2, 18u };
		learnParams.MinSize = learnParams.Size;
		learnParams.Texture.clear(); learnParams.OverTexture.clear(); learnParams.DownTexture.clear();
		learnParams.TextureShader = "colour";
		learnParams.TextureOpacity = 0.70f * (4.0f / 3.0f);
		learnParams.TintColor = {0.27f, 0.29f, 0.31f};
		learnParams.Text = "Learn";
		learnParams.TextFontSize = graphics::FontOptions::FONT_TINY;
		learnParams.OverTextColor = glm::vec3{0.08f, 0.08f, 0.07f};
		learnParams.TextPadding = 2u;
		card->_learnButtons[slot] = std::make_shared<GuiHudLearnButton>(learnParams, [openLearn] { openLearn(false); });
		card->AddChild(card->_learnButtons[slot]);

		const std::string stem = activate ? "trigger_activate" : "trigger_ditch";
		GuiElementParams pedalParams;
		pedalParams.Position = { x, pedalY };
		pedalParams.Size = { pedalWidth, pedalHeight };
		pedalParams.TextureShader = "texture";
		pedalParams.Texture = stem;
		pedalParams.OverTexture = stem + "_over";
		pedalParams.DownTexture = stem + "_down";
		pedalParams.OutTexture = stem + "_down_out";
		pedalParams.GuiPassThrough = false;
		card->_pedals[slot] = std::make_shared<GuiHudTriggerPedal>(pedalParams, trigger, activate,
			hud._displayedRevision, hud._acceptTriggerInput, hud._directTriggerInput, openLearn);
	}
	// Add both pedals after both Learn controls so overlapping input goes to the pedal.
	for (const auto& pedal : card->_pedals) card->AddChild(pedal);
	card->SetAltLearnHeld(hud._altLearnHeld);

	card->_rename = std::make_shared<GuiTriggerRename>();
	card->_rename->Focus = hud._focusEditor;
	card->_rename->Submit = [&hud](const auto& name, const auto& id, auto revision) { return hud._SubmitRename(name, id, revision); };
	card->_rename->Feedback = [&hud](const auto& message) { hud.SetQuantisationFeedback(message); };
	card->_rename->SetDisplay(hud._triggerNames[index]);
	card->AddChild(card->_rename);
	card->_manual = std::make_shared<GuiHudManualToggle>([&hud, id, revision = hud._displayedRevision]
	{
		if (hud._toggleManual) hud.SetQuantisationFeedback(hud._toggleManual(revision, id));
	});
	card->AddChild(card->_manual);

	auto grip = GuiButtonParams::PanelButton(52u);
	grip.Position = {42, 111};
	grip.Size = grip.MinSize = {52u, 20u};
	grip.GuiPassThrough = true;
	grip.Text = ":::";
	grip.TextPadding = 0u;
	grip.TextFontSize = graphics::FontOptions::FONT_TINY;
	grip.TintColor = {0.25f, 0.55f, 0.65f};
	card->_grip = std::make_shared<GuiButton>(grip);
	card->_grip->SetVisible(false);
	card->AddChild(card->_grip);

	constexpr unsigned int closeSize = 24u;
	GuiButtonParams closeParams;
	closeParams.Texture = "trigger_close";
	closeParams.OverTexture = "trigger_close_over";
	closeParams.DownTexture = "trigger_close_down";
	closeParams.Size = { closeSize, closeSize };
	closeParams.MinSize = closeParams.Size;
	closeParams.Position = { static_cast<int>(Width - closeSize),
		static_cast<int>(Height) - pinOffset - static_cast<int>(closeSize / 2u) };
	closeParams.TextPadding = 0u;
	closeParams.TintColor = glm::vec3(1.0f);
	card->_close = std::make_shared<GuiHudActionButton>(closeParams, [&hud, index] { hud._OpenDeleteConfirmation(index); });
	card->AddChild(card->_close);

	auto editParams = GuiButtonParams::PanelButton(GuiTriggerRename::ActionSize);
	editParams.Texture = "rename_pencil";
	editParams.OverTexture = "rename_pencil_over";
	editParams.DownTexture = "rename_pencil_down";
	editParams.TintColor = glm::vec3(1.0f);
	editParams.Size = { GuiTriggerRename::ActionSize, GuiTriggerRename::ActionSize };
	editParams.MinSize = editParams.Size;
	editParams.Position = { GuiTriggerRename::ActionX, GuiTriggerRename::RowY + GuiTriggerRename::ActionYInset };
	card->_edit = std::make_shared<GuiHudActionButton>(editParams, [&hud, index] { hud._OpenRename(index); });
	card->AddChild(card->_edit);

	constexpr int socketRadius = static_cast<int>(_SocketSize / 2u);
	card->_inputSocket = std::make_shared<GuiHudSocket>(
		Position2d{ 0, static_cast<int>(Height) - pinOffset - socketRadius }, _SocketSize, glm::vec3(0.86f, 0.24f, 0.26f));
	card->AddChild(card->_inputSocket);
	card->_outputSocket = std::make_shared<GuiHudSocket>(
		Position2d{ 0, pinOffset - socketRadius }, _SocketSize, glm::vec3(0.92f, 0.79f, 0.20f));
	card->AddChild(card->_outputSocket);

	GuiLabelParams sourceParams;
	sourceParams.Position = {16, 3};
	sourceParams.Size = {100u, 18u};
	sourceParams.MinSize = sourceParams.Size;
	sourceParams.String = "";
	sourceParams.ClipText = sourceParams.Ellipsize = sourceParams.GuiPassThrough = true;
	card->_sourceLabel = std::make_shared<GuiLabel>(sourceParams);
	card->AddChild(card->_sourceLabel);
	return card;
}

void GuiHud::TriggerCard::Draw(base::DrawContext& ctx)
{
	const auto previousTint = _guiParams.TintColor;
	_guiParams.TintColor = _TriggerTint();
	GuiButton::Draw(ctx);
	_guiParams.TintColor = previousTint;
}

glm::vec3 GuiHud::TriggerCard::_TriggerTint() const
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

void GuiHud::TriggerCard::PresentControls(bool canClose, bool canEdit, bool applying, bool manualActive, bool selected)
{
	_close->SetEnabled(canClose);
	_edit->SetEnabled(canEdit);
	_edit->SetVisible(!_rename->Active());
	_rename->Update(applying);
	_manual->SetToggleState(selected ? GuiToggleParams::TOGGLE_ON : GuiToggleParams::TOGGLE_OFF, true);
	_rename->SetManualAppearance(manualActive, selected);
}

void GuiHud::TriggerCard::SetAltLearnHeld(bool held)
{
	for (const auto& pedal : _pedals) pedal->SetAltOverlay(held);
	for (const auto& button : _learnButtons)
	{
		if (held) button->ClearPointerState();
		button->SetVisible(!held);
		button->SetEnabled(!held);
	}
}

void GuiHud::TriggerCard::SetOverdubSource(const std::string& text, bool invalid, bool explicitChoice, bool dragging)
{
	_sourceLabel->SetString(text);
	_sourceLabel->SetTextColor(invalid ? glm::vec3(1.0f, 0.35f, 0.25f) : glm::vec3(0.25f, 0.95f, 0.85f));
	_outputSocket->SetTint(dragging ? glm::vec3(0.95f, 0.35f, 1.0f) : invalid ? glm::vec3(1.0f, 0.3f, 0.2f)
		: explicitChoice ? glm::vec3(0.2f, 0.95f, 0.8f) : glm::vec3(0.92f, 0.79f, 0.20f));
}

void GuiHud::TriggerCard::BeginRename(const std::string& id, const std::string& name, std::uint64_t revision)
{
	_rename->Begin(id, name, revision);
	_edit->SetVisible(false);
}

void GuiHud::TriggerCard::CancelRename()
{
	_rename->Cancel();
}

bool GuiHud::TriggerCard::HitLabel(Position2d global) const
{
	return _rename->HitLabel(_rename->GlobalToLocal(global));
}

bool GuiHud::TriggerCard::RouteRenameTouch(actions::TouchAction global, bool inViewport)
{
	return _rename->OwnsPointer() && _rename->Touch(_rename->GlobalToLocal(global), inViewport);
}

bool GuiHud::TriggerCard::BlocksCableAt(Position2d global)
{
	const auto control = FindTopmostDescendant(GlobalToLocal(global));
	return _edit->HitTest(_edit->GlobalToLocal(global)) || _close->HitTest(_close->GlobalToLocal(global)) ||
		_manual->HitTest(_manual->GlobalToLocal(global)) || control == _close || control == _edit ||
		control == _pedals[0] || control == _pedals[1] || control == _learnButtons[0] || control == _learnButtons[1] ||
		HitLabel(global);
}

void GuiHud::TriggerCard::SetSocketHighlights(bool input, bool output)
{
	_inputSocket->SetHighlighted(input);
	_outputSocket->SetHighlighted(output);
}

const GuiHudSocket& GuiHud::TriggerCard::Socket(bool input) const noexcept
{
	return input ? *_inputSocket : *_outputSocket;
}

std::array<base::GuiElement*, 4u> GuiHud::TriggerCard::OverlayControls() const noexcept
{
	return { _close.get(), _edit.get(), _inputSocket.get(), _outputSocket.get() };
}
