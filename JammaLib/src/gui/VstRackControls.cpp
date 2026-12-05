#include "VstRackControls.h"
#include "../utils/PathUtils.h"
#include "../utils/StringUtils.h"
#include <algorithm>
#include <utility>

using namespace gui;

bool VstRackControls::_AvailableLocked(const Target& target) const
{
	if (!_host.EditsEnabled() || !target.Station || target.Station->IsRemote() ||
		target.Station->MembershipRemoving() ||
		std::find(_host.Stations.begin(), _host.Stations.end(), target.Station) == _host.Stations.end()) return false;
	if (!target.Take) return !target.Loop;
	const auto& takes = target.Station->GetLoopTakes();
	if (std::find(takes.begin(), takes.end(), target.Take) == takes.end()) return false;
	if (!target.Loop) return true;
	const auto& loops = target.Take->GetLoops();
	return std::find(loops.begin(), loops.end(), target.Loop) != loops.end();
}

vst::VstRackSlot VstRackControls::_LiveSlot(const engine::Station::LiveRackGroup& group, std::size_t index)
{
	const auto& entry = group.Configuration.Entries[index];
	vst::VstRackSlot slot;
	slot.Path = utils::DecodeUtf8(entry.Path);
	slot.Identity = entry.Id;
	slot.GroupId = entry.GroupId;
	slot.Plugin = group.Chain ? group.Chain->GetPlugin(index) : nullptr;
	slot.Failed = !slot.Plugin;
	return slot;
}

std::vector<vst::VstRackSlot> VstRackControls::_SlotsLocked(const Target& target) const
{
	if (target.LiveDepth)
	{
		std::vector<vst::VstRackSlot> slots;
		for (const auto& group : target.Station->LiveRackGroups(*target.LiveDepth))
			for (std::size_t index = 0u; index < group.Configuration.Entries.size(); ++index)
				slots.push_back(_LiveSlot(group, index));
		return slots;
	}
	if (target.Loop) return target.Loop->GetVstRackSlots();
	if (target.Take) return target.Take->GetVstRackSlots();
	return target.Station->GetVstRackSlots();
}

vst::VstRackSlot VstRackControls::_SlotLocked(const Target& target) const
{
	if (target.LiveDepth)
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
	rack->SetVstControlState(state, available && !_busy);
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

void VstRackControls::UpdateLocked(base::SelectDepth depth)
{
	for (const auto& station : _host.Stations)
	{
		_PresentStationLocked(station);
		for (const auto& take : station->GetLoopTakes())
		{
			auto rack = take->GetGuiRack();
			if (depth != base::DEPTH_LOOP)
			{
				_PresentLocked(rack, {station, take, {}}, "VST");
				continue;
			}
			std::shared_ptr<engine::Loop> selected;
			size_t index = 0, selectedIndex = 0, count = 0;
			for (const auto& loop : take->GetLoops())
			{
				if (loop->IsSelected()) { selected = loop; selectedIndex = index; ++count; }
				++index;
			}
			if (count == 1)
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
	_PresentLiveLocked(depth);
}

void VstRackControls::Pump()
{
	if (_busy) return;
	_busy = true;
	struct BusyRelease { bool& Busy; ~BusyRelease() { Busy = false; } } release{_busy};
	_PumpTemplateLoads();
	std::wstring failure;
	std::vector<std::pair<Target, std::shared_ptr<vst::IVstPlugin>>> readyEditors;
	{
		std::scoped_lock lock(_host.Mutex);
		std::erase_if(_loads, [&](const Target& target) {
			if (!_AvailableLocked(target)) return true;
			const auto completed = _SlotLocked(target);
			if (completed.Pending) return false;
			const auto rolledBack = !target.Take && !target.Loop && !target.PluginId.empty()
				? target.Station->TakeFailedInteractiveVstLoad(target.PluginId) : std::nullopt;
			if (rolledBack || completed.Failed)
				failure = L"Could not load VST:\n" + (rolledBack ? *rolledBack : completed.Path) +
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
	if (!_intent) return;
	const auto intent = std::exchange(_intent, std::nullopt).value();
	if (intent.RackCommand)
	{
		if (intent.RackCommand->Operation == GuiVstRack::Command::Kind::WriteTemplate) _PumpTemplateWrite(intent);
		else if (intent.Owner.LiveDepth) _PumpLive(intent);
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
	const auto path = _host.PickPlugin ? _host.PickPlugin() : utils::PickFile(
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
		_loads.push_back(intent.Owner);
		_host.Commit();
	}
}

void VstRackControls::Reset()
{
	if (_confirmation) { *_confirmation->Decision = false; _confirmation.reset(); }
	_intent.reset();
	_loads.clear();
	_templateLoads.clear();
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
	const auto& station = intent.Owner.Station;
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

bool VstRackControls::HandleTemplateShortcut(const actions::KeyAction& action, base::SelectDepth depth)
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
		else if (auto result = station->InstantiateRackTemplate(depth))
		{
			feedback = prefix + ": loading " + (depth == base::DEPTH_STATION ? "Station" : depth == base::DEPTH_LOOPTAKE ? "live LoopTake" : "live Loop")
				+ " rack on MIDI ch " + std::to_string(result->Channel) + ".";
			_templateLoads.push_back({station, std::move(result), depth, index + 1u});
		}
		else feedback = prefix + ": " + station->RackTemplateDiagnostic();
	}
	_Feedback(std::move(feedback));
	return true;
}

void VstRackControls::_PumpTemplateLoads()
{
	std::vector<TemplateLoad> completed;
	{
		std::scoped_lock lock(_host.Mutex);
		std::erase_if(_templateLoads, [&](const TemplateLoad& load) {
			if (load.Result->State == vst::RackGroupLoadResult::Status::Pending && !load.Station.expired()) return false;
			completed.push_back(load);
			return true;
		});
	}
	for (const auto& load : completed)
	{
		const auto prefix = "Station " + std::to_string(load.StationNumber) + " | "
			+ (load.Depth == base::DEPTH_STATION ? "Station" : load.Depth == base::DEPTH_LOOPTAKE ? "Live LoopTake" : "Live Loop")
			+ " | MIDI ch " + std::to_string(load.Result->Channel);
		const auto station = load.Station.lock();
		if (!station || load.Result->State == vst::RackGroupLoadResult::Status::Failed)
		{
			_Feedback(prefix + ": " + (station ? load.Result->Diagnostic : "Rack load cancelled."));
			continue;
		}
		const auto plugin = load.Result->FirstInstrument.lock();
		Target target{station, {}, {}, plugin ? plugin->StateId() : std::string{},
			load.Depth == base::DEPTH_STATION ? std::nullopt : std::optional{load.Depth}};
		const auto owned = [&] { return plugin && _AvailableLocked(target) && _SlotLocked(target).Plugin == plugin; };
		bool current = false;
		{
			std::scoped_lock lock(_host.Mutex);
			current = owned();
		}
		if (!current) { _Feedback(prefix + ": rack is no longer available."); continue; }
		const bool opened = _host.Editors.OpenVstEditorForPlugin(plugin);
		bool stillOwned = false;
		{
			std::scoped_lock lock(_host.Mutex);
			stillOwned = owned();
		}
		if (!stillOwned) _host.Editors.CloseVstEditorForPlugin(plugin);
		else _Feedback(prefix + (opened ? " ready" : " ready. The instrument editor could not be opened."));
	}
}

void VstRackControls::LayoutLiveView(utils::Size2d viewport, bool visible, utils::Rect2d occupiedRightRail)
{
	_liveView->SetVisible(visible && _hasLiveSlots);
	if (!_liveView->IsVisible()) return;
	const auto right = occupiedRightRail.IsEmpty() ? static_cast<int>(viewport.Width) : occupiedRightRail.Left;
	const auto width = std::min({246u, std::max(64u, viewport.Width / 3u), static_cast<unsigned int>(std::max(1, right - 10))});
	_liveView->SetPosition({std::max(0, right - static_cast<int>(width) - 10),
		std::max(0, static_cast<int>(viewport.Height) - 94)});
	_liveView->SetViewport(viewport);
	if (_liveView->GetSize().Width != width) _liveView->Layout(width, 0, {}, {});
}

void VstRackControls::_PresentLiveLocked(base::SelectDepth depth)
{
	GuiVstRack::Model model;
	model.OwnerId = "live-racks-" + std::to_string(depth);
	model.ShowStructureControls = false;
	model.Heading = depth == base::DEPTH_LOOP ? "Live Loop racks" : "Live LoopTake racks";
	std::vector<Target> targets;
	if (depth != base::DEPTH_STATION)
	{
		unsigned int stationNumber = 0u;
		for (const auto& station : _host.Stations)
		{
			if (!station || !station->IsVisible()) continue;
			++stationNumber;
			if (station->IsRemote() || station->MembershipRemoving()) continue;
			const auto& groups = station->LiveRackGroups(depth);
			for (const auto& group : groups)
			{
				const auto prefix = "S" + std::to_string(stationNumber) + " ch" + std::to_string(group.Configuration.Channel) + "  ";
				for (std::size_t index = 0u; index < group.Configuration.Entries.size(); ++index)
				{
					const auto& entry = group.Configuration.Entries[index];
					const auto ordinal = model.TotalSlots++;
					if (ordinal < _liveView->PageOffset() || ordinal >= _liveView->PageOffset() + engine::Station::MaxRackPlugins) continue;
					auto slot = _LiveSlot(group, index);
					const bool open = slot.Plugin && _host.Editors.IsVstEditorOpen(slot.Plugin);
					GuiVstRack::Slot row{std::move(slot), open};
					row.Prefix = prefix;
					model.Slots.push_back(std::move(row));
					targets.push_back({station, {}, {}, entry.Id, depth});
				}
			}
		}
	}
	model.Editable = _host.EditsEnabled() && !_busy;
	_hasLiveSlots = model.TotalSlots != 0u;
	const auto page = _liveView->PageOffset();
	_liveView->Update(std::move(model), [this, life = std::weak_ptr<int>(_lifetime), targets = std::move(targets), page](GuiVstRack::Command command) {
		if (life.expired() || _busy || _intent || _confirmation || command.Ordinal < page) return;
		const auto index = command.Ordinal - page;
		if (index >= targets.size() || targets[index].PluginId != command.Identity) return;
		_intent = Intent{targets[index], command.Modifiers, std::move(command)};
	});
}

void VstRackControls::_PumpLive(const Intent& intent)
{
	using Kind = GuiVstRack::Command::Kind;
	const auto& target = intent.Owner;
	const auto valid = [&] { return _AvailableLocked(target); };
	if (intent.RackCommand->Operation == Kind::ToggleAudio || intent.RackCommand->Operation == Kind::ToggleMidi)
		return _PumpStream(intent, valid);
	if (intent.RackCommand->Operation != Kind::Slot || (intent.Modifiers & base::Action::MODIFIER_ALT)) return;
	std::shared_ptr<vst::IVstPlugin> plugin;
	{
		std::scoped_lock lock(_host.Mutex);
		if (valid()) plugin = _SlotLocked(target).Plugin;
	}
	if (!plugin) { _Feedback("The live rack plugin is unavailable."); return; }
	const bool opened = _host.Editors.ToggleVstEditorForPlugin(plugin);
	bool owned = false;
	{
		std::scoped_lock lock(_host.Mutex);
		owned = valid() && _SlotLocked(target).Plugin == plugin;
	}
	if (!owned) _host.Editors.CloseVstEditorForPlugin(plugin);
	else if (!opened) _Feedback("The live rack is playable. Its editor could not be opened.");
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
	if (source.empty() || !vst::RackState::CaptureEntries(*chain, entries))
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
			changed = owner.Station->SetRackTemplate(std::move(entries));
			stationName = owner.Station->Name();
		}
	}
	if (changed) _Feedback("Rack template saved to " + stationName + ".");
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
		{
			std::scoped_lock lock(_host.Mutex);
			if (!valid()) { report("Rack changed; retry the gesture."); return; }
			switch (command.Operation)
			{
			case Kind::Routes: changed = station->SetMidiChannelRoutes(command.ChannelRoutes, command.Revision); break;
			case Kind::Recover: changed = station->RecoverRack(command.Revision); break;
			case Kind::ClearInactiveRoutes: changed = station->ClearInactiveRackRoutes(command.Revision); break;
			default: break;
			}
			if (!changed) failure = station->RackDiagnostic();
		}
		if (changed) _host.Commit();
		else report(failure.empty() ? "Rack edit rejected; check plugin roles and capacity." : failure);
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
	const auto path = _host.PickPlugin ? _host.PickPlugin() : utils::PickFile(slot.Failed ? L"Retry saved VST slot" : L"Append VST plugin");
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
			_loads.push_back(std::move(target));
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
	model.OwnerId = target.Loop ? target.Loop->Id() : target.Take->Id();
	model.OwnerScope = target.Loop ? vst::RackMove::Scope::Loop : vst::RackMove::Scope::Take;
	model.Revision = target.Loop ? target.Loop->RackRevision() : target.Take->RackRevision();
	model.Editable = _AvailableLocked(target) && !_busy;
	model.ChannelRoutes = target.Loop ? target.Loop->MidiChannelRoutes() : target.Take->MidiChannelRoutes();
	model.Diagnostic = target.Station->MidiRoutingDiagnostic();
	model.RetryCaptureRack = model.Editable && target.Station->CanRetryCapturedRacks(target.Take);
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
		if (owner.LiveDepth) _liveView->RefreshStreamLabels();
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
			queued = valid() && owner.Station->RetryCapturedRacks(owner.Take);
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
		{
			std::scoped_lock lock(_host.Mutex);
			if (!valid()) return;
			if (command.Operation == Kind::Channels)
			{
				if (owner.Loop) owner.Loop->SetAllowedMidiChannels(command.AllowedMidiChannels);
				else owner.Take->SetAllowedMidiChannels(command.AllowedMidiChannels);
				changed = true;
			}
			else changed = owner.Loop ? owner.Loop->SetMidiChannelRoutes(command.ChannelRoutes, command.Revision)
				: owner.Take->SetMidiChannelRoutes(command.ChannelRoutes, command.Revision);
		}
		if (changed) _host.Commit();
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
	const auto path = _host.PickPlugin ? _host.PickPlugin() : utils::PickFile(L"Choose VST plugin");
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
	if (changed) { _loads.push_back(std::move(loadOwner)); _host.Commit(); }
}
