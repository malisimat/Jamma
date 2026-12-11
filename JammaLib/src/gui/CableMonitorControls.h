#pragma once

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>
#include "../actions/TouchAction.h"
#include "../io/RigFile.h"

namespace actions { class TouchMoveAction; }
namespace base { class DrawContext; class GuiElement; }
namespace resources { class ResourceLib; }

namespace gui
{
	// Presents one Monitor control per ADC source card.
	class CableMonitorControls
	{
	public:
		struct Toggle
		{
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
		void SetRouting(const std::vector<io::RigFileRouting::TriggerResolution>& triggers);
		void BeginLayout() noexcept { _controls.clear(); }
		void Place(unsigned int channel, bool available, utils::Position2d anchor, utils::Rect2d clip);
		void Draw(base::DrawContext& ctx);

		TouchResult Touch(const actions::TouchAction& action, const std::function<bool()>& canEdit);
		bool Move(const actions::TouchMoveAction& action) noexcept;
		void CancelPress() noexcept { _press.reset(); }

	private:
		friend class GuiHudTestAccess;
		enum class State { Unavailable, Off, On, Limit };
		struct Control
		{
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
		static constexpr int _IconSize = 16;
		std::array<std::shared_ptr<base::GuiElement>, 4u> _icons;
		std::unordered_map<unsigned int, State> _monitorByChannel;
		std::vector<Control> _controls;
		std::optional<Press> _press;
	};
}
