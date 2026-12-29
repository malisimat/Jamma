#include "FxPanel.h"
#include "../midi/MidiRouter.h"
#include "../utils/PathUtils.h"
#include "../utils/StringUtils.h"

using namespace gui;

std::shared_ptr<GuiButton> FxPanel::_Button(std::string text, int x, int y, unsigned int width)
{
	auto params = GuiButtonParams::PanelButton(width);
	params.Text = std::move(text);
	params.TextEllipsize = true;
	params.DispatchCommand = true;
	auto button = std::make_shared<GuiButton>(params);
	button->SetPosition({x, y});
	_children.push_back(button);
	return button;
}

std::shared_ptr<GuiSlider> FxPanel::_Slider(unsigned int index, int x)
{
	auto params = GuiSliderParams::PanelHorizontal("yellow", 152u);
	params.Index = index;
	auto slider = std::make_shared<GuiSlider>(params);
	slider->SetPosition({x, -38});
	_children.push_back(slider);
	return slider;
}

FxPanel::FxPanel(VstRackControls::Host host, audio::AudioHost& audio, midi::PerformanceKnobs& knobs) :
	GuiElement(base::GuiElementParams{}), _host(std::move(host)), _audio(audio), _knobs(knobs)
{
	_toggle = _Button("FX A", 0, 0, 94);
	_confirm = _Button("Confirm 100% wet", 98, 0, 212);
	_zero = _Button("Zero send", 314, -38, 114);
	_status = _Button("Send / Return", 0, -76, 428);
	_send = _Slider(0, 0);
	_trim = _Slider(1, 156);
	_activity = _Button("Sending: none", 0, 116, 600);
	_kill = _Button("Kill FX", 314, 0, 114);
	for (unsigned int i = 0; i < 4; ++i)
	{
		const auto x = static_cast<int>(i) * 152;
		_jobs[i] = _Button("Off", x, 78, 148);
		_controls[i] = _Slider(2 + i, x);
		_controls[i]->SetPosition({x, 40});
		_controls[i]->SetSize({148, 34});
	}
	_view = std::make_shared<GuiVstRack>();
	_view->SetPosition({0, -80});
	_view->Layout(310, 0, {}, {});
	_children.push_back(_view);
	SetVisible(false);
}

void FxPanel::_InitReceivers()
{
	for (const auto& child : _children)
		if (child != _view) child->SetReceiver(base::ActionReceiver::shared_from_this());
}

void FxPanel::Reset()
{
	_send->InvalidateUndoHistory();
	_trim->InvalidateUndoHistory();
	_pending.clear();
	_killPending = false;
	_reference.reset();
	_intent.reset();
	_entries.clear();
	_selected.clear();
	++_revision;
	_view->CancelInteraction();
	_view->Update({}, {});
}

actions::ActionResult FxPanel::OnAction(actions::GuiAction action)
{
	if (action.ElementType == actions::GuiAction::ACTIONELEMENT_BUTTON && action.Index == _toggle->Index())
	{
		_open = !_open;
		return {true};
	}
	// Pointer cancellation can arrive with the Scene lock already held.
	// Drain on the next locked presentation, before resolving new selection.
	if (_pending.size() < 256) _pending.push_back(action);
	else _pending.back() = action;
	return {true};
}

void FxPanel::Prefer(const std::shared_ptr<base::GuiElement>& source)
{
	auto item = source;
	while (item && !std::dynamic_pointer_cast<engine::Station>(item)) item = item->Parent();
	_reference = std::dynamic_pointer_cast<engine::Station>(item);
}

void FxPanel::_ApplyLocked(const actions::GuiAction& action)
{
	const auto rack = _audio.Fx.Current();
	if (action.ElementType == actions::GuiAction::ACTIONELEMENT_BUTTON && action.Index == _kill->Index())
	{
		if (rack && rack->Chain->NumPlugins()) { rack->Killed.store(true); rack->Enabled.store(false); }
		for (const auto& station : _host.Stations) if (!station->IsRemote()) station->FxSend.Close();
		_knobs.ResetPickup();
		_killPending = rack && rack->Chain->NumPlugins();
		return;
	}
	if (!_host.EditsEnabled() || _killPending) return;
	if (action.ElementType == actions::GuiAction::ACTIONELEMENT_BUTTON)
	{
		for (unsigned int i = 0; i < 4; ++i) if (action.Index == _jobs[i]->Index())
		{
			using Job = midi::PerformanceKnobs::Job;
			if (action.InputModifiers & base::Action::MODIFIER_CTRL)
			{
				_knobs.UseLastTouch(i, action.InputModifiers & base::Action::MODIFIER_SHIFT,
					action.InputModifiers & base::Action::MODIFIER_ALT);
				_controls[i]->InvalidateUndoHistory();
				return;
			}
			const auto prior = _knobs.Jobs()[i].Kind;
			_open = true;
			const auto& jobs = _knobs.Jobs();
			const auto used = [&](Job kind) { return std::any_of(jobs.begin(), jobs.end(),
				[&](const auto& job) { return job.Kind == kind; }); };
			if (action.InputModifiers & base::Action::MODIFIER_SHIFT)
				_knobs.SetJob(i, {action.InputModifiers & base::Action::MODIFIER_ALT ? Job::Trim : Job::Send});
			else if (prior == Job::Off && used(Job::Send))
				_knobs.SetJob(i, {Job::Trim});
			else
				_knobs.SetJob(i, {prior == Job::Off ? Job::Send : prior == Job::Send && !used(Job::Trim) ? Job::Trim : Job::Off});
			_controls[i]->InvalidateUndoHistory();
			return;
		}
		if (!rack || !rack->Chain->NumPlugins()) return;
		if (action.Index == _confirm->Index()) { rack->Enabled.store(!rack->Enabled.load()); return; }
		if (action.Index == _zero->Index())
			for (const auto& source : _selected) if (auto station = source.lock()) station->FxSend.Set(0.f);
		return;
	}
	if (auto data = std::get_if<actions::GuiAction::GuiDouble>(&action.Data))
	{
		const auto value = static_cast<float>(data->Value);
		if (action.Index >= 2 && action.Index < 6)
			_knobs.Move(action.Index - 2, value, false, 0, midi::MidiRouter::IsAutomationRecordHeld());
		else if (action.Index == 1) _audio.Fx.Trim.Set(value);
		else for (const auto& source : _selected)
			if (auto station = source.lock(); station && !station->MembershipRemoving()) station->FxSend.Set(value);
	}
}

void FxPanel::_ClearTail()
{
	auto& fx = _audio.Fx;
	auto prior = fx.Current();
	const auto revision = _revision;
	if (!prior || (!prior->Quiet.load() && !_audio.CallbackAdmissionIsQuiescent())) return;
	vst::RackGroupLoad load;
	load.Configuration.Entries = _entries;
	const bool captured = vst::RackState::CaptureEntries(*prior->Chain, load.Configuration.Entries);
	load.TargetFormat = {static_cast<float>(prior->Rate), prior->Block, 2};
	if (!captured || !load.PrepareOnUiThread() || !load.PreparedChain->CanProcessProgram())
	{
		if (_host.ShowError) _host.ShowError(L"FX A could not reset. Alt+Shift-click a slot to discard the entire rack.");
		_killPending = false;
		prior->Killed.store(true);
		return;
	}
	{
		std::scoped_lock lock(_host.Mutex);
		if (revision != _revision || prior != fx.Current()) return;
		_killPending = false;
		if (!fx.Publish(load.PreparedChain, prior->Rate, prior->Block)) { prior->Killed.store(true); return; }
		load.Installed = true;
		_knobs.RackChanged();
		++_revision;
	}
	for (std::size_t i = 0; i < prior->Chain->NumPlugins(); ++i)
		_host.Editors.CloseVstEditorForPlugin(prior->Chain->GetPlugin(i));
}

void FxPanel::SelectLocked(base::SelectDepth depth)
{
	for (const auto& action : _pending) _ApplyLocked(action);
	_pending.clear();
	auto previous = std::move(_selected);
	_selected.clear();
	bool routed = true;
	for (const auto& station : _host.Stations)
	{
		if (station->IsRemote() || station->MembershipRemoving()) continue;
		bool selected = depth == base::DEPTH_STATION && station->IsSelected();
		if (depth != base::DEPTH_STATION)
			for (const auto& take : station->GetLoopTakes())
			{
				if (depth == base::DEPTH_LOOPTAKE) selected |= take->IsSelected();
				else
				{
					for (const auto& loop : take->GetLoops()) selected |= loop->IsSelected();
					for (const auto& loop : take->GetMidiLoops()) if (auto model = loop->Model()) selected |= model->IsSelected();
				}
			}
		if (!selected) continue;
		const auto routes = station->SnapshotAudioRoutesForExport();
		routed &= std::any_of(routes.begin(), routes.end(), [](const auto& bus) {
			return std::any_of(bus.begin(), bus.end(), [](auto channel) { return channel < 2; });
		});
		_selected.push_back(station);
	}
	if (const auto reference = _reference.lock())
	{
		const auto item = std::find_if(_selected.begin(), _selected.end(), [&](const auto& s){ return s.lock() == reference; });
		if (item != _selected.end()) std::rotate(_selected.begin(), item, item + 1);
		else _reference.reset();
	}
	_routed = routed;
	_knobs.Select(_selected, routed);
	_changed |= !std::equal(_selected.begin(), _selected.end(), previous.begin(), previous.end(),
		[](const auto& a, const auto& b) { return a.lock() == b.lock(); });
}

void FxPanel::UpdateLocked(base::SelectDepth depth, utils::Size2d viewport, bool visible)
{
	auto& fx = _audio.Fx;
	fx.Collect();
	for (const auto& action : _pending) _ApplyLocked(action);
	_pending.clear();
	if (!visible || !_open)
	{
		_send->InvalidateUndoHistory();
		_trim->InvalidateUndoHistory();
	}
	SetVisible(visible);
	if (!visible) for (auto& slider : _controls) slider->InvalidateUndoHistory();
	SetPosition({12, std::max(40, static_cast<int>(viewport.Height) - 218)});
	const auto rack = fx.Current();
	const auto stream = _audio.GetStreamParams();
	const bool stereo = stream.NumOutputChannels >= 2;
	const bool compatible = !rack || !rack->Chain->NumPlugins() ||
		(rack->Rate == stream.SampleRate && rack->Block == stream.BufSize);
	const bool ready = stereo && compatible && rack && rack->Chain->NumPlugins() && !fx.Fault.load() && !rack->Killed.load() && !_killPending;
	_toggle->SetText(!stereo ? "FX: no 1/2" : fx.Fault.load() ? "FX: fault" : "FX A");
	for (const auto& child : _children)
		if (child == _view || child == _send || child == _trim || child == _zero || child == _confirm)
			child->SetVisible(_open);
	_kill->SetText(_killPending ? "Clearing" : "Kill FX");
	const bool editable = _host.EditsEnabled();
	_confirm->SetEnabled(ready && editable);
	_confirm->SetText(ready && rack->Enabled.load() ? "Mute FX A" : "Confirm 100% wet");
	_trim->SetEnabled(ready && editable);
	_trim->SetValue(fx.Trim.Value(), true);
	SelectLocked(depth);
	const bool changed = std::exchange(_changed, false);
	const bool routed = _routed;
	std::string names, active;
	float first = 0;
	bool mixed = false;
	auto drops = fx.Trim.Drops() + _knobs.Drops;
	for (const auto& item : _selected) if (const auto station = item.lock())
	{
		if (names.empty()) first = station->FxSend.Value();
		else { names += " + "; mixed |= first != station->FxSend.Value(); }
		names += station->Name();
	}
	for (const auto& station : _host.Stations) if (!station->IsRemote())
	{
		drops += station->FxSend.Drops();
		const auto value = station->FxSend.Value();
		if (value > 0.f) active += " " + station->Name() + " " + std::to_string(static_cast<int>(100 * value)) + "%";
	}
	_activity->SetText("Sending:" + (active.empty() ? std::string(" none") : active));
	if (!ready || !editable || changed) _send->InvalidateUndoHistory();
	for (unsigned int i = 0; i < 4; ++i)
	{
		const auto value = _knobs.Value(i);
		_jobs[i]->SetEnabled(editable && !_killPending);
		_jobs[i]->SetText(_knobs.Description(i));
		if (changed || !value || !editable) _controls[i]->InvalidateUndoHistory();
		_controls[i]->SetEnabled(editable && value.has_value() && !_killPending);
		_controls[i]->SetValue(value.value_or(0.f), true);
	}
	if (!ready || !editable) _trim->InvalidateUndoHistory();
	_send->SetEnabled(ready && routed && editable && !_selected.empty());
	_zero->SetEnabled(editable && !_selected.empty());
	_send->SetValue(first, true);
	const auto percent = [](float v) { return std::to_string(static_cast<int>(std::min(10.f, v) * 100.f)) + "%"; };
	_status->SetPosition({0, _open ? -76 : -38});
	_status->SetSize({600, GuiButtonParams::DefaultHeight});
	_status->SetText(rack && rack->Killed.load() && !_killPending ? "Reset failed - Alt+Shift-click slot to discard rack" : !compatible ? "Format changed - Alt-click to remove old slots" :
		!routed ? "Not routed to 1/2" : "Send " + (mixed ? std::string("Mixed") : percent(first)) + " / Return " +
		percent(fx.Trim.Value()) + " | " + (names.empty() ? "Select a Station" : std::to_string(_selected.size()) + " Stations: " + names) +
		" | In " + percent(fx.InputPeak.load()) + " Wet " + percent(fx.ReturnPeak.load()) +
		(fx.ReturnPeak.load() >= 1 ? " CLIP" : "") + (drops ? " drops " + std::to_string(drops) : ""));
	if (!_open) return;
	GuiVstRack::Model model;
	model.OwnerName = model.OwnerId = "FX A";
	model.Heading = "DAC 1/2 - wet only, dry off";
	model.Revision = _revision;
	model.ShowMidiChannels = false;
	model.Editable = editable && stereo;
	model.TotalSlots = _entries.size();
	for (std::size_t i = 0; rack && i < _entries.size(); ++i)
	{
		GuiVstRack::Slot slot;
		slot.Value.Plugin = rack->Chain->GetPlugin(i);
		slot.Value.Identity = _entries[i].Id;
		slot.Value.Path = utils::DecodeUtf8(_entries[i].Path);
		slot.PluginName = slot.Value.Plugin->Name();
		slot.EditorOpen = _host.Editors.IsVstEditorOpen(slot.Value.Plugin);
		if (!i) slot.Prefix = "Wet: ";
		model.Slots.push_back(std::move(slot));
	}
	if (!_knobs.Status.empty() && !_knobs.Setup()) model.Heading = _knobs.Status;
	_view->SetViewport(viewport);
	_view->Update(std::move(model), [this](auto command) { _intent = std::move(command); });
	_view->AppendButton()->SetEnabled(compatible && editable && stereo && _entries.size() < audio::ProgramFx::MaxSlots);
}

void FxPanel::Pump()
{
	if (_killPending) { _intent.reset(); _ClearTail(); return; }
	auto command = std::exchange(_intent, std::nullopt);
	auto& fx = _audio.Fx;
	const auto prior = fx.Current();
	if (prior) prior->Chain->PollPendingChanges();
	if (!command || command->Revision != _revision) return;
	using Kind = GuiVstRack::Command::Kind;
	const auto stream = _audio.GetStreamParams();
	auto entries = _entries;
	auto chain = std::make_shared<vst::VstChain>();
	vst::RackGroupLoad load;
	std::shared_ptr<vst::IVstPlugin> removed;
	if (command->Operation == Kind::Append)
	{
		if ((prior && prior->Killed.load()) || entries.size() >= audio::ProgramFx::MaxSlots || (prior && !entries.empty() &&
			(prior->Rate != stream.SampleRate || prior->Block != stream.BufSize))) return;
		auto path = _host.PickPlugin ? _host.PickPlugin() : utils::PickFile(L"FX A - stereo effect (100% wet)");
		if (path.empty() || command->Revision != _revision) return;
		auto& entry = entries.emplace_back();
		entry.Id = utils::GetGuid();
		entry.Path = utils::EncodeUtf8(path);
		entry.MidiEnabled = false;
		load.Configuration.Entries = entries;
		load.TargetFormat = {static_cast<float>(stream.SampleRate), stream.BufSize, 2};
		if (prior) load.ReuseChain = prior->Chain;
		if (!load.PrepareOnUiThread() || !load.PreparedChain->CanProcessProgram())
		{
			if (_host.ShowError) _host.ShowError(L"FX A requires a stereo effect with zero reported latency.");
			return;
		}
		chain = load.PreparedChain;
	}
	else if (prior && command->Operation == Kind::Move &&
		prior->Rate == stream.SampleRate && prior->Block == stream.BufSize &&
		command->Move.Valid(vst::RackMove::Scope::Station, "FX A", _revision, entries))
		chain = command->Move.Stage(prior->Chain, entries);
	else if (prior && command->Operation == Kind::Slot && command->Ordinal < entries.size() &&
		command->Identity == entries[command->Ordinal].Id)
	{
		auto plugin = prior->Chain->GetPlugin(command->Ordinal);
		if (!(command->Modifiers & base::Action::MODIFIER_ALT))
		{
			_host.Editors.ToggleVstEditorForPlugin(plugin);
			return;
		}
		removed = plugin;
		if (prior->Killed.load())
		{
			if (!(command->Modifiers & base::Action::MODIFIER_SHIFT)) return;
			entries.clear();
		}
		else
		{
		for (std::size_t i = 0; i < entries.size(); ++i)
			if (i != command->Ordinal) chain->AddSlot(prior->Chain->GetPlugin(i));
		entries.erase(entries.begin() + command->Ordinal);
		}
	}
	else return;
	{
		std::scoped_lock lock(_host.Mutex);
		if (!_host.EditsEnabled() || command->Revision != _revision || prior != fx.Current() ||
			_audio.GetStreamParams().StreamRevision != stream.StreamRevision ||
			!fx.Publish(chain, prior && removed ? prior->Rate : stream.SampleRate,
				prior && removed ? prior->Block : stream.BufSize)) return;
		load.Installed = true;
		_knobs.RackChanged();
		_entries = std::move(entries);
		++_revision;
	}
	if (removed && prior->Killed.load())
	{
		for (std::size_t i = 0; i < prior->Chain->NumPlugins(); ++i)
			_host.Editors.CloseVstEditorForPlugin(prior->Chain->GetPlugin(i));
	}
	else if (removed) _host.Editors.CloseVstEditorForPlugin(removed);
}
