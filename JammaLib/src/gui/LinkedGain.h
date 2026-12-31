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
		std::shared_ptr<GuiSlider> Leader() const { return _members[_leader].Slider.lock(); }
		std::string Apply(const Stations& stations, bool reset);
		void Cancel(const Stations& stations);
		std::shared_ptr<base::ActionUndo> Finish();
		enum class RestoreResult { Restored, Blocked, Stale };
		RestoreResult Restore(const Stations& stations) const;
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
			double LeftStart, RightStart;

			double Level() const;
			bool Changed() const;
			void Write(const Stations& stations, double value) const;
			enum class Binding { Current, Blocked, Stale };
			Binding Resolve(const Stations& stations, unsigned& channel) const;
		};
		std::vector<Member> _members;
		size_t _leader = 0, _pairs = 0, _skipped = 0;
	};
	class LinkedGainUndo final : public base::ActionUndo
	{
	public:
		explicit LinkedGainUndo(LinkedGain edit) : ActionUndo(std::weak_ptr<base::ActionSender>{}), Edit(std::move(edit)) {}
		const LinkedGain Edit;
	};
}
