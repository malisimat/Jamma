#pragma once

#include <memory>
#include "GuiPanel.h"
#include "GuiScrollBar.h"
#include "../actions/TouchAction.h"

namespace gui
{
	struct GuiScrollPanelParams : public base::GuiElementParams
	{
		static constexpr unsigned int DefaultPanelPaddingWidth = 10u;
		static constexpr unsigned int DefaultPanelMinWidth = 60u;
		static constexpr unsigned int DefaultPanelMinHeight = 40u;

		GuiScrollPanelParams()
		{
			GuiPassThrough = false;
		}

		unsigned int ScrollBarWidth = 18u;
		unsigned int WheelStep      = 24u;   // pixels scrolled per wheel notch.
		GuiScrollOrientation Orientation = GuiScrollOrientation::Vertical;
		std::string  ScrollBarTexture = "rounded_but";
		std::string  ThumbTexture      = "blue";

		static GuiScrollPanelParams PanelScroll(unsigned int width, unsigned int height)
		{
			GuiScrollPanelParams params;
			params.TextureShader = "texture_tinted";
			params.Texture = "rounded_but";
			params.Size = { width + DefaultPanelPaddingWidth, height };
			params.MinSize = { DefaultPanelMinWidth, DefaultPanelMinHeight };
			return params;
		}
	};

	// Scrollable viewport driven by wheel or scrollbar.
	class GuiScrollPanel : public GuiPanel
	{
	public:
		explicit GuiScrollPanel(GuiScrollPanelParams params);

	public:
		void SetContent(std::shared_ptr<base::GuiElement> content);
		std::shared_ptr<base::GuiElement> Content() const;

		int ScrollOffset() const;
		void SetScrollOffset(int offset);
		// Reveal content-local bounds only when they fall outside the current viewport.
		void ScrollToVisible(utils::Rect2d bounds);
		void SetScrollFraction(double fraction);
		int MaxScrollOffset() const;
		unsigned int ViewportWidth() const;
		unsigned int ViewportHeight() const;
		bool IsScrollBarVisible() const;
		// Local content bounds shared by drawing, socket clipping and input.
		utils::Rect2d ContentRect() const;
		// Global bounds after ancestor scroll clips and the actual window clip.
		utils::Rect2d EffectiveContentRect(utils::Rect2d windowRect) const;

		using base::GuiElement::OnAction;
		void SetScrollBarWidth(unsigned int width)
		{
			if (_scrollBarWidth == width) return;
			_scrollBarWidth = width;
			SetSize(GetSize());
		}
		virtual void SetSize(utils::Size2d size) override;
		virtual void Draw(base::DrawContext& ctx) override;
		virtual void InitResources(resources::ResourceLib& resourceLib, bool forceInit) override;
		virtual actions::ActionResult OnAction(actions::TouchAction action) override;
		virtual actions::ActionResult OnAction(actions::TouchMoveAction action) override;
		virtual bool RouteHitTest(utils::Position2d localPos) override;
		virtual std::shared_ptr<base::GuiElement> FindTopmostDescendant(utils::Position2d localPos) override;
		virtual void ClearPointerState() override;
		virtual void FinalizeEdits() override;

	protected:
		virtual void _InitResources(resources::ResourceLib& resourceLib, bool forceInit) override;
		virtual void _ReleaseResources() override;

	private:
		unsigned int _ContentHeight() const;
		unsigned int _ContentWidth() const;
		void _UpdateMetrics();
		void _ClampOffset();
		void _UpdateContentHostPosition();
		bool _IsInViewport(utils::Position2d localPos) const;

		static GuiScrollBarParams _MakeScrollBarParams(const GuiScrollPanelParams& params);

		std::shared_ptr<base::GuiElement> _content;
		std::shared_ptr<base::GuiElement> _contentHost;
		std::shared_ptr<GuiScrollBar>     _scrollBar;
		static constexpr unsigned int _ContentClipPadding = 2u;
		unsigned int _scrollBarWidth;
		unsigned int _wheelStep;
		GuiScrollOrientation _orientation;
		int          _scrollOffset;
		bool         _draggingScrollBar;
	};
}
