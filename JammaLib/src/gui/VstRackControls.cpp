#include "VstRackControls.h"
#include "CableInteraction.h"
#include "GuiDropDown.h"
#include "GuiSlider.h"
#include "../io/FreezeFile.h"
#include "Constants.h"
#include "../utils/PathUtils.h"
#include "../utils/StringUtils.h"
#include <algorithm>
#include <iterator>
#include <utility>

using namespace gui;

class VstRackControls::StationRackPanel final : public base::GuiElement
{
public:
	static constexpr unsigned int ControlHeight = 42u;
	static constexpr unsigned int TextPadding = 8u;
	static constexpr auto FontSize = graphics::FontOptions::FONT_SMALL;
	static constexpr int GridHeadingHeight = 28;
	static constexpr std::array Modes{io::JamFile::VstRackMode::SharedStation,
		io::JamFile::VstRackMode::NewRackPerTake, io::JamFile::VstRackMode::NewRackPerLoop};

	StationRackPanel(const std::shared_ptr<engine::Station>& station, GuiPopupManager* popups)
		: GuiElement(base::GuiElementParams{}), Station(station),
		Collapser(_Expander()), Mode(_ModeList()),
		Store(_Button("Store")), Channel(_ChannelLabel()), ChannelSocket(_ChannelSocket()),
		ChannelGrid(_ChannelGrid(station->GetGuiRack(), ChannelSelection))
	{
		Mode->SetPopupManager(popups);
		_children = {Live, Collapser, Mode, Store, Template, Channel, ChannelSocket, ChannelGrid};
		SetVisible(false);
	}

	void Init() override
	{
		GuiElement::Init();
		Collapser->SetReceiver(ActionReceiver::shared_from_this());
		Mode->SetReceiver(ActionReceiver::shared_from_this());
		Store->SetReceiver(ActionReceiver::shared_from_this());
		// Restore the command indices after tree initialization assigns child ordinals.
		ChannelSelection[0]->SetIndex(GuiRack::MidiDeselectAllIndex);
		ChannelSelection[1]->SetIndex(GuiRack::MidiSelectAllIndex);
		for (const auto& button : ChannelSelection) button->SetReceiver(ActionReceiver::shared_from_this());
	}

	using GuiElement::OnAction;
	actions::ActionResult OnAction(actions::GuiAction action) override
	{
		if (!Submit) return actions::ActionResult::NoAction();
		if (action.ElementType == actions::GuiAction::ACTIONELEMENT_TOGGLE)
			Submit({Station, TemplateEdit::Open});
		else if (action.ElementType == actions::GuiAction::ACTIONELEMENT_BUTTON && action.Index == Store->Index())
			Submit({Station, TemplateEdit::Store});
		else if (action.ElementType == actions::GuiAction::ACTIONELEMENT_BUTTON &&
			(action.Index == GuiRack::MidiDeselectAllIndex || action.Index == GuiRack::MidiSelectAllIndex))
			Submit({Station, action.Index == GuiRack::MidiSelectAllIndex ?
				TemplateEdit::SelectAllMidiChannels : TemplateEdit::SelectNoMidiChannels});
		else if (action.ElementType == actions::GuiAction::ACTIONELEMENT_RADIO && action.Index == Mode->Index())
		{
			const auto* choice = std::get_if<actions::GuiAction::GuiInt>(&action.Data);
			if (choice && choice->Value >= 0 && static_cast<std::size_t>(choice->Value) < Modes.size())
				Submit({Station, TemplateEdit::Mode, {}, Modes[choice->Value]});
		}
		return actions::ActionResult::NoAction();
	}

	std::weak_ptr<engine::Station> Station;
	std::shared_ptr<GuiVstRack> Live = std::make_shared<GuiVstRack>();
	std::shared_ptr<GuiToggle> Collapser;
	std::shared_ptr<GuiDropDown> Mode;
	std::shared_ptr<GuiButton> Store;
	std::shared_ptr<GuiVstRack> Template = std::make_shared<GuiVstRack>();
	std::shared_ptr<GuiLabel> Channel;
	std::shared_ptr<base::GuiElement> ChannelSocket;
	std::array<std::shared_ptr<GuiButton>, 2> ChannelSelection{
		GuiRack::MakeMidiSelectionButton(false), GuiRack::MakeMidiSelectionButton(true)};
	std::shared_ptr<GuiVstRack> ChannelGrid;
	std::weak_ptr<GuiVstRack> ChannelSource;
	std::function<void(TemplateIntent)> Submit;
	bool Expanded = false;

private:
	static std::shared_ptr<GuiToggle> _Expander()
	{
		auto params = GuiToggleParams::RackExpander(false);
		params.Rot90 = false;
		params.Size = params.MinSize = {64u, 32u};
		return std::make_shared<GuiToggle>(params);
	}

	static std::shared_ptr<GuiLabel> _ChannelLabel()
	{
		auto params = GuiLabelParams::PanelHeader({}, 180, GuiLabelParams::DefaultHeight);
		params.FontSize = FontSize;
		params.CenterHorizontally = true;
		params.Ellipsize = true;
		params.GuiPassThrough = true;
		params.UseDarkFlatBackground();
		return std::make_shared<GuiLabel>(params);
	}

	static std::shared_ptr<base::GuiElement> _ChannelSocket()
	{
		base::GuiElementParams params;
		params.Size = params.MinSize = {12u, 12u};
		params.Texture = "hud_socket_cable";
		params.TextureShader = "texture_tinted";
		params.TintColor = glm::vec3{0.78f};
		params.GuiPassThrough = true;
		return std::make_shared<base::GuiElement>(params);
	}

	static std::shared_ptr<GuiVstRack> _ChannelGrid(const std::shared_ptr<GuiRack>& stationRack,
		const std::array<std::shared_ptr<GuiButton>, 2>& selection)
	{
		auto panel = std::make_shared<base::GuiElement>(base::GuiElementParams{});
		std::vector<std::shared_ptr<GuiToggle>> toggles;
		for (auto channel = 0u; channel < 16u; ++channel)
		{
			auto toggle = GuiRack::MakeMidiChannelToggle(channel);
			toggle->SetReceiver(stationRack);
			panel->AddChild(toggle);
			toggles.push_back(std::move(toggle));
		}
		for (const auto& button : selection) panel->AddChild(button);
		auto grid = std::make_shared<GuiVstRack>(std::move(panel), toggles);
		const auto size = grid->ChannelsPanel()->GetSize();
		const auto expander = grid->ChannelsExpander()->GetSize();
		grid->Layout(size.Width, 0, {static_cast<int>(size.Width) + 2,
			(static_cast<int>(size.Height - expander.Height) + GridHeadingHeight) / 2}, expander);
		GuiRack::LayoutMidiSelectionButtons(selection, size.Width);
		grid->SetChannelsCollapsed(false);
		grid->SetVisible(false);
		return grid;
	}

	static std::shared_ptr<GuiButton> _Button(const std::string& text)
	{
		auto params = GuiButtonParams::PanelButton();
		params.Text = text;
		params.Size.Height = params.MinSize.Height = ControlHeight;
		params.TextPadding = TextPadding;
		params.TextFontSize = FontSize;
		params.TextEllipsize = true;
		params.DispatchCommand = true;
		return std::make_shared<GuiButton>(params);
	}
	static std::shared_ptr<GuiDropDown> _ModeList()
	{
		auto params = GuiDropDownParams::PanelInput(174u);
		params.Items = {"Shared Station", "New rack per take", "New rack per loop"};
		params.Size.Height = params.MinSize.Height = ControlHeight;
		params.FontSize = FontSize;
		return std::make_shared<GuiDropDown>(std::move(params));
	}
};

VstRackControls::~VstRackControls()
{
	Reset();
}

bool VstRackControls::_AvailableLocked(const Target& target) const
{
	if (!_host.EditsEnabled() || !target.Station || target.Station->IsRemote() ||
		target.Station->MembershipRemoving() ||
		std::find(_host.Stations.begin(), _host.Stations.end(), target.Station) == _host.Stations.end()) return false;
	if (!target.Take) return !target.Loop;
	const auto& takes = target.Station->GetLoopTakes();
	if (std::find(takes.begin(), takes.end(), target.Take) == takes.end()) return false;
	if (target.Stream)
	{
		const auto& streams = target.Take->GetMidiLoops();
		return std::find(streams.begin(), streams.end(), target.Stream) != streams.end();
	}
	if (!target.Loop) return true;
	const auto& loops = target.Take->GetLoops();
	return std::find(loops.begin(), loops.end(), target.Loop) != loops.end();
}

vst::VstRackSlot VstRackControls::_GroupSlot(const std::vector<io::JamFile::VstEntry>& entries,
	const std::shared_ptr<vst::VstChain>& chain, std::size_t index)
{
	const auto& entry = entries[index];
	vst::VstRackSlot slot;
	slot.Path = utils::DecodeUtf8(entry.Path);
	slot.Identity = entry.Id;
	slot.GroupId = entry.GroupId;
	slot.Plugin = chain ? chain->GetPlugin(index) : nullptr;
	slot.Failed = !slot.Plugin;
	return slot;
}

std::vector<vst::VstRackSlot> VstRackControls::_SlotsLocked(const Target& target) const
{
	if (target.LiveDepth)
	{
		std::vector<vst::VstRackSlot> slots;
		for (const auto& group : target.Station->LiveRacks().LiveRackGroups(*target.LiveDepth))
			for (std::size_t index = 0u; index < group.Configuration.Entries.size(); ++index)
				slots.push_back(_GroupSlot(group.Configuration.Entries, group.Chain, index));
		return slots;
	}
	if (target.Stream)
	{
		std::vector<vst::VstRackSlot> slots;
		for (const auto& rack : target.Take->MidiStreamRacks())
			if (rack.Stream == target.Stream)
				for (std::size_t index = 0u; index < rack.Configuration.Entries.size(); ++index)
					slots.push_back(_GroupSlot(rack.Configuration.Entries, rack.Chain, index));
		return slots;
	}
	if (target.Loop) return target.Loop->GetVstRackSlots();
	if (target.Take) return target.Take->GetVstRackSlots();
	return target.Station->GetVstRackSlots();
}

vst::VstRackSlot VstRackControls::_SlotLocked(const Target& target) const
{
	if (target.LiveDepth || target.Stream)
	{
		for (auto& slot : _SlotsLocked(target)) if (slot.Identity == target.PluginId) return std::move(slot);
		return {};
	}
	if (target.Loop || target.Take)
	{
		if (target.PluginId.empty()) return target.Loop ? target.Loop->GetVstRackSlot() : target.Take->GetVstRackSlot();
		const auto slots = target.Loop ? target.Loop->GetVstRackSlots() : target.Take->GetVstRackSlots();
		for (const auto& slot : slots) if (slot.Identity == target.PluginId) return slot;
		auto pending = target.Loop ? target.Loop->GetVstRackSlot() : target.Take->GetVstRackSlot();
		if (pending.Pending) { pending.Identity = target.PluginId; pending.Plugin.reset(); return pending; }
		return {};
	}
	if (!target.PluginId.empty())
		for (const auto& slot : target.Station->GetVstRackSlots()) if (slot.Identity == target.PluginId) return slot;
	if (!target.PluginId.empty()) return {};
	return target.Station->GetVstRackSlot();
}

bool VstRackControls::_LoadLocked(const Target& target, const std::wstring& path)
{
	if (target.Loop) return target.Loop->LoadManagedVstPlugin(path, target.PluginId);
	if (target.Take) return target.Take->LoadManagedVstPlugin(path, target.PluginId);
	return target.Station->LoadManagedVstPlugin(path);
}

bool VstRackControls::_UnloadLocked(const Target& target, const std::string& identity)
{
	if (target.Take || target.Loop)
	{
		const auto slots = target.Loop ? target.Loop->GetVstRackSlots() : target.Take->GetVstRackSlots();
		for (auto index = 0u; index < slots.size(); ++index)
			if (slots[index].Identity == identity && !slots[index].Pending)
			{
				if (target.Loop) target.Loop->UnloadVstPlugin(index); else target.Take->UnloadVstPlugin(index);
				return true;
			}
		return false;
	}
	return target.Station->UnloadManagedVstPlugin(identity);
}

void VstRackControls::_PresentLocked(const std::shared_ptr<GuiRack>& rack, Target target, const std::string& label)
{
	if (!rack) return;
	const bool available = _AvailableLocked(target);
	const auto slot = _SlotLocked(target);
	const auto state = slot.Pending ? GuiRack::VstControlState::Loading :
		slot.Failed ? GuiRack::VstControlState::Failed :
		slot.Plugin ? (_host.Editors.IsVstEditorOpen(slot.Plugin) ? GuiRack::VstControlState::Open : GuiRack::VstControlState::Closed) :
		GuiRack::VstControlState::Empty;
	const auto selection = Freeze::Inspect(_Scope(target));
	rack->SetVstControlState(state, available && !_busy && !selection.Direct && selection.Parent.empty());
	rack->SetVstControlText(slot.Failed ? "Retry " + label : slot.Identity.empty() ? "Add " + label : label);
	// The hierarchy owns its racks. Capturing strong owners here would form a
	// cycle; pin them only when a gesture becomes an intent.
	rack->SetVstControlCallback([this, lifetime = std::weak_ptr<int>(_lifetime),
		station = std::weak_ptr<engine::Station>(target.Station),
		take = std::weak_ptr<engine::LoopTake>(target.Take),
		loop = std::weak_ptr<engine::Loop>(target.Loop),
		hasTake = bool(target.Take), hasLoop = bool(target.Loop)](base::Action::Modifiers modifiers) {
		if (lifetime.expired()) return;
		Target owner{station.lock(), take.lock(), loop.lock()};
		if (!owner.Station || (hasTake && !owner.Take) || (hasLoop && !owner.Loop)) return;
		if (!_busy && !_intent && !_confirmation) _intent = Intent{std::move(owner), modifiers};
	});
	if (target.Take && rack->VstRack()) _PresentChildLocked(rack, target, label);
}

bool VstRackControls::UpdateLocked(base::SelectDepth depth, const glm::mat4& projection,
	utils::Size2d viewport, bool visible)
{
	bool changed = std::erase_if(_stationPanels, [&](const auto& panel) {
		const auto station = panel->Station.lock();
		if (station && !station->MembershipRemoving() &&
			std::find(_host.Stations.begin(), _host.Stations.end(), station) != _host.Stations.end()) return false;
		panel->Mode->Close();
		panel->SetVisible(false);
		panel->ReleaseResources();
		_stationViews->RemoveChild(panel);
		panel->DetachGuiOwnershipForRetirement();
		return true;
	}) != 0u;
	for (const auto& station : _host.Stations)
	{
		_PresentStationLocked(station);
		changed |= _PresentStationPanelLocked(station, depth, projection, viewport, visible);
		for (const auto& take : station->GetLoopTakes())
		{
			auto rack = take->GetGuiRack();
			if (rack)
			{
				if (const auto master = rack->GetMasterSlider(); master && master->IsEnabled() == take->MixFrozen()) master->SetEnabled(!take->MixFrozen());
				for (auto i = 0u; i < rack->NumInputChannels(); ++i)
					if (const auto slider = rack->GetChannelSlider(i); slider && slider->IsEnabled() == take->RackFrozen()) slider->SetEnabled(!take->RackFrozen());
			}
			if (depth != base::DEPTH_LOOP)
			{
				_PresentLocked(rack, {station, take, {}}, "VST");
				continue;
			}
			std::shared_ptr<engine::Loop> selected;
			std::shared_ptr<midi::MidiLoop> selectedStream;
			size_t index = 0, selectedIndex = 0, count = 0;
			for (const auto& loop : take->GetLoops())
			{
				if (loop->IsSelected()) { selected = loop; selectedIndex = index; ++count; }
				++index;
			}
			index = 0u;
			for (const auto& stream : take->GetMidiLoops())
			{
				if (const auto model = stream->Model(); model && model->IsSelected())
				{
					selectedStream = stream;
					selectedIndex = index;
					++count;
				}
				++index;
			}
			if (count == 1u && selectedStream)
				_PresentLocked(rack, {station, take, {}, {}, {}, selectedStream}, "MIDI " + std::to_string(selectedIndex + 1));
			else if (count == 1u)
				_PresentLocked(rack, {station, take, selected}, "VST L" + std::to_string(selectedIndex + 1));
			else if (rack)
			{
				rack->SetVstControlState(GuiRack::VstControlState::Empty, false);
				rack->SetVstControlText("VST L?");
				rack->SetVstControlCallback({});
				rack->SetAllowedMidiChannelsCallback({});
				rack->SetAllowedMidiChannels({}, true);
				if (const auto view = rack->VstRack()) { GuiVstRack::Model model; view->Update(std::move(model), {}); }
			}
		}
	}
	return changed;
}

void VstRackControls::_FreezeModel(const Target& owner, GuiVstRack::Model& model) const
{
	const auto scope = _Scope(owner);
	const auto info = Freeze::Inspect(scope);
	const auto active = _freeze.Includes(scope);
	model.FreezeEnabled = active || (!info.MissingPlugin && model.Editable && !_freeze.Busy() && info.Parent.empty() && !model.Inactive);
	model.FreezeActions = { !active && info.Total > info.Frozen && !info.Direct, active,
		!active && info.Frozen > 0u, !active && info.Direct && info.Frozen > 1u };
	if (!info.Parent.empty() || info.Direct)
	{
		model.Editable = false;
		model.ShowStructureControls = false;
	}
	model.ShowStatus = [this, life = std::weak_ptr<int>(_lifetime)](std::string text) {
		if (!life.expired()) _Feedback(std::move(text));
	};
	using Badge = GuiVstRack::FreezeBadge;
	if (active) model.Heading = _freeze.Progress();
	else if (!info.Parent.empty())
	{
		model.FreezeActions = {};
		model.Badge = Badge::Locked;
		model.FreezeInfo = "Unfreeze " + info.Parent + " first";
	}
	else if (info.Frozen)
	{
		model.Badge = info.Missing || info.MissingPlugin ? Badge::Warning : Badge::Frozen;
		if (info.MissingPlugin) model.FreezeActions = {};
		model.FreezeInfo = info.Missing ? "Missing or damaged print. Restore the files and reopen the JAM." :
			info.MissingPlugin ? "Frozen audio is playing. Restore the missing plug-in and reopen the JAM to unfreeze." :
			info.Frozen < info.Total ? std::to_string(info.Frozen) + " of " + std::to_string(info.Total) + " racks frozen. Freeze again to retry." :
			"Frozen. Unfreeze to edit.";
	}
}

void VstRackControls::_PumpFreeze(const Intent& intent, bool confirmed)
{
	using Kind = GuiVstRack::Command::Kind;
	const auto kind = intent.RackCommand->Operation;
	const auto scope = _Scope(intent.Owner);
	const auto label = scope.Leaf || scope.Stream ? "Loop" : scope.Take ? "Take" : "Station";
	const auto action = kind == Kind::Freeze ? Freeze::Action::Freeze :
		kind == Kind::UnfreezeFx ? Freeze::Action::ParentOnly : Freeze::Action::Unfreeze;
	{
		std::scoped_lock lock(_host.Mutex);
		if (kind == Kind::CancelFreeze)
		{
			if (_freeze.Includes(scope)) _freeze.Cancel();
			return;
		}
		if (!_AvailableLocked(intent.Owner) || _freeze.Busy()) return;
		if (confirmed || action != Freeze::Action::Freeze)
		{
			_freeze.Start(_host.Stations, scope, action, [this](const auto& plugin) {
				return _host.Editors.IsVstEditorOpen(plugin);
			});
			return;
		}
	}
	std::string locks = scope.Leaf || scope.Stream ? "The selected source, routing and rack will lock." :
		scope.Take ? "Child sources and racks lock. Take FX also lock the child mix." :
		"Sources and racks lock. Station FX also lock take faders, mutes and routing.";
	_RequestConfirmation(intent, {}, intent.RackCommand->Revision, std::string("Freeze ") + label,
		locks + " Close target editors first. Speed changes affect pitch and effect timing, including MIDI. "
		"Grid changes apply after Unfreeze. Shared and live instruments stay live.", "Freeze");
}

void VstRackControls::Pump()
{
	if (_busy) return;
	_busy = true;
	struct BusyRelease { bool& Busy; ~BusyRelease() { Busy = false; } } release{_busy};
	if (_freeze.Busy())
	{
		const auto before = _freeze.Status();
		{
			std::scoped_lock lock(_host.Mutex);
			_freeze.Tick(_host.Stations);
		}
		if (before != _freeze.Status()) _Feedback(_freeze.Status());
		// PreInit may pump native window messages. Pin the work, and let the
		// next tick recheck membership before MIDI or audio can start.
		if (const auto load = _freeze.PendingActivation(); load && !load->Ready)
		{
			try { load->Ready = io::FreezeFile::Activate(*load->Rack, load->Rate); }
			catch (...) { load->Ready = false; }
		}
	}
	_PumpTemplateLoads();
	std::wstring failure;
	std::vector<std::pair<Target, std::shared_ptr<vst::IVstPlugin>>> readyEditors;
	{
		std::scoped_lock lock(_host.Mutex);
		std::erase_if(_loads, [&](const PendingLoad& load) {
			const auto& target = load.Owner;
			if (!_AvailableLocked(target)) return true;
			const auto completed = _SlotLocked(target);
			if (completed.Pending) return false;
			const bool rolledBack = !target.Take && !target.Loop && !target.PluginId.empty()
				&& target.Station->TakeFailedInteractiveVstLoad(target.PluginId);
			if (rolledBack || completed.Failed)
				failure = L"Could not load VST:\n" + load.Path +
					L"\n\nCheck that the file is an installed 64-bit VST2 or VST3 plugin compatible with this item's channels." +
					(rolledBack ? L"\nThe rack has been restored." : L"\nClick the red VST button to choose a replacement.");
			else if (completed.Plugin) readyEditors.emplace_back(target, completed.Plugin);
			return true;
		});
	}
	for (const auto& [target, plugin] : readyEditors)
	{
		// Plugin editors can pump window messages; never enter native code while
		// holding the Scene lock, and reject a slot retired during that pump.
		{
			std::scoped_lock lock(_host.Mutex);
			if (!_AvailableLocked(target) || _SlotLocked(target).Plugin != plugin) continue;
		}
		if (!_host.Editors.OpenVstEditorForPlugin(plugin))
			_ShowError(L"The plugin loaded, but its editor could not be opened. Click its VST button to retry.");
		bool stillOwned = false;
		{
			std::scoped_lock lock(_host.Mutex);
			stillOwned = _AvailableLocked(target) && _SlotLocked(target).Plugin == plugin;
		}
		if (!stillOwned) _host.Editors.CloseVstEditorForPlugin(plugin);
	}
	if (!failure.empty())
	{
		_ShowError(failure);
	}
	if (_confirmation) { _CompleteConfirmation(); return; }
	if (_templateIntent)
	{
		const auto pending = std::exchange(_templateIntent, std::nullopt).value();
		if (const auto bus = pending.Station.lock(); bus && bus->BusFrozen())
			_Feedback("Unfreeze Station FX to change inputs");
		else _PumpTemplateEditor(pending);
		return;
	}
	if (!_intent) return;
	const auto intent = std::exchange(_intent, std::nullopt).value();
	if (intent.RackCommand && intent.RackCommand->Operation >= GuiVstRack::Command::Kind::Freeze)
	{
		_PumpFreeze(intent);
		return;
	}
	if (!intent.Owner.LiveDepth)
	{
		std::scoped_lock lock(_host.Mutex);
		if (!_AvailableLocked(intent.Owner)) return;
		const auto info = Freeze::Inspect(_Scope(intent.Owner));
		if (intent.Owner.Station->BusFrozen() || info.Direct || !info.Parent.empty())
		{
			if (intent.RackCommand && intent.RackCommand->Operation == GuiVstRack::Command::Kind::Diagnostic)
			{
				// Surface the lock reason through the same status line as progress.
				_Feedback(!info.Parent.empty() ? "Unfreeze " + info.Parent + " first" :
					info.Missing ? "Repair missing print files and reopen the Jam, or restore the original rack" :
					info.MissingPlugin ? "Frozen - restore the missing plug-in and reopen the Jam to unfreeze" :
					"Unfreeze to edit. Sun restores this scope. Waveform restores only the parent FX.");
			}
			return;
		}
	}
	if (intent.RackCommand)
	{
		if (intent.RackCommand->Operation == GuiVstRack::Command::Kind::WriteTemplate) _PumpTemplateWrite(intent);
		else if (intent.Owner.LiveDepth ||
			(intent.Owner.Stream && intent.RackCommand->Operation != GuiVstRack::Command::Kind::RetryCaptureRack))
			_PumpGroup(intent);
		else if (intent.Owner.Take) _PumpChild(intent);
		else _PumpStation(intent);
		return;
	}
	vst::VstRackSlot slot;
	std::uint64_t rackRevision = 0u;
	{
		std::scoped_lock lock(_host.Mutex);
		if (!_AvailableLocked(intent.Owner)) return;
		slot = _SlotLocked(intent.Owner);
		rackRevision = intent.Owner.Loop ? intent.Owner.Loop->RackRevision() : intent.Owner.Take ? intent.Owner.Take->RackRevision() : intent.Owner.Station->RackRevision();
		if (slot.Pending) return;
	}
	const bool remove = (intent.Modifiers & base::Action::MODIFIER_ALT) != 0;
	if (remove)
	{
		if (slot.Identity.empty()) return;
		_RequestConfirmation(intent,slot,rackRevision,"Remove VST",
			"Remove this VST slot? The other plugins stay in their chain.","Remove VST");
		return;
	}
	if (slot.Plugin && !slot.Failed)
	{
		if (!_host.Editors.ToggleVstEditorForPlugin(slot.Plugin))
		{
			const std::wstring error = L"The plugin is loaded, but its editor could not be opened.\nAudio processing is unchanged. You can try again or Alt-click to remove it.";
			_ShowError(error);
		}
		bool stillOwned = false;
		{
			std::scoped_lock lock(_host.Mutex);
			stillOwned = _AvailableLocked(intent.Owner) && _SlotLocked(intent.Owner).Plugin == slot.Plugin;
		}
		if (!stillOwned) _host.Editors.CloseVstEditorForPlugin(slot.Plugin);
		return;
	}
	auto path = _host.PickPlugin ? _host.PickPlugin() : utils::PickFile(
		slot.Failed ? L"Replace failed VST plugin" : L"Choose VST plugin");
	if (path.empty()) return;
	bool changed = false;
	{
		std::scoped_lock lock(_host.Mutex);
		if (_AvailableLocked(intent.Owner))
		{
			const auto current = _SlotLocked(intent.Owner);
			if (current.Identity == slot.Identity && !current.Pending)
				changed = _LoadLocked(intent.Owner, path);
		}
	}
	if (changed)
	{
		_loads.push_back({intent.Owner, std::move(path)});
		_host.Commit();
	}
}

void VstRackControls::Reset()
{
	_freeze.Cancel();
	_freeze = {};
	if (_confirmation) { *_confirmation->Decision = false; _confirmation.reset(); }
	_intent.reset();
	_loads.clear();
	_templateLoads.clear();
	_templateIntent.reset();
	for (const auto& panel : _stationPanels)
	{
		panel->Mode->Close();
		panel->SetVisible(false);
		panel->ReleaseResources();
		_stationViews->RemoveChild(panel);
		panel->DetachGuiOwnershipForRetirement();
	}
	_stationPanels.clear();
	ResetTemplateKeys();
}

void VstRackControls::_ShowError(const std::wstring& message) const
{
	if (_host.ShowError) _host.ShowError(message);
	else std::cerr << "[VST] " << utils::EncodeUtf8(message) << std::endl;
}

void VstRackControls::_RequestConfirmation(const Intent& intent, vst::VstRackSlot slot,
	std::uint64_t revision, std::string title, std::string message, std::string accept)
{
	if (!_host.Confirm) { _ShowError(utils::DecodeUtf8(message)); return; }
	auto decision = _host.Confirm(std::move(title),std::move(message),std::move(accept));
	if (decision) _confirmation = Confirmation{intent,std::move(slot),revision,std::move(decision)};
}

void VstRackControls::_CompleteConfirmation()
{
	if (!_confirmation->Decision->has_value()) return;
	auto confirmation = std::move(*_confirmation); _confirmation.reset();
	if (!confirmation.Decision->value()) return;
	const auto& intent = confirmation.Captured;
	if (intent.RackCommand && intent.RackCommand->Operation == GuiVstRack::Command::Kind::Freeze)
	{
		_PumpFreeze(intent, true);
		return;
	}
	const auto& station = intent.Owner.Station;
	if (intent.Owner.LiveDepth)
	{
		std::vector<std::shared_ptr<vst::IVstPlugin>> plugins;
		std::string failure;
		{
			std::scoped_lock lock(_host.Mutex);
			if (!_AvailableLocked(intent.Owner)) return;
			const auto current = _SlotLocked(intent.Owner);
			if (current.Identity != confirmation.Slot.Identity || current.GroupId != confirmation.Slot.GroupId ||
				current.Plugin != confirmation.Slot.Plugin) return;
			for (const auto& slot : _SlotsLocked(intent.Owner))
				if (slot.GroupId == current.GroupId && slot.Plugin) plugins.push_back(slot.Plugin);
			if (!station->LiveRacks().RemoveLiveRackGroup(*intent.Owner.LiveDepth, current.GroupId))
				failure = station->LiveRacks().RackTemplateDiagnostic();
		}
		if (!failure.empty()) { _Feedback(std::move(failure)); return; }
		for (const auto& plugin : plugins) _host.Editors.CloseVstEditorForPlugin(plugin);
		_host.Commit();
		return;
	}
	const bool child = bool(intent.Owner.Take);
	const bool clear = !child && intent.RackCommand && intent.RackCommand->Operation == GuiVstRack::Command::Kind::ClearInactiveRoutes;
	const auto valid = [&] {
		if (!_AvailableLocked(intent.Owner) || (child ? (intent.Owner.Loop ? intent.Owner.Loop->RackRevision() : intent.Owner.Take->RackRevision()) : station->RackRevision()) != confirmation.RackRevision) return false;
		if (clear) return station->RackInactive();
		if (!child && intent.RackCommand && station->RackInactive()) return true; // Ordinal is protected by rack revision.
		const auto current = _SlotLocked(intent.Owner);
		return !current.Pending && current.Identity == confirmation.Slot.Identity && current.Plugin == confirmation.Slot.Plugin;
	};
	{
		std::scoped_lock lock(_host.Mutex);
		if (!valid()) return;
	}
	// Native editor teardown can pump messages. Keep it on UI and outside Scene's
	// lock, then validate the captured identity/revision again before mutation.
	if (!clear) _host.Editors.CloseVstEditorForPlugin(confirmation.Slot.Plugin);
	bool changed = false;
	{
		std::scoped_lock lock(_host.Mutex);
		if (!valid()) return;
		if (clear) changed = station->ClearInactiveRackRoutes(confirmation.RackRevision);
		else if (!child && intent.RackCommand && station->RackInactive())
			changed = station->RemoveInactiveRackSlot(intent.RackCommand->Ordinal,confirmation.RackRevision);
		else changed = _UnloadLocked(intent.Owner,confirmation.Slot.Identity);
	}
	if (changed) _host.Commit();
}

void VstRackControls::_Feedback(std::string message) const
{
	if (_host.Feedback) _host.Feedback(std::move(message));
}

bool VstRackControls::ConsumeTemplateRelease(const actions::KeyAction& action)
{
	if (action.KeyActionType != actions::KeyAction::KEY_UP || action.KeyChar < '1' || action.KeyChar > '9') return false;
	const auto index = action.KeyChar - '1';
	const auto consumed = _templateKeys.test(index);
	_templateKeys.reset(index);
	return consumed;
}

bool VstRackControls::HandleTemplateShortcut(const actions::KeyAction& action)
{
	if (action.KeyActionType != actions::KeyAction::KEY_DOWN || action.IsSynthetic ||
		action.Modifiers != base::Action::MODIFIER_ALT || action.KeyChar < '1' || action.KeyChar > '9') return false;
	const auto index = action.KeyChar - '1';
	if (_templateKeys.test(index)) return true;
	_templateKeys.set(index);

	const auto prefix = "Station " + std::to_string(index + 1u);
	std::string feedback;
	{
		std::scoped_lock lock(_host.Mutex);
		// Number the same visible Stations the Workspace presents, including remote Stations.
		unsigned int number = 0u;
		std::shared_ptr<engine::Station> station;
		for (const auto& candidate : _host.Stations)
			if (candidate && candidate->IsVisible() && number++ == index) { station = candidate; break; }
		if (!_AvailableLocked({station, {}, {}})) feedback = prefix + " is unavailable.";
		else
		{
			if (station->LiveRacks().RackMode() != io::JamFile::VstRackMode::SharedStation)
				for (const auto& panel : _stationPanels)
					if (panel->Station.lock() == station) panel->Expanded = true;
			if (auto result = station->LiveRacks().InstantiateRackTemplate())
				_templateLoads.push_back({station, std::move(result), index + 1u});
			else feedback = prefix + " | " + station->LiveRacks().RackTemplateDiagnostic();
		}
	}
	if (!feedback.empty()) _Feedback(std::move(feedback));
	return true;
}

void VstRackControls::_PumpTemplateLoads()
{
	std::vector<TemplateLoad> completed;
	std::vector<std::shared_ptr<vst::IVstPlugin>> retiredEditors;
	{
		std::scoped_lock lock(_host.Mutex);
		if (!_host.EditsEnabled()) return;
		unsigned int number = 0u;
		for (const auto& station : _host.Stations)
		{
			if (!station) continue;
			auto retired = station->LiveRacks().TakeRetiredRackEditors();
			retiredEditors.insert(retiredEditors.end(), std::make_move_iterator(retired.begin()), std::make_move_iterator(retired.end()));
			if (station->IsVisible()) ++number;
			for (auto& result : station->LiveRacks().TakeAutomaticRackLoadResults())
				_templateLoads.push_back({station, std::move(result), station->IsVisible() ? number : 0u});
		}
		std::erase_if(_templateLoads, [&](const TemplateLoad& load) {
			if (load.Result->State == vst::RackGroupLoadResult::Status::Pending && !load.Station.expired()) return false;
			completed.push_back(load);
			return true;
		});
	}
	for (const auto& plugin : retiredEditors) _host.Editors.CloseVstEditorForPlugin(plugin);
	for (const auto& load : completed)
	{
		const auto station = load.Station.lock();
		if (!station) continue;
		const auto& result = *load.Result;
		if (const auto removed = load.RemovedPlugin.lock())
		{
			bool committed = false;
			{
				std::scoped_lock lock(_host.Mutex);
				committed = result.State == vst::RackGroupLoadResult::Status::Ready;
			}
			if (committed) _host.Editors.CloseVstEditorForPlugin(removed);
		}
		const auto current = [&] {
			if (!_AvailableLocked({station, {}, {}})) return false;
			if (result.TemplateRevision) return result.TemplateRevision == station->LiveRacks().ActiveRackTemplateRevision();
			if (result.State == vst::RackGroupLoadResult::Status::Failed) return true;
			const auto instrument = result.FirstInstrument.lock();
			return instrument && std::ranges::any_of(station->LiveRacks().LiveRackGroups(result.Depth), [&](const auto& group) {
				return group.Configuration.Channel == result.Channel && group.Chain && group.Chain->ContainsPlugin(instrument.get());
			});
		};
		std::string message;
		std::shared_ptr<vst::IVstPlugin> plugin;
		{
			std::scoped_lock lock(_host.Mutex);
			if (!current()) continue;
			message = load.StationNumber ? "Station " + std::to_string(load.StationNumber) : station->Name();
			message += " | ";
			if (!result.Diagnostic.empty()) message += result.Diagnostic;
			else if (result.State == vst::RackGroupLoadResult::Status::Failed) message += "Could not load the VST template.";
			else if (result.Channel)
				message += std::string(result.TemplateRevision ? "VST template" : "Live VST rack")
					+ " ready on MIDI ch " + std::to_string(result.Channel) + ".";
			else if (station->LiveRacks().ActiveRackTemplate()) message += "Add a MIDI instrument to play the template.";
			else message += "VST template rack cleared.";
			if (result.State == vst::RackGroupLoadResult::Status::Ready)
			{
				plugin = result.EditedPlugin.lock();
				if (!plugin && load.OpenInstrument) plugin = result.FirstInstrument.lock();
			}
		}
		if (plugin)
		{
			const bool opened = _host.Editors.OpenVstEditorForPlugin(plugin);
			bool retained = false;
			{
				std::scoped_lock lock(_host.Mutex);
				retained = current();
			}
			if (!retained)
			{
				_host.Editors.CloseVstEditorForPlugin(plugin);
				continue;
			}
			if (!opened) message += " The plugin editor could not be opened.";
		}
		_Feedback(std::move(message));
	}
}

std::shared_ptr<GuiVstRack> VstRackControls::LiveView(const std::shared_ptr<engine::Station>& station) const
{
	for (const auto& panel : _stationPanels)
		if (panel->Station.lock() == station) return panel->Live;
	return {};
}

void VstRackControls::VisitStationViews(const std::function<void(GuiVstRack&)>& visit) const
{
	for (const auto& panel : _stationPanels)
	{
		visit(*panel->Live);
		visit(*panel->Template);
		visit(*panel->ChannelGrid);
	}
}

bool VstRackControls::_PresentStationPanelLocked(const std::shared_ptr<engine::Station>& station, base::SelectDepth depth,
	const glm::mat4& projection, utils::Size2d viewport, bool visible)
{
	if (station->IsRemote() || station->MembershipRemoving()) return false;
	const auto position = station->PresentationModelPosition();
	const auto anchor = CableInteraction::ProjectAnchor(projection * glm::vec4(position.X, position.Y, position.Z, 1.0f), viewport);
	const bool presented = visible && station->IsVisible() && anchor;
	auto found = std::find_if(_stationPanels.begin(), _stationPanels.end(), [&](const auto& panel) {
		return panel->Station.lock() == station;
	});
	if (found == _stationPanels.end())
	{
		if (!presented) return false;
		auto panel = std::make_shared<StationRackPanel>(station, _host.Popups);
		panel->Submit = [this, life = std::weak_ptr<int>(_lifetime)](TemplateIntent intent) {
			if (!life.expired() && !_busy && !_intent && !_templateIntent && !_confirmation)
				_templateIntent = std::move(intent);
		};
		_stationViews->AddChild(panel);
		_stationPanels.push_back(std::move(panel));
		found = std::prev(_stationPanels.end());
	}
	auto& panel = **found;
	bool changed = presented != panel.IsVisible();
	if (changed)
	{
		if (!presented)
		{
			panel.ClearPointerState();
			if (const auto grid = panel.ChannelSource.lock()) grid->SetTemplateCable({});
			panel.ChannelSource.reset();
		}
		panel.SetVisible(presented);
	}
	if (!presented) return changed;

	const bool liveBefore = panel.Live->IsVisible();
	const bool templateBefore = panel.Template->IsVisible();
	_PresentLiveLocked(station, depth, *panel.Live);
	_PresentTemplateLocked(station, panel);
	changed |= liveBefore != panel.Live->IsVisible() || templateBefore != panel.Template->IsVisible();
	constexpr int gap = 6;
	const auto controlHeight = std::max(panel.Mode->GetSize().Height, panel.Store->GetSize().Height);
	constexpr unsigned int storeWidth = 62u;
	const auto labelHeight = panel.Channel->GetSize().Height;
	const auto width = std::min(viewport.Width, std::clamp(viewport.Width / 4u, 252u, 256u));
	const auto expander = panel.Collapser->GetSize();
	const auto ordinary = station->GetGuiRack()->VstRack();
	const bool normalHere = depth == base::DEPTH_STATION && ordinary && ordinary->IsPresented();
	const bool hasSocket = panel.ChannelSocket->IsVisible();
	const bool mirror = depth != base::DEPTH_STATION && hasSocket;
	const auto source = mirror ? panel.ChannelGrid : hasSocket && normalHere ? ordinary : nullptr;
	const auto templateFooter = panel.Template->AppendButton()->GetSize().Height + gap;
	const auto controlsHeight = expander.Height + controlHeight + labelHeight + 3 * gap;
	auto center = static_cast<int>(anchor->x);
	auto top = static_cast<int>(anchor->y) - gap;
	if (normalHere)
	{
		ordinary->SetBottomInset(panel.Expanded ? controlsHeight + 2u * templateFooter : expander.Height + gap);
		const auto rackOffset = ordinary->GlobalPosition() - station->GlobalPosition();
		center += rackOffset.X + static_cast<int>(ordinary->GetSize().Width / 2u);
		top += rackOffset.Y - static_cast<int>(ordinary->BottomExtension());
	}
	else if (depth != base::DEPTH_STATION)
	{
		// Keep the template beneath the recorded racks.
		for (const auto& take : station->GetLoopTakes())
		{
			const auto& rack = take->GetGuiRack()->VstRack();
			if (rack && rack->IsPresented())
				top = std::min(top, rack->GlobalPosition().Y - static_cast<int>(rack->BottomExtension()) - gap);
		}
	}
	const auto columnWidth = static_cast<int>(width);
	auto x = center - columnWidth / 2;
	const int feedbackInset = std::max(0, GuiStyle::StatusMessageBounds(viewport).Top - GuiStyle::StatusBarHeight);
	const auto legacyClearance = panel.Live->IsVisible() ?
		panel.Live->AppendButton()->GetSize().Height + labelHeight + 2u * gap : 0u;
	const int bottom = GuiStyle::StatusBarHeight + feedbackInset + static_cast<int>(panel.Expanded ?
		controlsHeight + templateFooter + legacyClearance : expander.Height);
	// Dock beside the rack when the viewport cannot fit the controls beneath it.
	if (top < bottom && anchor->y > GuiStyle::StatusBarHeight)
	{
		const auto faderHalfWidth = ordinary ? static_cast<int>(ordinary->GetSize().Width / 2u) : 32;
		const int right = center + faderHalfWidth + gap;
		x = right + columnWidth <= static_cast<int>(viewport.Width) ? right : center - faderHalfWidth - gap - columnWidth;
		top = std::max(bottom, static_cast<int>(anchor->y));
	}
	const auto availableX = static_cast<int>(viewport.Width) - columnWidth;
	const auto gridExpander = panel.ChannelGrid->ChannelsExpander();
	const auto gridSpace = gridExpander->Position().X + static_cast<int>(gridExpander->GetSize().Width) + gap;
	const auto minX = mirror && availableX >= gridSpace ? gridSpace : 0;
	x = std::clamp(x, minX, availableX);
	top = std::min(top, static_cast<int>(viewport.Height));
	const auto positionChanged = [&](base::GuiElement& element, utils::Position2d next) {
		if (element.Position() == next) return;
		element.SetPosition(next);
		changed = true;
	};
	positionChanged(panel, {x, top});
	const auto placeButton = [&](base::GuiElement& button, utils::Position2d pos, unsigned int buttonWidth) {
		positionChanged(button, pos);
		if (button.GetSize() != utils::Size2d{buttonWidth, controlHeight}) button.SetSize({buttonWidth, controlHeight});
	};
	const int arrowY = -static_cast<int>(expander.Height);
	positionChanged(*panel.Collapser, {(columnWidth - static_cast<int>(expander.Width)) / 2, arrowY});
	const auto rowY = arrowY - gap - static_cast<int>(controlHeight);
	const auto store = std::min(storeWidth, width / 3u);
	const auto mode = width - store - std::min(width - store, static_cast<unsigned int>(gap));
	placeButton(*panel.Mode, {0, rowY}, mode);
	placeButton(*panel.Store, {static_cast<int>(width - store), rowY}, store);
	const auto labelY = rowY - gap - static_cast<int>(labelHeight);
	const auto socketSize = panel.ChannelSocket->GetSize();
	const auto labelInset = std::min(width / 2u, gap + socketSize.Width / 2u);
	positionChanged(*panel.Channel, {static_cast<int>(labelInset), labelY});
	const auto labelWidth = width - 2u * labelInset;
	if (panel.Channel->GetSize().Width != labelWidth) panel.Channel->SetSize({labelWidth, labelHeight});
	positionChanged(*panel.ChannelSocket, {gap, labelY + (static_cast<int>(labelHeight) - static_cast<int>(socketSize.Height)) / 2});
	const auto templateTop = labelY - gap;
	positionChanged(*panel.Template, {0, templateTop});
	panel.Template->SetViewport(viewport);
	if (panel.Template->GetSize().Width != width) panel.Template->Layout(width, 0, {}, {});
	panel.Template->SetBottomInset(static_cast<unsigned int>(feedbackInset) + legacyClearance);
	if (panel.Live->IsVisible())
	{
		const auto legacyTop = panel.Expanded ? templateTop - static_cast<int>(panel.Template->BottomExtension()) : arrowY;
		positionChanged(*panel.Live, {0, legacyTop - gap - static_cast<int>(labelHeight)});
		panel.Live->SetViewport(viewport);
		if (panel.Live->GetSize().Width != width) panel.Live->Layout(width, 0, {}, {});
	}
	if (const auto former = panel.ChannelSource.lock(); former != source)
	{
		if (former) former->SetTemplateCable({});
		panel.ChannelSource = source;
		if (source && source == ordinary && source->ChannelsCollapsed()) source->SetChannelsCollapsed(false);
		changed = true;
	}
	if (panel.ChannelGrid->IsVisible() != mirror) panel.ChannelGrid->SetVisible(mirror);
	if (mirror)
	{
		GuiVstRack::Model model;
		model.OwnerId = station->Id();
		model.Editable = _AvailableLocked({station, {}, {}}) && !_busy;
		model.ShowStructureControls = false;
		for (const auto& button : panel.ChannelSelection) button->SetEnabled(model.Editable);
		source->Update(std::move(model), {});
		source->SetAllowedMidiChannels(station->AllowedMidiChannels());
		const auto gridHeight = static_cast<int>(source->ChannelsPanel()->GetSize().Height) + StationRackPanel::GridHeadingHeight;
		const auto left = x - gridSpace;
		const auto gridX = std::max(0, left);
		const auto footer = static_cast<int>(GuiRack::MidiSelectionFooterHeight);
		const auto gridTop = left >= 0 ? top : top + gridHeight + footer + gap;
		const auto minGridBottom = GuiStyle::StatusBarHeight + footer;
		const auto gridBottom = std::clamp(gridTop - gridHeight, minGridBottom,
			std::max(minGridBottom, static_cast<int>(viewport.Height) - gridHeight));
		positionChanged(*source, {gridX - x, gridBottom - top});
		source->SetViewport(viewport);
	}
	if (source)
	{
		const auto& active = *station->LiveRacks().ActiveRackTemplate();
		const auto point = panel.ChannelSocket->GlobalPosition() +
			utils::Position2d{static_cast<int>(socketSize.Width / 2u), static_cast<int>(socketSize.Height / 2u)};
		source->SetTemplateCable(GuiVstRack::TemplateCable{{active.Configuration.Entries.front().GroupId,
			station->LiveRacks().ActiveRackTemplateRevision(), active.Configuration.Channel}, point, mirror},
			[submit = panel.Submit, weak = panel.Station](GuiVstRack::TemplateChannel channel) {
				submit({weak, TemplateEdit::Channel, {}, {}, std::move(channel)});
			});
	}
	return changed;
}

void VstRackControls::_PresentLiveLocked(const std::shared_ptr<engine::Station>& station, base::SelectDepth depth, GuiVstRack& view)
{
	GuiVstRack::Model model;
	model.OwnerId = station->Id() + "-live-" + std::to_string(depth);
	model.ShowStructureControls = false;
	model.Heading = depth == base::DEPTH_LOOP ? "Live Loop racks" : "Live LoopTake racks";
	std::vector<std::string> identities;
	const auto page = view.PageOffset();
	if (depth != base::DEPTH_STATION)
	{
		for (const auto& group : station->LiveRacks().LiveRackGroups(depth))
		{
			const auto prefix = "Ch " + std::to_string(group.Configuration.Channel) + "  ";
			for (std::size_t index = 0u; index < group.Configuration.Entries.size(); ++index)
			{
				const auto ordinal = model.TotalSlots++;
				if (ordinal < page || ordinal >= page + engine::Station::MaxRackPlugins) continue;
				auto slot = _GroupSlot(group.Configuration.Entries, group.Chain, index);
				const bool open = slot.Plugin && _host.Editors.IsVstEditorOpen(slot.Plugin);
				identities.push_back(slot.Identity);
				GuiVstRack::Slot row{std::move(slot), open};
				row.Prefix = prefix;
				model.Slots.push_back(std::move(row));
			}
		}
	}
	model.Editable = _AvailableLocked({station, {}, {}}) && !_busy;
	view.SetVisible(model.TotalSlots != 0u);
	view.Update(std::move(model), [this, life = std::weak_ptr<int>(_lifetime), weak = std::weak_ptr<engine::Station>(station),
		depth, identities = std::move(identities), page](GuiVstRack::Command command) {
		if (life.expired() || _busy || _intent || _templateIntent || _confirmation || command.Ordinal < page) return;
		const auto index = command.Ordinal - page;
		if (index >= identities.size() || identities[index] != command.Identity) return;
		if (auto station = weak.lock())
			_intent = Intent{{station, {}, {}, command.Identity, depth}, command.Modifiers, std::move(command)};
	});
}

void VstRackControls::_PresentTemplateLocked(const std::shared_ptr<engine::Station>& station, StationRackPanel& panel)
{
	const bool editable = _AvailableLocked({station, {}, {}}) && !_busy;
	panel.Collapser->SetToggleState(panel.Expanded ? GuiToggleParams::TOGGLE_ON : GuiToggleParams::TOGGLE_OFF, true);
	panel.Collapser->SetEnabled(editable);
	const auto& modes = StationRackPanel::Modes;
	const auto selected = static_cast<int>(std::find(modes.begin(), modes.end(), station->LiveRacks().RackMode()) - modes.begin());
	if (panel.Mode->SelectedIndex() != selected) panel.Mode->SetSelectedIndex(selected);
	panel.Mode->SetVisible(panel.Expanded);
	panel.Mode->SetEnabled(editable);
	panel.Channel->SetVisible(panel.Expanded);
	const auto& active = station->LiveRacks().ActiveRackTemplate();
	const auto channel = active && active->Chain ? active->Configuration.Channel : 0u;
	panel.ChannelSocket->SetVisible(panel.Expanded && station->LiveRacks().ActiveRackHasMidiInstrument());
	panel.Channel->SetString(channel ? "MIDI ch " + std::to_string(channel) : "No live MIDI channel");
	panel.Store->SetVisible(panel.Expanded);
	panel.Store->SetEnabled(editable && active && active->Chain);
	panel.Template->SetVisible(panel.Expanded);
	if (!panel.Expanded) return;

	GuiVstRack::Model model;
	model.OwnerId = station->Id() + "-template";
	model.Revision = station->LiveRacks().ActiveRackTemplateRevision();
	model.Editable = editable;
	model.ShowMidiChannels = false;
	if (active)
	{
		model.TotalSlots = active->Configuration.Entries.size();
		const auto page = panel.Template->PageOffset();
		for (auto index = page; index < std::min(model.TotalSlots, page + engine::Station::MaxRackPlugins); ++index)
		{
			auto slot = _GroupSlot(active->Configuration.Entries, active->Chain, index);
			const bool open = slot.Plugin && _host.Editors.IsVstEditorOpen(slot.Plugin);
			model.Slots.push_back({std::move(slot), open});
		}
	}
	panel.Template->Update(std::move(model), [submit = panel.Submit, weak = panel.Station](GuiVstRack::Command command) {
		using Kind = GuiVstRack::Command::Kind;
		switch (command.Operation)
		{
		case Kind::Append: submit({weak, TemplateEdit::Add, std::move(command)}); break;
		case Kind::Slot: submit({weak, TemplateEdit::Slot, std::move(command)}); break;
		case Kind::Move: submit({weak, TemplateEdit::Move, std::move(command)}); break;
		case Kind::WriteTemplate: submit({weak, TemplateEdit::Store, std::move(command)}); break;
		case Kind::ToggleAudio: submit({weak, TemplateEdit::Audio, std::move(command)}); break;
		case Kind::ToggleMidi: submit({weak, TemplateEdit::Midi, std::move(command)}); break;
		default: break;
		}
	});
}

void VstRackControls::_PumpTemplateEditor(const TemplateIntent& intent)
{
	const auto station = intent.Station.lock();
	const Target target{station, {}, {}};
	std::shared_ptr<StationRackPanel> panel;
	std::shared_ptr<vst::VstChain> chain;
	std::vector<io::JamFile::VstEntry> entries;
	std::string stationLabel;
	std::uint64_t revision = 0u;
	bool modeChanged = false;
	bool channelChanged = false;
	std::string channelFeedback;
	const auto& command = intent.Slot;
	{
		std::scoped_lock lock(_host.Mutex);
		if (!_AvailableLocked(target)) return;
		const auto found = std::find_if(_stationPanels.begin(), _stationPanels.end(), [&](const auto& current) {
			return current->Station.lock() == station;
		});
		if (found == _stationPanels.end()) return;
		panel = *found;
		if (intent.Edit == TemplateEdit::Open)
		{
			panel->Expanded = !panel->Expanded;
			if (!panel->Expanded) panel->Mode->Close();
			return;
		}
		if (!panel->Expanded) return;
		if (intent.Edit == TemplateEdit::SelectAllMidiChannels || intent.Edit == TemplateEdit::SelectNoMidiChannels)
		{
			if (panel->ChannelGrid->IsPresented() && !panel->ChannelGrid->ChannelsCollapsed())
				station->GetGuiRack()->SelectAllMidiChannels(intent.Edit == TemplateEdit::SelectAllMidiChannels);
			return;
		}
		if (intent.Edit == TemplateEdit::Mode)
		{
			modeChanged = intent.Mode && station->LiveRacks().SetRackMode(*intent.Mode);
		}
		else if (intent.Edit == TemplateEdit::Channel && intent.Channel)
		{
			const auto& channel = *intent.Channel;
			channelChanged = station->LiveRacks().SetActiveRackTemplateChannel(channel.GroupId, channel.Revision, channel.Channel);
			channelFeedback = station->Name() + " | " + (channelChanged ?
				"VST template on MIDI ch " + std::to_string(channel.Channel) + "." : station->LiveRacks().RackTemplateDiagnostic());
		}
		else
		{
			revision = station->LiveRacks().ActiveRackTemplateRevision();
			if (intent.Edit != TemplateEdit::Store && command.Revision != revision) return;
			stationLabel = station->Name();
			if (const auto& active = station->LiveRacks().ActiveRackTemplate())
			{
				chain = active->Chain;
				entries = active->Configuration.Entries;
			}
		}
	}
	if (intent.Edit == TemplateEdit::Mode)
	{
		if (modeChanged) _host.Commit();
		return;
	}
	if (intent.Edit == TemplateEdit::Channel)
	{
		if (channelChanged) _host.Commit();
		if (!channelFeedback.empty()) _Feedback(std::move(channelFeedback));
		return;
	}

	const auto feedback = [&](std::string message) { _Feedback(stationLabel + " | " + std::move(message)); };
	const auto current = [&] {
		const auto& active = station->LiveRacks().ActiveRackTemplate();
		return _AvailableLocked(target) && station->LiveRacks().ActiveRackTemplateRevision() == revision &&
			(active ? active->Chain : nullptr) == chain &&
			std::find(_stationPanels.begin(), _stationPanels.end(), panel) != _stationPanels.end();
	};
	if (intent.Edit == TemplateEdit::Store)
	{
		if (!chain || !vst::RackState::CaptureEntries(*chain, entries, vst::RackState::StateCapture::RackCopy))
		{
			feedback("Could not read the active template settings. Check that its plugins are ready and retry Store.");
			return;
		}
		bool stored = false;
		{
			std::scoped_lock lock(_host.Mutex);
			stored = current() && station->LiveRacks().SetRackTemplate(std::move(entries));
		}
		feedback(stored ? "VST template stored." : "The active rack changed. Retry Store.");
		return;
	}

	const bool adding = intent.Edit == TemplateEdit::Add;
	const auto ordinal = command.Ordinal;
	if (adding ? entries.size() >= engine::Station::MaxRackPlugins :
		ordinal >= entries.size() || entries[ordinal].Id != command.Identity) return;
	const auto plugin = !adding && chain ? chain->GetPlugin(ordinal) : nullptr;
	const bool removing = intent.Edit == TemplateEdit::Slot && (command.Modifiers & base::Action::MODIFIER_ALT);
	if (intent.Edit == TemplateEdit::Slot && !removing && plugin)
	{
		const bool opened = _host.Editors.ToggleVstEditorForPlugin(plugin);
		bool retained = false;
		{
			std::scoped_lock lock(_host.Mutex);
			retained = current();
		}
		if (!retained) _host.Editors.CloseVstEditorForPlugin(plugin);
		else if (!opened) feedback("The template plugin editor could not be opened.");
		return;
	}

	// Preserve live flags when editing the ordered rack. Saved blobs are read
	// only by Store and by the engine when it needs a new processor.
	for (std::size_t index = 0; chain && index < entries.size(); ++index)
		if (const auto old = chain->GetPlugin(index))
		{
			entries[index].Bypass = old->IsBypassed();
			entries[index].AudioEnabled = old->AudioEnabled();
			entries[index].MidiEnabled = old->MidiEnabled();
		}

	if (adding)
	{
		const auto path = _host.PickPlugin ? _host.PickPlugin() : utils::PickFile(L"Add template VST");
		if (path.empty()) return;
		io::JamFile::VstEntry entry;
		entry.Path = utils::EncodeUtf8(path);
		entries.push_back(std::move(entry));
	}
	else if (removing)
	{
		entries.erase(entries.begin() + ordinal);
	}
	else if (intent.Edit == TemplateEdit::Move)
	{
		const auto to = command.Move.Target;
		if (to >= entries.size() || to == ordinal) return;
		const auto first = entries.begin();
		if (ordinal < to) std::rotate(first + ordinal, first + ordinal + 1u, first + to + 1u);
		else std::rotate(first + to, first + ordinal, first + ordinal + 1u);
	}
	else if (intent.Edit == TemplateEdit::Audio || intent.Edit == TemplateEdit::Midi)
	{
		if (!plugin || !plugin->HasMidiOutput()) return;
		auto& entry = entries[ordinal];
		if (intent.Edit == TemplateEdit::Audio) entry.AudioEnabled = !entry.AudioEnabled;
		else entry.MidiEnabled = !entry.MidiEnabled;
	}

	std::shared_ptr<vst::RackGroupLoadResult> result;
	std::string failure;
	{
		std::scoped_lock lock(_host.Mutex);
		if (current())
		{
			result = station->LiveRacks().EditActiveRackTemplate(std::move(entries));
			failure = station->LiveRacks().RackTemplateDiagnostic();
		}
	}
	if (!result)
	{
		feedback(failure.empty() ? "The active rack changed. Retry the edit." : std::move(failure));
		return;
	}
	_templateLoads.push_back({station, std::move(result), 0u, false, removing ? plugin : nullptr});
	_host.Commit();
}

void VstRackControls::_PumpGroup(const Intent& intent)
{
	using Kind = GuiVstRack::Command::Kind;
	const auto& target = intent.Owner;
	const auto valid = [&] { return _AvailableLocked(target); };
	if (intent.RackCommand->Operation == Kind::ToggleAudio || intent.RackCommand->Operation == Kind::ToggleMidi)
		return _PumpStream(intent, valid);
	if (intent.RackCommand->Operation != Kind::Slot) return;
	if (intent.Modifiers & base::Action::MODIFIER_ALT)
	{
		if (!target.LiveDepth) return;
		vst::VstRackSlot slot;
		{
			std::scoped_lock lock(_host.Mutex);
			if (valid()) slot = _SlotLocked(target);
		}
		if (!slot.GroupId.empty())
			_RequestConfirmation(intent, std::move(slot), 0u, "Remove live VST rack",
				"Remove this live rack and free its MIDI channel?", "Remove rack");
		return;
	}
	std::shared_ptr<vst::IVstPlugin> plugin;
	{
		std::scoped_lock lock(_host.Mutex);
		if (valid()) plugin = _SlotLocked(target).Plugin;
	}
	if (!plugin) { _Feedback("The rack plugin is unavailable."); return; }
	const bool opened = _host.Editors.ToggleVstEditorForPlugin(plugin);
	bool owned = false;
	{
		std::scoped_lock lock(_host.Mutex);
		owned = valid() && _SlotLocked(target).Plugin == plugin;
	}
	if (!owned) _host.Editors.CloseVstEditorForPlugin(plugin);
	else if (!opened) _Feedback("The rack is playable. Its editor could not be opened.");
}

void VstRackControls::_PumpTemplateWrite(const Intent& intent)
{
	const auto& owner = intent.Owner;
	const auto resolve = [&]() {
		if (!_AvailableLocked(owner)) return std::vector<vst::VstRackSlot>{};
		const auto revision = owner.Loop ? owner.Loop->RackRevision() : owner.Take ? owner.Take->RackRevision() : owner.Station->RackRevision();
		if (!owner.LiveDepth && revision != intent.RackCommand->Revision) return std::vector<vst::VstRackSlot>{};
		auto slots = _SlotsLocked(owner);
		const auto found = std::find_if(slots.begin(), slots.end(), [&](const auto& slot) { return slot.Identity == owner.PluginId; });
		if (found == slots.end()) return std::vector<vst::VstRackSlot>{};
		const auto groupId = found->GroupId;
		std::erase_if(slots, [&](const auto& slot) { return slot.GroupId != groupId; });
		return slots;
	};
	std::vector<vst::VstRackSlot> source;
	{
		std::scoped_lock lock(_host.Mutex);
		source = resolve();
	}
	auto chain = std::make_shared<vst::VstChain>();
	std::vector<io::JamFile::VstEntry> entries;
	for (const auto& slot : source)
	{
		io::JamFile::VstEntry entry;
		entry.Id = slot.Identity;
		entry.GroupId = slot.GroupId;
		entry.Path = utils::EncodeUtf8(slot.Path);
		entries.push_back(std::move(entry));
		chain->AddSlot(slot.Plugin, slot.GroupId);
	}
	if (source.empty() || !vst::RackState::CaptureEntries(*chain, entries, vst::RackState::StateCapture::RackCopy))
	{
		_Feedback("Rack state could not be captured. Check that its plugins are ready and retry.");
		return;
	}
	bool changed = false;
	std::string stationName;
	{
		std::scoped_lock lock(_host.Mutex);
		const auto current = resolve();
		if (source.size() == current.size() && std::equal(source.begin(), source.end(), current.begin(),
			[](const auto& before, const auto& after) { return before.Identity == after.Identity && before.Plugin == after.Plugin; }))
		{
			changed = owner.Station->LiveRacks().SetRackTemplate(std::move(entries));
			stationName = owner.Station->Name();
		}
	}
	if (changed)
	{
		_Feedback("Rack template saved to " + stationName + ".");
		_host.Commit();
	}
	else _Feedback("Rack changed while capturing its template. Retry the gesture.");
}

void VstRackControls::_PresentStationLocked(const std::shared_ptr<engine::Station>& station)
{
	const auto rack = station->GetGuiRack();
	const auto control = rack ? rack->VstRack() : nullptr;
	if (!control || !control->IsPresented()) return;
	GuiVstRack::Model model;
	model.OwnerName = station->Name();
	model.OwnerId = station->Id();
	model.TotalSlots = station->RackSlotCount(); model.Revision = station->RackRevision();
	model.Editable = _AvailableLocked({station, {}, {}}) && !_busy;
	model.Inactive = station->RackInactive(); model.Suspended = station->RackLatencySuspended();
	model.Diagnostic = station->MidiRoutingDiagnostic().empty() ? station->RackDiagnostic() : station->MidiRoutingDiagnostic();
	_FreezeModel({station}, model);
	if (!model.Inactive) model.ChannelRoutes = station->MidiChannelRoutes();
	for (auto slot : station->GetVstRackSlots(control->PageOffset()))
	{
		const bool open = slot.Plugin && _host.Editors.IsVstEditorOpen(slot.Plugin);
		model.Slots.push_back({std::move(slot), open});
	}
	control->Update(std::move(model), [this, life = std::weak_ptr<int>(_lifetime), weak = std::weak_ptr<engine::Station>(station)](GuiVstRack::Command command) {
		if (life.expired() || _busy || _intent || _confirmation) return;
		if (auto owner = weak.lock())
		{
			Target target{std::move(owner), {}, {}, command.Identity};
			_intent = Intent{std::move(target), command.Modifiers, std::move(command)};
		}
	});
}

void VstRackControls::_PumpStation(const Intent& intent)
{
	const auto command = *intent.RackCommand;
	const auto station = intent.Owner.Station;
	const auto rack = station->GetGuiRack()->VstRack();
	using Kind = GuiVstRack::Command::Kind;
	const auto report = [&](const std::string& message) { if (rack) rack->SetFeedback(message); _ShowError(utils::DecodeUtf8(message)); };
	const auto valid = [&] { return _AvailableLocked(intent.Owner) && station->RackRevision() == command.Revision; };
	if (command.Operation == Kind::ToggleAudio || command.Operation == Kind::ToggleMidi)
		return _PumpStream(intent, valid);
	const auto show = [&](const std::string& message) {
		const auto text = utils::DecodeUtf8(message);
		_ShowError(text);
	};
	vst::VstRackSlot slot;
	bool inactive = false;
	{
		std::scoped_lock lock(_host.Mutex);
		if (!valid()) { report("Rack changed; retry the gesture."); return; }
		inactive = station->RackInactive();
		if (command.Operation == Kind::Slot && !station->RackInactive())
		{
			slot = _SlotLocked(intent.Owner);
			if (slot.Identity != command.Identity) { report("This slot is no longer available."); return; }
		}
	}
	if (command.Operation == Kind::Move)
	{
		bool changed = false;
		{ std::scoped_lock lock(_host.Mutex); if (valid()) changed = station->MoveVstSlot(command.Move); }
		if (changed) _host.Commit(); else report("Rack changed or move is invalid; retry the gesture.");
		return;
	}
	if (command.Operation == Kind::Diagnostic)
	{
		std::string message;
		{ std::scoped_lock lock(_host.Mutex); message = station->MidiRoutingDiagnostic().empty() ? station->RackDiagnostic() : station->MidiRoutingDiagnostic(); }
		if (message.empty() && rack) message = rack->Feedback();
		if (!message.empty()) show(message);
		return;
	}
	if (command.Operation == Kind::Append && (command.Modifiers & base::Action::MODIFIER_ALT)) return;
	if (command.Operation == Kind::ClearInactiveRoutes)
	{
		_RequestConfirmation(intent,slot,command.Revision,"Station rack",
			"Clear saved live MIDI cables? Channels return to Broadcast. Plugin entries, state and recorded MIDI routes are preserved.","Clear MIDI");
		return;
	}
	if (command.Operation == Kind::Routes ||
		command.Operation == Kind::Recover || command.Operation == Kind::ClearInactiveRoutes)
	{
		bool changed = false; std::string failure;
		std::string stationName;
		{
			std::scoped_lock lock(_host.Mutex);
			stationName = station->Name();
			if (!valid()) failure = "Rack changed. Retry the cable edit.";
			else
			{
				switch (command.Operation)
				{
				case Kind::Routes: changed = station->SetMidiChannelRoutes(command.ChannelRoutes, command.Revision); break;
				case Kind::Recover: changed = station->RecoverRack(command.Revision); break;
				case Kind::ClearInactiveRoutes: changed = station->ClearInactiveRackRoutes(command.Revision); break;
				default: break;
				}
				if (!changed)
				{
					if (command.Operation == Kind::Routes) failure = station->LiveRacks().RackTemplateDiagnostic();
					if (failure.empty()) failure = station->RackDiagnostic();
				}
			}
		}
		if (changed) _host.Commit();
		else if (command.Operation == Kind::Routes)
			_Feedback(stationName + " | " + (failure.empty() ? "Cable edit rejected. Check plugin roles and capacity." : failure));
		else report(failure.empty() ? "Rack edit rejected. Check plugin roles and capacity." : failure);
		return;
	}
	if (command.Operation == Kind::Slot && (command.Modifiers & base::Action::MODIFIER_ALT))
	{
		_RequestConfirmation(intent,slot,command.Revision,"Remove VST",
			"Remove this VST slot? The other plugins stay in their chain.","Remove VST");
		return;
	}
	if (command.Operation == Kind::Slot && (slot.Pending || inactive)) return;
	if (slot.Plugin && !slot.Failed)
	{
		const bool opened = _host.Editors.ToggleVstEditorForPlugin(slot.Plugin);
		bool stillOwned = false;
		{
			std::scoped_lock lock(_host.Mutex);
			stillOwned = valid() && _SlotLocked(intent.Owner).Plugin == slot.Plugin;
		}
		if (!stillOwned) _host.Editors.CloseVstEditorForPlugin(slot.Plugin);
		else if (!opened) report("The plugin editor could not be opened; click Rack info for details.");
		return;
	}
	auto path = _host.PickPlugin ? _host.PickPlugin() : utils::PickFile(slot.Failed ? L"Retry saved VST slot" : L"Append VST plugin");
	if (path.empty()) return;
	bool changed = false; std::string failure;
	{
		std::scoped_lock lock(_host.Mutex);
		if (!valid()) { report("Rack changed while choosing a plugin; retry."); return; }
		changed = station->LoadManagedVstSlot(path, command.Operation == Kind::Slot ? command.Identity : std::string{},
			command.Operation == Kind::Append);
		if (!changed) failure = station->RackDiagnostic();
		else
		{
			auto target = intent.Owner;
			if (command.Operation == Kind::Append)
			{
				const auto slots = station->GetVstRackSlots();
				if (!slots.empty()) target.PluginId = slots.back().Identity;
			}
			_loads.push_back({std::move(target), std::move(path)});
		}
	}
	if (changed) _host.Commit(); else report(failure.empty() ? "Rack is full or still retiring a removed plugin; retry shortly." : failure);
}

std::optional<actions::ActionResult> gui::VstRackControls::OnKeyboard(const actions::KeyAction& action, base::SelectDepth depth,
	const std::shared_ptr<base::GuiElement>& hovering, const std::vector<std::shared_ptr<engine::Station>>& stations)
{
	if (action.KeyActionType != actions::KeyAction::KEY_UP || !(action.Modifiers & base::Action::MODIFIER_CTRL) ||
		!(action.Modifiers & base::Action::MODIFIER_SHIFT)) return std::nullopt;
	if (action.KeyChar == 69u) return _host.Editors.HandleVstEditorOpen(hovering, depth, stations);
	return std::nullopt;
}

void VstRackControls::_PresentChildLocked(const std::shared_ptr<GuiRack>& rack, const Target& target, const std::string& label)
{
	const auto control = rack->VstRack();
	if (!control || !control->IsPresented()) return;
	GuiVstRack::Model model;
	model.OwnerName = label;
	model.OwnerId = target.Stream ? target.Stream->Id() : target.Loop ? target.Loop->Id() : target.Take->Id();
	model.OwnerScope = target.Loop || target.Stream ? vst::RackMove::Scope::Loop : vst::RackMove::Scope::Take;
	model.Revision = target.Loop ? target.Loop->RackRevision() : target.Take->RackRevision();
	model.Editable = _AvailableLocked(target) && !_busy;
	model.Diagnostic = target.Station->MidiRoutingDiagnostic();
	_FreezeModel(target, model);
	model.RetryCaptureRack = model.Editable && target.Station->LiveRacks().CanRetryCapturedRacks(target.Take);
	if (target.Stream)
	{
		model.ShowStructureControls = false;
		model.ShowMidiChannels = false;
		rack->SetAllowedMidiChannelsCallback({});
		const auto slots = _SlotsLocked(target);
		model.TotalSlots = slots.size();
		for (const auto& slot : slots)
		{
			GuiVstRack::Slot row{slot, slot.Plugin && _host.Editors.IsVstEditorOpen(slot.Plugin)};
			row.Prefix = label + "  ";
			model.Slots.push_back(std::move(row));
		}
		control->Update(std::move(model), [this, life = std::weak_ptr<int>(_lifetime),
			station = std::weak_ptr<engine::Station>(target.Station), take = std::weak_ptr<engine::LoopTake>(target.Take),
			stream = std::weak_ptr<midi::MidiLoop>(target.Stream)](GuiVstRack::Command command) {
			if (life.expired() || _busy || _intent || _templateIntent || _confirmation) return;
			Target owner{station.lock(), take.lock(), {}, command.Identity, {}, stream.lock()};
			if (owner.Station && owner.Take && owner.Stream)
				_intent = Intent{std::move(owner), command.Modifiers, std::move(command)};
		});
		return;
	}
	model.ChannelRoutes = target.Loop ? target.Loop->MidiChannelRoutes() : target.Take->MidiChannelRoutes();
	rack->SetAllowedMidiChannels(target.Loop ? target.Loop->AllowedMidiChannels() : target.Take->AllowedMidiChannels(), true);
	rack->SetAllowedMidiChannelsCallback([this, life = std::weak_ptr<int>(_lifetime),
		station = std::weak_ptr<engine::Station>(target.Station), take = std::weak_ptr<engine::LoopTake>(target.Take),
		loop = std::weak_ptr<engine::Loop>(target.Loop), hasLoop = bool(target.Loop), revision = model.Revision](const std::vector<int>& channels) {
		if (life.expired() || _busy || _intent || _confirmation) return;
		Target owner{station.lock(), take.lock(), loop.lock()};
		if (!owner.Station || !owner.Take || (hasLoop && !owner.Loop)) return;
		GuiVstRack::Command command;
		command.Operation = GuiVstRack::Command::Kind::Channels;
		command.Revision = revision; command.AllowedMidiChannels = channels;
		_intent = Intent{std::move(owner), base::Action::MODIFIER_NONE, std::move(command)};
	});
	const auto slots = target.Loop ? target.Loop->GetVstRackSlots() : target.Take->GetVstRackSlots();
	model.TotalSlots = slots.size();
	for (const auto& slot : slots) model.Slots.push_back({slot, slot.Plugin && _host.Editors.IsVstEditorOpen(slot.Plugin)});
	control->Update(std::move(model), [this, life = std::weak_ptr<int>(_lifetime),
		station = std::weak_ptr<engine::Station>(target.Station), take = std::weak_ptr<engine::LoopTake>(target.Take),
		loop = std::weak_ptr<engine::Loop>(target.Loop), hasLoop = bool(target.Loop)](GuiVstRack::Command command) {
		if (life.expired() || _busy || _intent || _confirmation) return;
		Target owner{station.lock(), take.lock(), loop.lock(), command.Identity};
		if (!owner.Station || !owner.Take || (hasLoop && !owner.Loop)) return;
		_intent = Intent{std::move(owner), command.Modifiers, std::move(command)};
	});
}

void VstRackControls::_PumpStream(const Intent& intent, const std::function<bool()>& valid)
{
	{
		std::scoped_lock lock(_host.Mutex);
		if (!valid()) return;
		const auto slot = _SlotLocked(intent.Owner);
		if (slot.Pending || !slot.Plugin || !slot.Plugin->IsLoaded() || !slot.Plugin->HasMidiOutput()) return;
		if (intent.RackCommand->Operation == GuiVstRack::Command::Kind::ToggleAudio)
			slot.Plugin->SetAudioEnabled(!slot.Plugin->AudioEnabled());
		else
			slot.Plugin->SetMidiEnabled(!slot.Plugin->MidiEnabled());
		const auto& owner = intent.Owner;
		const auto rack = owner.Take ? owner.Take->GetGuiRack() : owner.Station->GetGuiRack();
		if (owner.LiveDepth)
		{
			if (const auto view = LiveView(owner.Station)) view->RefreshStreamLabels();
		}
		else if (const auto control = rack->VstRack()) control->RefreshStreamLabels();
	}
	_host.Commit();
}

void VstRackControls::_PumpChild(const Intent& intent)
{
	const auto command = *intent.RackCommand;
	const auto& owner = intent.Owner;
	using Kind = GuiVstRack::Command::Kind;
	const auto revision = [&] { return owner.Loop ? owner.Loop->RackRevision() : owner.Take->RackRevision(); };
	const auto valid = [&] { return _AvailableLocked(owner) && revision() == command.Revision; };
	if (command.Operation == Kind::RetryCaptureRack)
	{
		bool queued;
		{
			std::scoped_lock lock(_host.Mutex);
			queued = valid() && owner.Station->LiveRacks().RetryCapturedRacks(owner.Take);
		}
		if (queued)
		{
			_Feedback("Retrying the recorded VST rack.");
			_host.Commit();
		}
		return;
	}
	if (command.Operation == Kind::ToggleAudio || command.Operation == Kind::ToggleMidi)
		return _PumpStream(intent, valid);
	vst::VstRackSlot slot;
	{
		std::scoped_lock lock(_host.Mutex);
		if (!valid()) return;
		slot = _SlotLocked(owner);
	}
	if (command.Operation == Kind::Move)
	{
		bool changed = false;
		{ std::scoped_lock lock(_host.Mutex); if (valid()) changed = owner.Loop ? owner.Loop->MoveVstSlot(command.Move) : owner.Take->MoveVstSlot(command.Move); }
		if (changed) _host.Commit();
		return;
	}
	if (command.Operation == Kind::Diagnostic)
	{
		std::string message;
		{ std::scoped_lock lock(_host.Mutex); if (valid()) message = owner.Station->MidiRoutingDiagnostic(); }
		if (!message.empty()) _ShowError(utils::DecodeUtf8(message));
		return;
	}
	if (command.Operation == Kind::Channels || command.Operation == Kind::Routes)
	{
		bool changed = false;
		std::string feedback;
		{
			std::scoped_lock lock(_host.Mutex);
			if (!valid()) return;
			if (command.Operation == Kind::Channels)
			{
				if (owner.Loop) owner.Loop->SetAllowedMidiChannels(command.AllowedMidiChannels);
				else owner.Take->SetAllowedMidiChannels(command.AllowedMidiChannels);
				changed = true;
			}
			else
			{
				const auto& before = owner.Loop ? owner.Loop->MidiChannelRoutes() : owner.Take->MidiChannelRoutes();
				for (auto channel = 0u; channel < command.ChannelRoutes.size(); ++channel)
				{
					const auto& next = command.ChannelRoutes[channel].PluginIds;
					if (!next.empty() && next != before[channel].PluginIds && owner.Station->LiveRacks().TemplateChannelReserved(channel))
					{
						feedback = owner.Station->Name() + " | The active VST template reserves MIDI ch " + std::to_string(channel + 1u) + ".";
						break;
					}
				}
				if (feedback.empty())
					changed = owner.Loop ? owner.Loop->SetMidiChannelRoutes(command.ChannelRoutes, command.Revision)
						: owner.Take->SetMidiChannelRoutes(command.ChannelRoutes, command.Revision);
			}
		}
		if (changed) _host.Commit();
		else if (!feedback.empty()) _Feedback(std::move(feedback));
		else if (const auto view = owner.Take->GetGuiRack()->VstRack()) view->SetFeedback("Rack edit rejected; retry after the rack finishes changing.");
		return;
	}
	if (command.Operation != Kind::Slot && command.Operation != Kind::Append) return;
	if (command.Operation == Kind::Slot && (slot.Identity != command.Identity || slot.Pending)) return;
	if (command.Modifiers & base::Action::MODIFIER_ALT)
	{
		if (command.Operation == Kind::Slot) _RequestConfirmation(intent, slot, command.Revision, "Remove VST", "Remove this VST slot?", "Remove VST");
		return;
	}
	if (slot.Plugin && command.Operation == Kind::Slot)
	{
		const bool opened = _host.Editors.ToggleVstEditorForPlugin(slot.Plugin);
		bool owned = false;
		{ std::scoped_lock lock(_host.Mutex); owned = valid() && _SlotLocked(owner).Plugin == slot.Plugin; }
		if (!owned) _host.Editors.CloseVstEditorForPlugin(slot.Plugin);
		else if (!opened) _ShowError(L"The plugin editor could not be opened.");
		return;
	}
	auto path = _host.PickPlugin ? _host.PickPlugin() : utils::PickFile(L"Choose VST plugin");
	if (path.empty()) return;
	bool changed = false;
	Target loadOwner = owner;
	{
		std::scoped_lock lock(_host.Mutex);
		if (!valid()) return;
		if (command.Operation == Kind::Append)
		{
			const auto slots = owner.Loop ? owner.Loop->GetVstRackSlots() : owner.Take->GetVstRackSlots();
			if (slots.size() >= vst::RackState::MaxRackPlugins) return;
			loadOwner.PluginId = owner.Loop ? owner.Loop->LoadVstPlugin(path) : owner.Take->LoadVstPlugin(path);
			changed = !loadOwner.PluginId.empty();
		}
		else changed = _LoadLocked(owner, path);
	}
	if (changed) { _loads.push_back({std::move(loadOwner), std::move(path)}); _host.Commit(); }
}
