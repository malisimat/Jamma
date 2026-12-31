#include "FxPanel.h"
#include "../engine/HierarchySelection.h"
#include "GuiVu.h"
#include "../midi/MidiRouter.h"
#include "../utils/PathUtils.h"
#include "../utils/StringUtils.h"
#include <format>
#include <glm/ext.hpp>

using namespace gui;

class FxPanel::OutputFader final : public GuiSlider
{
public:
	static constexpr int MeterHeight = 18;
	explicit OutputFader(const GuiSliderParams& params) : GuiSlider(params)
	{
		base::GuiElementParams backing;
		backing.TextureShader = "colour";
		backing.TintColor = {0.055f, 0.06f, 0.07f};
		backing.TextureOpacity = 0.85f;
		backing.CornerRadius = 3.f;
		backing.Position = {0, -MeterHeight};
		backing.Size = {params.Size.Width, MeterHeight - 2};
		_backing = std::make_shared<base::GuiElement>(backing);
		_children.push_back(_backing);
	}

	void SetSize(utils::Size2d size) override
	{
		GuiSlider::SetSize(size);
		_backing->SetSize({size.Width, MeterHeight - 2});
	}

	void UpdateMeters(const std::array<float, 2>& peaks)
	{
		// Advance the standard meter envelopes in UI time, even when audio is paused.
		const auto now = std::chrono::steady_clock::now();
		const auto seconds = std::chrono::duration<double>(now - _lastUpdate).count();
		_lastUpdate = now;
		const auto frames = static_cast<unsigned>(std::clamp(seconds * 48000., 1., 48000.));
		for (unsigned i = 0; i < _meters.size(); ++i) _meters[i].SetPeak(peaks[i], frames);
	}

	void Draw(base::DrawContext& ctx) override
	{
		if (!IsVisible()) return;
		GuiSlider::Draw(ctx);
		auto& gl = static_cast<graphics::GlDrawContext&>(ctx);
		const auto origin = glm::translate(glm::mat4(1.f), glm::vec3(Position().X + 3, Position().Y - 4, 0));
		gl.PushMvp(glm::rotate(origin, glm::radians(-90.f), glm::vec3(0, 0, 1)));
		for (int i = 0; i < 2; ++i)
		{
			_meters[i].SetPosition({i * 7, 0});
			_meters[i].SetSize({5, GetSize().Width - 6});
			_meters[i].Draw(ctx, true);
		}
		gl.PopMvp();
	}

private:
	void _InitResources(resources::ResourceLib& resources, bool force) override
	{
		GuiSlider::_InitResources(resources, force);
		for (auto& meter : _meters) meter.InitResources(resources, force);
	}
	void _ReleaseResources() override
	{
		for (auto& meter : _meters) meter.ReleaseResources();
		GuiSlider::_ReleaseResources();
	}
	std::shared_ptr<base::GuiElement> _backing;
	std::array<GuiVu, 2> _meters;
	std::chrono::steady_clock::time_point _lastUpdate = std::chrono::steady_clock::now();
};

class FxPanel::SendBinding final : public base::ActionReceiver
{
public:
	std::weak_ptr<FxPanel> Panel;
	std::weak_ptr<audio::SendGain> Gain;
	std::string Label;

	using ActionReceiver::OnAction;
	actions::ActionResult OnAction(actions::GuiAction action) override
	{
		const auto panel = Panel.lock();
		const auto* data = std::get_if<actions::GuiAction::GuiDouble>(&action.Data);
		if (!panel || !data) return {};
		// Capture cancellation can arrive inside the Scene lock. Resolve membership
		// on the next locked flush, never against the current selection.
		PendingSend send{Gain, static_cast<float>(data->Value), vst::IVstPlugin::NextGesture()};
		// Pointer events in one presentation flush share one sample. Keep
		// only the final position per strip, ordered by its last gesture.
		const auto gain = Gain.lock();
		if (!gain) return {};
		std::erase_if(panel->_pending, [&](const auto& prior) { return prior.Gain.lock() == gain; });
		if (panel->_pending.size() < 256) panel->_pending.push_back(send);
		else panel->_pending.back() = send;
		return {true};
	}
};

FxPanel::FxPanel(VstRackControls::Host host, audio::AudioHost& audio, midi::PerformanceKnobs& knobs,
	vst::RackGroupLoad::PluginFactory createPlugin) :
	GuiElement(base::GuiElementParams{}), _host(std::move(host)), _audio(audio), _knobs(knobs), _createPlugin(std::move(createPlugin))
{
	_frame = std::make_shared<GuiPanel>(GuiPanel::FrameParams());
	_frame->SetHoverWithDescendants(true);
	for (auto& view : _views)
	{
		view = std::make_shared<GuiVstRack>();
		_frame->AddChild(view);
	}
	GuiSliderParams output;
	output.ApplyFaderTextures();
	output.Orientation = GuiSliderParams::SLIDER_HORIZONTAL;
	output.Size = output.MinSize = {64, GuiSliderParams::DefaultHeight};
	output.DragControlSize = {28, GuiSliderParams::DefaultHeight + 4};
	output.DragControlOffset = {4, -2};
	output.DragGap = {4, 0};
	output.Rot90 = true;
	output.ScaleMarksEnabled = true;
	output.Scale = GuiSliderParams::SliderScale::Decibels;
	output.InitValue = _audio.OutputGain();
	output.DefaultValue = 1.0;
	_output = std::make_shared<OutputFader>(output);
	_frame->AddChild(_output);
	auto label = GuiLabelParams::PanelHeader("Master out", 104);
	label.GuiPassThrough = true;
	_outputLabel = std::make_shared<GuiLabel>(label);
	_frame->AddChild(_outputLabel);
	label.CenterHorizontally = true;
	_outputLevel = std::make_shared<GuiLabel>(label);
	_frame->AddChild(_outputLevel);
	_frame->SetVisible(false);
	auto params = GuiToggleParams::PanelHandle(false);
	params.FlipV = true;
	params.InitState = GuiToggleParams::TOGGLE_OFF;
	_handle = std::make_shared<GuiToggle>(params);
	_children = {_frame, _handle};
	SetVisible(false);
}

void FxPanel::_InitReceivers()
{
	_handle->SetReceiver(base::ActionReceiver::shared_from_this());
	_output->SetReceiver(std::make_shared<GuiCommandReceiver>(0, base::ActionReceiver::shared_from_this()));
}

void FxPanel::_SetExpanded(bool open)
{
	_frame->SetVisible(open);
	_handle->SetToggleState(open ? GuiToggleParams::TOGGLE_ON : GuiToggleParams::TOGGLE_OFF, true);
	_message.clear();
	_intent.reset();
	_frame->ClearPointerState();
	++_revision;
}

void FxPanel::Reset(bool removeVsts)
{
	_SetExpanded(false);
	_pending.clear();
	_reference.reset();
	if (!removeVsts) return;
	_repair = {};
	for (auto& view : _views) view->Update({}, {});
}

actions::ActionResult FxPanel::OnAction(actions::GuiAction action)
{
	if (action.ElementType == actions::GuiAction::ACTIONELEMENT_SLIDER)
	{
		if (const auto* gain = std::get_if<actions::GuiAction::GuiDouble>(&action.Data))
			_audio.SetOutputGain(static_cast<float>(gain->Value));
		return {true};
	}
	if (action.ElementType != actions::GuiAction::ACTIONELEMENT_TOGGLE) return {};
	_SetExpanded(_handle->GetToggleState() == GuiToggleParams::TOGGLE_ON);
	return {true};
}

void FxPanel::_BindSend(const std::shared_ptr<GuiSlider>& knob, const std::shared_ptr<audio::SendGain>& gain,
	std::string_view label)
{
	auto binding = std::dynamic_pointer_cast<SendBinding>(knob->GetReceiver());
	if (!binding || binding->Gain.lock() != gain)
	{
		knob->InvalidateUndoHistory();
		binding = std::make_shared<SendBinding>();
		binding->Panel = std::static_pointer_cast<FxPanel>(GuiElement::shared_from_this());
		binding->Gain = gain;
		binding->Label = label;
		knob->SetReceiver(binding);
	}
	knob->SetVisible(gain != nullptr);
	if (gain && knob->Value() != gain->Value()) knob->SetValue(gain->Value(), true);
}

void FxPanel::_UpdateSends()
{
	for (const auto& station : _host.Stations)
	{
		if (!station || station->IsRemote() || station->MembershipRemoving()) continue;
		const auto rack = station->GetGuiRack();
		if (rack->GetRackState() != GuiRackParams::RACK_MASTER && !rack->SendKnobs().empty())
			_BindSend(rack->SendKnobs().front(), {station, &station->FxSend}, "Station");
		for (const auto& take : station->GetLoopTakes())
		{
			const auto strips = take->GetGuiRack();
			if (strips->GetRackState() == GuiRackParams::RACK_MASTER) continue;
			const auto& knobs = strips->SendKnobs();
			const auto& loops = take->GetLoops();
			if (knobs.empty()) continue;
			_BindSend(knobs.front(), {take, &take->FxSend}, "Take");
			for (size_t i = 1; i < knobs.size(); ++i)
			{
				const auto loop = i <= loops.size() ? loops[i - 1] : nullptr;
				_BindSend(knobs[i], loop ? std::shared_ptr<audio::SendGain>(loop, &loop->FxSend) : nullptr, "Loop");
			}
		}
	}
}

void FxPanel::FlushLocked()
{
	for (const auto& pending : _pending)
	{
		const auto gain = pending.Gain.lock();
		if (!gain || !_host.EditsEnabled()) continue;
		const auto target = engine::SendSelection::Resolve(_host.Stations, base::DEPTH_STATION, true, nullptr, gain.get());
		if (target.Sources.size() != 1) continue;
		if (target.Reason.empty()) _knobs.TouchSend(target.Sources.front(), pending.Gesture);
		if (pending.Value && !target.Reason.empty()) { _Notify(target.Reason); continue; }
		_knobs.MoveSend(target.Sources.front(), pending.Value, midi::MidiRouter::IsAutomationRecordHeld());
	}
	_pending.clear();
}

void FxPanel::SelectLocked(base::SelectDepth depth)
{
	FlushLocked();
	const auto selection = engine::SendSelection::Resolve(_host.Stations, depth, _audio.Fx.Configuration.FollowDepth, _reference.lock().get());
	_knobs.Depth = static_cast<unsigned>(depth);
	// An excluded or unavailable selection must never redirect a CC to live mics.
	const bool available = !selection.Sources.empty() ||
		!engine::HierarchySelection::HasSelection(engine::HierarchySelection::BorrowLocked(_host.Stations));
	_knobs.SelectSources(selection.Sources, available && !selection.Incomplete);
}

std::string FxPanel::_LevelText(float gain)
{
	return gain > 0.f ? std::format("{:.1f} dB", 20.f * std::log10(gain)) : "Mute";
}

void FxPanel::_Notify(std::string message)
{
	_message = std::move(message);
	_until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
}

std::string FxPanel::Feedback(base::GuiElement* target) const
{
	if (!IsVisible()) return {};
	if (!_message.empty() && std::chrono::steady_clock::now() < _until) return _message;
	if (!target && !Expanded() && std::chrono::steady_clock::now() < _initialLevelUntil)
		return "Master out " + _LevelText(_audio.OutputGain());
	if (target == _handle.get() && !Expanded()) return "Global FX / Master out " + _LevelText(_audio.OutputGain());
	if (target == _output.get()) return "All outputs   DAC 1/2 meters   Double-click for 0 dB";
	if (const auto slider = dynamic_cast<GuiSlider*>(target))
		if (const auto binding = std::dynamic_pointer_cast<SendBinding>(slider->GetReceiver()))
			return binding->Label + " send " + std::to_string(std::lround(slider->Value() * 100)) + "%";
	for (const auto& view : _views)
		for (auto item = target; item; item = item->Parent().get())
			if (item == view.get())
			{
				const bool master = view == _views[1];
				const auto& bus = master ? _audio.Master : _audio.Fx;
				if (!bus.Current() && !bus.Configuration.Slots.empty())
					return _audio.GetStreamParams().NumOutputChannels < 2 ? "Rack repair requires stereo audio"
						: "Click a slot to relink it. Alt-click to remove it.";
				if (_audio.GetStreamParams().NumOutputChannels < 2)
					return "Rack suspended - choose a stereo output device";
				return master ? "Master: Shift-click a slot to enable/bypass the rack; Alt-click to remove"
					: "Global FX: Shift-click a slot to enable/mute the rack; Alt-click to remove";
			}
	return {};
}

void FxPanel::Prefer(const std::shared_ptr<base::GuiElement>& source)
{
	FlushLocked();
	auto item = source;
	while (item && !std::dynamic_pointer_cast<engine::Station>(item) &&
		!(_audio.Fx.Configuration.FollowDepth && (std::dynamic_pointer_cast<engine::LoopTake>(item)
			|| std::dynamic_pointer_cast<engine::Loop>(item)))) item = item->Parent();
	_reference = item;
}

void FxPanel::UpdateLocked(base::SelectDepth depth, utils::Size2d viewport, bool visible, bool painting, int left, int right)
{
	_audio.Fx.Collect();
	_audio.Master.Collect();
	_output->UpdateMeters(_audio.ConsumeOutputPeaks());
	FlushLocked();
	_knobs.Poll();
	if (!painting) SelectLocked(depth);
	_UpdateSends();
	if (_lastStatus != _knobs.Status || _feedbackRevision != _knobs.FeedbackRevision)
	{
		_feedbackRevision = _knobs.FeedbackRevision;
		_lastStatus = _knobs.Status;
		if (!_lastStatus.empty())
		{
			_Notify(_lastStatus);
			if (_knobs.Wiring()) _until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		}
		else _message.clear();
	}
	if (!visible && IsVisible()) ClearPointerState();
	SetVisible(visible);
	if (!visible) return;
	if (_initialLevelUntil == std::chrono::steady_clock::time_point{})
		_initialLevelUntil = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	const int floor = std::max(GuiStyle::StatusBarHeight, GuiStyle::StatusMessageBounds(viewport).Top);
	const int screen = static_cast<int>(viewport.Width);
	// Keep both add buttons in the window even if the side panels fill it.
	constexpr int gap = 8, top = 16;
	constexpr int minimum = 2 * (40 + 24) + gap;
	if (right - left < minimum) right = screen;
	left = std::clamp(left, 0, std::max(0, right - minimum));
	const int available = std::max(minimum, right - left);
	const unsigned width = std::min(644, available);
	const int half = static_cast<int>(width / 2);
	const int centre = std::clamp(screen / 2, left + half, left + available - half);
	SetPosition({centre - static_cast<int>(_handle->GetSize().Width / 2), floor});
	if (!Expanded()) return;
	const int frameBottom = GuiStyle::MainPanelBottom(static_cast<int>(viewport.Height));
	// The status message can lift the handle in narrow windows. Keep the add buttons clear.
	const int outputY = floor + static_cast<int>(_handle->GetSize().Height) - frameBottom + 9 + OutputFader::MeterHeight;
	const int side = std::min(40, (static_cast<int>(width) - gap - 2 * 40) / 2);
	const auto column = (width - 2 * side - gap) / 2u;
	const int inner = static_cast<int>(width) - 2 * side;
	// Stack the labels above the fader when the side panels squeeze the rack.
	constexpr int titleWidth = 104, levelWidth = 80, sliderHeight = GuiSliderParams::DefaultHeight;
	constexpr int labelHeight = GuiLabelParams::HeaderHeight;
	constexpr int labelSpace = titleWidth + levelWidth + 2 * gap;
	const bool compact = inner < labelSpace + 80;
	const int bottom = outputY + sliderHeight + 2 + (compact ? labelHeight + 2 : 0);
	const auto rows = std::max(_repair[0] ? _repair[0]->size() : _audio.Fx.Configuration.Slots.size(),
		_repair[1] ? _repair[1]->size() : _audio.Master.Configuration.Slots.size());
	const int fixedHeight = top + 22 + 40 + bottom + 8;
	const int budget = std::max(40, static_cast<int>(viewport.Height) - frameBottom - fixedHeight - 11);
	const int body = rows ? std::min({static_cast<int>(std::min<size_t>(rows, 7) * 40 + 4), 280, budget}) : 0;
	const int height = fixedHeight + body;
	_frame->SetPosition({static_cast<int>(_handle->GetSize().Width / 2) - half, frameBottom - floor});
	if (_frame->GetSize() != utils::Size2d{width, static_cast<unsigned>(height)})
		_frame->SetSize({width, static_cast<unsigned>(height)});
	const int labelY = outputY + (compact ? sliderHeight + 2 : (sliderHeight - labelHeight) / 2);
	const bool shortTitle = inner < titleWidth + gap + levelWidth;
	const int textInset = inner < 40 + levelWidth ? gap : side;
	_outputLabel->SetString(shortTitle ? "Out" : "Master out");
	_outputLabel->SetPosition({textInset, labelY});
	_outputLabel->SetSize({shortTitle ? 40u : titleWidth, labelHeight});
	_outputLevel->SetPosition({static_cast<int>(width) - textInset - levelWidth, labelY});
	_outputLevel->SetSize({levelWidth, labelHeight});
	_output->SetPosition({side + (compact ? 0 : titleWidth + gap), outputY});
	const auto sliderWidth = static_cast<unsigned>(compact ? inner : inner - labelSpace);
	if (_output->GetSize().Width != sliderWidth) _output->SetSize({sliderWidth, sliderHeight});
	const auto gain = _audio.OutputGain();
	if (static_cast<float>(_output->Value()) != gain) _output->SetValue(gain, true);
	_outputLevel->SetString(_LevelText(gain));
	for (unsigned i = 0; i < _views.size(); ++i)
	{
		auto& view = _views[i];
		view->SetPosition({side + static_cast<int>(i * (column + gap)), height - top});
		view->SetBottomInset(static_cast<unsigned>(frameBottom - GuiStyle::StatusBarHeight + bottom));
		if (view->GetSize() != utils::Size2d{column, 1u}) view->Layout(column, 0, {}, {});
		_UpdateView(i == 1, viewport);
	}
}

void FxPanel::_UpdateView(bool master, utils::Size2d viewport)
{
	const auto& view = _views[master];
	const auto& bus = master ? _audio.Master : _audio.Fx;
	const auto shown = bus.Current();
	const auto& repair = _repair[master];
	const auto& entries = repair ? *repair : bus.Configuration.Slots;
	const auto stream = _audio.GetStreamParams();
	const bool stereo = stream.NumOutputChannels >= 2;
	const bool editable = _host.EditsEnabled();
	const bool match = !shown || !shown->Chain->NumPlugins() ||
		(shown->Rate == stream.SampleRate && shown->Block == stream.BufSize);
	GuiVstRack::Model model;
	model.OwnerName = model.OwnerId = master ? "Master" : "FX A";
	model.Heading = master ? "Master" : "Global FX";
	model.Revision = _revision;
	model.ShowMidiChannels = false;
	model.Editable = editable && stereo;
	model.ProcessingEnabled = stereo && shown && shown->Enabled && !bus.Fault;
	model.TotalSlots = entries.size();
	for (std::size_t i = 0; i < entries.size(); ++i)
	{
		GuiVstRack::Slot slot;
		slot.Value.Plugin = shown ? shown->Chain->GetPlugin(i) : nullptr;
		slot.Value.Failed = !slot.Value.Plugin;
		slot.Value.Identity = entries[i].Id;
		slot.Value.Path = utils::DecodeUtf8(entries[i].Path);
		slot.EditorOpen = slot.Value.Plugin && _host.Editors.IsVstEditorOpen(slot.Value.Plugin);
		model.Slots.push_back(std::move(slot));
	}
	view->SetViewport(viewport);
	view->Update(std::move(model), [this, master](auto command) { _intent = Intent{master, std::move(command)}; });
	view->AppendButton()->SetEnabled(match && editable && stereo && (shown || entries.empty()) &&
		entries.size() < audio::ProgramFx::MaxSlots);
}

void FxPanel::Pump()
{
	// Resolve saved controls after asynchronous local rack completion.
	// Never hold the Scene lock across a controller SDK call.
	std::vector<std::pair<std::shared_ptr<vst::IVstPlugin>, unsigned>> refresh;
	{
		std::scoped_lock lock(_host.Mutex);
		for (const auto& job : _knobs.Jobs())
			if (auto plugin = job.Plugin.lock(); plugin && !plugin->Observed(job.Index))
				refresh.emplace_back(std::move(plugin), job.Index);
	}
	for (const auto& [plugin, id] : refresh)
		if (!plugin->Observed(id)) plugin->TryRefreshControlOnUiThread(id);
	auto intent = std::exchange(_intent, std::nullopt);
	const bool master = intent && intent->Master;
	auto* command = intent ? &intent->Command : nullptr;
	for (auto* bus : {&_audio.Fx, &_audio.Master})
		if (auto current = bus->Current()) current->Chain->PollPendingChanges();
	auto& fx = master ? _audio.Master : _audio.Fx;
	const auto prior = fx.Current();
	using Kind = GuiVstRack::Command::Kind;
	if (!command || command->Revision != _revision) return;
	if (command->Operation == Kind::ToggleBypass)
	{
		std::scoped_lock lock(_host.Mutex);
		if (!_host.EditsEnabled()) return;
		if (!prior) { _Notify("Click a slot to relink the unavailable rack"); return; }
		if (command->Ordinal >= fx.Configuration.Slots.size() ||
			fx.Configuration.Slots[command->Ordinal].Id != command->Identity) return;
		const auto stream = _audio.GetStreamParams();
		if (stream.NumOutputChannels < 2 || prior->Rate != stream.SampleRate || prior->Block != stream.BufSize ||
			fx.Fault) { _Notify("Rack unavailable"); return; }
		prior->Enabled.store(!prior->Enabled.load());
		_Notify(master ? (prior->Enabled ? "Master on" : "Master bypassed") :
			(prior->Enabled ? "Global FX on" : "Global FX muted"));
		return;
	}
	const auto stream = _audio.GetStreamParams();
	auto& repair = _repair[master];
	auto entries = repair ? *repair : fx.Configuration.Slots;
	auto chain = std::make_shared<vst::VstChain>();
	vst::RackGroupLoad load;
	load.CreatePlugin = _createPlugin;
	std::shared_ptr<vst::IVstPlugin> removed;
	if (!prior && !entries.empty() && (command->Operation == Kind::Slot || command->Operation == Kind::Recover)
		&& command->Ordinal < entries.size() && command->Identity == entries[command->Ordinal].Id)
	{
		if (command->Modifiers & base::Action::MODIFIER_ALT)
			entries.erase(entries.begin() + command->Ordinal);
		else
		{
			const auto path = _host.PickPlugin ? _host.PickPlugin() : utils::PickFile(L"Relink missing stereo effect");
			if (path.empty() || command->Revision != _revision) return;
			entries[command->Ordinal].Path = utils::EncodeUtf8(path);
		}
		load.Configuration.Entries = entries;
		load.TargetFormat = {static_cast<float>(stream.SampleRate), stream.BufSize, 2};
		if (!entries.empty())
		{
			if (!load.PrepareOnUiThread() || !load.PreparedChain->CanProcessProgram())
			{
				{
					std::scoped_lock lock(_host.Mutex);
					if (command->Revision != _revision || prior != fx.Current()) return;
					repair = std::move(entries);
					++_revision;
				}
				if (_host.ShowError) _host.ShowError(L"Repair pending. Relink or remove the other missing slots. The saved rack stays intact until all slots load.");
				return;
			}
			chain = load.PreparedChain;
		}
	}
	else if (command->Operation == Kind::Append)
	{
		if (!prior && !entries.empty()) return;
		if (entries.size() >= audio::ProgramFx::MaxSlots || (prior && !entries.empty() &&
			(prior->Rate != stream.SampleRate || prior->Block != stream.BufSize))) return;
		auto path = _host.PickPlugin ? _host.PickPlugin() : utils::PickFile(master ? L"Master - stereo insert" : L"FX A - stereo effect (100% wet)");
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
			if (_host.ShowError) _host.ShowError(L"Choose a supported stereo effect. Check bypass and latency.");
			return;
		}
		chain = load.PreparedChain;
	}
	else if (prior && command->Operation == Kind::Move &&
		prior->Rate == stream.SampleRate && prior->Block == stream.BufSize &&
		command->Move.Valid(vst::RackMove::Scope::Station, master ? "Master" : "FX A", _revision, entries))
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
	const bool clearsReturn = !master && prior && entries.empty();
	const auto install = [&](bool exclusive) {
		std::scoped_lock lock(_host.Mutex);
		if ((!exclusive && !_host.EditsEnabled()) || command->Revision != _revision || prior != fx.Current() ||
			_audio.GetStreamParams().StreamRevision != stream.StreamRevision) return false;
		const bool drained = exclusive || (_host.TimingEditable && _host.TimingEditable());
		// A first Insert movement need not have a lane yet. With no return
		// left it can never be acknowledged, even after resuming playback.
		const bool cancelSends = clearsReturn && _knobs.HasPendingSends();
		if (cancelSends && !drained) return false;
		const auto& other = master ? _audio.Fx : _audio.Master;
		if (!fx.Publish(chain, stream.SampleRate, stream.BufSize,
			{stream.NumOutputChannels, drained, other.Latency()}))
		{
			_knobs.Status = drained ? "Unsupported FX format or delay budget" : "Latency change - pause audio and finish capture, then retry";
			return false;
		}
		load.Installed = true;
		if (cancelSends) _knobs.RestartSendsAfterDrain();
		_knobs.RackChanged();
		for (std::size_t i = 0; i < entries.size(); ++i)
			entries[i].ProgramClass = chain->GetPlugin(i)->ProgramClass();
		repair.reset();
		fx.SetSlots(std::move(entries));
		_message.clear();
		++_revision;
		return true;
	};
	bool needsDrain;
	{
		std::scoped_lock lock(_host.Mutex);
		if (!_host.EditsEnabled()) return;
		const auto latency = chain->ProgramLatency();
		needsDrain = ((latency && (stream.NumOutputChannels < 2 ? 0u : *latency) != fx.Latency()) ||
			(clearsReturn && _knobs.HasPendingSends())) &&
			!(_host.TimingEditable && _host.TimingEditable());
	}
	const bool installed = needsDrain && _host.EditProgramFx
		? _host.EditProgramFx([&] { return install(true); }) : install(false);
	if (!installed)
	{
		if (_host.ShowError) _host.ShowError(needsDrain
			? L"Could not pause for the FX edit. Finish capture or recording, pause audio, then retry."
			: L"Could not install the effect rack. Check the audio format and delay budget, then retry.");
		return;
	}
	if (removed) _host.Editors.CloseVstEditorForPlugin(removed);
}
