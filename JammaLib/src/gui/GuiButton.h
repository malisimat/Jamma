#pragma once

#include <memory>
#include <optional>
#include "GuiElement.h"
#include "GuiLabel.h"
#include "GuiPanel.h"
#include "ActionReceiver.h"

namespace gui
{
	class GuiButtonParams :
		public base::GuiElementParams
	{
	public:
		static constexpr unsigned int DefaultWidth = 102u;
		static constexpr unsigned int DefaultHeight = GuiStyle::ControlHeight;
		static constexpr unsigned int DefaultMinWidth = 36u;
		static constexpr unsigned int DefaultTextPadding = GuiStyle::TextPadding;

		GuiButtonParams() : GuiButtonParams(base::GuiElementParams{})
		{
		}

		GuiButtonParams(base::GuiElementParams guiParams) :
			base::GuiElementParams(guiParams)
		{
			GuiPassThrough = false;
		}

		static GuiButtonParams PanelButton(unsigned int width = DefaultWidth)
		{
			GuiButtonParams params;
			params.TextureShader = "texture_tinted";
			params.TintColor = GuiStyle::Control();
			params.Texture = "rounded_but";
			params.OverTexture = "rounded_but_over";
			params.DownTexture = "rounded_but_down";
			params.Size = { width, DefaultHeight };
			params.MinSize = { DefaultMinWidth, DefaultHeight };
			return params;
		}

		static GuiButtonParams MoveGrip(unsigned int side, const std::string& texture)
		{
			GuiButtonParams params;
			params.Size = params.MinSize = {side, side};
			params.Texture = texture;
			params.OverTexture = texture + "_over";
			params.DownTexture = texture + "_down";
			return params;
		}

	public:
		std::string Text;
		glm::vec3 TextColor{1.0f};
		// Unset state colours fall back to TextColor; pressed falls back to hover.
		std::optional<glm::vec3> OverTextColor;
		std::optional<glm::vec3> DownTextColor;
		// Existing button subclasses dispatch their own actions. Plain command
		// buttons opt in so one activation cannot submit two different commands.
		bool DispatchCommand = false;
		// Destructive modifier gestures must retain the intent at pointer press.
		bool CapturePressModifiers = false;
		unsigned int TextPadding = DefaultTextPadding;
		std::optional<graphics::FontOptions::FontSize> TextFontSize;
		bool TextEllipsize = false;
		bool CenterText = true;
		unsigned int HorizontalTextPadding() const
		{
			return CenterText ? TextPadding : std::max(TextPadding, GuiStyle::LeftAlignedTextPadding);
		}
	};

	class GuiButton :
		public base::GuiElement
	{
	public:
		GuiButton(GuiButtonParams guiParams);
		void Draw(base::DrawContext& context) override;
		using base::GuiElement::OnAction;
		virtual void SetSize(utils::Size2d size) override;
		virtual actions::ActionResult OnAction(actions::TouchAction action) override;
		actions::ActionResult OnAction(actions::KeyAction action) override;
		void ClearPointerState() override;
		void SetText(const std::string& text);
		void SetTextHighlight(std::optional<glm::vec3> color) { _textHighlight = color; }
		const std::string& Text() const noexcept { return _buttonParams.Text; }

	protected:
		void SetTextLeadingInset(unsigned int inset);

	private:
		static GuiLabelParams _MakeLabelParams(const GuiButtonParams& params);
		void _LayoutLabel();

		bool _pressed = false;
		base::Action::Modifiers _pressModifiers = base::Action::MODIFIER_NONE;
		GuiButtonParams _buttonParams;
		unsigned int _textLeadingInset = 0u;
		std::optional<glm::vec3> _textHighlight;
		std::shared_ptr<GuiLabel> _label;
	};

	// Grip artwork follows the move owner independently of ordinary button dispatch.
	class GuiMoveGrip final : public GuiButton
	{
	public:
		using GuiButton::GuiButton;
		void SetGestureState(GuiElementState state) { _gestureState = state; }
		GuiElementState GestureState() const { return _gestureState; }

	protected:
		graphics::Image& _CurrentTexture() override
		{
			return _ResolveStateTexture(_gestureState, _texture, _overTexture, _downTexture, _outTexture);
		}

	private:
		GuiElementState _gestureState = STATE_NORMAL;
	};
}
