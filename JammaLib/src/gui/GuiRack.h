#pragma once

#include <functional>
#include <array>
#include <span>
#include <variant>
#include "GuiButton.h"
#include "GuiSlider.h"
#include "GuiToggle.h"
#include "GuiRouter.h"
#include "GuiLabel.h"
#include "GuiStationLabel.h"
#include "ActionReceiver.h"
#include "../audio/StereoLinks.h"

namespace gui
{
	class GuiVstRack;
	class GuiRackParams :
		public base::GuiElementParams
	{
	public:
		enum RackState
		{
			RACK_MASTER = 0,
			RACK_CHANNELS = 1,
			RACK_ROUTER = 2
		};

	public:
		GuiRackParams() = default;

		GuiRackParams(base::GuiElementParams params,
			unsigned int numInputs,
			unsigned int numOutputs,
			std::weak_ptr<base::ActionReceiver> receiver) :
			GuiElementParams(params),
			NumInputChannels(numInputs),
			NumOutputChannels(numOutputs),
			Receiver(receiver)
		{}

	public:
		unsigned int NumInputChannels = 0u;
		unsigned int NumOutputChannels = 0u;
		double InitLevel = 1.0;
		RackState InitState = RACK_MASTER;
		std::weak_ptr<base::ActionReceiver> Receiver;
		std::vector<int> AllowedMidiChannels;
		std::function<void(const std::vector<int>&)> OnAllowedMidiChannelsChanged;
		bool EnableVstControl = false;
		bool EnableStationLabel = false;
		enum class Sends { None, Station, TakeAndLoops };
		Sends FxSends = Sends::None;
		bool EnableVstRack = false;
		// MIDI filters and cables belong to the rack currently presented at this depth.
		bool EnableVstRackMidiRouting = false;
		std::function<void(base::Action::Modifiers)> OnVstControl;
	};

	class GuiRack :
		public base::GuiElement
	{
	public:
		GuiRack(GuiRackParams params);
		std::string LinkFeedback(const base::GuiElement* target) const;
		struct StereoHooks
		{
			std::function<std::string(unsigned int)> LinkError;
			std::function<void(unsigned int)> ToggleLink;
			std::function<bool(const audio::StereoRows&)> CanRoute;
		};
		StereoHooks Stereo;
		void SetStereoLinks(const audio::StereoLinks& links, const std::vector<double>& levels);
		void RefreshStereoAvailability();

	public:
		static constexpr unsigned int RackStateNotificationIndex = ~0u;
		static constexpr unsigned int StereoLinkToggleBaseIndex = 0x80000000u;
		static constexpr unsigned int MidiGridOpenedNotificationIndex = ~0u - 2u;
		static constexpr unsigned int MidiChannelToggleBaseIndex = 100u;
		static std::shared_ptr<GuiToggle> MakeMidiChannelToggle(unsigned int channel);
		static constexpr unsigned int MidiDeselectAllIndex = 116u;
		static constexpr unsigned int MidiSelectAllIndex = 117u;
		static constexpr unsigned int MidiSelectionGap = 6u;
		static constexpr unsigned int MidiSelectionFooterHeight = GuiButtonParams::DefaultHeight + MidiSelectionGap;
		static std::shared_ptr<GuiButton> MakeMidiSelectionButton(bool selectAll);
		static void LayoutMidiSelectionButtons(const std::array<std::shared_ptr<GuiButton>, 2>& buttons,
			unsigned int gridWidth);
		static constexpr unsigned int VstControlActionIndex = ~0u - 1u;
		void Init() override;
		enum class VstControlState { Empty, Closed, Open, Failed, Loading };
		void SetVstControlState(VstControlState state, bool enabled = true);
		void SetVstControlCallback(std::function<void(base::Action::Modifiers)> callback);
		void SetVstControlText(const std::string& text);
		std::shared_ptr<GuiButton> GetVstControl() const;
		std::shared_ptr<GuiStationLabel> StationLabel() const { return _stationLabel; }
		std::shared_ptr<GuiVstRack> VstRack() const { return _vstRack; }

		virtual void SetSize(utils::Size2d size) override;
		unsigned int ConstrainHeight(unsigned int height) const noexcept;
		bool SetArpRowVisible(bool visible);
		static constexpr int ArpGap = 6;
		virtual void SetVisible(bool visible) override;
		void SetMasterControlsVisible(bool visible);
		bool MasterControlsVisible() const { return _masterPanel->IsVisible(); }
		bool IsInView(utils::Size2d viewport) const;

		virtual actions::ActionResult OnAction(actions::GuiAction action) override;

		// Borrowed intents are consumed synchronously while the source action lives.
		// The hierarchy owner applies mixer/topology consequences after decoding.
		struct PanelOpened { GuiRackParams::RackState State; };
		struct MidiGridOpened {};
		struct InputCountChange { unsigned int Count; };
		struct RouteChange
		{
			std::span<const std::pair<unsigned int, unsigned int>> Connections;
			std::vector<unsigned int> OutputsFor(unsigned int input) const;
		};
		struct LevelChange { unsigned int Index; double Value; };
		using ControlIntent = std::variant<std::monostate, PanelOpened, MidiGridOpened, InputCountChange, RouteChange, LevelChange>;
		static ControlIntent DecodeControlAction(const actions::GuiAction& action) noexcept;

		GuiRackParams::RackState GetRackState() const;
		void SetRackState(GuiRackParams::RackState state, bool bypassUpdates);
		unsigned int NumInputChannels() const;
		unsigned int NumOutputChannels() const;
		void SetNumInputChannels(unsigned int channels);
		void SetNumOutputChannels(unsigned int channels);
		void AddRoute(unsigned int inputChan, unsigned int outputChan);
		void ClearRoutes();
		const std::vector<std::pair<unsigned int, unsigned int>>& Routes() const { return _router->Routes(); }
		void SelectAllMidiChannels(bool select);
		void SetAllowedMidiChannels(const std::vector<int>& channels, bool bypassUpdates);
		void SetAllowedMidiChannelsCallback(std::function<void(const std::vector<int>&)> callback)
		{ _rackParams.OnAllowedMidiChannelsChanged = std::move(callback); }

		std::shared_ptr<gui::GuiSlider> GetMasterSlider() const;
		// Index zero follows this rack's master. Take channels follow their audio Loops.
		const auto& SendKnobs() const { return _sendKnobs; }
		int SendRowHeight() const
		{
			return !_sendKnobs.empty() && _channelPanel->IsVisible() ? static_cast<int>(_sendKnobs.front()->GetSize().Height) : 0;
		}
		std::shared_ptr<gui::GuiSlider> GetChannelSlider(unsigned int index) const;

	protected:
		static const utils::Size2d _SliderGap;
		static const unsigned int _ChannelTogglePaddingLeft;
		static const unsigned int _ChannelExpanderInset;
		static const unsigned int _RouterSpacingY;
		static const utils::Size2d _ChannelToggleSize;
		static const utils::Size2d _RouterToggleSize;
		static const unsigned int _RouterTogglePaddingBottom;
		static const utils::Size2d _DragGap;
		static constexpr unsigned int _MinimumScaleLayoutHeight = 55u;
		static constexpr unsigned int _DragHeight = 28u;
		static constexpr unsigned int _DragOverhang = 2u;

		virtual void _InitReceivers() override;

		virtual void _AddChannel(unsigned int channel, utils::Size2d size);
		virtual void _OnRackChange(unsigned int index, bool bypassUpdates);

		utils::Size2d _CalcSliderSize(utils::Size2d size);
		unsigned int _CalcChannelPannelWidth(utils::Size2d sliderSize);
		unsigned int _CalcRouterHeight(utils::Size2d size);
		base::GuiElementParams _GetPanelParams(GuiRackParams::RackState state, utils::Size2d);
		gui::GuiSliderParams _GetSliderParams(unsigned int index, utils::Size2d size);
		gui::GuiToggleParams _GetToggleParams(GuiRackParams::RackState state, utils::Size2d);
		gui::GuiRouterParams _GetRouterParams(utils::Size2d size);

	private:
		bool _receiversInitialized;
		bool _masterControlsVisible = true;
		GuiRackParams::RackState _rackState;
		std::shared_ptr<base::GuiElement> _masterPanel;
		std::shared_ptr<gui::GuiSlider> _masterSlider;
		std::array<std::shared_ptr<GuiButton>, 4> _vstControls;
		VstControlState _vstControlState = VstControlState::Empty;
		std::string _vstControlText = "VST";
		std::shared_ptr<gui::GuiToggle> _channelToggle;
		std::shared_ptr<base::GuiElement> _channelPanel;
		std::vector<std::shared_ptr<gui::GuiSlider>> _channelSliders;
		std::vector<std::shared_ptr<GuiSlider>> _sendKnobs;
		void _LayoutSends();
		std::vector<std::shared_ptr<gui::GuiToggle>> _stereoToggles;
		audio::StereoLinks _stereoLinks;
		std::shared_ptr<gui::GuiToggle> _routerToggle;
		std::shared_ptr<base::GuiElement> _routerPanel;
		std::shared_ptr<gui::GuiRouter> _router;
		std::shared_ptr<base::GuiElement> _midiChannelPanel;
		std::vector<std::shared_ptr<gui::GuiToggle>> _midiChannelToggles;
		std::array<std::shared_ptr<GuiButton>, 2> _midiSelectionButtons;
		GuiRackParams _rackParams;
		utils::Size2d _requestedSize{};
		unsigned int _arpSpace = 0;
		std::shared_ptr<GuiStationLabel> _stationLabel;
		std::shared_ptr<GuiLabel> _noAudio;
		std::shared_ptr<GuiVstRack> _vstRack;
	};
}
