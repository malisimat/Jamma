#pragma once

#include <memory>
#include <string>
#include <optional>
#include "GuiElement.h"
#include "GuiLabel.h"
#include "GuiPanel.h"
#include "../graphics/Font.h"
#include "../actions/KeyAction.h"
#include "../actions/TouchAction.h"

namespace gui
{
	struct GuiTextBoxParams : public base::GuiElementParams
	{
		static constexpr unsigned int DefaultHeight = GuiStyle::ControlHeight;
		static constexpr unsigned int DefaultMinWidth = 60u;
		static constexpr unsigned int DefaultMinHeight = GuiStyle::ControlHeight;
		static constexpr unsigned int DefaultPadding = GuiStyle::TextPadding;

		GuiTextBoxParams()
		{
			GuiPassThrough = false;
		}

		static GuiTextBoxParams PanelInput(unsigned int width)
		{
			GuiTextBoxParams params;
			params.TextureShader = "texture_tinted";
			params.TintColor = GuiStyle::Control();
			params.Texture = "rounded_but";
			params.Size = { width, DefaultHeight };
			params.MinSize = { DefaultMinWidth, DefaultMinHeight };
			params.Padding = DefaultPadding;
			return params;
		}

		std::string  Text;
		unsigned int Padding     = DefaultPadding;   // inner padding in pixels.
		std::optional<unsigned int> HorizontalPadding;
		std::string  CaretTexture = "blue"; // solid colour used for caret/selection.
		std::weak_ptr<base::ActionReceiver> Receiver;
	};

	// Single-line, focus-aware text entry control.
	//
	// The editing core (caret, selection, insert/delete/navigation) is plain CPU
	// state so it is fully testable without a GL context.  Rendering reuses a
	// child GuiLabel for the glyphs, with a selection fill behind the text.
	//
	// Keyboard input arrives as Windows virtual-key codes (see Window.cpp), so
	// printable characters are reconstructed from VK + Shift.  Scope is ASCII
	// printable; this is not a full Unicode editor.
	class GuiTextBox : public base::GuiElement
	{
	public:
		explicit GuiTextBox(GuiTextBoxParams params);

	public:
		const std::string& Text() const;
		void SetText(const std::string& text, bool notify = false);
		void BeginEditing(bool selectAll = true);

		// Editing-state accessors (testable without GL).
		unsigned int CaretIndex() const;
		bool HasSelection() const;
		unsigned int SelectionStart() const;
		unsigned int SelectionLength() const;
		std::string SelectedText() const;

		virtual bool IsTextEditing() const override;
		virtual bool WantsFocusOnPress() const override;
		static utils::Rect2d ResolveTextBand(utils::Rect2d labelFrame, GuiTextLineFrame line,
			float firstAdvance, float lastAdvance);
		virtual void FinalizeEdits() override;

		using base::GuiElement::OnAction;
		virtual void SetSize(utils::Size2d size) override;
		virtual void Draw(base::DrawContext& ctx) override;
		virtual actions::ActionResult OnAction(actions::TouchAction action) override;
		virtual actions::ActionResult OnAction(actions::KeyAction action) override;

		// Map a Windows virtual-key code (+ shift) to a printable ASCII char.
		static std::optional<char> VkToChar(unsigned int vk, bool shift);

	protected:
		virtual void _InitResources(resources::ResourceLib& resourceLib, bool forceInit) override;
		void _ReleaseResources() override;

		// Extension hooks for derived controls (e.g. numeric input).
		virtual bool _AcceptChar(char c) const;
		virtual void _OnTextChanged();
		virtual void _OnCommit();

		// Editing primitives operating on _text / _caret / _anchor.
		void _InsertChar(char c);
		void _Backspace();
		void _Delete();
		void _MoveCaret(int delta, bool select);
		void _SetCaret(unsigned int index, bool select);
		bool _DeleteSelection();
		unsigned int _CaretFromLocalX(int localX) const;
		void _SyncLabel();
		void _NotifyReceiver(bool commit);

		static base::GuiElementParams _MakeCaretParams(const std::string& texture);
		static base::GuiElementParams _MakeSelectionParams();
		static GuiLabelParams _MakeLabelParams(const GuiTextBoxParams& params);

	protected:
		std::string _text;
		unsigned int _caret;
		unsigned int _anchor;
		unsigned int _padding;
		unsigned int _horizontalPadding;
		bool _editing;
		std::shared_ptr<GuiLabel> _label;
		base::GuiElement _selectionQuad;
		base::GuiElement _caretQuad;
		std::weak_ptr<base::ActionReceiver> _receiver;
	};
}
