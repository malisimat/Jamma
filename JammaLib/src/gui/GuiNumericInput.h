#pragma once

#include <string>
#include "GuiTextBox.h"

namespace gui
{
	struct GuiNumericInputParams : public GuiTextBoxParams
	{
		GuiNumericInputParams() { HorizontalPadding = GuiStyle::LeftAlignedTextPadding; }

		double Min       = 0.0;
		double Max       = 1.0;
		double Step      = 0.01;   // value change per drag step.
		int PixelsPerStep = 1;
		double InitValue = 0.0;
		bool IntegerOnly = false;
		bool RejectOutOfRange = false;
		std::function<void()> OnInvalidValue;
		int    Decimals  = 2;

		static GuiNumericInputParams PanelInput(unsigned int width)
		{
			GuiNumericInputParams params;
			params.TextureShader = "texture_tinted";
			params.TintColor = GuiStyle::Control();
			params.Texture = "rounded_but";
			params.Size = { width, DefaultHeight };
			params.MinSize = { DefaultMinWidth, DefaultMinHeight };
			params.Padding = DefaultPadding;
			return params;
		}
	};

	// Numeric entry composed from GuiTextBox plus drag/step adjustment.
	//
	// Typing accepts digits only. Ordinary dragging selects text. Hold Alt to
	// adjust by Step every PixelsPerStep pixels. Values remain programmatically
	// formattable with a sign or decimal point where their domain requires it.
	class GuiNumericInput : public GuiTextBox
	{
	public:
		explicit GuiNumericInput(GuiNumericInputParams params);

	public:
		double Value() const;
		void SetValue(double value, bool notify = false);
		// Keep the last owner-applied value without replacing an in-progress edit.
		void SynchronizeValueFromOwner(double value);
		virtual void ClearPointerState() override;

		using GuiTextBox::OnAction;
		virtual actions::ActionResult OnAction(actions::TouchAction action) override;
		virtual actions::ActionResult OnAction(actions::TouchMoveAction action) override;

	protected:
		virtual bool _AcceptChar(char c) const override;
		virtual void _OnCommit() override;

	private:
		double _Clamp(double v) const;
		std::string _Format(double v) const;
		void _ApplyValue(double v, bool notify);

		static GuiNumericInputParams _WithInitialText(GuiNumericInputParams params);

		bool _integerOnly = false, _rejectOutOfRange = false;
		std::function<void()> _onInvalidValue;
		double _min;
		double _max;
		double _step;
		int _pixelsPerStep;
		int    _decimals;
		double _value;

		bool              _dragging;
		bool              _dragMoved;
		bool              _selectingText;
		utils::Position2d _dragStart;
		double            _dragStartValue;
	};
}
