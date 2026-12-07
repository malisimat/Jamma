#pragma once

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include "CableInteraction.h"
#include "../actions/TouchAction.h"

namespace actions { class TouchMoveAction; }
namespace base { class DrawContext; class GuiElement; }
namespace resources { class ResourceLib; }

namespace gui
{
	class GuiLabel;

	// Draws and hit-tests the Monitor controls at the current cable geometry.
	// A completed press supplies a requested binding edit to the parent HUD.
	class CableMonitorControls
	{
	public:
		struct Toggle
		{
			size_t TriggerIndex;
			unsigned int Channel;
			bool Enabled;
		};
		struct TouchResult
		{
			bool Consumed = false;
			std::optional<Toggle> Request;
		};

		CableMonitorControls();
		void InitResources(resources::ResourceLib& resourceLib, bool forceInit);
		void ReleaseResources();
		void Layout(std::span<const CableInteraction::Cable> cables, const base::GuiElement& owner,
			std::span<const base::GuiElement* const> occluders,
			const std::function<bool(const CableInteraction::Cable&)>& visible);
		void Draw(base::DrawContext& ctx);

		bool Contains(utils::Position2d point) const noexcept;
		TouchResult Touch(const actions::TouchAction& action, const std::function<bool()>& canEdit);
		bool Move(const actions::TouchMoveAction& action) noexcept;
		void Reset() noexcept;
		void CancelPress() noexcept { _press.reset(); }

	private:
		friend class GuiHudTestAccess;
		enum class State { Off, On, Limit };
		struct Control
		{
			size_t TriggerIndex;
			unsigned int Channel;
			State Status;
			utils::Rect2d Bounds;
		};
		struct Press
		{
			Toggle Request;
			actions::TouchAction::TouchType Source;
			int Index;
		};

		const Control* _Find(utils::Position2d point) const noexcept;
		static std::optional<utils::Rect2d> _Bounds(const CableInteraction::Cable& cable,
			utils::Size2d viewport, std::span<const utils::Rect2d> occupied);
		static constexpr utils::Size2d _LabelSize{102u, 20u};
		std::array<std::shared_ptr<GuiLabel>, 3u> _labels;
		std::vector<Control> _controls;
		std::optional<Press> _press;
	};
}
