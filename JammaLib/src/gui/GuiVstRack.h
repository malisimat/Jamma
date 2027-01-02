#pragma once

#include "GuiButton.h"
#include "GuiToggle.h"
#include "GuiScrollPanel.h"
#include "GuiLabel.h"
#include "CableInteraction.h"
#include "../vst/VstRackSlot.h"
#include "../vst/RackMove.h"
#include "../midi/MidiChannelRoute.h"
#include <array>
#include <chrono>
#include <functional>
#include <utility>

namespace gui
{
	// Window-owned presentation and gestures only. Commands are applied by
	// VstRackControls after Scene membership/revision validation.
	class GuiVstRack : public base::GuiElement
	{
	public:
		using Routes = std::array<midi::MidiChannelRoute, 16>;
		struct Command
		{
			enum class Kind { Slot, Append, Recover, ClearInactiveRoutes, Diagnostic, Routes, Channels, Move, ToggleAudio, ToggleMidi, WriteTemplate, RetryCaptureRack, Freeze, CancelFreeze, Unfreeze, ToggleBypass };
			Kind Operation = Kind::Slot;
			std::string Identity;
			std::size_t Ordinal = 0u;
			std::uint64_t Revision = 0u;
			base::Action::Modifiers Modifiers = base::Action::MODIFIER_NONE;
			std::vector<int> AllowedMidiChannels;
			GuiVstRack::Routes ChannelRoutes{};
			vst::RackMove Move;
		};
		struct Slot
		{
			vst::VstRackSlot Value;
			bool EditorOpen = false;
			std::string PluginName;
			bool MidiKnown = false;
			bool Eligible = false;
			std::string Prefix;
			bool ProcessingDisabled = false;
		};
		struct TemplateChannel
		{
			std::string GroupId;
			std::uint64_t Revision = 0u;
			unsigned int Channel = 0u;
			bool operator==(const TemplateChannel&) const = default;
		};
		struct TemplateCable
		{
			TemplateChannel Assignment;
			utils::Position2d Socket;
			bool UseRedChannelText = false;
			bool operator==(const TemplateCable&) const = default;
		};
		struct Model
		{
			std::string OwnerName;
			std::string Heading;
			std::optional<Command::Kind> FreezeAction;
			float FreezeProgress = 0.f;
			std::string FreezeInfo;
			std::function<void(std::string)> ShowStatus;
			bool ShowStructureControls = true;
			bool ShowMidiChannels = true;
			std::string OwnerId;
			vst::RackMove::Scope OwnerScope = vst::RackMove::Scope::Station;
			std::vector<Slot> Slots;
			std::size_t TotalSlots = 0u;
			std::uint64_t Revision = 0u;
			bool Editable = false;
			bool Inactive = false;
			bool Suspended = false;
			// When present, Shift-clicking a slot toggles this whole rack.
			std::optional<bool> ProcessingEnabled;
			std::string Diagnostic;
			bool RetryCaptureRack = false;
			Routes ChannelRoutes{}; // Never populated from unbounded inactive imports.
		};

		GuiVstRack(std::shared_ptr<base::GuiElement> channels = {},
			const std::vector<std::shared_ptr<GuiToggle>>& toggles = {});
		~GuiVstRack();
		using base::GuiElement::OnAction;
		void Update(Model model, std::function<void(Command)> submit);
		void Layout(unsigned int width, int faderBottom,
			utils::Position2d expanderPosition, utils::Size2d expanderSize);
		void SetViewport(utils::Size2d viewport);
		void SetTemplateCable(std::optional<TemplateCable> cable, std::function<void(TemplateChannel)> submit = {});
		void SetFeedback(std::string message);
		const std::string& Feedback() const noexcept { return _feedback; }
		void SetRevealHeld(bool held) { _revealHeld = held; }
		void SetChannelsCollapsed(bool collapsed);
		void SetChannelsOpenedCallback(std::function<void()> callback) { _channelsOpened = std::move(callback); }
		void SetAllowedMidiChannels(const std::vector<int>& channels);
		bool ChannelsCollapsed() const noexcept { return _collapsed; }
		std::shared_ptr<base::GuiElement> ChannelsPanel() const { return _channels; }
		bool ChannelShownActive(unsigned int channel) const noexcept;
		std::size_t PageOffset() const noexcept { return _pageOffset; }
		std::shared_ptr<GuiButton> AppendButton() const;
		std::shared_ptr<GuiButton> FreezeButton() const;
		std::shared_ptr<GuiToggle> ChannelsExpander() const;
		std::shared_ptr<GuiButton> SlotButton(std::size_t index) const;
		std::shared_ptr<GuiButton> SlotControl(std::size_t index, Command::Kind operation) const;
		unsigned int BottomExtension() const noexcept;
		unsigned int BottomInset() const noexcept { return _bottomInset; }
		void SetBottomInset(unsigned int height);
		void SetStacked(bool stacked);
		bool HasSlotMove() const noexcept { return _slotMove.has_value(); }
		std::shared_ptr<GuiScrollPanel> SlotScroll() const { return _scroll; }
		bool HasCableDrag() const noexcept { return _drag.has_value(); }
		void CancelInteraction();
		bool IsInView(utils::Size2d viewport) const;
		bool IsPresented() const;
		void MovePointer(actions::TouchMoveAction action);
		void RefreshStreamLabels();
		static bool CanToggleStreams(const vst::IVstPlugin& plugin) noexcept;
		bool UpdateStreamHover(utils::Position2d point, bool enabled);
		bool StreamControlsVisible() const noexcept { return _streamRow.has_value(); }
		bool StreamPressActive() const noexcept { return bool(_streamPress); }
		void BuildInteractionGeometry(std::vector<CableInteraction::Endpoint>& endpoints,
			std::vector<CableInteraction::Cable>& cables) const;
		actions::ActionResult OnAction(actions::TouchAction action) override;
		actions::ActionResult OnAction(actions::TouchMoveAction action) override;
		actions::ActionResult OnAction(actions::KeyAction action) override;
		bool RouteHitTest(utils::Position2d point) override;
		std::shared_ptr<base::GuiElement> FindTopmostDescendant(utils::Position2d point) override;
		void ClearPointerState() override;
		void SetVisible(bool visible) override;
		void Draw(base::DrawContext& context) override;
	protected:
		void _InitResources(resources::ResourceLib& resources, bool force) override;
		void _ReleaseResources() override;
	private:
		template<class Control> class CommandButton;
		using Button = CommandButton<GuiButton>;
		using StreamIcon = CommandButton<GuiToggle>;
		class Socket;
		std::optional<unsigned int> _hoveredMidiSocket;
		std::optional<std::size_t> _hoveredSlot;
		std::optional<std::size_t> _streamRow;
		std::shared_ptr<GuiButton> _streamPress;
		class Expander;
		struct Row
		{
			std::string Id;
			std::size_t Ordinal = 0u;
			bool Missing = false;
			bool Eligible = false;
			std::array<std::shared_ptr<Button>, 4> Buttons;
			std::array<std::shared_ptr<GuiButton>, 3> StreamButtons;
			std::shared_ptr<base::GuiElement> Socket;
		};
		struct Link { unsigned int Channel; std::string Id; bool Template = false; };
		struct Drag
		{
			std::uint64_t Revision;
			bool MoveSource;
			std::optional<Link> Original;
			unsigned int Channel;
			std::string Id;
			utils::Position2d Pointer;
			std::optional<CableInteraction::Endpoint> Snap;
			bool Template = false;
		};
		struct SlotMove
		{
			vst::RackMove Move;
			std::optional<std::size_t> Target;
			std::shared_ptr<Button> SourceButton;
			utils::Position2d Start, Pointer, Offset;
			bool Dragging = false;
			int Index;
			actions::TouchAction::TouchType Touch;
		};
		struct ChannelPress
		{
			unsigned int Channel;
			utils::Position2d Position;
			int Index;
			actions::TouchAction::TouchType Touch;
		};
		static constexpr unsigned int _IconSize = 28u;
		static constexpr unsigned int _ControlGap = 2u;
		static constexpr unsigned int _PairWidth = 2u * _IconSize + _ControlGap;
		bool _CompactStrip() const noexcept { return _width < 180u; }
		static constexpr unsigned int _RowHeight = 36u;
		static constexpr unsigned int _RowPitch = 40u;
		bool _reserveControlStrip = false;
		std::optional<std::pair<int, int>> _stripAutoScroll;
		static constexpr unsigned int _PageSize = 32u;
		std::shared_ptr<Button> _MakeButton(std::string text, std::string texture,
			std::function<Command()> capture,
			graphics::FontOptions::FontSize fontSize = graphics::FontOptions::FONT_COMPACT, unsigned textPadding = 4u);
		void _RebuildRows();
		void _LayoutRows();
		void _LayoutChannelPanel();
		unsigned int _StripHeight() const noexcept;
		bool _OverSlotStrip(std::size_t index, utils::Position2d global) const;
		void _Geometry(std::vector<CableInteraction::Endpoint>& endpoints,
			std::vector<CableInteraction::Cable>& cables, std::vector<Link>& links) const;
		bool _BeginDrag(utils::Position2d point);
		bool _BeginSlotMove(const actions::TouchAction& action);
		void _UpdateSlotMove(utils::Position2d point);
		void _FinishSlotMove(const actions::TouchAction& action);
		void _DrawSlotMove(graphics::GlDrawContext& context);
		void _UpdateDrag(utils::Position2d point);
		void _FinishDrag();
		void _RemoveLink(Routes& routes, const Link& link) const;
		void _DrawCables(graphics::GlDrawContext& context);
		void _RefreshChannelToggles();
		actions::ActionResult _Captured();
		Model _model;
		std::function<void(Command)> _submit;
		std::optional<TemplateCable> _templateCable;
		std::function<void(TemplateChannel)> _submitTemplateChannel;
		std::function<void()> _channelsOpened;
		std::shared_ptr<base::GuiElement> _channels;
		std::vector<std::shared_ptr<GuiToggle>> _toggles;
		std::vector<std::shared_ptr<base::GuiElement>> _sourceSockets;
		std::shared_ptr<GuiScrollPanel> _scroll;
		std::shared_ptr<GuiPanel> _content;
		std::shared_ptr<Button> _freezeButton;
		graphics::Image _freezeFrame{graphics::ImageParams{{}, {}, "rack_freeze", false, false, false}};
		static constexpr int _FrameMargin = 5;
		int _FrameFooter() const noexcept { return _model.FreezeAction ? _FrameMargin + 3 : 0; }
		int _FrameBottom() const;
		void _DrawFreeze(graphics::GlDrawContext& context);
		unsigned int _FreezeHeight() const;
		std::shared_ptr<Button> _append, _recover, _clearRoutes, _diagnostic, _previous, _next;
		std::shared_ptr<Expander> _collapse;
		std::shared_ptr<GuiLabel> _midiLabel, _heading;
		std::array<bool, 16> _allowedChannels{};
		std::vector<Row> _rows;
		std::size_t _pageOffset = 0u;
		unsigned int _width = 64u;
		int _faderBottom = 40;
		unsigned int _bottomInset = 0u;
		utils::Size2d _viewport{1920u, 1080u};
		utils::Position2d _channelPanelHome{};
		std::optional<int> _rowsGlobalY;
		float _cableAlpha = 0.0f;
		bool _slowCableFade = false;
		std::chrono::steady_clock::time_point _lastCableFrame = std::chrono::steady_clock::now();
		std::chrono::steady_clock::time_point _cableEditRevealUntil{};
		bool _collapsed = true, _revealHeld = false, _hovered = false, _consumeRelease = false, _consumeEscape = false, _rowsBuilt = false;
		bool _presentationDirty = false;
		std::optional<Drag> _drag;
		std::optional<SlotMove> _slotMove;
		std::optional<ChannelPress> _channelPress;
		std::string _feedback;
		std::shared_ptr<int> _lifetime = std::make_shared<int>(0);
		std::vector<graphics::CableRenderer::Stroke> _cableStrokes;
		graphics::CableRenderer _cableRenderer;
	};
}
