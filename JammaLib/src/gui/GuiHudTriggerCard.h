#pragma once

#include <array>
#include "GuiHud.h"
#include "GuiButton.h"

namespace gui
{
	class GuiHudLearnButton;
	class GuiHudTriggerPedal;
	class GuiTriggerRename;
	class GuiToggle;

	class GuiHud::TriggerCard final : public GuiButton
	{
	public:
		static constexpr unsigned int Width = 136u;
		static constexpr unsigned int Height = 132u;
		explicit TriggerCard(std::weak_ptr<engine::Trigger> trigger);
		static std::shared_ptr<TriggerCard> Build(GuiHud& hud, std::size_t index);

		void SetPreviewOffset(int pixels) { _previewY = pixels; }
		utils::Position2d Position() const override
		{
			auto p = GuiButton::Position();
			p.Y += _previewY;
			return p;
		}
		const auto& Grip() const { return _grip; }
		void Draw(base::DrawContext& ctx) override;
		void PresentControls(bool canClose, bool canEdit, bool applying, bool manualActive, bool selected);
		void SetAltLearnHeld(bool held);
		void SetOverdubSource(const std::string& text, bool invalid, bool explicitChoice, bool dragging);
		void BeginRename(const std::string& id, const std::string& name, std::uint64_t revision);
		void CancelRename();
		bool HitLabel(utils::Position2d global) const;
		bool RouteRenameTouch(actions::TouchAction global, bool inViewport);
		bool BlocksCableAt(utils::Position2d global);
		void SetSocketHighlights(bool input, bool output);
		const GuiHudSocket& Socket(bool input) const noexcept;
		std::array<base::GuiElement*, 4u> OverlayControls() const noexcept;

	private:
		friend class GuiHudTestAccess;
		static GuiButtonParams _Params();
		glm::vec3 _TriggerTint() const;
		int _previewY = 0;
		std::weak_ptr<engine::Trigger> _trigger;
		std::array<std::shared_ptr<GuiHudLearnButton>, 2u> _learnButtons;
		std::array<std::shared_ptr<GuiHudTriggerPedal>, 2u> _pedals;
		std::shared_ptr<GuiMoveGrip> _grip;
		std::shared_ptr<GuiButton> _close;
		std::shared_ptr<GuiButton> _edit;
		std::shared_ptr<GuiTriggerRename> _rename;
		std::shared_ptr<GuiToggle> _manual;
		std::shared_ptr<GuiHudSocket> _inputSocket;
		std::shared_ptr<GuiHudSocket> _outputSocket;
		std::shared_ptr<GuiLabel> _sourceLabel;
	};
}
