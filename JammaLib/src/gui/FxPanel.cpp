#include "FxPanel.h"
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

FxPanel::FxPanel(VstRackControls::Host host, audio::AudioHost& audio) :
	GuiElement(base::GuiElementParams{}), _host(std::move(host)), _audio(audio)
{
	_toggle = _Button("FX A", 0, 0, 94);
	_confirm = _Button("Confirm 100% wet", 98, 0, 212);
	_zero = _Button("Zero send", 314, -38, 114);
	_status = _Button("Send / Return", 0, -76, 428);
	_send = _Slider(0, 0);
	_trim = _Slider(1, 156);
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
	const auto rack = _audio.Fx.Current();
	if (!_open || !_confirm->IsEnabled() || !rack || !rack->Chain->NumPlugins()) return {true};
	if (action.ElementType == actions::GuiAction::ACTIONELEMENT_BUTTON && action.Index == _confirm->Index())
	{
		rack->Enabled.store(!rack->Enabled.load());
		return {true};
	}
	float value = 0.f;
	if (action.ElementType == actions::GuiAction::ACTIONELEMENT_SLIDER)
	{
		auto data = std::get_if<actions::GuiAction::GuiDouble>(&action.Data);
		if (!data) return {true};
		value = static_cast<float>(data->Value);
		if (action.Index == 1) { _audio.Fx.Trim.Set(value); return {true}; }
	}
	else if (action.Index != _zero->Index()) return {true};
	for (const auto& source : _selected)
		if (auto station = source.lock(); station && !station->MembershipRemoving()) station->FxSend.Set(value);
	return {true};
}

void FxPanel::UpdateLocked(base::SelectDepth depth, utils::Size2d viewport, bool visible)
{
	auto& fx = _audio.Fx;
	fx.Collect();
	if (!visible || !_open)
	{
		_send->InvalidateUndoHistory();
		_trim->InvalidateUndoHistory();
	}
	SetVisible(visible);
	if (!visible) return;
	SetPosition({12, std::max(40, static_cast<int>(viewport.Height) - 136)});
	const auto rack = fx.Current();
	const auto stream = _audio.GetStreamParams();
	const bool stereo = stream.NumOutputChannels >= 2;
	const bool compatible = !rack || !rack->Chain->NumPlugins() ||
		(rack->Rate == stream.SampleRate && rack->Block == stream.BufSize);
	const bool ready = stereo && compatible && rack && rack->Chain->NumPlugins() && !fx.Fault.load();
	_toggle->SetText(!stereo ? "FX: no 1/2" : fx.Fault.load() ? "FX: fault" : "FX A");
	for (const auto& child : _children) if (child != _toggle) child->SetVisible(_open);
	if (!_open) return;
	const bool editable = _host.EditsEnabled();
	_confirm->SetEnabled(ready && editable);
	_confirm->SetText(ready && rack->Enabled.load() ? "Mute FX A" : "Confirm 100% wet");
	_trim->SetEnabled(ready && editable);
	_trim->SetValue(fx.Trim.Value(), true);
	auto previous = std::move(_selected);
	_selected.clear();
	std::string names;
	float first = 0;
	bool mixed = false, routed = true;
	for (const auto& station : _host.Stations)
	{
		if (station->IsRemote() || station->MembershipRemoving()) continue;
		bool selected = depth == base::DEPTH_STATION && station->IsSelected();
		if (depth != base::DEPTH_STATION)
			for (const auto& take : station->GetLoopTakes()) selected |= take->IsSelected();
		if (!selected) continue;
		const auto routes = station->SnapshotAudioRoutesForExport();
		routed &= std::any_of(routes.begin(), routes.end(), [](const auto& bus) {
			return std::any_of(bus.begin(), bus.end(), [](auto channel) { return channel < 2; });
		});
		if (_selected.empty()) first = station->FxSend.Value();
		else { names += " + "; mixed |= first != station->FxSend.Value(); }
		names += station->Name();
		_selected.push_back(station);
	}
	if (!ready || !editable || !std::equal(_selected.begin(), _selected.end(), previous.begin(), previous.end(),
		[](const auto& a, const auto& b) { return a.lock() == b.lock(); })) _send->InvalidateUndoHistory();
	if (!ready || !editable) _trim->InvalidateUndoHistory();
	_send->SetEnabled(ready && routed && editable && !_selected.empty());
	_zero->SetEnabled(editable && !_selected.empty());
	_send->SetValue(first, true);
	const auto percent = [](float v) { return std::to_string(static_cast<int>(std::min(10.f, v) * 100.f)) + "%"; };
	_status->SetText(!compatible ? "Format changed - Alt-click to remove old slots" :
		!routed ? "Not routed to 1/2" : "Send " + (mixed ? std::string("Mixed") : percent(first)) + " / Return " +
		percent(fx.Trim.Value()) + " | " + (names.empty() ? "Select a Station" : names + " (whole Station)"));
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
	_view->SetViewport(viewport);
	_view->Update(std::move(model), [this](auto command) { _intent = std::move(command); });
	_view->AppendButton()->SetEnabled(compatible && editable && stereo && _entries.size() < audio::ProgramFx::MaxSlots);
}

void FxPanel::Pump()
{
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
		if (entries.size() >= audio::ProgramFx::MaxSlots || (prior && !entries.empty() &&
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
		for (std::size_t i = 0; i < entries.size(); ++i)
			if (i != command->Ordinal) chain->AddSlot(prior->Chain->GetPlugin(i));
		entries.erase(entries.begin() + command->Ordinal);
	}
	else return;
	{
		std::scoped_lock lock(_host.Mutex);
		if (!_host.EditsEnabled() || command->Revision != _revision || prior != fx.Current() ||
			_audio.GetStreamParams().StreamRevision != stream.StreamRevision ||
			!fx.Publish(chain, prior && removed ? prior->Rate : stream.SampleRate,
				prior && removed ? prior->Block : stream.BufSize)) return;
		load.Installed = true;
		_entries = std::move(entries);
		++_revision;
	}
	if (removed) _host.Editors.CloseVstEditorForPlugin(removed);
}
