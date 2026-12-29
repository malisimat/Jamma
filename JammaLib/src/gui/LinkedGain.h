#pragma once

#include "../engine/HierarchySelection.h"

namespace gui
{
	// Workspace-owned press snapshot. Never use a position as lasting identity.
	class LinkedGain
	{
	public:
		using Stations = std::vector<std::shared_ptr<engine::Station>>;
		static std::optional<LinkedGain> Capture(const Stations& stations, base::SelectDepth depth,
			const std::shared_ptr<GuiSlider>& leader);
		bool Current(const Stations& stations) const;
		size_t Size() const { return _members.size(); }

	private:
		struct Member
		{
			engine::GroupTargetId Id;
			std::weak_ptr<engine::Station> Owner;
			std::weak_ptr<engine::LoopTake> Take;
			std::weak_ptr<engine::Loop> Audio, Right;
			std::weak_ptr<GuiSlider> Slider;
			std::uint64_t Epoch;
			double Start;
			std::optional<float> Balance;

			bool Resolve(const Stations& stations, unsigned& channel) const;
		};
		std::vector<Member> _members;
		size_t _leader = 0, _pairs = 0, _skipped = 0;
	};
}
