#pragma once
#include "../io/IoInputSubsystem.h"
#include "../actions/ActionUndoHistory.h"
#include "GuiLabel.h"
#include "GuiButton.h"
#include "GuiPanel.h"
#include <chrono>
#include "../actions/TouchMoveAction.h"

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
			bool Live = false;
			std::vector<std::string> Devices;
			midi::LiveArpSettings LiveSettings() const;
			midi::MidiQuantisationFraction Division() const;
			bool SetDivision(midi::MidiQuantisationFraction fraction, std::string& refusal) const;
			Pattern Current() const;
			bool Same(const Target& other) const;
			std::string DisplayLabel() const;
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
		void BindUndoMutex(std::mutex& mutex) { _mutex = &mutex; }
		void Context(bool modal, bool editor);
		void Refresh(const Stations&);
		bool ApplyRackRows(const Stations&) const;
		void Pump(std::mutex& mutex, const Stations&, const engine::RigSnapshot&, midi::MidiRouter::ArpPorts ports, bool blocked, bool gateOpen = true);
		void Cancel(std::string reason = {});
		void Reset(bool session = false);
		bool Key(const actions::KeyAction&, bool contextual);
		bool Touch(const actions::TouchAction&,
			const std::function<bool(int, utils::Position2d)>& beginRelative = {});
		bool Move(const actions::TouchMoveAction&);
		utils::Rect2d LayoutButton(base::SelectDepth, const glm::mat4& view, utils::Size2d, int top,
			const std::shared_ptr<midi::MidiLoop>& editor = {});
		static utils::Rect2d LessonBounds(utils::Size2d viewport);
		static utils::Rect2d LessonCloseBounds(utils::Size2d viewport);
		void DrawShortcuts(base::DrawContext&, utils::Position2d);
		void LayoutPresentation(utils::Size2d, const std::shared_ptr<midi::MidiLoop>& editor,
			int top, base::SelectDepth, const glm::mat4& view, bool suppressed);
		void DrawOverlay(base::DrawContext&, utils::Size2d, utils::Position2d);
		bool ShortcutAt(utils::Position2d) const;
		bool Covers(utils::Position2d) const;
		static bool IsStaleUndo(const std::shared_ptr<base::ActionUndo>& entry);
		void LayoutStationLabel(const std::shared_ptr<engine::Station>& station) const;
		void LayoutLiveButtons(utils::Size2d);
		std::string Feedback(utils::Position2d cursor) const;
		void Init(resources::ResourceLib&, bool force);
		void Release();
		void TransferUndo(actions::ActionUndoHistory& history);
	private:
		std::mutex* _mutex = nullptr;
		std::weak_ptr<engine::LoopTake> _filter;
		bool _groupClosing = false;
		bool _stayOpen = false;
		std::vector<Target> _live;
		void RefreshLive(const engine::RigSnapshot&);
		bool _back = false, _escape = false;
		enum class Command { Streams, Quick, Open, Learn, Power, Length, Gate, Page, Live, Division, Velocity, Channel, Retrigger };
		struct Hit { int X, Y, W, H; Command Action; Target Row; unsigned Step; };
		struct Tool { int X, Y, W, H; Command Action; unsigned Step; };
		std::optional<Hit> _button;
		utils::Rect2d _closeBounds, _gridBounds;
		void Notify(std::string message);
		void Run(const Hit&);
		void Open(Target);
		void GridAction(Tool);
		void LayoutTools();
		void DrawTools(base::DrawContext&, utils::Position2d cursor);
		void DrawShortcut(base::DrawContext&, const Hit&, bool enabled, utils::Position2d cursor);
		void ApplyCells();
		void SyncGridUndo();
		void CopyToLive(const Target&);
		struct Drag
		{
			midi::ArpPattern Before, Preview;
			int Button, StartY, Delta = 0;
			unsigned Column = 0, Rank = 0;
			std::optional<midi::MidiQuantisationFraction> StartDivision;
			bool VelocityMoved = false;
		};
		std::optional<Drag> _drag;
		std::optional<std::pair<actions::TouchAction::TouchType, int>> _pressed;
		void ClearPresentation();
		void CancelDrag();
		void Start(const Target&, bool prepareOnly);
		void Disarm();
		void Drain();
		void JoinInputs();
		void FinishInputs();
		bool Connected(const Target&, const std::string& device) const;
		struct Teacher
		{
			std::shared_ptr<Port> Input;
			std::bitset<2048> Held;
		};
		std::vector<Teacher> _teachers;
		void Finish();
		midi::ArpPattern GridPattern() const;
		int OccupiedColumns(const midi::ArpPattern& phrase) const
		{
			return static_cast<int>(phrase.Count) + (_lesson.Pending.Mask || _lesson.Rest);
		}
		// Hit-test the last displayed cells even if queued notes extend the draft.
		int _columns = 1;
		std::array<std::array<float, 11>, 32> _displayGate{};
		std::chrono::steady_clock::time_point _lastGridFrame{};
		void Change(const Target&, const Pattern&);
		bool _modal = false, _editor = false;
		std::shared_ptr<Port> Input(const Target&) const;
		bool Viewing() const { return _target && !_input; }
		bool Active() const;
		void DrawLesson(base::DrawContext&, utils::Size2d);
		class Shape final : public GuiPanel
		{
		public:
			explicit Shape(base::GuiElementParams p) : GuiPanel(p) {}
			void Paint(base::DrawContext&, int x, int y, int w, int h, glm::vec3 color, float alpha, float radius = 0);
		};
		static constexpr utils::Size2d ButtonSize{84, GuiButtonParams::DefaultHeight};
		static constexpr int KeyStripHeight = 23;
		class Shortcut final : public GuiButton
		{
		public:
			using GuiButton::GuiButton;
			void Paint(base::DrawContext& ctx, utils::Position2d position, bool hovered)
			{
				SetPosition(position);
				_state = hovered ? STATE_OVER : STATE_NORMAL;
				Draw(ctx);
			}
		};
		static constexpr int ToolHeight = 24;
		std::shared_ptr<Shortcut> _shortcut, _learning, _close;
		static constexpr int ToolGap = 4;
		std::uint8_t _drawVelocity = midi::ArpStep::MediumVelocity;
		std::array<std::shared_ptr<Shape>, 2> _art;
		std::shared_ptr<GuiLabel> _arpLabel, _liveLabel, _lengthLabel, _divisionLabel, _gridLabel;
		utils::Rect2d _gridLabelBounds{};
		std::vector<Tool> _tools;
		std::vector<Hit> _hits;
		std::vector<Target> _rows, _latest;
		std::vector<std::shared_ptr<Edit>> _edits;
		midi::MidiRouter::ArpPorts _ports;
		std::shared_ptr<Port> _input;
		std::optional<Target> _target;
		std::optional<unsigned> _replace;
		std::vector<std::string> _recording;
		midi::ArpLesson _lesson;
		enum class Source { None, Keyboard, Grid };
		Source _source = Source::None;
		std::bitset<12> _flash;
		std::string _feedback;
		std::chrono::steady_clock::time_point _feedbackUntil{};
		std::uint64_t _rig = 0, _id = 0;
		bool _blocked = false, _keyBound = false, _keyHeld = false, _list = false, _picker = false;
		unsigned _page = 0;
	};
}
