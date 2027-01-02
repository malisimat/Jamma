#pragma once
#include "MoveSlots.h"
#include "../actions/TouchMoveAction.h"
#include "../base/Jammable.h"
#include <optional>

namespace engine { class Station; class LoopTake; }

namespace gui
{
	class GuiHud;
	class GuiMoveGrip;
	class GuiStationControls;

	class MoveGesture
	{
	public:
		using Stations = std::vector<std::shared_ptr<engine::Station>>;
		enum class Kind { Stations, Takes, Triggers };
		struct Item
		{
			std::string Id;
			std::weak_ptr<void> Owner;
			float Centre;
			bool Selected;
		};
		struct Transfer
		{
			std::weak_ptr<engine::Station> Destination;
			std::weak_ptr<engine::LoopTake> Grabbed;
			std::vector<std::weak_ptr<base::GuiElement>> Selection;
		};
		struct Request
		{
			Kind List = Kind::Stations;
			std::vector<Item> Items;
			std::vector<int> Order;
			std::weak_ptr<engine::Station> Parent;
			std::vector<std::weak_ptr<engine::Station>> Remote;
			std::uint64_t RigRevision = 0, Membership = 0, DisplayRevision = 0;
			std::optional<Transfer> Drop;
			bool Undo = false;
			bool ChangedPermutation() const;
			Request Inverse() const;
			bool Matches(const Stations& stations) const;
		};
		std::shared_ptr<engine::Station> PreviewDestination() const { return _transfer.Destination.lock(); }
		std::string PreviewFeedback() const;
		bool Captured() const { return _state == State::Pressed || _state == State::Dragging; }
		std::optional<size_t> DraggedTrigger() const
		{
			if (_state == State::Dragging && List() == Kind::Triggers) return static_cast<size_t>(_grabbed);
			return std::nullopt;
		}
		bool Pending() const { return _state == State::AwaitingAcceptance; }
		const Request& Submitted() const { return _request; }
		bool Busy() const { return _slots.has_value(); }
		Kind List() const { return _request.List; }
		bool ConsumeRelease(const actions::TouchAction& action);
		bool Press(const actions::TouchAction& action, base::SelectDepth depth, const Stations& stations,
			const GuiStationControls& controls, GuiHud& hud, bool enabled = true, bool allowTrigger = true);
		bool Current(base::SelectDepth depth, const Stations& stations, const GuiHud& hud) const;
		void Move(const actions::TouchMoveAction& action, GuiHud& hud);
		std::optional<Request> Release(const actions::TouchAction& action);
		void Cancel();
		void Complete(bool accepted, GuiHud& hud);
		std::optional<utils::Position3d> TakeReveal() { return std::exchange(_reveal, {}); }
		bool Advance(float elapsed, utils::Size2d viewport, GuiHud& hud);
	private:
		enum class State { Idle, Pressed, Dragging, AwaitingAcceptance };
		static constexpr int _TransferThreshold = 100;
		struct Column { std::weak_ptr<engine::Station> Owner; int Offset; };
		std::vector<Column> _columns;
		Transfer _transfer;
		bool _horizontal = false;
		void _PreviewTransfer(int travel);
		void _Target(bool restore);
		void _Apply(GuiHud& hud, bool reset);
		void _ClearGrip();
		int _Axis(utils::Position2d p) const;
		State _state = State::Idle;
		Request _request;
		base::SelectDepth _depth = base::DEPTH_STATION;
		actions::TouchAction _press;
		std::weak_ptr<GuiMoveGrip> _pressedGrip;
		std::optional<MoveSlots> _slots;
		int _grabbed = 0, _pointer = 0, _reversingEdge = 0;
		bool _consumeRelease = false;
		std::optional<utils::Position3d> _reveal;
		float _edgeTime = 0, _elapsed = 0, _spacing = 0;
		std::vector<float> _from, _drawn, _target;
	};
}
