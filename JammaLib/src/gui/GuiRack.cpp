#include "GuiToggle.h"
#include "GuiRack.h"
#include "GuiVu.h"
#include "../midi/MidiChannelList.h"
#include "GuiVstRack.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
using namespace graphics;

using namespace base;
using namespace gui;
using namespace actions;
using namespace resources;
using namespace utils;

namespace gui
{
	class GuiStationMidiToggle : public GuiToggle
	{
	public:
		explicit GuiStationMidiToggle(GuiToggleParams params) : GuiToggle(params) {}
		void Draw(base::DrawContext& context) override
		{
			const auto tint = _guiParams.TintColor;
			if (GetToggleState() == GuiToggleParams::TOGGLE_OFF && GetState() != STATE_DOWN)
				_guiParams.TintColor = glm::vec3(0.45f);
			GuiToggle::Draw(context); _guiParams.TintColor = tint;
		}
	};

	class GuiStereoLinkToggle : public GuiToggle
	{
	public:
		explicit GuiStereoLinkToggle(GuiToggleParams params) : GuiToggle(std::move(params)) {}
		void SetLinkAllowed(bool allowed) { _linkAllowed = allowed; }
		void Draw(base::DrawContext& context) override
		{
			const auto tint = _guiParams.TintColor;
			if (!_linkAllowed) _guiParams.TintColor = glm::vec3(0.45f);
			GuiToggle::Draw(context);
			_guiParams.TintColor = tint;
		}
	private:
		bool _linkAllowed = true;
	};
}

const utils::Size2d GuiRack::_SliderGap = { 8, 4 };
const unsigned int GuiRack::_ChannelTogglePaddingLeft = 18;
const unsigned int GuiRack::_ChannelExpanderInset = 8;
const unsigned int GuiRack::_RouterSpacingY = 64;
const utils::Size2d GuiRack::_ChannelToggleSize = { 32, 64 };
const utils::Size2d GuiRack::_RouterToggleSize = { 64, 32 };
const unsigned int GuiRack::_RouterTogglePaddingBottom = 8;
const utils::Size2d GuiRack::_DragGap = { 4, 4 };

std::shared_ptr<GuiToggle> GuiRack::MakeMidiChannelToggle(unsigned int channel)
{
	auto params = GuiToggleParams::PanelSecondary();
	params.ToggleIndex = MidiChannelToggleBaseIndex + channel;
	params.Size = params.MinSize = {32u, 32u};
	params.Text = std::to_string(channel + 1u);
	params.Rot90 = false;
	params.TextFontSize = graphics::FontOptions::FONT_SMALL;
	params.TextPadding = 2u;
	return std::make_shared<GuiStationMidiToggle>(params);
}

std::shared_ptr<GuiButton> GuiRack::MakeMidiSelectionButton(bool selectAll)
{
	auto params = GuiButtonParams::PanelButton();
	params.Index = selectAll ? MidiSelectAllIndex : MidiDeselectAllIndex;
	params.Text = selectAll ? "All" : "None";
	params.TextFontSize = graphics::FontOptions::FONT_SMALL;
	params.TextPadding = 2u;
	params.DispatchCommand = true;
	return std::make_shared<GuiButton>(params);
}

void GuiRack::LayoutMidiSelectionButtons(const std::array<std::shared_ptr<GuiButton>, 2>& buttons,
	unsigned int gridWidth)
{
	const auto width = (gridWidth - MidiSelectionGap) / 2u;
	for (auto i = 0u; i < buttons.size(); ++i)
	{
		buttons[i]->SetPosition({static_cast<int>(i * (width + MidiSelectionGap)),
			-static_cast<int>(MidiSelectionFooterHeight)});
		buttons[i]->SetSize({width, GuiButtonParams::DefaultHeight});
	}
}

GuiRack::GuiRack(GuiRackParams params) :
	GuiElement(params),
	_receiversInitialized(false),
	_rackState(params.InitState),
	_masterPanel(nullptr),
	_masterSlider(nullptr),
	_channelToggle(nullptr),
	_channelPanel(nullptr),
	_routerToggle(nullptr),
	_routerPanel(nullptr),
	_router(nullptr),
	_midiChannelPanel(nullptr),
	_midiChannelToggles(),
	_rackParams(params)
{
	const auto vstSpace = params.EnableVstControl ? GuiButtonParams::DefaultHeight + _SliderGap.Height : 0u;
	params.Size.Height = std::max(params.Size.Height, _MinimumScaleLayoutHeight + vstSpace);
	const auto minFaderWidth = params.EnableVstControl ? 64u : 40u;
	params.Size.Width = std::max(params.Size.Width, minFaderWidth + _ChannelToggleSize.Width + _ChannelTogglePaddingLeft + 2u * _SliderGap.Width);
	_rackParams.Size = params.Size;
	_masterPanel = std::make_shared<base::GuiElement>(_GetPanelParams(GuiRackParams::RACK_MASTER, params.Size));
	_masterSlider = std::make_shared<gui::GuiSlider>(_GetSliderParams(0, params.Size));
	_channelToggle = std::make_shared<gui::GuiToggle>(_GetToggleParams(GuiRackParams::RACK_CHANNELS, params.Size));
	_channelPanel = std::make_shared<base::GuiElement>(_GetPanelParams(GuiRackParams::RACK_CHANNELS, params.Size));
	_routerToggle = std::make_shared<gui::GuiToggle>(_GetToggleParams(GuiRackParams::RACK_ROUTER, params.Size));
	_routerPanel = std::make_shared<base::GuiElement>(_GetPanelParams(GuiRackParams::RACK_ROUTER, params.Size));
	_midiChannelPanel = std::make_shared<base::GuiElement>(base::GuiElementParams());
	_router = std::make_shared<gui::GuiRouter>(_GetRouterParams(params.Size),
		params.NumInputChannels,
		params.NumOutputChannels);
	_router->SetRouteEditHandler([this](const auto& routes, bool clear, unsigned int input,
		unsigned int output, bool inputSocket) -> std::optional<std::vector<std::pair<unsigned int, unsigned int>>>
	{
		audio::StereoRows rows(_router->NumInputs());
		for (const auto& [routeInput, routeOutput] : routes)
		{
			if (routeInput >= rows.size() || routeOutput >= _router->NumOutputs()) return {};
			rows[routeInput].push_back(routeOutput);
		}
		if (clear)
			audio::StereoLayout::Clear(rows, _stereoLinks, inputSocket, inputSocket ? input : output);
		else if (!audio::StereoLayout::Toggle(rows, _stereoLinks, input, output, _router->NumOutputs()))
			return {};
		if (Stereo.CanRoute && !Stereo.CanRoute(rows)) return {};
		std::vector<std::pair<unsigned int, unsigned int>> candidate;
		for (auto routeInput = 0u; routeInput < rows.size(); ++routeInput)
			for (const auto routeOutput : rows[routeInput]) candidate.emplace_back(routeInput, static_cast<unsigned int>(routeOutput));
		return candidate;
	});

	for (auto channel = 0u; params.EnableVstRackMidiRouting && channel < 16u; ++channel)
	{
		auto toggle = MakeMidiChannelToggle(channel);
		_midiChannelToggles.push_back(toggle);
		_midiChannelPanel->AddChild(toggle);
	}

	for (auto i = 0u; params.EnableVstRackMidiRouting && i < _midiSelectionButtons.size(); ++i)
	{
		_midiSelectionButtons[i] = MakeMidiSelectionButton(i != 0u);
		_midiChannelPanel->AddChild(_midiSelectionButtons[i]);
	}

	_children.push_back(_masterPanel);
	_masterPanel->AddChild(_masterSlider);
	if (params.EnableStationLabel)
	{
		_stationLabel = std::make_shared<GuiStationLabel>();
		_masterPanel->AddChild(_stationLabel);
		_stationLabel->SetVisible(true);
	}
	if (params.EnableVstControl && !params.EnableVstRack)
	{
		const std::array<std::string, 4> names = { "vst_empty", "vst_closed", "vst_open", "vst_failed" };
		for (size_t i = 0; i < _vstControls.size(); ++i)
		{
			GuiButtonParams button;
			button.Index = VstControlActionIndex;
			button.Text = "VST";
			button.TextFontSize = graphics::FontOptions::FONT_SMALL;
			button.TextPadding = 2;
			button.DispatchCommand = true;
			button.CapturePressModifiers = true;
			button.Texture = names[i];
			button.OverTexture = names[i] + "_over";
			button.DownTexture = names[i] + "_down";
			button.Size = { 40u, GuiButtonParams::DefaultHeight };
			button.MinSize = button.Size;
			_vstControls[i] = std::make_shared<GuiButton>(button);
			_masterPanel->AddChild(_vstControls[i]);
		}
		SetVstControlState(VstControlState::Empty);
	}
	_masterPanel->AddChild(_channelToggle);
	_masterPanel->AddChild(_channelPanel);
	if (params.EnableVstRack)
	{
		_vstRack = params.EnableVstRackMidiRouting ? std::make_shared<GuiVstRack>(_midiChannelPanel, _midiChannelToggles) : std::make_shared<GuiVstRack>();
		_masterPanel->AddChild(_vstRack);
	}
	if (params.EnableVstRack && !params.EnableStationLabel)
	{
		auto label = GuiLabelParams::PanelHeader("No audio channels", 160);
		label.CenterHorizontally = true;
		label.UseDarkFlatBackground(.65f);
		_noAudio = std::make_shared<GuiLabel>(label);
		_channelPanel->AddChild(_noAudio);
	}
	_channelPanel->AddChild(_routerToggle);
	_channelPanel->AddChild(_routerPanel);
	_routerPanel->AddChild(_router);

	SetNumInputChannels(params.NumInputChannels);
	SetNumOutputChannels(params.NumOutputChannels);
	SetAllowedMidiChannels(params.AllowedMidiChannels, true);

	_OnRackChange((unsigned int)params.InitState, true);
	SetSize(params.Size);
}


bool GuiRack::SetArpRowVisible(bool visible)
{
	const auto space = visible ? GuiButtonParams::DefaultHeight + ArpGap : 0u;
	if (_arpSpace == space) return false;
	_arpSpace = space;
	SetSize(_requestedSize);
	return true;
}

unsigned int GuiRack::ConstrainHeight(unsigned int height) const noexcept
{
	const auto vstSpace = _rackParams.EnableVstControl ? GuiButtonParams::DefaultHeight + _SliderGap.Height : 0u;
	const auto stereoSpace = _stereoLinks.empty() ? 0u : GuiStyle::StereoLinkSize.Height + 2u + GuiSlider::BalanceHeight;
	return std::max(height, _MinimumScaleLayoutHeight + std::max(vstSpace + _arpSpace, stereoSpace));
}

void GuiRack::SetSize(utils::Size2d size)
{
	// The silence, unity and maximum anchors need distinct pixel rows even on
	// compact layouts. This leaves at least three pixels of handle travel.
	_requestedSize = size;
	size.Height = ConstrainHeight(size.Height);
	// Leave room for the small Loop target hint as well as the VST glyphs.
	const auto minFaderWidth = _rackParams.EnableVstControl ? 64u : 40u;
	size.Width = std::max(size.Width, minFaderWidth + _ChannelToggleSize.Width + _ChannelTogglePaddingLeft + 2u * _SliderGap.Width);
	_rackParams.Size = size;

	auto masterPanelParams = _GetPanelParams(GuiRackParams::RACK_MASTER, size);
	_masterPanel->SetPosition(masterPanelParams.Position);
	_masterPanel->SetSize(masterPanelParams.Size);

	auto masterSliderParams = _GetSliderParams(0, size);
	_masterSlider->SetPosition(masterSliderParams.Position);
	_masterSlider->SetSize(masterSliderParams.Size);
	_masterSlider->SetDragParams(masterSliderParams.DragControlOffset, masterSliderParams.DragControlSize, masterSliderParams.DragGap);

	for (auto& button : _vstControls)
		if (button)
		{
			button->SetPosition({ static_cast<int>(_SliderGap.Width), static_cast<int>(_SliderGap.Height) });
			button->SetSize({ masterSliderParams.Size.Width, GuiButtonParams::DefaultHeight });
		}

	auto channelToggleParams = _GetToggleParams(GuiRackParams::RACK_CHANNELS, size);
	_channelToggle->SetPosition(channelToggleParams.Position);
	_channelToggle->SetSize(channelToggleParams.Size);

	auto channelPanelParams = _GetPanelParams(GuiRackParams::RACK_CHANNELS, size);
	_channelPanel->SetPosition(channelPanelParams.Position);
	_channelPanel->SetSize(channelPanelParams.Size);
	if (_noAudio)
	{
		const bool empty = !_rackParams.NumInputChannels;
		_noAudio->SetVisible(empty);
		_noAudio->SetPosition({0, static_cast<int>(_SliderGap.Height)});
		_noAudio->SetSize({160u, static_cast<unsigned>(channelToggleParams.Position.Y)
			+ channelToggleParams.Size.Height - _SliderGap.Height});
	}

	_routerToggle->SetVisible(_rackParams.NumInputChannels != 0u);
	auto routerToggleParams = _GetToggleParams(GuiRackParams::RACK_ROUTER, size);
	_routerToggle->SetPosition(routerToggleParams.Position);
	_routerToggle->SetSize(routerToggleParams.Size);

	auto routerPanelParams = _GetPanelParams(GuiRackParams::RACK_ROUTER, size);
	_routerPanel->SetPosition(routerPanelParams.Position);
	_routerPanel->SetSize(routerPanelParams.Size);

	auto routerParams = _GetRouterParams(size);
	_router->SetPosition(routerParams.Position);
	_router->SetSize(routerParams.Size);

	if (_vstRack)
	{
		_vstRack->SetPosition({masterSliderParams.Position.X, 0});
		// Share one clearance around the fader, so resizing keeps both expanders mirrored.
		const int rightGap = channelToggleParams.Position.X -
			(masterSliderParams.Position.X + static_cast<int>(masterSliderParams.Size.Width));
		// Keep the VST header below the recorded ARP row.
		_vstRack->Layout(masterSliderParams.Size.Width, masterSliderParams.Position.Y - static_cast<int>(_arpSpace),
			{-rightGap - static_cast<int>(channelToggleParams.Size.Width), channelToggleParams.Position.Y},
			channelToggleParams.Size);
	}

	if (_rackParams.EnableVstRackMidiRouting)
		LayoutMidiSelectionButtons(_midiSelectionButtons, _midiChannelPanel->GetSize().Width);

	for (auto i = 0u; i < _channelSliders.size(); ++i)
	{
		auto chanSliderParams = _GetSliderParams(i + 1, size);
		auto& position = chanSliderParams.Position;
		auto& extent = chanSliderParams.Size;
		std::optional<GuiSlider::StereoMeter> meter;
		if (const auto* pair = audio::StereoLayout::Member(_stereoLinks, i))
		{
			// Keep the original socket pitch. Both controls share the gap centre,
			// but each mixer still draws its own meter alongside the fader.
			const auto pitch = extent.Width + _SliderGap.Width;
			const auto centre = pair->Left * pitch + extent.Width + _SliderGap.Width / 2u;
			const auto bottom = GuiStyle::StereoLinkSize.Height + 2u;
			const auto faderHeight = extent.Height - bottom - GuiSlider::BalanceHeight;
			const auto halfWidth = static_cast<int>(extent.Width / 2u);
			if (i == pair->Left)
			{
				position.X = static_cast<int>(centre) - halfWidth;
				position.Y += bottom + GuiSlider::BalanceHeight;
				extent.Height = faderHeight;
				meter = GuiSlider::StereoMeter{{-GuiVu::VuWidth - 6, 0}, faderHeight};
			}
			else
			{
				extent = {std::min(2u * pitch - GuiStyle::StereoLinkSize.Width, 112u), GuiSlider::BalanceHeight};
				position.X = static_cast<int>(centre - extent.Width / 2u);
				position.Y += bottom;
				meter = GuiSlider::StereoMeter{{static_cast<int>(extent.Width / 2u) + halfWidth + 6,
					static_cast<int>(GuiSlider::BalanceHeight)}, faderHeight};
			}
		}
		_channelSliders[i]->SetStereoMeter(meter);
		_channelSliders[i]->SetPosition(chanSliderParams.Position);
		_channelSliders[i]->SetSize(chanSliderParams.Size);
		_channelSliders[i]->SetDragParams(chanSliderParams.DragControlOffset, chanSliderParams.DragControlSize, chanSliderParams.DragGap);
	}
	const auto stereoSliderSize = _CalcSliderSize(size);
	for (auto left = 0u; left < _stereoToggles.size(); ++left)
	{
		const auto x = (static_cast<int>(left) * static_cast<int>(stereoSliderSize.Width + _SliderGap.Width)) +
			static_cast<int>(stereoSliderSize.Width) + (static_cast<int>(_SliderGap.Width) - static_cast<int>(GuiStyle::StereoLinkSize.Width)) / 2;
		_stereoToggles[left]->SetPosition({x, static_cast<int>(_SliderGap.Height)});
		_stereoToggles[left]->SetSize(GuiStyle::StereoLinkSize);
	}

	GuiElement::SetSize(size);
	_LayoutSends();
}

void GuiRack::_LayoutSends()
{
	const auto master = _masterSlider->Position();
	const int top = master.Y + static_cast<int>(_masterSlider->GetSize().Height) + 4;
	if (_stationLabel)
	{
		const int extra = !_sendKnobs.empty() && _channelPanel->IsVisible() ? 40 : 0;
		_stationLabel->Layout({master.X, top + extra + 2}, _masterSlider->GetSize().Width);
	}
	// Keep the original channel pitch even for independently sendable linked Loops.
	const int width = static_cast<int>(_masterSlider->GetSize().Width);
	for (unsigned i = 0; i < _sendKnobs.size(); ++i)
	{
		const int left = i ? static_cast<int>(i - 1) * (width + static_cast<int>(_SliderGap.Width))
			: master.X - _channelPanel->Position().X;
		_sendKnobs[i]->SetPosition({left + (width - static_cast<int>(GuiSlider::BalanceDiameter)) / 2, top});
	}
}

ActionResult GuiRack::OnAction(GuiAction action)
{
	auto res = GuiElement::OnAction(action);

	if (!_isEnabled || !_isVisible)
		return res;
	if (action.ElementType == GuiAction::ACTIONELEMENT_TOGGLE &&
		action.Index >= StereoLinkToggleBaseIndex && action.Index - StereoLinkToggleBaseIndex < _stereoToggles.size())
	{
		const auto left = action.Index - StereoLinkToggleBaseIndex;
		const auto linked = std::any_of(_stereoLinks.begin(), _stereoLinks.end(), [left](const auto& link) { return link.Left == left; });
		if (!linked && Stereo.LinkError && !Stereo.LinkError(left).empty())
		{
			_stereoToggles[left]->SetToggleState(GuiToggleParams::TOGGLE_OFF, true);
			return ActionResult::NoAction();
		}
		if (Stereo.ToggleLink) Stereo.ToggleLink(left);
		return ActionResult::NoAction();
	}

	bool toggleOn;
	if (action.ElementType == GuiAction::ACTIONELEMENT_BUTTON &&
		(action.Index == MidiDeselectAllIndex || action.Index == MidiSelectAllIndex))
	{
		SelectAllMidiChannels(action.Index == MidiSelectAllIndex);
		return ActionResult::NoAction();
	}
	bool routerVisible = _routerPanel->IsVisible();
	GuiRackParams::RackState newRackState;
	if (action.ElementType == GuiAction::ACTIONELEMENT_BUTTON && action.Index == VstControlActionIndex)
	{
		auto control = GetVstControl();
		if (!control || !control->IsEnabled()) return ActionResult::NoAction();
		if (_rackParams.OnVstControl) _rackParams.OnVstControl(action.InputModifiers);
		else if (_receiver)
		{
			action.ElementType = GuiAction::ACTIONELEMENT_RACK;
			_receiver->OnAction(action);
		}
		return ActionResult::NoAction();
	}

	if (_receiver)
	{
		switch (action.ElementType)
		{
		case GuiAction::ACTIONELEMENT_TOGGLE:
			if (action.Index >= MidiChannelToggleBaseIndex &&
				action.Index < (MidiChannelToggleBaseIndex + 16u))
			{
				const auto channel = static_cast<int>(action.Index - MidiChannelToggleBaseIndex + 1u);
				auto it = std::find(_rackParams.AllowedMidiChannels.begin(),
					_rackParams.AllowedMidiChannels.end(),
					channel);
				bool membershipChanged = false;
				if (it == _rackParams.AllowedMidiChannels.end())
				{
					_rackParams.AllowedMidiChannels.push_back(channel);
					std::sort(_rackParams.AllowedMidiChannels.begin(), _rackParams.AllowedMidiChannels.end());
					membershipChanged = true;
				}
				else if (it != _rackParams.AllowedMidiChannels.end())
				{ _rackParams.AllowedMidiChannels.erase(it); membershipChanged = true; }

				if (membershipChanged && _rackParams.OnAllowedMidiChannelsChanged)
					_rackParams.OnAllowedMidiChannelsChanged(_rackParams.AllowedMidiChannels);
				if (_vstRack) _vstRack->SetAllowedMidiChannels(_rackParams.AllowedMidiChannels);

				break;
			}

			toggleOn = false;
			if (auto i = std::get_if<GuiAction::GuiInt>(&action.Data))
				toggleOn = (1 == i->Value);

			newRackState = action.Index <= GuiRackParams::RACK_ROUTER ?
				(GuiRackParams::RackState)action.Index :
				GuiRackParams::RACK_MASTER;

			{
				GuiRackParams::RackState computedState = _rackState;
				if (newRackState == GuiRackParams::RACK_ROUTER)
					computedState = toggleOn ? GuiRackParams::RACK_ROUTER : GuiRackParams::RACK_CHANNELS;
				else if (newRackState == GuiRackParams::RACK_CHANNELS)
					computedState = (routerVisible && toggleOn) ? GuiRackParams::RACK_ROUTER :
						(toggleOn ? GuiRackParams::RACK_CHANNELS : GuiRackParams::RACK_MASTER);

				// Pre-notify receiver before state change so it can collapse
				// other takes appropriately based on the new state.
				const bool opensRouter = computedState == GuiRackParams::RACK_ROUTER &&
					_rackState != GuiRackParams::RACK_ROUTER;
				const bool opensChannels = computedState == GuiRackParams::RACK_CHANNELS &&
					_rackState == GuiRackParams::RACK_MASTER;
				if (_receiver && (opensRouter || opensChannels))
				{
					GuiAction preNotify;
					preNotify.ElementType = GuiAction::ACTIONELEMENT_RACK;
					preNotify.Index = RackStateNotificationIndex;
					preNotify.Data = GuiAction::GuiInt{static_cast<int>(computedState)};
					_receiver->OnAction(preNotify);
				}

				_rackState = computedState;
			}
			_OnRackChange(action.Index, true);
			break;
		case GuiAction::ACTIONELEMENT_SLIDER:
			action.ElementType = GuiAction::ACTIONELEMENT_RACK;
			if (_receiver)
				_receiver->OnAction(action);

			break;
		case GuiAction::ACTIONELEMENT_ROUTER:
			action.ElementType = GuiAction::ACTIONELEMENT_RACK;
			if (_receiver)
				_receiver->OnAction(action);

			break;
		}
	}

	return ActionResult::NoAction();
}

GuiRackParams::RackState GuiRack::GetRackState() const
{
	return _rackState;
}

void GuiRack::SetRackState(GuiRackParams::RackState state, bool bypassUpdates)
{
	_rackState = state;

	_OnRackChange(0, bypassUpdates);
}

void GuiRack::SetVisible(bool visible)
{
	if (!visible)
	{
		if (_vstRack) { _vstRack->ClearPointerState(); _vstRack->SetRevealHeld(false); }
		if (_stationLabel) _stationLabel->Cancel();
		SetRackState(GuiRackParams::RACK_MASTER, true);
	}
	GuiElement::SetVisible(visible);
}

void GuiRack::SetMasterControlsVisible(bool visible)
{
	if (!visible && _vstRack) { _vstRack->ClearPointerState(); _vstRack->SetRevealHeld(false); }
	if (!visible && _stationLabel) _stationLabel->Cancel();
	_masterControlsVisible = visible;
	// Suppression must not overwrite selection-depth visibility or collapse
	// the rack being edited.
	_masterPanel->SetVisible(visible || _rackState != GuiRackParams::RACK_MASTER);
}

bool GuiRack::IsInView(utils::Size2d viewport) const
{
	if (!IsVisible())
		return false;
	for (auto ancestor = Parent(); ancestor; ancestor = ancestor->Parent())
		if (!ancestor->IsVisible()) return false;
	if (_vstRack && _vstRack->IsInView(viewport)) return true;

	// Expanded panels may extend into view after their owner has left it.
	// Only the persistent master rectangle determines whether the rack is in view.
	const auto position = GlobalPosition();
	const auto size = GetSize();
	return position.X < static_cast<int>(viewport.Width) &&
		position.Y < static_cast<int>(viewport.Height) &&
		static_cast<std::int64_t>(position.X) + size.Width > 0 &&
		static_cast<std::int64_t>(position.Y) + size.Height > 0;
}

void GuiRack::_InitReceivers()
{
	_receiversInitialized = true;
	if (_vstRack) _vstRack->SetChannelsOpenedCallback([weak = std::weak_ptr<GuiRack>(
		std::static_pointer_cast<GuiRack>(ActionReceiver::shared_from_this()))] {
		if (const auto rack = weak.lock(); rack && rack->_receiver)
		{
			GuiAction action;
			action.ElementType = GuiAction::ACTIONELEMENT_RACK;
			action.Index = MidiGridOpenedNotificationIndex;
			action.Data = GuiAction::GuiInt{0};
			rack->_receiver->OnAction(action);
		}
	});

	_masterSlider->SetReceiver(ActionReceiver::shared_from_this());
	for (auto& button : _vstControls)
		if (button) button->SetReceiver(ActionReceiver::shared_from_this());
	_masterSlider->SetValue(_masterSlider->Value(), true);

	_channelToggle->SetReceiver(ActionReceiver::shared_from_this());

	for (auto& slider : _channelSliders)
	{
		slider->SetReceiver(ActionReceiver::shared_from_this());
	}
	for (auto& toggle : _stereoToggles)
		toggle->SetReceiver(ActionReceiver::shared_from_this());

	_routerToggle->SetReceiver(ActionReceiver::shared_from_this());
	_router->SetReceiver(ActionReceiver::shared_from_this());
	for (auto& toggle : _midiChannelToggles)
		toggle->SetReceiver(ActionReceiver::shared_from_this());
	for (auto& button : _midiSelectionButtons)
		if (button) button->SetReceiver(ActionReceiver::shared_from_this());
}

void GuiRack::_AddChannel(unsigned int index, utils::Size2d size)
{
	auto slider = std::make_shared<gui::GuiSlider>(_GetSliderParams(index, size));
	_channelSliders.push_back(slider);
	_channelPanel->AddChild(slider);

	if (_receiversInitialized)
		slider->SetReceiver(ActionReceiver::shared_from_this());
}

void GuiRack::_OnRackChange(unsigned int index, bool bypassUpdates)
{
	switch (_rackState)
	{
	case GuiRackParams::RACK_MASTER:
		_masterPanel->SetVisible(true);
		_channelToggle->SetToggleState(GuiToggleParams::TOGGLE_OFF, 1 == index ? true : bypassUpdates);
		_channelPanel->SetVisible(false);
		_routerPanel->SetVisible(false);
		break;
	case GuiRackParams::RACK_CHANNELS:
		_masterPanel->SetVisible(true);
		_channelToggle->SetToggleState(GuiToggleParams::TOGGLE_ON, 1 == index ? true : bypassUpdates);
		_channelPanel->SetVisible(true);
		_routerToggle->SetToggleState(GuiToggleParams::TOGGLE_OFF, 2 == index ? true : bypassUpdates);
		_routerPanel->SetVisible(false);
		break;
	case GuiRackParams::RACK_ROUTER:
		_masterPanel->SetVisible(true);
		_channelToggle->SetToggleState(GuiToggleParams::TOGGLE_ON, 1 == index ? true : bypassUpdates);
		_channelPanel->SetVisible(true);
		_routerToggle->SetToggleState(GuiToggleParams::TOGGLE_ON, 2 == index ? true : bypassUpdates);
		_routerPanel->SetVisible(true);
		break;
	}

	_LayoutSends();
	SetMasterControlsVisible(_masterControlsVisible);
}

utils::Size2d GuiRack::_CalcSliderSize(utils::Size2d size)
{
	return {
		size.Width - _ChannelToggleSize.Width - _ChannelTogglePaddingLeft - (2u * _SliderGap.Width),
		size.Height - (2 * _SliderGap.Height)
	};
}

base::GuiElementParams GuiRack::_GetPanelParams(GuiRackParams::RackState state, utils::Size2d size)
{
	GuiElementParams params;

	auto sliderSize = _CalcSliderSize(size);

	switch (state)
	{
	case GuiRackParams::RACK_ROUTER:
		params.Size = { _CalcChannelPannelWidth(sliderSize),
			_CalcRouterHeight(size)};
		params.Position = { 0, -(int)(params.Size.Height + _RouterToggleSize.Height + _RouterTogglePaddingBottom) };
		break;
	case GuiRackParams::RACK_CHANNELS:
		params.Size = { _CalcChannelPannelWidth(sliderSize),
			size.Height };
		params.Position = { static_cast<int>(size.Width - _ChannelExpanderInset), 0 };
		break;
	default:
		params.Size = { size.Width, size.Height };
		params.Position = { 0, 0 };
		break;
	}

	return params;
}

unsigned int GuiRack::_CalcChannelPannelWidth(utils::Size2d sliderSize)
{
	if (_noAudio && !_rackParams.NumInputChannels) return 160u;
	return _rackParams.NumInputChannels * (sliderSize.Width + _SliderGap.Width);
}

unsigned int GuiRack::_CalcRouterHeight(utils::Size2d size)
{
	auto sliderSize = _CalcSliderSize(size);
	return sliderSize.Width + _RouterSpacingY;
}

gui::GuiSliderParams GuiRack::_GetSliderParams(unsigned int index, utils::Size2d size)
{
	auto sliderSize = _CalcSliderSize(size);

	GuiSliderParams sliderParams;
	sliderParams.Index = index;
	sliderParams.Min = 0.0;
	sliderParams.Max = std::pow(10.0, GuiSliderParams::RackMaxDecibels / 20.0);
	sliderParams.Scale = GuiSliderParams::SliderScale::Decibels;
	sliderParams.MinDecibels = GuiSliderParams::RackMinDecibels;
	sliderParams.ScaleMarksEnabled = true;
	sliderParams.DefaultValue = 1.0;
	sliderParams.InitValue = _rackParams.InitLevel;
	sliderParams.Orientation = GuiSliderParams::SLIDER_VERTICAL;

	sliderParams.Size = sliderSize;
	sliderParams.MinSize = { std::max(40u,sliderParams.Size.Width), std::max(47u, sliderParams.Size.Height) };

	if (0 == index)
	{
		sliderParams.Position = { (int)_SliderGap.Width, (int)_SliderGap.Height };
		if (_rackParams.EnableVstControl)
		{
			const auto reserved = GuiButtonParams::DefaultHeight + _SliderGap.Height + _arpSpace;
			sliderSize.Height -= reserved;
			sliderParams.Size.Height = sliderSize.Height;
			sliderParams.MinSize.Height = std::max(47u, sliderSize.Height);
			sliderParams.Position.Y += static_cast<int>(reserved);
		}
	}
	else
	{
		sliderParams.Position = {
			((int)_SliderGap.Width + (int)sliderSize.Width) * (int)(index-1),
			(int)_SliderGap.Height
		};
	}

	// Small overhangs leave clearance within the eight-pixel channel gap.
	utils::Size2d dragSize = {
		sliderSize.Width + (2u * _DragOverhang),
		std::min(_DragHeight, sliderSize.Height)
	};
	sliderParams.DragControlOffset = { -static_cast<int>(_DragOverhang), (int)_DragGap.Height };
	sliderParams.DragControlSize = dragSize;
	sliderParams.DragGap = _DragGap;
	sliderParams.ApplyFaderTextures();

	return sliderParams;
}

gui::GuiToggleParams GuiRack::_GetToggleParams(GuiRackParams::RackState state, utils::Size2d size)
{
	GuiToggleParams toggleParams;

	auto sliderSize = _CalcSliderSize(size);

	switch (state)
	{
	case GuiRackParams::RACK_CHANNELS:
		toggleParams = GuiToggleParams::RackExpander(false);
		toggleParams.ToggleIndex = 1;
		toggleParams.Position = {
			static_cast<int>(size.Width - _ChannelToggleSize.Width - _ChannelExpanderInset),
			((int)size.Height - (int)_ChannelToggleSize.Height) / 2 };
		toggleParams.Size = _ChannelToggleSize;
		toggleParams.Rot90 = true;
		break;
	case GuiRackParams::RACK_ROUTER:
		toggleParams.ToggleIndex = 2;
		toggleParams.Position = {
			// The toggle is a channel-panel child. The last pitch has no trailing fader gap.
			(static_cast<int>(_CalcChannelPannelWidth(sliderSize)) -
				static_cast<int>(_rackParams.NumInputChannels ? _SliderGap.Width : 0u) -
				static_cast<int>(_RouterToggleSize.Width)) / 2,
			 -(int)_RouterToggleSize.Height
		};
		toggleParams.Size = _RouterToggleSize;
		break;
	}

	toggleParams.MinSize = toggleParams.Size;
	if (state != GuiRackParams::RACK_CHANNELS)
	{
		toggleParams.Texture = "arrow";
		toggleParams.OverTexture = "arrow_over";
		toggleParams.DownTexture = "arrow_down";
		toggleParams.ToggledTexture = "arrowup2";
		toggleParams.ToggledOverTexture = "arrowup2_over";
		toggleParams.ToggledDownTexture = "arrowup2_down";
	}

	return toggleParams;
}

gui::GuiRouterParams GuiRack::_GetRouterParams(utils::Size2d size)
{
	auto sliderSize = _CalcSliderSize(size);
	auto routerParams = GuiRouterParams::RackRouter(
		_CalcChannelPannelWidth(sliderSize),
		_CalcRouterHeight(size),
		sliderSize.Width + _SliderGap.Width,
		sliderSize.Width);

	routerParams.Position = { 0, 0 };

	return routerParams;
}

unsigned int GuiRack::NumInputChannels() const
{
	return (unsigned int)_channelSliders.size();
}

unsigned int GuiRack::NumOutputChannels() const
{
	if (nullptr != _router)
		return _router->NumOutputs();

	return 0u;
}

void GuiRack::SetNumInputChannels(unsigned int channels)
{
	while (_channelSliders.size() > channels)
	{
		const auto& slider = _channelSliders.back();
		_channelPanel->RemoveChild(slider);
		slider->DetachGuiOwnershipForRetirement();
		_channelSliders.pop_back();
	}
	for (auto i = static_cast<unsigned int>(_channelSliders.size()); i < channels; ++i)
		_AddChannel(i + 1u, _rackParams.Size);

	const unsigned sends = _rackParams.FxSends == GuiRackParams::Sends::TakeAndLoops ? channels + 1 :
		_rackParams.FxSends == GuiRackParams::Sends::Station ? 1 : 0;
	while (_sendKnobs.size() > sends)
	{
		_channelPanel->RemoveChild(_sendKnobs.back());
		_sendKnobs.back()->DetachGuiOwnershipForRetirement();
		_sendKnobs.pop_back();
	}
	while (_sendKnobs.size() < sends)
	{
		GuiSliderParams params;
		params.SendKnob = true;
		params.DefaultValue = 0.0;
		params.Size = params.MinSize = {GuiSlider::BalanceDiameter, GuiSlider::BalanceDiameter + 4u};
		auto knob = std::make_shared<GuiSlider>(params);
		knob->SetVisible(false); // Only local sources bound by the Workspace have a send.
		_sendKnobs.push_back(knob);
		_channelPanel->AddChild(knob);
	}
	_rackParams.NumInputChannels = channels;
	_router->SetNumInputs(channels);
	while (_stereoToggles.size() + 1u < channels)
	{
		const auto left = static_cast<unsigned int>(_stereoToggles.size());
		auto toggleParams = GuiToggleParams{};
		toggleParams.Index = StereoLinkToggleBaseIndex + left;
		toggleParams.ToggleIndex = StereoLinkToggleBaseIndex + left;
		toggleParams.Texture = "stereo_link_split";
		toggleParams.OverTexture = "stereo_link_over";
		toggleParams.DownTexture = "stereo_link_down";
		toggleParams.ToggledTexture = "stereo_link_linked";
		toggleParams.ToggledOverTexture = "stereo_link_linked_over";
		toggleParams.ToggledDownTexture = "stereo_link_linked_down";
		toggleParams.TextureShader = "texture_tinted";
		toggleParams.TintColor = glm::vec3(1.f);
		toggleParams.Size = toggleParams.MinSize = GuiStyle::StereoLinkSize;
		toggleParams.InitState = GuiToggleParams::TOGGLE_OFF;
		auto toggle = std::make_shared<GuiStereoLinkToggle>(toggleParams);
		_stereoToggles.push_back(toggle);
		_channelPanel->AddChild(toggle);
		if (_receiversInitialized) toggle->SetReceiver(ActionReceiver::shared_from_this());
	}
	const auto desiredStereoToggles = channels ? channels - 1u : 0u;
	while (_stereoToggles.size() > desiredStereoToggles)
	{
		_channelPanel->RemoveChild(_stereoToggles.back());
		_stereoToggles.back()->DetachGuiOwnershipForRetirement();
		_stereoToggles.pop_back();
	}
	SetSize(_requestedSize);
}

void GuiRack::SetNumOutputChannels(unsigned int channels)
{
	_router->SetNumOutputs(channels);
}

void GuiRack::AddRoute(unsigned int inputChan, unsigned int outputChan)
{
	_router->AddRoute(inputChan, outputChan);
}

void GuiRack::SetStereoLinks(const audio::StereoLinks& links, const std::vector<double>& levels)
{
	const auto topologyChanged = _stereoLinks.size() != links.size() ||
		!std::equal(_stereoLinks.begin(), _stereoLinks.end(), links.begin(), links.end(),
			[](const auto& oldLink, const auto& newLink) { return oldLink.Left == newLink.Left; });
	if (topologyChanged)
	{
		_router->ClearPointerState();
		for (auto& slider : _channelSliders)
		{
			slider->InvalidateUndoHistory();
			slider->ClearPointerState();
		}
	}
	_stereoLinks = links;
	if (topologyChanged) SetSize(_requestedSize);
	_router->SetStereoLinks(links);
	RefreshStereoAvailability();
	for (auto i = 0u; i < _channelSliders.size(); ++i)
	{
		const auto* link = audio::StereoLayout::Member(links, i);
		if (link && i == link->Left + 1u)
		{
			_channelSliders[i]->SetBalanceControl(true);
			_channelSliders[i]->SynchronizeValueFromOwner(link->Balance);
			if (link->Left + 1u < levels.size())
			{
				const auto fader = std::max(levels[link->Left], levels[link->Left + 1u]);
				_channelSliders[link->Left]->SynchronizeValueFromOwner(fader);
			}
		}
		else
		{
			_channelSliders[i]->SetBalanceControl(false);
			if (i < levels.size()) _channelSliders[i]->SynchronizeValueFromOwner(levels[i]);
		}
	}
}

std::string GuiRack::LinkFeedback(const base::GuiElement* target) const
{
	if (!IsVisible() || !_channelPanel->IsVisible() || !Stereo.LinkError) return {};
	for (unsigned left = 0; left < _stereoToggles.size(); ++left)
		if (_stereoToggles[left].get() == target) return Stereo.LinkError(left);
	return {};
}

void GuiRack::RefreshStereoAvailability()
{
	for (auto left = 0u; left < _stereoToggles.size(); ++left)
	{
		const auto linked = std::any_of(_stereoLinks.begin(), _stereoLinks.end(), [left](const auto& link) { return link.Left == left; });
		_stereoToggles[left]->SetToggleState(linked ? GuiToggleParams::TOGGLE_ON : GuiToggleParams::TOGGLE_OFF, true);
		const auto allowed = linked || !Stereo.LinkError || Stereo.LinkError(left).empty();
		if (auto toggle = std::dynamic_pointer_cast<GuiStereoLinkToggle>(_stereoToggles[left]))
			toggle->SetLinkAllowed(allowed);
		_stereoToggles[left]->SetEnabled(true);
	}
}

void GuiRack::ClearRoutes()
{
	_router->ClearRoutes();
}

void GuiRack::SelectAllMidiChannels(bool select)
{
	SetAllowedMidiChannels(select ? midi::AllMidiChannels : std::initializer_list<int>{}, false);
}

void GuiRack::SetAllowedMidiChannels(const std::vector<int>& channels, bool bypassUpdates)
{
	midi::MidiChannelList filtered(channels);
	std::sort(filtered.Channels.begin(), filtered.Channels.end());
	_rackParams.AllowedMidiChannels = std::move(filtered.Channels);

	for (auto channel = 0u; channel < _midiChannelToggles.size(); ++channel)
	{
		const auto on = (filtered.Mask & (1u << channel)) != 0u;
		_midiChannelToggles[channel]->SetToggleState(on ? GuiToggleParams::TOGGLE_ON : GuiToggleParams::TOGGLE_OFF,
			true);
	}
	if (_vstRack) _vstRack->SetAllowedMidiChannels(_rackParams.AllowedMidiChannels);

	if (!bypassUpdates && _rackParams.OnAllowedMidiChannelsChanged)
		_rackParams.OnAllowedMidiChannelsChanged(_rackParams.AllowedMidiChannels);
}

std::shared_ptr<gui::GuiSlider> GuiRack::GetMasterSlider() const
{
	return _masterSlider;
}

std::shared_ptr<GuiButton> GuiRack::GetVstControl() const
{
	if (_vstRack) return _vstRack->AppendButton();
	const auto index = _vstControlState == VstControlState::Loading ?
		static_cast<size_t>(VstControlState::Closed) : static_cast<size_t>(_vstControlState);
	return _vstControls[index];
}

void GuiRack::SetVstControlState(VstControlState state, bool enabled)
{
	const auto previousState = _vstControlState;
	_vstControlState = state;
	const auto active = GetVstControl();
	for (auto& button : _vstControls)
		if (button)
		{
			button->SetVisible(button == active);
			button->SetEnabled(enabled && state != VstControlState::Loading);
		}
	if (previousState != state && active)
		active->SetText(state == VstControlState::Loading ? "Loading..." : _vstControlText);
}

void GuiRack::SetVstControlCallback(std::function<void(base::Action::Modifiers)> callback)
{
	_rackParams.OnVstControl = std::move(callback);
}

void GuiRack::Init()
{
	GuiElement::Init();
	// Tree initialization assigns child ordinals; this command has a stable index.
	for (auto& button : _vstControls)
		if (button) button->SetIndex(VstControlActionIndex);
	if (_midiSelectionButtons[0]) _midiSelectionButtons[0]->SetIndex(MidiDeselectAllIndex);
	if (_midiSelectionButtons[1]) _midiSelectionButtons[1]->SetIndex(MidiSelectAllIndex);
}

void GuiRack::SetVstControlText(const std::string& text)
{
	if (_vstControlText == text) return;
	_vstControlText = text;
	for (auto& button : _vstControls)
		if (button) button->SetText(text);
	if (_vstControlState == VstControlState::Loading && GetVstControl())
		GetVstControl()->SetText("Loading...");
}

std::shared_ptr<gui::GuiSlider> GuiRack::GetChannelSlider(unsigned int index) const
{
	if (index < _channelSliders.size())
		return _channelSliders[index];
	return nullptr;
}

GuiRack::ControlIntent GuiRack::DecodeControlAction(const actions::GuiAction& action) noexcept
{
	if (action.ElementType != GuiAction::ACTIONELEMENT_RACK && action.ElementType != GuiAction::ACTIONELEMENT_ROUTER)
		return {};
	if (action.ElementType == GuiAction::ACTIONELEMENT_RACK)
	{
		if (const auto* count = std::get_if<GuiAction::GuiInt>(&action.Data))
		{
			if (action.Index == MidiGridOpenedNotificationIndex) return MidiGridOpened{};
			if (action.Index == RackStateNotificationIndex)
			{
				if (count->Value >= GuiRackParams::RACK_MASTER && count->Value <= GuiRackParams::RACK_ROUTER)
					return PanelOpened{static_cast<GuiRackParams::RackState>(count->Value)};
				return {};
			}
			return InputCountChange{static_cast<unsigned int>(count->Value)};
		}
		if (const auto* level = std::get_if<GuiAction::GuiDouble>(&action.Data))
			return LevelChange{action.Index, level->Value};
	}
	if (const auto* routes = std::get_if<GuiAction::GuiConnections>(&action.Data))
		return RouteChange{routes->Connections};
	return {};
}

std::vector<unsigned int> GuiRack::RouteChange::OutputsFor(unsigned int input) const
{
	std::vector<unsigned int> outputs;
	for (const auto& connection : Connections)
		if (connection.first == input) outputs.push_back(connection.second);
	return outputs;
}
