#pragma once
#include "../io/IoInputSubsystem.h"
#include "../actions/ActionUndoHistory.h"
#include "GuiLabel.h"
#include "GuiPanel.h"

namespace gui
{
	// Workspace collaborator. Scene serializes all operations. Only ArpInput
	// crosses into the endpoint callback, and only drawing touches GL objects.
	class ArpControls
	{
		using Port = midi::ArpInput;
		using Stations = std::vector<std::shared_ptr<engine::Station>>;
		using Pattern = std::optional<midi::ArpPattern>;
		struct Target
		{
			std::weak_ptr<engine::Station> Bus;
			std::weak_ptr<engine::LoopTake> Take;
			std::weak_ptr<midi::MidiLoop> Stream;
			std::string Id, Device, Label;
			unsigned Channel;
			std::uint64_t Close;
			bool Closing, Played;
			std::uint32_t Last;
			bool Same(const Target& other) const;
			bool Frozen() const;
			bool Apply(const Pattern& value) const;
		};
		struct Edit final : base::ActionUndo
		{
			Edit(Target target, Pattern before, Pattern after, std::mutex& mutex)
				: ActionUndo({}), Row(target), Before(before), After(after), Mutex(mutex) {}
			bool Undo() override { std::scoped_lock lock(Mutex); return Row.Apply(Before); }
			bool Redo() override { std::scoped_lock lock(Mutex); return Row.Apply(After); }
			Target Row;
			Pattern Before, After;
			std::mutex& Mutex;
		};
	public:
		std::shared_ptr<midi::ArpReservation> Reservation = std::make_shared<midi::ArpReservation>();
		void Context(bool modal, bool editor);
		void Refresh(const Stations&);
		void Pump(std::mutex& mutex, const Stations&, const engine::RigSnapshot&, midi::MidiRouter::ArpPorts ports, bool blocked);
		void Cancel(std::string reason = {});
		void Reset(bool session = false);
		bool Key(const actions::KeyAction&, bool contextual);
		bool Touch(const actions::TouchAction&);
		void Draw(base::DrawContext&, utils::Size2d, utils::Position2d, const std::shared_ptr<midi::MidiLoop>& editor, int top);
		void Init(resources::ResourceLib&, bool force);
		void Release();
		void TransferUndo(actions::ActionUndoHistory& history);
	private:
		std::mutex* _mutex = nullptr;
		std::weak_ptr<engine::LoopTake> _filter;
		bool _groupClosing = false;
		bool _back = false, _escape = false;
		enum class Command { Badge, Quick, List, Learn, Power, Input, Gate, Replace, Cancel, Page };
		struct Hit { int X, Y, W, H; Command Action; Target Row; unsigned Step; };
		void Run(const Hit&);
		void Start(const Target&, bool prepareOnly);
		void Disarm();
		void Drain();
		void Change(const Target&, const Pattern&);
		bool _modal = false, _editor = false;
		std::string Status(const Target&) const;
		std::shared_ptr<Port> Input(const Target&) const;
		bool Active() const;
		void DrawLesson(base::DrawContext&, utils::Size2d);
		class Shape final : public GuiPanel
		{
		public:
			explicit Shape(base::GuiElementParams p) : GuiPanel(p) {}
			void Paint(base::DrawContext&, int x, int y, int w, int h, glm::vec3 color, float alpha, float radius = 0);
		};
		std::array<std::shared_ptr<Shape>, 5> _art;
		std::array<std::shared_ptr<GuiLabel>, 48> _labels;
		std::vector<Hit> _hits;
		std::vector<Target> _rows, _latest;
		std::vector<std::shared_ptr<Edit>> _edits;
		midi::MidiRouter::ArpPorts _ports;
		std::shared_ptr<Port> _input;
		std::optional<Target> _target;
		std::optional<unsigned> _replace;
		std::vector<std::string> _recording;
		midi::ArpLesson _lesson;
		std::bitset<12> _flash;
		std::string _device, _feedback;
		std::uint64_t _rig = 0, _id = 0;
		bool _blocked = false, _keyBound = false, _keyHeld = false, _pressed = false, _list = false, _picker = false;
		unsigned _page = 0;
	};
}
