#pragma once

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <vector>
#include <glm/mat4x4.hpp>
#include "../engine/PerformanceGroupController.h"
#include "../actions/TouchAction.h"
#include "../actions/TouchMoveAction.h"
#include "../base/Jammable.h"

namespace graphics { class Camera; }

namespace gui
{
	class GuiPanel;
	class SceneSelector;

	// Window-owned gesture and presentation. The caller owns Scene locking.
	class MuteMarquee
	{
	public:
		using Stations = engine::PerformanceGroupService::Stations;
		using PreviewMembers = std::map<std::vector<unsigned int>, bool>;

		struct Context
		{
			const Stations& Members;
			SceneSelector& Selector;
			engine::PerformanceGroupController* Controller;
			const engine::PerformanceGroupController::Publish& Publish;
			std::optional<std::uint64_t> RigRevision;
			const graphics::Camera& Camera;
			const glm::mat4& ViewProjection;
			utils::Size2d Viewport;
		};

		enum class TouchResult { Ignored, Consumed, UnmuteAll };

		MuteMarquee();
		const auto& Outline() const noexcept { return _outline; }
		bool Active() const noexcept { return _gesture.has_value(); }
		bool HandlesInput() const noexcept { return Active() || _cancelRequested; }
		void RequestCancel() noexcept { _cancelRequested |= Active(); }
		bool ConsumePendingRelease(const actions::TouchAction& action) noexcept;

		void BeginLocked(const Context& context);
		void CancelLocked(const Context& context);
		void MoveLocked(const actions::TouchMoveAction& action, const Context& context, bool blocked);
		TouchResult TouchLocked(const actions::TouchAction& action, const Context& context, bool blocked);
		void UpdateLocked(const Context& context);

		std::optional<PreviewMembers> PreviewLocked(const Stations& stations, const SceneSelector& selector) const;
		static std::vector<engine::GroupTargetId> TargetsLocked(const Context& context,
			utils::Rect2d rectangle, base::SelectDepth depth);

	private:
		struct Gesture
		{
			std::uint64_t RigRevision;
			std::vector<const base::GuiElement*> Membership;
			std::vector<engine::GroupTargetId> Targets;
		};

		template<typename Visitor>
		static bool _VisitMembership(const Stations& stations, Visitor visit);
		bool _CurrentLocked(const Context& context) const;
		void _Finish(SceneSelector& selector);

		std::optional<Gesture> _gesture;
		bool _consumeRelease = false;
		bool _cancelRequested = false;
		std::array<std::shared_ptr<GuiPanel>, 4u> _outline;
	};
}
