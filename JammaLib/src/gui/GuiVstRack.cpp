#include "GuiVstRack.h"
#include "../graphics/GlDrawContext.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <utility>

using namespace gui;
using namespace utils;
using namespace actions;

class GuiVstRack::Socket : public base::GuiElement
{
public:
	Socket(base::GuiElementParams params) : GuiElement(params) {}
	void ApplyHoverState(bool inside) override
	{
		_guiParams.TintColor = inside ? glm::vec3{1.0f, 0.90f, 0.35f} : glm::vec3{0.4f, 0.85f, 1.0f};
	}
	void ClearPointerState() override { ApplyHoverState(false); GuiElement::ClearPointerState(); }
};

class GuiVstRack::Button : public GuiButton
{
	class StreamIcon final : public GuiToggle
	{
	public:
		explicit StreamIcon(const std::string& texture) : GuiToggle(_Params(texture)) {}
		void SetButtonState(GuiElementState state) { _state = state; }
	private:
		static GuiToggleParams _Params(const std::string& texture)
		{
			GuiToggleParams params;
			params.Position = {3, 2};
			params.Size = params.MinSize = {18u, 18u};
			params.GuiPassThrough = true;
			params.Texture = texture;
			params.OverTexture = texture + "_over";
			params.DownTexture = texture + "_down";
			params.ToggledTexture = texture + "_toggled";
			params.ToggledOverTexture = texture + "_toggled_over";
			params.ToggledDownTexture = texture + "_toggled_down";
			return params;
		}
	};
public:
	Button(GuiButtonParams params) : GuiButton(params) {}
	void AddStreamIcon(const std::string& texture)
	{
		_streamIcon = std::make_shared<StreamIcon>(texture);
		AddChild(_streamIcon);
	}
	void PresentStream(bool active, const char* name, const char* abbreviation)
	{
		const auto width = GetSize().Width;
		_streamIcon->SetVisible(width >= 52u);
		_streamIcon->SetToggleState(active ? GuiToggleParams::TOGGLE_ON : GuiToggleParams::TOGGLE_OFF, true);
		SetTextLeadingInset(_streamIcon->IsVisible() ? 20u : 0u);
		SetText(std::string(width >= 72u ? name : abbreviation) + (active ? " on" : " off"));
	}
	void SetSize(Size2d size) override
	{
		// Layout runs each frame; unchanged sizes must not dirty nine-patch buffers.
		if (GetSize().Width == size.Width && GetSize().Height == size.Height) return;
		GuiButton::SetSize(size);
	}
	std::function<Command()> Capture;
	std::function<void(Command)> Submit;
	bool KeepReadableWhenDisabled = false;
	bool MutedAppearance = false;
	std::function<void()> Hover;
	bool Hovered = false;
	bool CustomDraw = false;
	void ApplyHoverState(bool inside) override
	{
		GuiButton::ApplyHoverState(inside);
		if (Hover && inside != Hovered)
		{
			Hovered = inside;
			if (inside) Hover();
		}
	}
	void ClearPointerState() override { _press.reset(); Hovered = false; GuiButton::ClearPointerState(); }
	ActionResult OnAction(TouchAction action) override
	{
		if (action.Touch == TouchAction::TOUCH_MOUSE && action.Index != 0) return ActionResult::NoAction();
		if (!IsEnabled() || !IsVisible()) { _press.reset(); return ActionResult::NoAction(); }
		auto result = GuiButton::OnAction(action);
		if (action.State == TouchAction::TOUCH_DOWN && result.IsEaten && Capture)
		{
			_press = Capture(); _press->Modifiers = action.Modifiers;
			_indexDown = action.Index; _sourceDown = action.Touch;
		}
		else if (action.State == TouchAction::TOUCH_UP)
		{
			auto captured = std::exchange(_press, std::nullopt);
			if (captured && action.Index == _indexDown && action.Touch == _sourceDown && HitTest(action.Position) && Submit)
				Submit(std::move(*captured));
		}
		return result;
	}
	void Draw(base::DrawContext& context) override
	{
		if (CustomDraw) return;
		if (_streamIcon) _streamIcon->SetButtonState(IsEnabled() ? GetState() : STATE_NORMAL);
		auto opacity = context.WithOpacity(MutedAppearance ? 0.55f : IsEnabled() || KeepReadableWhenDisabled ? 1.0f : 0.40f);
		auto& gl = static_cast<graphics::GlDrawContext&>(context);
		const auto grayscale = gl.GetUniform("Grayscale");
		gl.SetUniform("Grayscale", MutedAppearance ? 1.f : 0.f);
		GuiButton::Draw(context);
		gl.SetUniform("Grayscale", grayscale.value_or(0.f));
	}
private:
	std::shared_ptr<StreamIcon> _streamIcon;
	std::optional<Command> _press;
	int _indexDown = 0;
	TouchAction::TouchType _sourceDown = TouchAction::TOUCH_MOUSE;
};

class GuiVstRack::Expander : public GuiToggle
{
public:
	Expander() : GuiToggle(_Params()) {}
	std::function<void()> ToggleChannels;
	void ClearPointerState() override { _press.reset(); GuiToggle::ClearPointerState(); }
	ActionResult OnAction(TouchAction action) override
	{
		if (action.Touch == TouchAction::TOUCH_MOUSE && action.Index != 0) return ActionResult::NoAction();
		if (!IsEnabled() || !IsVisible()) { _press.reset(); return ActionResult::NoAction(); }
		if (action.State == TouchAction::TOUCH_UP)
		{
			const bool matched = _press && _press->first == action.Index && _press->second == action.Touch && HitTest(action.Position);
			_press.reset();
			if (!matched) return ActionResult::NoAction();
		}
		auto result = GuiToggle::OnAction(action);
		if (action.State == TouchAction::TOUCH_DOWN && result.IsEaten)
			_press = std::pair{action.Index, action.Touch};
		if (result.IsEaten && action.State == TouchAction::TOUCH_UP && ToggleChannels)
			ToggleChannels();
		return result;
	}
	ActionResult OnAction(KeyAction action) override
	{
		auto result = GuiToggle::OnAction(action);
		if (result.IsEaten && result.ResultType == ACTIONRESULT_TOGGLE && ToggleChannels)
			ToggleChannels();
		return result;
	}
private:
	std::optional<std::pair<int, TouchAction::TouchType>> _press;
	static GuiToggleParams _Params()
	{
		auto params = GuiToggleParams::RackExpander(true);
		params.Size = {32u, 64u}; params.MinSize = params.Size;
		return params;
	}
};

std::shared_ptr<GuiVstRack::Button> GuiVstRack::_MakeButton(
	std::string text, std::string texture, std::function<Command()> capture,
	graphics::FontOptions::FontSize fontSize, unsigned textPadding)
{
	auto params = GuiButtonParams::PanelButton();
	params.Text = std::move(text); params.TextFontSize = fontSize;
	params.TextPadding = textPadding; params.TextEllipsize = true;
	if (!texture.empty())
	{
		params.TextureShader = "texture"; params.Texture = texture;
		params.OverTexture = texture + "_over"; params.DownTexture = texture + "_down";
		if (texture == "plus") params.OutTexture = texture + "_down_out";
	}
	params.Size = {_width, _RowHeight}; params.MinSize = {1u, _RowHeight};
	auto button = std::make_shared<Button>(params);
	button->Capture = [life = std::weak_ptr<int>(_lifetime), capture = std::move(capture)] {
		return life.expired() ? Command{} : capture();
	};
	button->Submit = [this, life = std::weak_ptr<int>(_lifetime)](Command command) {
		if (life.expired() || !_submit) return;
		if (_model.ProcessingEnabled.has_value() && command.Operation == Command::Kind::Slot &&
			command.Modifiers == base::Action::MODIFIER_SHIFT) command.Operation = Command::Kind::ToggleBypass;
		if (command.Operation != Command::Kind::Diagnostic && !_feedback.empty()) { _feedback.clear(); _presentationDirty = true; }
		_submit(std::move(command));
	};
	return button;
}

GuiVstRack::GuiVstRack(std::shared_ptr<base::GuiElement> channels,
	const std::vector<std::shared_ptr<GuiToggle>>& toggles) :
	GuiElement(base::GuiElementParams{}), _channels(channels ? std::move(channels) : std::make_shared<base::GuiElement>(base::GuiElementParams{})), _toggles(toggles)
{
	GuiScrollPanelParams scroll; scroll.ScrollBarWidth = 8u; scroll.WheelStep = _RowPitch;
	scroll.MinSize = {1u, 1u}; scroll.Size = {_width, _RowPitch};
	_scroll = std::make_shared<GuiScrollPanel>(scroll);
	_content = std::make_shared<GuiPanel>(base::GuiElementParams{});
	_scroll->SetContent(_content);
	for (auto channel = 0u; channel < _toggles.size(); ++channel)
	{
		base::GuiElementParams socket; socket.Size = {8u, 8u}; socket.MinSize = socket.Size;
		socket.Texture = "hud_socket_cable"; socket.TextureShader = "texture_tinted";
		socket.TintColor = {0.4f, 0.85f, 1.0f};
		auto icon = std::make_shared<Socket>(socket); _channels->AddChild(icon); _sourceSockets.push_back(icon);
	}
	const auto command = [this](Command::Kind kind) { Command result; result.Operation = kind; result.Revision = _model.Revision; return result; };
	_freezeButton = _MakeButton("", "", [this, command] {
		return command(_model.FreezeAction.value_or(Command::Kind::Freeze));
	});
	_freezeButton->CustomDraw = true;
	_freezeButton->SetMinSize({1u, 1u});
	_freezeButton->SetVisible(false);
	_freezeButton->Hover = [this, life = std::weak_ptr<int>(_lifetime)] {
		if (!life.expired() && _model.ShowStatus) _model.ShowStatus(_model.OwnerName + " | " + _model.FreezeInfo);
	};
	_append = _MakeButton("", "plus", [command] { return command(Command::Kind::Append); });
	_append->SetMinSize({_RowHeight, _RowHeight});
	_recover = _MakeButton("Resume", "", [command] { return command(Command::Kind::Recover); });
	_clearRoutes = _MakeButton("Clear MIDI", "", [command] { return command(Command::Kind::ClearInactiveRoutes); });
	_diagnostic = _MakeButton("Rack info", "", [this, command] {
		return command(_model.RetryCaptureRack ? Command::Kind::RetryCaptureRack : Command::Kind::Diagnostic);
	});
	_collapse = std::make_shared<Expander>();
	_collapse->ToggleChannels = [this, life = std::weak_ptr<int>(_lifetime)] { if (!life.expired()) SetChannelsCollapsed(!_collapsed); };
	auto labelParams = GuiLabelParams::PanelHeader("MIDI", 148, 22u);
	labelParams.CenterHorizontally = true;
	labelParams.UseDarkFlatBackground();
	_midiLabel = std::make_shared<GuiLabel>(labelParams);
	labelParams.FontSize = graphics::FontOptions::FONT_SMALL;
	labelParams.Ellipsize = true;
	_heading = std::make_shared<GuiLabel>(labelParams);
	_heading->SetVisible(false);
	_channels->AddChild(_midiLabel);
	_previous = _MakeButton("<", "", [command] { return command(Command::Kind::Diagnostic); });
	_next = _MakeButton(">", "", [command] { return command(Command::Kind::Diagnostic); });
	_previous->Submit = [this, life = std::weak_ptr<int>(_lifetime)](Command) { if (!life.expired() && _pageOffset >= _PageSize) _pageOffset -= _PageSize; };
	_next->Submit = [this, life = std::weak_ptr<int>(_lifetime)](Command) { if (!life.expired() && _pageOffset + _PageSize < _model.TotalSlots) _pageOffset += _PageSize; };
	AddChild(_channels); AddChild(_scroll); AddChild(_append); AddChild(_collapse);
	AddChild(_recover); AddChild(_clearRoutes); AddChild(_diagnostic); AddChild(_heading);
	AddChild(_previous); AddChild(_next);
	AddChild(_freezeButton);
	_collapse->SetVisible(!_toggles.empty()); SetChannelsCollapsed(true);
	Layout(_width, _faderBottom, {-50, 42}, {32u, 64u});
}

GuiVstRack::~GuiVstRack()
{
	_lifetime.reset();
	ReleaseResources();
	_scroll->SetContent(nullptr);
}

std::shared_ptr<GuiButton> GuiVstRack::AppendButton() const { return _append; }
std::shared_ptr<GuiToggle> GuiVstRack::ChannelsExpander() const { return _collapse; }
unsigned int GuiVstRack::BottomExtension() const noexcept
{
	int bottom = _scroll->IsVisible() ? std::min(0, _FrameBottom()) : 0;
	for (const auto& control : {
		std::static_pointer_cast<base::GuiElement>(_append), std::static_pointer_cast<base::GuiElement>(_recover),
		std::static_pointer_cast<base::GuiElement>(_clearRoutes), std::static_pointer_cast<base::GuiElement>(_diagnostic),
		std::static_pointer_cast<base::GuiElement>(_previous), std::static_pointer_cast<base::GuiElement>(_next) })
		if (control->IsVisible()) bottom = std::min(bottom, control->Position().Y);
	return static_cast<unsigned int>(-bottom);
}
int GuiVstRack::_FrameBottom() const
{
	const auto last = _model.FreezeAction && _append->IsVisible() ? _append->Position().Y : _scroll->Position().Y;
	return last - _FrameFooter();
}

void GuiVstRack::SetBottomInset(unsigned int height)
{
	if (_bottomInset == height) return;
	_bottomInset = height;
	_LayoutRows();
}
void GuiVstRack::SetAvailableExtension(unsigned int height)
{
	const bool reserveControlStrip = height != (std::numeric_limits<unsigned int>::max)() &&
		std::any_of(_model.Slots.begin(), _model.Slots.end(), [](const auto& row) {
			const auto& slot = row.Value;
			return !slot.Pending && slot.Plugin && slot.Plugin->IsLoaded();
		});
	const auto stripHeight = reserveControlStrip ? _StripHeight() : 0u;
	unsigned int footerRows = _previous->IsVisible() ? 1u : 0u;
	for (const auto& control : { _append, _recover, _clearRoutes, _diagnostic })
		if (control->IsVisible()) ++footerRows;
	auto rowHeight = _RowHeight;
	while (rowHeight > 22u)
	{
		const auto pitch = rowHeight + 4u;
		const auto available = std::clamp(GlobalPosition().Y + _faderBottom - 4 - static_cast<int>(_FreezeHeight()) - GuiStyle::StatusBarHeight
			- static_cast<int>(footerRows * pitch) - _FrameFooter() - 4, static_cast<int>(pitch), 280);
		const auto rowsHeight = _rows.empty() ? 0u : std::min(static_cast<unsigned int>(_rows.size()) * pitch + stripHeight + 4u,
			std::max(pitch + stripHeight, static_cast<unsigned int>(available)));
		const auto extension = (std::max)(0, 4 + _FrameFooter() + static_cast<int>(rowsHeight + footerRows * pitch + _FreezeHeight()) - _faderBottom);
		if (static_cast<unsigned int>(extension) <= height) break;
		--rowHeight;
	}
	if (_rowHeight == rowHeight && _reserveControlStrip == reserveControlStrip) return;
	_reserveControlStrip = reserveControlStrip;
	_rowHeight = rowHeight;
	_LayoutRows();
}
std::shared_ptr<GuiButton> GuiVstRack::SlotButton(std::size_t index) const
{
	if (index >= _rows.size()) return {};
	for (const auto& button : _rows[index].Buttons) if (button->IsVisible()) return button;
	return {};
}

std::shared_ptr<GuiButton> GuiVstRack::SlotControl(std::size_t index, Command::Kind operation) const
{
	if (index >= _rows.size()) return {};
	const auto& controls = _rows[index].StreamButtons;
	switch (operation)
	{
	case Command::Kind::WriteTemplate: return controls[0];
	case Command::Kind::ToggleAudio: return controls[1];
	case Command::Kind::ToggleMidi: return controls[2];
	default: return {};
	}
}

void GuiVstRack::Update(Model model, std::function<void(Command)> submit)
{
	// Callers may fill a public Slot after construction. Capture live plugin state
	// here so the comparison also notices capability and editor changes.
	for (auto& slot : model.Slots)
	{
		slot.PluginName.clear();
		slot.MidiKnown = false;
		slot.Eligible = false;
		slot.ProcessingDisabled = false;
		if (!slot.Value.Plugin) continue;
		slot.ProcessingDisabled = slot.Value.Plugin->IsBypassed() || !slot.Value.Plugin->AudioEnabled();
		slot.PluginName = slot.Value.Plugin->Name();
		const auto midi = slot.Value.Plugin->MidiInput();
		slot.MidiKnown = midi.Known;
		slot.Eligible = slot.Value.Plugin->IsLoaded() && !slot.Value.Plugin->IsBypassed()
			&& midi.Known && (midi.Notes || midi.Controllers);
	}
	const auto sameSlot = [](const Slot& a, const Slot& b) {
		return a.Value.Identity == b.Value.Identity && a.Value.Path == b.Value.Path
			&& a.Value.Pending == b.Value.Pending && a.Value.Failed == b.Value.Failed
			&& a.Value.Plugin == b.Value.Plugin && a.EditorOpen == b.EditorOpen && a.Prefix == b.Prefix
			&& a.PluginName == b.PluginName && a.MidiKnown == b.MidiKnown && a.Eligible == b.Eligible
			&& a.ProcessingDisabled == b.ProcessingDisabled;
	};
	const bool samePresentation = !_presentationDirty && _rowsBuilt
		&& (_rows.empty() || _rows.front().Ordinal == _pageOffset)
		&& _model.OwnerName == model.OwnerName && _model.OwnerId == model.OwnerId
		&& _model.FreezeAction.has_value() == model.FreezeAction.has_value()
		&& _model.Heading == model.Heading && _model.ShowStructureControls == model.ShowStructureControls
		&& _model.ShowMidiChannels == model.ShowMidiChannels
		&& _model.OwnerScope == model.OwnerScope && _model.Revision == model.Revision
		&& _model.TotalSlots == model.TotalSlots && _model.Editable == model.Editable
		&& _model.Inactive == model.Inactive && _model.Suspended == model.Suspended
		&& _model.ProcessingEnabled == model.ProcessingEnabled
		&& _model.Diagnostic == model.Diagnostic && _model.RetryCaptureRack == model.RetryCaptureRack
		&& _model.ChannelRoutes == model.ChannelRoutes
		&& _model.Slots.size() == model.Slots.size()
		&& std::equal(_model.Slots.begin(), _model.Slots.end(), model.Slots.begin(), sameSlot);
	if (samePresentation)
	{
		// The callback can change with hierarchy membership even when the display is identical.
		_model.FreezeAction = model.FreezeAction;
		_model.FreezeProgress = model.FreezeProgress;
		_model.FreezeInfo = std::move(model.FreezeInfo);
		_model.ShowStatus = std::move(model.ShowStatus);
		_submit = std::move(submit);
		return;
	}
	_presentationDirty = false;
	const bool sameOwner = _model.OwnerId == model.OwnerId && _model.OwnerScope == model.OwnerScope;
	if (!sameOwner || _model.Revision != model.Revision) ClearPointerState();
	if (!sameOwner)
	{
		_cableAlpha = 0.0f;
		_slowCableFade = false;
		_cableEditRevealUntil = {};
	}
	else if (_rowsBuilt && _model.ChannelRoutes != model.ChannelRoutes)
	{
		// Keep applied MIDI routing changes visible before the slower fade.
		_slowCableFade = true;
		_cableEditRevealUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
	}
	if (!model.Editable || model.Inactive || (_drag && _drag->Revision != model.Revision)
		|| (_slotMove && (_slotMove->Move.Revision != model.Revision || _slotMove->Move.OwnerId != model.OwnerId
			|| _slotMove->Move.OwnerScope != model.OwnerScope))) CancelInteraction();
	bool rebuild = _model.Inactive != model.Inactive || _model.Slots.size() != model.Slots.size();
	if (!rebuild) for (std::size_t i = 0u; i < model.Slots.size(); ++i)
		if (_model.Slots[i].Value.Identity != model.Slots[i].Value.Identity) { rebuild = true; break; }
	if (_model.ChannelRoutes != model.ChannelRoutes) rebuild = true;
	if (!_rows.empty() && _rows.front().Ordinal != _pageOffset) rebuild = true;
	bool report = rebuild || !_rowsBuilt;
	if (!report) for (std::size_t i = 0u; i < model.Slots.size(); ++i)
		if (_model.Slots[i].Value.Plugin != model.Slots[i].Value.Plugin
			|| _model.Slots[i].Value.Pending != model.Slots[i].Value.Pending
			|| _model.Slots[i].Value.Failed != model.Slots[i].Value.Failed) { report = true; break; }
	_model = std::move(model); _submit = std::move(submit);
	_RefreshChannelToggles();
	if (_pageOffset >= std::max(std::size_t{1u}, _model.TotalSlots))
	{
		_pageOffset = _model.TotalSlots ? ((_model.TotalSlots - 1u) / _PageSize) * _PageSize : 0u;
		_model.Slots.clear(); rebuild = true; // The presenter obtains this page next frame.
	}
	if (rebuild || !_rowsBuilt) _RebuildRows();
	if (report)
	{
		std::clog << "[VST][rack] station='" << _model.OwnerName << "' saved-slots=" << _model.TotalSlots
			<< " page=" << _pageOffset << " presented-slots=" << _model.Slots.size()
			<< " rows=" << _rows.size() << " inactive=" << _model.Inactive << std::endl;
		for (const auto& slot : _model.Slots)
			std::clog << "[VST][rack] id='" << slot.Value.Identity << "' path='" << utils::EncodeUtf8(slot.Value.Path)
				<< "' processor=" << bool(slot.Value.Plugin) << " loaded=" << (slot.Value.Plugin && slot.Value.Plugin->IsLoaded())
				<< " pending=" << slot.Value.Pending << " failed=" << slot.Value.Failed << std::endl;
		for (const auto& row : _rows) if (row.Missing)
			std::cerr << "[ERROR][VST][rack] station='" << _model.OwnerName << "' missing cable target id='" << row.Id << "'" << std::endl;
	}
	for (std::size_t index = 0u; index < _model.Slots.size(); ++index)
	{
		auto& row = _rows[index]; const auto& slot = _model.Slots[index];
		const bool disabled = slot.ProcessingDisabled || _model.ProcessingEnabled == false || _model.Suspended;
		const auto state = slot.Value.Pending ? 1u : slot.Value.Failed ? 3u : slot.Value.Plugin ? (disabled ? 0u : slot.EditorOpen ? 2u : 1u) : 0u;
		row.Eligible = slot.Eligible;
		const auto savedName = !slot.Value.Failed || slot.Value.Pending || slot.Value.Path.empty() ? std::string{} :
			utils::EncodeUtf8(std::filesystem::path(slot.Value.Path).stem().wstring());
		auto label = slot.Value.Pending ? "Loading..." : slot.Value.Plugin ? slot.PluginName :
			slot.Value.Failed ? (_model.ShowStructureControls ? "Retry " : "Unavailable ") + (savedName.empty() ? "VST" : savedName) : "Add VST";
		label = slot.Prefix + label;
		if (slot.Value.Plugin && disabled) label += " [bypassed]";
		if (!_toggles.empty() && slot.Value.Plugin && !slot.MidiKnown) label = "MIDI? " + label;
		for (auto i = 0u; i < row.Buttons.size(); ++i)
		{
			row.Buttons[i]->SetVisible(i == state);
			row.Buttons[i]->SetEnabled(_model.Editable && !slot.Value.Pending);
			row.Buttons[i]->SetText(label.empty() ? "VST" : label);
			row.Buttons[i]->MutedAppearance = disabled;
			row.Buttons[i]->SetTextHighlight(disabled ? std::optional{glm::vec3{0.65f}} : std::nullopt);
		}
		const bool linked = std::any_of(_model.ChannelRoutes.begin(), _model.ChannelRoutes.end(), [&](const auto& route) {
			return std::find(route.PluginIds.begin(), route.PluginIds.end(), row.Id) != route.PluginIds.end();
		});
		row.Socket->SetVisible(!_model.Inactive && _model.ShowMidiChannels && !_toggles.empty() && (row.Eligible || linked));
	}
	_freezeButton->SetVisible(_model.FreezeAction.has_value());
	_heading->SetString(_model.Heading);
	_heading->SetVisible(!_model.Heading.empty());
	_append->SetVisible(_model.ShowStructureControls);
	_append->SetText("");
	_append->SetEnabled(_model.Editable && !_model.Inactive && _model.TotalSlots < 32u);
	_recover->SetVisible(_model.Inactive); _recover->SetEnabled(_model.Editable && _model.TotalSlots <= 32u);
	_clearRoutes->SetVisible(_model.Inactive); _clearRoutes->SetEnabled(_model.Editable);
	_diagnostic->SetVisible(_model.RetryCaptureRack || !_model.Diagnostic.empty() || !_feedback.empty());
	_diagnostic->SetText(_model.RetryCaptureRack ? "Retry VST" : _model.Inactive || _model.Suspended ? "Rack paused" : "Rack info");
	if (!_model.ShowMidiChannels && !_collapsed) SetChannelsCollapsed(true);
	_collapse->SetVisible(_model.ShowMidiChannels && !_toggles.empty());
	_collapse->SetEnabled(_model.Editable && !_model.Inactive);
	for (const auto& toggle : _toggles) toggle->SetEnabled(_model.Editable && !_model.Inactive);
	_previous->SetVisible(_model.TotalSlots > _PageSize); _next->SetVisible(_model.TotalSlots > _PageSize);
	_previous->SetEnabled(_pageOffset >= _PageSize); _next->SetEnabled(_pageOffset + _PageSize < _model.TotalSlots);
	_LayoutRows();
}

void GuiVstRack::_RebuildRows()
{
	_rowsBuilt = true;
	CancelInteraction();
	for (auto& row : _rows)
	{
		for (auto& button : row.Buttons)
		{
			button->ClearPointerState(); button->SetEnabled(false); button->SetVisible(false);
			button->ReleaseResources(); _content->RemoveChild(button); button->DetachGuiOwnershipForRetirement();
		}
		for (auto& button : row.StreamButtons)
		{
			button->ReleaseResources(); _content->RemoveChild(button); button->DetachGuiOwnershipForRetirement();
		}
		row.Socket->ReleaseResources(); _content->RemoveChild(row.Socket); row.Socket->DetachGuiOwnershipForRetirement();
	}
	_rows.clear();
	std::vector<std::string> identities;
	for (const auto& slot : _model.Slots) identities.push_back(slot.Value.Identity);
	if (!_model.Inactive)
		for (const auto& route : _model.ChannelRoutes)
			for (const auto& id : route.PluginIds)
				if (std::find(identities.begin(), identities.end(), id) == identities.end()) identities.push_back(id);
	for (std::size_t index = 0u; index < identities.size(); ++index)
	{
		Row row; row.Id = identities[index]; row.Ordinal = _pageOffset + index;
		row.Missing = index >= _model.Slots.size();
		const std::array<std::string, 4> textures{"vst_empty", "vst_closed", "vst_open", "vst_failed"};
		for (auto i = 0u; i < textures.size(); ++i)
		{
			row.Buttons[i] = _MakeButton(row.Missing ? "Missing" : "VST", textures[i],
				[this, id = row.Id, ordinal = row.Ordinal] { Command command; command.Identity = id;
					command.Ordinal = ordinal; command.Revision = _model.Revision; return command; },
				graphics::FontOptions::FONT_COMPACT);
			row.Buttons[i]->SetVisible(row.Missing ? i == 3u : i == 0u);
			row.Buttons[i]->SetEnabled(!row.Missing && _model.Editable);
			row.Buttons[i]->KeepReadableWhenDisabled = row.Missing || !_model.ShowStructureControls;
			_content->AddChild(row.Buttons[i]);
		}
		for (std::size_t stream = 0; stream < row.StreamButtons.size(); ++stream)
		{
			static constexpr std::array operations{Command::Kind::WriteTemplate, Command::Kind::ToggleAudio, Command::Kind::ToggleMidi};
			const auto operation = operations[stream];
			auto& button = row.StreamButtons[stream];
			// Parent and initialise the labels with the row, before the first Ctrl-hover.
			static constexpr std::array labels{"Template", "Audio", "MIDI"};
			button = _MakeButton(labels[stream], {}, [this, id = row.Id, operation, ordinal = row.Ordinal] {
				Command command; command.Operation = operation; command.Identity = id; command.Ordinal = ordinal;
				command.Revision = _model.Revision; return command;
			}, graphics::FontOptions::FONT_COMPACT, stream ? 0u : 4u);
			if (operation == Command::Kind::ToggleAudio) button->AddStreamIcon("vst_audio");
			if (operation == Command::Kind::ToggleMidi) button->AddStreamIcon("vst_midi");
			button->SetVisible(false);
			_content->AddChild(button);
		}
		base::GuiElementParams socket; socket.Size = {10u, 10u}; socket.MinSize = socket.Size;
		socket.Texture = "hud_socket_cable"; socket.TextureShader = "texture_tinted";
		socket.TintColor = row.Missing ? glm::vec3{1.0f, 0.25f, 0.2f} : glm::vec3{0.4f, 0.85f, 1.0f};
		row.Socket = std::make_shared<base::GuiElement>(socket); _content->AddChild(row.Socket);
		_rows.push_back(std::move(row));
	}
	_resourcesNeedInitialising.store(true, std::memory_order_release);
}

void GuiVstRack::Layout(unsigned int width, int faderBottom,
	Position2d expanderPosition, Size2d expanderSize)
{
	_width = width; _faderBottom = faderBottom;
	SetSize({width, static_cast<unsigned int>(std::max(1, faderBottom))});
	const Size2d channelPanelSize{148u, 148u};
	_channels->SetSize(channelPanelSize);
	_channelPanelHome = {expanderPosition.X - static_cast<int>(channelPanelSize.Width) - 2, faderBottom};
	for (auto channel = 0u; channel < _toggles.size(); ++channel)
	{
		_toggles[channel]->SetPosition({static_cast<int>((channel % 4u) * 38u), static_cast<int>((3u - channel / 4u) * 38u)});
		_toggles[channel]->SetSize({32u, 32u});
		_sourceSockets[channel]->SetPosition({static_cast<int>((channel % 4u) * 38u + 25u), static_cast<int>((3u - channel / 4u) * 38u + 12u)});
	}
	_midiLabel->SetPosition({0, 154}); _midiLabel->SetSize({148u, 22u});
	_LayoutChannelPanel();
	_collapse->SetPosition(expanderPosition); _collapse->SetSize(expanderSize);
	_LayoutRows();
}

std::shared_ptr<GuiButton> GuiVstRack::FreezeButton() const
{
	return _freezeButton;
}

unsigned int GuiVstRack::_FreezeHeight() const
{
	if (_model.FreezeAction) return std::clamp(_rowHeight, 32u, 40u);
	return _model.Heading.empty() ? 0u : 22u;
}

void GuiVstRack::_LayoutRows()
{
	_rowsGlobalY = GlobalPosition().Y;
	const auto rowPitch = _rowHeight + 4u;
	// Reserve room in a stack of take racks so Ctrl hover cannot move a row or cover a neighbor.
	const auto stripHeight = _streamRow || _reserveControlStrip ? _StripHeight() : 0u;
	const auto rowsHeight = static_cast<unsigned int>(_rows.size()) * rowPitch + stripHeight + 4u;
	const auto header = _FreezeHeight();
	const int top = _faderBottom - 4 - static_cast<int>(header);
	const auto hitWidth = _model.FreezeAction ? std::min(_width, header + 12u) : 0u;
	if (hitWidth)
	{
		const auto left = (_width - hitWidth) / (_model.Heading.empty() ? 2u : 1u);
		_freezeButton->SetPosition({static_cast<int>(left), top});
		_freezeButton->SetSize({hitWidth, header});
	}
	unsigned int footerRows = _previous->IsVisible() ? 1u : 0u;
	for (const auto& control : {_append, _recover, _clearRoutes, _diagnostic})
		if (control->IsVisible()) ++footerRows;
	const int available = std::clamp(GlobalPosition().Y + top - GuiStyle::StatusBarHeight
		- static_cast<int>(_bottomInset + footerRows * rowPitch) - _FrameFooter() - 4, static_cast<int>(rowPitch), 280);
	const auto height = std::min(rowsHeight, std::max(rowPitch + stripHeight, static_cast<unsigned int>(available)));
	_heading->SetPosition({0, top + static_cast<int>(header) / 2 - 11});
	_heading->SetSize({std::max(1u, _width - hitWidth), 22u});
	const auto scrollHeight = _rows.empty() ? 0u : height;
	_scroll->SetPosition({0, top - static_cast<int>(scrollHeight)}); _scroll->SetSize({_width, scrollHeight});
	_scroll->SetVisible(!_rows.empty());
	_content->SetSize({_width, rowsHeight});
	// Keep the button borders inside the scroll panel's inset clipping rectangle.
	const auto contentRect = _scroll->ContentRect();
	const auto rowWidth = static_cast<unsigned int>(std::max(1, contentRect.Right - contentRect.Left));
	for (std::size_t i = 0u; i < _rows.size(); ++i)
	{
		const auto y = static_cast<int>(rowsHeight - (i + 1u) * rowPitch - (_streamRow && i > *_streamRow ? stripHeight : 0u));
		for (auto& button : _rows[i].Buttons) { button->SetPosition({contentRect.Left, y}); button->SetSize({rowWidth, _rowHeight}); }
		const bool compact = _width < 180u;
		constexpr unsigned int controlHeight = 22u;
		constexpr unsigned int gap = 2u;
		const auto stripBottom = y - static_cast<int>(_StripHeight());
		auto& buttons = _rows[i].StreamButtons;
		const auto split = compact ? rowWidth / 2u : rowWidth * 2u / 5u;
		const auto audioRight = compact ? split : (rowWidth + split) / 2u;
		buttons[0]->SetPosition({contentRect.Left, compact ? stripBottom + static_cast<int>(controlHeight + gap) : stripBottom});
		buttons[0]->SetSize({std::max(1u, compact ? rowWidth : split - std::min(split, gap)), controlHeight});
		const auto audioLeft = compact ? 0u : split;
		buttons[1]->SetPosition({contentRect.Left + static_cast<int>(audioLeft), stripBottom});
		buttons[1]->SetSize({std::max(1u, audioRight - audioLeft - std::min(audioRight - audioLeft, gap)), controlHeight});
		buttons[2]->SetPosition({contentRect.Left + static_cast<int>(audioRight), stripBottom});
		buttons[2]->SetSize({std::max(1u, rowWidth - audioRight), controlHeight});
		_rows[i].Socket->SetPosition({contentRect.Left + 1, y + static_cast<int>((_rowHeight - 10u) / 2u)});
	}
	_scroll->SetSize({_width, scrollHeight}); // Refresh content metrics without resetting scroll.
	int bottom = top - static_cast<int>(scrollHeight) - _FrameFooter() - static_cast<int>(rowPitch);
	for (const auto& control : {_append, _recover, _clearRoutes, _diagnostic})
	{
		if (control == _append)
		{
			control->SetPosition({std::max(0, (static_cast<int>(_width) - static_cast<int>(_rowHeight)) / 2),
				bottom + (_model.FreezeAction ? _FrameFooter() : 4)});
			control->SetSize({_rowHeight, _rowHeight});
		}
		else { control->SetPosition({0, bottom}); control->SetSize({_width, _rowHeight}); }
		if (control->IsVisible()) bottom -= static_cast<int>(rowPitch);
	}
	_previous->SetPosition({0, bottom}); _next->SetPosition({static_cast<int>(_width / 2u), bottom});
	_previous->SetSize({_width / 2u, _rowHeight}); _next->SetSize({_width - _width / 2u, _rowHeight});
}

unsigned int GuiVstRack::_StripHeight() const noexcept
{
	return _width < 180u ? 48u : 24u;
}

bool GuiVstRack::_OverSlotStrip(std::size_t index, Position2d global) const
{
	const auto button = SlotButton(index);
	if (!button) return false;
	const auto origin = button->GlobalPosition();
	const auto size = button->GetSize();
	return Rect2d{origin.X, origin.Y - static_cast<int>(_StripHeight()),
		origin.X + static_cast<int>(size.Width), origin.Y + static_cast<int>(size.Height)}.Contains(global);
}

void GuiVstRack::SetViewport(Size2d viewport)
{
	const bool changed = _viewport != viewport || _rowsGlobalY != GlobalPosition().Y;
	_viewport = viewport;
	_LayoutChannelPanel();
	if (!changed) return;
	if (_templateCable) CancelInteraction();
	_LayoutRows();
}

void GuiVstRack::_LayoutChannelPanel()
{
	auto position = _channelPanelHome;
	if (_templateCable)
	{
		const auto origin = GlobalPosition();
		const auto size = _channels->GetSize();
		const auto heading = _midiLabel->Position().Y + static_cast<int>(_midiLabel->GetSize().Height);
		const auto dockX = std::max(0, static_cast<int>(_viewport.Width) - static_cast<int>(size.Width));
		const auto dockY = std::max(GuiStyle::StatusBarHeight, static_cast<int>(_viewport.Height) - heading);
		const auto global = origin + position;
		position = Position2d{std::clamp(global.X, 0, dockX),
			std::clamp(global.Y, GuiStyle::StatusBarHeight, dockY)} - origin;
	}
	if (_channels->Position() == position) return;
	if (_drag) CancelInteraction();
	_channels->SetPosition(position);
}

void GuiVstRack::SetTemplateCable(std::optional<TemplateCable> cable, std::function<void(TemplateChannel)> submit)
{
	if (_templateCable != cable)
	{
		CancelInteraction();
		_templateCable = std::move(cable);
		_LayoutChannelPanel();
		for (auto index = 0u; index < _toggles.size(); ++index)
		{
			std::optional<glm::vec3> highlight;
			if (_templateCable && _templateCable->Assignment.Channel == index + 1u)
				highlight = _templateCable->UseRedChannelText ? glm::vec3{1.0f, 0.12f, 0.12f} : glm::vec3{1.0f, 0.78f, 0.38f};
			_toggles[index]->SetTextHighlight(highlight);
		}
	}
	_submitTemplateChannel = std::move(submit);
}
void GuiVstRack::SetFeedback(std::string message)
{
	if (_feedback == message) return;
	_feedback = std::move(message);
	_presentationDirty = true;
}
void GuiVstRack::SetChannelsCollapsed(bool collapsed)
{
	// Close sibling grids before opening this one; collapsing never notifies.
	if (!collapsed && _collapsed && _channelsOpened) _channelsOpened();
	CancelInteraction();
	if (collapsed) _channels->ClearPointerState();
	_collapsed = collapsed; _channels->SetVisible(!collapsed);
	_collapse->SetToggleState(collapsed ? GuiToggleParams::TOGGLE_OFF : GuiToggleParams::TOGGLE_ON, true);
}

void GuiVstRack::SetAllowedMidiChannels(const std::vector<int>& channels)
{
	std::array<bool, 16> allowed{};
	for (const auto channel : channels)
		if (channel >= 1 && channel <= 16) allowed[static_cast<std::size_t>(channel - 1)] = true;
	if (_allowedChannels == allowed) return;
	_allowedChannels = allowed;
	_RefreshChannelToggles();
}

bool GuiVstRack::ChannelShownActive(unsigned int channel) const noexcept
{
	if (channel >= _allowedChannels.size()) return false;
	return _allowedChannels[channel];
}

void GuiVstRack::_RefreshChannelToggles()
{
	for (auto channel = 0u; channel < _toggles.size() && channel < 16u; ++channel)
		_toggles[channel]->SetToggleState(ChannelShownActive(channel) ? GuiToggleParams::TOGGLE_ON : GuiToggleParams::TOGGLE_OFF, true);
}
void GuiVstRack::CancelInteraction()
{
	if (_drag || _slotMove || _streamPress) _consumeRelease = true;
	if (_streamPress) _streamPress->ClearPointerState();
	_streamPress.reset();
	UpdateStreamHover({}, false);
	if (_slotMove) _slotMove->SourceButton->ClearPointerState();
	_slotMove.reset();
	if (_channelPress) _toggles[_channelPress->Channel]->ClearPointerState();
	_channelPress.reset();
	_drag.reset(); _hovered = false; _hoveredSlot.reset();
	if (_hoveredMidiSocket) _toggles[*_hoveredMidiSocket]->ApplyHoverState(false);
	_hoveredMidiSocket.reset();
	for (const auto& socket : _sourceSockets) socket->ApplyHoverState(false);
}
void GuiVstRack::ClearPointerState() { CancelInteraction(); GuiElement::ClearPointerState(); }
void GuiVstRack::SetVisible(bool visible)
{
	if (!visible) { ClearPointerState(); _revealHeld = false; }
	GuiElement::SetVisible(visible);
}
bool GuiVstRack::IsInView(Size2d viewport) const
{
	if (!IsVisible()) return false;
	const Rect2d window{0, 0, static_cast<int>(viewport.Width), static_cast<int>(viewport.Height)};
	for (const std::shared_ptr<GuiButton>& control : {std::static_pointer_cast<GuiButton>(_append), std::static_pointer_cast<GuiButton>(_collapse)})
	{
		const auto p = control->GlobalPosition(); const auto s = control->GetSize();
		if (!Rect2d{p.X, p.Y, p.X + static_cast<int>(s.Width), p.Y + static_cast<int>(s.Height)}.Intersected(window).IsEmpty()) return true;
	}
	return !_scroll->EffectiveContentRect(window).IsEmpty();
}
bool GuiVstRack::IsPresented() const
{
	if (!IsVisible()) return false;
	for (auto element = Parent(); element; element = element->Parent())
		if (!element->IsVisible()) return false;
	return true;
}

void GuiVstRack::_Geometry(std::vector<CableInteraction::Endpoint>& endpoints,
	std::vector<CableInteraction::Cable>& cables, std::vector<Link>& links) const
{
	if ((_model.Inactive && !_templateCable) || _toggles.size() != 16u) return;
	const auto origin = GlobalPosition();
	const auto bounds = Rect2d{0, 0, static_cast<int>(_viewport.Width), static_cast<int>(_viewport.Height)}
		.Translated({-origin.X, -origin.Y});
	const auto clipEndpoint = [](CableInteraction::Endpoint& endpoint, const Rect2d& clip) {
		if (const auto bounded = CableInteraction::ResolveBoundary(glm::dvec2{endpoint.Position.X, endpoint.Position.Y}, clip))
		{
			endpoint.Position = bounded->Position;
			endpoint.Continuation |= bounded->Clipped;
		}
		else endpoint.Continuation = true;
	};
	for (auto channel = 0u; channel < _toggles.size(); ++channel)
	{
		CableInteraction::Endpoint endpoint; endpoint.Kind = CableInteraction::EndpointKind::RackMidiChannel;
		endpoint.MidiChannel = channel;
		const auto control = _collapsed ? std::static_pointer_cast<GuiButton>(_collapse) : std::static_pointer_cast<GuiButton>(_toggles[channel]);
		const auto p = control->GlobalPosition() - origin; const auto s = control->GetSize();
		endpoint.Position = {p.X + static_cast<int>(s.Width) - 3, p.Y + static_cast<int>(s.Height / 2u)};
		if (_collapsed) endpoint.Position.Y += static_cast<int>(channel) - 8;
		endpoint.Continuation = _collapsed;
		if (_templateCable) clipEndpoint(endpoint, bounds);
		endpoints.push_back(std::move(endpoint));
	}
	const auto clip = _scroll->EffectiveContentRect({0, 0, static_cast<int>(_viewport.Width), static_cast<int>(_viewport.Height)})
		.Translated({-origin.X, -origin.Y});
	for (const auto& row : _rows)
	{
		CableInteraction::Endpoint endpoint; endpoint.Kind = CableInteraction::EndpointKind::RackVstPlugin;
		endpoint.PluginId = row.Id; endpoint.Available = row.Eligible && !_model.Suspended;
		const auto p = row.Socket->GlobalPosition() - origin;
		endpoint.Position = {p.X + 5, p.Y + 5};
		clipEndpoint(endpoint, clip);
		endpoints.push_back(std::move(endpoint));
	}
	for (auto channel = 0u; channel < 16u; ++channel)
		for (const auto& id : _model.ChannelRoutes[channel].PluginIds)
		{
			const auto finish = std::find_if(endpoints.begin() + 16u, endpoints.end(), [&](const auto& endpoint) { return endpoint.PluginId == id; });
			if (finish == endpoints.end()) continue;
			CableInteraction::Cable cable;
			cable.Route.Revision = _model.Revision; cable.Route.Kind = CableInteraction::RouteKind::StationRack;
			cable.Route.RouteIndex = links.size(); cable.Start = endpoints[channel]; cable.Finish = *finish;
			cables.push_back(std::move(cable)); links.push_back({channel, id});
		}
	if (_templateCable)
	{
		const auto& assignment = _templateCable->Assignment;
		auto& socket = endpoints.emplace_back();
		socket.Kind = CableInteraction::EndpointKind::RackTemplate;
		socket.PluginId = assignment.GroupId;
		socket.Position = _templateCable->Socket - origin;
		clipEndpoint(socket, bounds);
		if (assignment.Channel >= 1u && assignment.Channel <= 16u)
		{
			const auto channel = assignment.Channel - 1u;
			CableInteraction::Cable cable;
			cable.Route = {assignment.Revision, 0u, CableInteraction::RouteKind::StationRack, links.size()};
			cable.Start = endpoints[channel];
			cable.Finish = socket;
			cables.push_back(std::move(cable));
			links.push_back({channel, assignment.GroupId, true});
		}
	}
}

void GuiVstRack::BuildInteractionGeometry(std::vector<CableInteraction::Endpoint>& endpoints,
	std::vector<CableInteraction::Cable>& cables) const
{
	std::vector<Link> links; _Geometry(endpoints, cables, links);
}

ActionResult GuiVstRack::_Captured()
{
	return {true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, shared_from_this()};
}

bool GuiVstRack::_BeginDrag(Position2d point)
{
	if (!_model.Editable || ((_model.Inactive || _model.Suspended) && !_templateCable)) return false;
	std::vector<CableInteraction::Endpoint> endpoints;
	std::vector<CableInteraction::Cable> cables; std::vector<Link> links;
	_Geometry(endpoints, cables, links);
	const auto end = CableInteraction::HitCableEnd(cables, point, 9.0f);
	const auto cable = end ? std::optional<std::size_t>(end->first) : CableInteraction::HitCable(cables, point, 5.0f);
	if (cable)
	{
		const auto& connection = cables[*cable];
		if (connection.Start.Continuation) return false; // Expand channels to edit their individual identities.
		const auto moving = end ? end->second : CableInteraction::ClosestEnd(connection, point);
		if ((moving == CableInteraction::End::Start ? connection.Start : connection.Finish).Continuation) return false;
		const bool source = moving == CableInteraction::End::Start;
		if (source && !connection.Finish.Available) return false;
		const auto& link = links[*cable];
		if (link.Template)
			_drag = Drag{_model.Revision, true, link, link.Channel, link.Id, point, {}, true};
		else
			_drag = Drag{_model.Revision, source, link, link.Channel, link.Id, point, {}};
	}
	else if (const auto index = CableInteraction::HitEndpoint(endpoints, point, 9.0f))
	{
		const auto& endpoint = endpoints[*index];
		if (endpoint.Continuation || !endpoint.Available) return false;
		const bool source = endpoint.Kind == CableInteraction::EndpointKind::RackMidiChannel;
		_drag = Drag{_model.Revision, !source, {}, endpoint.MidiChannel.value_or(0u), endpoint.PluginId, point, {},
			endpoint.Kind == CableInteraction::EndpointKind::RackTemplate};
	}
	if (!_drag) return false;
	_UpdateDrag(point); return true;
}

void GuiVstRack::_UpdateDrag(Position2d point)
{
	if (!_drag) return;
	_drag->Pointer = point; _drag->Snap.reset();
	std::vector<CableInteraction::Endpoint> endpoints;
	std::vector<CableInteraction::Cable> cables; std::vector<Link> links;
	_Geometry(endpoints, cables, links);
	if (!_drag->MoveSource && endpoints.size() >= 16u + _rows.size())
	{
		// Drop onto the visible slot control while keeping the cable anchored to its socket.
		const auto origin = GlobalPosition();
		const auto clip = _scroll->EffectiveContentRect({0, 0, static_cast<int>(_viewport.Width), static_cast<int>(_viewport.Height)});
		for (std::size_t i = 0u; i < _rows.size(); ++i)
		{
			const auto& control = _rows[i].Buttons[0];
			const auto p = control->GlobalPosition(); const auto s = control->GetSize();
			const auto bounds = Rect2d{p.X, p.Y, p.X + static_cast<int>(s.Width), p.Y + static_cast<int>(s.Height)}.Intersected(clip);
			const auto& endpoint = endpoints[16u + i];
			if (endpoint.Available && bounds.Contains(point + origin))
			{ _drag->Snap = endpoint; return; }
		}
	}
	for (const auto& endpoint : endpoints)
		if (!endpoint.Continuation && endpoint.Available &&
			((endpoint.Kind == CableInteraction::EndpointKind::RackMidiChannel) == _drag->MoveSource) &&
			(!(_drag->Original && !_drag->Template) || endpoint.Kind != CableInteraction::EndpointKind::RackTemplate) &&
			CableInteraction::HitTest(endpoint, point, 13.0f)) { _drag->Snap = endpoint; break; }
}

void GuiVstRack::_RemoveLink(Routes& routes, const Link& link) const
{
	auto& route = routes[link.Channel]; std::erase(route.PluginIds, link.Id);
}

void GuiVstRack::_FinishDrag()
{
	const auto drag = std::exchange(_drag, std::nullopt);
	if (!drag || drag->Revision != _model.Revision || !_model.Editable) return;
	if (drag->Template || (drag->Snap && drag->Snap->Kind == CableInteraction::EndpointKind::RackTemplate))
	{
		if (_templateCable && _submitTemplateChannel && drag->Snap)
		{
			auto assignment = _templateCable->Assignment;
			assignment.Channel = 1u + (drag->MoveSource ? drag->Snap->MidiChannel.value() : drag->Channel);
			_submitTemplateChannel(std::move(assignment));
		}
		return;
	}
	if (_model.Inactive || _model.Suspended) return;
	Command command; command.Operation = Command::Kind::Routes; command.Revision = drag->Revision;
	command.ChannelRoutes = _model.ChannelRoutes;
	if (!drag->Snap && drag->Original)
	{
		std::vector<CableInteraction::Endpoint> endpoints; std::vector<CableInteraction::Cable> cables; std::vector<Link> links;
		_Geometry(endpoints, cables, links);
		if (CableInteraction::HitEndpoint(endpoints, drag->Pointer, 13.0f))
		{ SetFeedback("This socket cannot accept that cable."); return; }
	}
	if (drag->Original)
	{
		if (drag->Snap && !drag->MoveSource) std::erase(command.ChannelRoutes[drag->Original->Channel].PluginIds, drag->Original->Id);
		else _RemoveLink(command.ChannelRoutes, *drag->Original);
	}
	if (drag->Snap)
	{
		const auto channel = drag->MoveSource ? drag->Snap->MidiChannel.value() : drag->Channel;
		const auto& id = drag->MoveSource ? drag->Id : drag->Snap->PluginId;
		if (drag->Original && channel == drag->Original->Channel && id == drag->Original->Id) return;
		auto& route = command.ChannelRoutes[channel];
		if (std::find(route.PluginIds.begin(), route.PluginIds.end(), id) == route.PluginIds.end()) route.PluginIds.push_back(id);
	}
	else if (!drag->Original) return;
	if (command.ChannelRoutes != _model.ChannelRoutes && _submit) _submit(std::move(command));
}

void GuiVstRack::RefreshStreamLabels()
{
	if (!_streamRow) return;
	const auto index = *_streamRow;
	const auto& plugin = _model.Slots[index].Value.Plugin;
	if (!plugin) return;
	const auto& buttons = _rows[index].StreamButtons;
	const bool compact = _width < 180u;
	buttons[0]->SetText(compact ? "Template" : "Save template");
	buttons[0]->SetEnabled(_model.Editable && !_model.Suspended);
	buttons[1]->PresentStream(plugin->AudioEnabled(), "Audio", "A");
	buttons[2]->PresentStream(plugin->MidiEnabled(), "MIDI", "M");
	for (auto index = 1u; index < buttons.size(); ++index)
		buttons[index]->SetEnabled(_model.Editable && !_model.Suspended && plugin->HasMidiOutput());
}

bool GuiVstRack::UpdateStreamHover(Position2d point, bool enabled)
{
	const auto global = point + GlobalPosition();
	const auto clip = _scroll->EffectiveContentRect({0, 0, static_cast<int>(_viewport.Width), static_cast<int>(_viewport.Height)});
	std::optional<std::size_t> next;
	if (_streamPress && !enabled)
	{
		_streamPress->ClearPointerState();
		_streamPress.reset();
		_consumeRelease = true;
	}
	if (_streamPress || (enabled && _streamRow && clip.Contains(global) && _OverSlotStrip(*_streamRow, global)))
		next = _streamRow;
	else if (enabled && IsPresented() && IsEnabled() && !_drag && !_slotMove && clip.Contains(global))
	{
		for (std::size_t i = 0u; i < _model.Slots.size(); ++i)
		{
			const auto& slot = _model.Slots[i].Value;
			const auto button = SlotButton(i);
			if (!slot.Pending && slot.Plugin && slot.Plugin->IsLoaded()
				&& button && button->HitTest(button->GlobalToLocal(global)))
			{
				next = i;
				break;
			}
		}
	}
	if (_streamRow && _streamRow != next)
		for (auto& button : _rows[*_streamRow].StreamButtons) button->SetVisible(false);
	if (_streamRow != next)
	{
		const auto autoScroll = std::exchange(_stripAutoScroll, std::nullopt);
		if (autoScroll && _scroll->ScrollOffset() == autoScroll->second)
			_scroll->SetScrollOffset(autoScroll->first);
		_streamRow = next;
		_LayoutRows();
		if (_streamRow)
		{
			const auto bounds = _scroll->EffectiveContentRect({0, 0, static_cast<int>(_viewport.Width), static_cast<int>(_viewport.Height)});
			const auto control = _rows[*_streamRow].StreamButtons.back();
			const auto clipped = bounds.Bottom - control->GlobalPosition().Y;
			if (clipped > 0 && !bounds.IsEmpty())
			{
				const auto previous = _scroll->ScrollOffset();
				_scroll->SetScrollOffset(previous + clipped);
				_stripAutoScroll = std::make_pair(previous, _scroll->ScrollOffset());
			}
		}
	}
	if (_streamRow)
	{
		auto& buttons = _rows[*_streamRow].StreamButtons;
		RefreshStreamLabels();
		for (auto& button : buttons)
		{
			button->SetVisible(true);
			button->ApplyHoverState(button->IsEnabled() && button->HitTest(button->GlobalToLocal(global)));
		}
	}
	return _streamRow.has_value();
}

void GuiVstRack::MovePointer(TouchMoveAction action)
{
	_hoveredSlot.reset();
	for (const auto& row : _rows)
		for (const auto& button : row.Buttons) button->ApplyHoverState(false);
	if (_hoveredMidiSocket) _toggles[*_hoveredMidiSocket]->ApplyHoverState(false);
	_hoveredMidiSocket.reset();
	for (const auto& socket : _sourceSockets) socket->ApplyHoverState(false);
	if (!IsVisible()) { _hovered = false; return; }
	if (_slotMove) { _UpdateSlotMove(action.Position); return; }
	if (_drag) { _UpdateDrag(action.Position); return; }
	std::vector<CableInteraction::Endpoint> endpoints;
	std::vector<CableInteraction::Cable> cables; std::vector<Link> links;
	_Geometry(endpoints, cables, links);
	const auto hoveredEndpoint = CableInteraction::HitEndpoint(endpoints, action.Position, 12.0f);
	if (!_collapsed && hoveredEndpoint && endpoints[*hoveredEndpoint].MidiChannel)
	{
		_hoveredMidiSocket = *endpoints[*hoveredEndpoint].MidiChannel;
		_sourceSockets[*_hoveredMidiSocket]->ApplyHoverState(true);
		_toggles[*_hoveredMidiSocket]->ApplyHoverState(true);
	}
	_hovered = CableInteraction::HitEndpoint(endpoints, action.Position, 12.0f).has_value()
		|| CableInteraction::HitCable(cables, action.Position, 7.0f).has_value()
		|| (_collapsed && _collapse->HitTest(_collapse->ParentToLocal(action.Position)));
	const auto point = action.Position + GlobalPosition();
	const auto hitsControl = [point](const auto& control, Rect2d clip)
	{
		if (!control->IsVisible()) return false;
		const auto p = control->GlobalPosition(); const auto s = control->GetSize();
		return Rect2d{p.X, p.Y, p.X + static_cast<int>(s.Width), p.Y + static_cast<int>(s.Height)}
			.Intersected(clip).Contains(point);
	};
	const auto window = Rect2d{0, 0, static_cast<int>(_viewport.Width), static_cast<int>(_viewport.Height)};
	if (!_collapsed)
		for (const auto& toggle : _toggles)
			_hovered = _hovered || hitsControl(toggle, window);
	const auto clip = _scroll->EffectiveContentRect(window);
	for (std::size_t i = 0u; i < _rows.size(); ++i)
		if (const auto button = SlotButton(i); button && hitsControl(button, clip))
		{
			_hoveredSlot = i;
			_hovered = true;
		}
}

ActionResult GuiVstRack::OnAction(TouchMoveAction action)
{
	if (_streamPress)
	{
		const auto point = action.Position + GlobalPosition();
		_streamPress->ApplyHoverState(_streamPress->HitTest(_streamPress->GlobalToLocal(point)));
		return _Captured();
	}
	if (_slotMove)
	{
		if (action.Index != _slotMove->Index || action.Touch != _slotMove->Touch) return _Captured();
		if (action.Touch == TouchAction::TOUCH_MOUSE && action.MouseButtonsDown == 0u) CancelInteraction();
		else _UpdateSlotMove(action.Position);
		return _Captured();
	}
	if (_channelPress && action.Index == _channelPress->Index && action.Touch == _channelPress->Touch)
	{
		if (action.Touch == TouchAction::TOUCH_MOUSE && action.MouseButtonsDown == 0u)
		{
			CancelInteraction(); return _Captured();
		}
		if (!_drag && (std::abs(action.Position.X - _channelPress->Position.X) > 4 ||
			std::abs(action.Position.Y - _channelPress->Position.Y) > 4))
		{
			const auto channel = _channelPress->Channel;
			if (_model.Editable && !_model.Inactive && !_model.Suspended)
			{
				_drag = Drag{_model.Revision, false, {}, channel, {}, action.Position, {}};
				_UpdateDrag(action.Position);
			}
		}
		// Keep the pressed channel lit even after the pointer leaves its bounds.
		if (_drag) _toggles[_channelPress->Channel]->ApplyHoverState(true);
	}
	MovePointer(action);
	if (_drag || _channelPress) return _Captured();
	return GuiElement::OnAction(action);
}

ActionResult GuiVstRack::OnAction(TouchAction action)
{
	if (!IsVisible() || !IsEnabled()) return ActionResult::NoAction();
	if (_streamPress)
	{
		if (action.State == TouchAction::TOUCH_UP && action.Index == 0)
		{
			const auto button = std::exchange(_streamPress, {});
			const auto point = action.Position + GlobalPosition();
			const auto clip = _scroll->EffectiveContentRect({0, 0, static_cast<int>(_viewport.Width), static_cast<int>(_viewport.Height)});
			if ((action.Modifiers & base::Action::MODIFIER_CTRL) && clip.Contains(point))
			{
				auto local = action;
				local.Position = button->GlobalToLocal(point);
				button->OnAction(local);
			}
			button->ClearPointerState();
			UpdateStreamHover(action.Position, (action.Modifiers & base::Action::MODIFIER_CTRL) != 0);
		}
		return _Captured();
	}
	if (_streamRow && (action.Modifiers & base::Action::MODIFIER_CTRL) && action.Index == 0 && action.State == TouchAction::TOUCH_DOWN)
	{
		const auto point = action.Position + GlobalPosition();
		for (const auto& button : _rows[*_streamRow].StreamButtons)
			if (button->HitTest(button->GlobalToLocal(point)))
			{
				if (!button->IsEnabled()) return _Captured();
				_streamPress = button;
				action.Position = button->GlobalToLocal(point);
				button->OnAction(action);
				return _Captured();
			}
	}
	if (_consumeRelease && action.State == TouchAction::TOUCH_DOWN && action.Index == 0) _consumeRelease = false;
	if (_consumeRelease)
	{
		if (action.State == TouchAction::TOUCH_UP && action.Index == 0) _consumeRelease = false;
		return _Captured();
	}
	if (_slotMove)
	{
		if (action.Index == 1 && action.State == TouchAction::TOUCH_DOWN) CancelInteraction();
		else if (action.Index == _slotMove->Index && action.Touch == _slotMove->Touch && action.State == TouchAction::TOUCH_UP)
		{ _UpdateSlotMove(action.Position); _FinishSlotMove(action); }
		return _Captured();
	}
	if (_drag)
	{
		if (action.Index == 1 && action.State == TouchAction::TOUCH_DOWN) CancelInteraction();
		else if (action.Index == 0 && action.State == TouchAction::TOUCH_UP)
		{
			_UpdateDrag(action.Position); _FinishDrag();
			if (_channelPress) _toggles[_channelPress->Channel]->ClearPointerState();
			_channelPress.reset();
		}
		return _Captured();
	}
	if (_channelPress && action.State == TouchAction::TOUCH_UP)
	{
		const auto press = std::exchange(_channelPress, std::nullopt);
		if (action.Index == press->Index && action.Touch == press->Touch)
		{
			action.Position = _toggles[press->Channel]->GlobalToLocal(action.Position + GlobalPosition());
			return _toggles[press->Channel]->OnAction(action);
		}
		_toggles[press->Channel]->ClearPointerState();
		return _Captured();
	}
	if (action.Index == 0 && action.State == TouchAction::TOUCH_DOWN)
	{
		// Disconnect all cables on this channel. Enabled channels then broadcast.
		if ((action.Modifiers & base::Action::MODIFIER_ALT) && !_collapsed && _model.Editable && !_model.Inactive)
		{
			std::vector<CableInteraction::Endpoint> endpoints; std::vector<CableInteraction::Cable> cables; std::vector<Link> links;
			_Geometry(endpoints, cables, links);
			for (const auto& endpoint : endpoints)
				if (endpoint.MidiChannel && CableInteraction::HitTest(endpoint, action.Position, 9.0f))
				{
					Command command; command.Operation = Command::Kind::Routes; command.Revision = _model.Revision;
					command.ChannelRoutes = _model.ChannelRoutes; command.ChannelRoutes[*endpoint.MidiChannel] = {};
					if (_submit) _submit(std::move(command)); _consumeRelease = true; return _Captured();
				}
		}
		if (_BeginDrag(action.Position) || _BeginSlotMove(action)) return _Captured();
	}
	auto result = GuiElement::OnAction(action);
	if (action.Index == 0 && action.State == TouchAction::TOUCH_DOWN && !_collapsed && result.IsEaten)
	{
		for (auto channel = 0u; channel < _toggles.size(); ++channel)
			if (result.ActiveElement.lock() == _toggles[channel])
			{
				_channelPress = ChannelPress{channel, action.Position, action.Index, action.Touch};
				result.ActiveElement = shared_from_this();
				break;
			}
	}
	return result;
}

ActionResult GuiVstRack::OnAction(KeyAction action)
{
	if (action.KeyChar == 27u && (_drag || _slotMove || _consumeEscape))
	{
		if (action.KeyActionType == KeyAction::KEY_DOWN) { CancelInteraction(); _consumeEscape = true; }
		else _consumeEscape = false;
		return {true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {}};
	}
	return GuiElement::OnAction(action);
}

bool GuiVstRack::RouteHitTest(Position2d point)
{
	if (!IsEnabled() || !IsVisible()) return false;
	std::vector<CableInteraction::Endpoint> endpoints; std::vector<CableInteraction::Cable> cables; std::vector<Link> links;
	_Geometry(endpoints, cables, links);
	return _slotMove.has_value() || _drag.has_value() || CableInteraction::HitEndpoint(endpoints, point, 9.0f).has_value()
		|| CableInteraction::HitCable(cables, point, 5.0f).has_value() || _ChildRectHitTest(point);
}

std::shared_ptr<base::GuiElement> GuiVstRack::FindTopmostDescendant(Position2d point)
{
	// Socket/cable gestures precede the underlying slot/channel buttons.
	std::vector<CableInteraction::Endpoint> endpoints; std::vector<CableInteraction::Cable> cables; std::vector<Link> links;
	_Geometry(endpoints, cables, links);
	if (IsEnabled() && IsVisible() && (CableInteraction::HitEndpoint(endpoints, point, 9.0f) || CableInteraction::HitCable(cables, point, 5.0f))) return shared_from_this();
	// The rack arbitrates clicks and drags on the same slot button.
	if (IsEnabled() && IsVisible())
	{
		const auto global = point + GlobalPosition();
		const auto clip = _scroll->EffectiveContentRect({0, 0, static_cast<int>(_viewport.Width), static_cast<int>(_viewport.Height)});
		if (clip.Contains(global))
			for (std::size_t i = 0u; i < _model.Slots.size(); ++i)
				if (const auto button = SlotButton(i); button && button->IsEnabled()
					&& button->HitTest(button->GlobalToLocal(global))) return shared_from_this();
	}
	return GuiElement::FindTopmostDescendant(point);
}

void GuiVstRack::_InitResources(resources::ResourceLib& resources, bool force)
{
	GuiElement::_InitResources(resources, force);
	_cableRenderer.InitResources(resources);
	_freezeFrame.InitResources(resources, force);
}

void GuiVstRack::_ReleaseResources()
{
	GuiElement::_ReleaseResources();
	_cableRenderer.ReleaseResources();
	_freezeFrame.ReleaseResources();
}

void GuiVstRack::Draw(base::DrawContext& context)
{
	if (!IsVisible()) return;
	// Scene hover picking may select the socket/rack instead of the channel button.
	if (_hoveredMidiSocket)
	{
		_toggles[*_hoveredMidiSocket]->ApplyHoverState(true);
		_sourceSockets[*_hoveredMidiSocket]->ApplyHoverState(true);
	}
	// Picking returns the rack so it can capture slot gestures; retain button hover feedback.
	if (_hoveredSlot)
		if (const auto button = SlotButton(*_hoveredSlot)) button->ApplyHoverState(true);
	if (_slotMove && !_slotMove->Dragging)
		_slotMove->SourceButton->ApplyHoverState(_slotMove->SourceButton->HitTest(
			_slotMove->SourceButton->GlobalToLocal(_slotMove->Pointer + GlobalPosition())));
	GuiElement::Draw(context);
	auto& gl = dynamic_cast<graphics::GlDrawContext&>(context);
	const auto p = Position(); gl.PushMvp(glm::translate(glm::mat4(1.0f), glm::vec3(p.X, p.Y, 0.0f)));
	_DrawFreeze(gl); _DrawCables(gl); _DrawSlotMove(gl); gl.PopMvp();
}

void GuiVstRack::_DrawFreeze(graphics::GlDrawContext& context)
{
	if (!_model.FreezeAction || !_scroll->IsVisible()) return;
	const auto area = _scroll->GetSize();
	const auto button = _freezeButton->GetSize();
	const auto p = _freezeButton->Position();
	const auto bottom = _FrameBottom();
	const utils::Size2d size{area.Width + 2u * _FrameMargin, static_cast<unsigned int>(p.Y - bottom) + button.Height};
	_freezeFrame.SetSize(size);
	// The hit area stays generous. Its centre defines both the badge and
	// the top edge, so the two stay aligned as the viewport changes.
	const auto centerX = p.X + button.Width * 0.5f + _FrameMargin;
	const auto centerY = p.Y + button.Height * 0.5f - bottom;
	const auto ready = *_model.FreezeAction == Command::Kind::Unfreeze;
	const auto pending = *_model.FreezeAction == Command::Kind::CancelFreeze;
	const auto progress = ready ? 1.f : pending ? std::clamp(_model.FreezeProgress, 0.f, 0.97f) : -1.f;
	context.SetUniform("RackFrame", glm::vec4{size.Width, size.Height, centerX, centerY});
	context.SetUniform("FreezeBadge", glm::vec3{button.Height * 0.38f, progress, _freezeButton->Hovered ? 1.f : 0.f});
	context.PushMvp(glm::translate(glm::mat4(1.f), glm::vec3(-_FrameMargin, bottom, 0.f)));
	_freezeFrame.Draw(context);
	context.PopMvp();
}

void GuiVstRack::_DrawCables(graphics::GlDrawContext& context)
{
	const auto now = std::chrono::steady_clock::now();
	const auto elapsed = std::chrono::duration<float>(now - _lastCableFrame).count();
	_lastCableFrame = now;
	const bool revealed = _revealHeld || _hovered || _drag || now < _cableEditRevealUntil;
	_cableAlpha = CableInteraction::FadeAlpha(_cableAlpha, revealed, elapsed, _slowCableFade);
	if (_cableAlpha <= 0.0f && !_templateCable)
	{
		_slowCableFade = false;
		return;
	}
	if (!_cableRenderer.IsReady()) return;
	std::vector<CableInteraction::Endpoint> endpoints;
	std::vector<CableInteraction::Cable> cables;
	std::vector<Link> links;
	_Geometry(endpoints, cables, links);

	_cableStrokes.clear();
	const auto append = [&](Position2d start, Position2d finish, unsigned int channel, bool available, bool isTemplate)
	{
		const float hue = static_cast<float>((channel * 7u) % 16u) / 15.0f;
		const bool enabled = _allowedChannels[channel] && !_model.Suspended;
		const auto inner = enabled && available
			? glm::vec4{ 0.3f + hue * 0.6f, 0.9f - hue * 0.4f, 1.0f - hue * 0.3f, 0.85f * _cableAlpha }
			: glm::vec4{ 0.55f, 0.55f, 0.55f, 0.55f * _cableAlpha };
		auto outerColor = isTemplate ? glm::vec4{ 0.63f, 0.63f, 0.63f, 0.9f }
			: inner * glm::vec4{ 0.45f, 0.45f, 0.45f, 1.0f };
		auto innerColor = isTemplate ? glm::vec4{ 0.24f, 0.24f, 0.24f, 1.0f } : inner;
		outerColor.a *= context.Opacity();
		innerColor.a *= context.Opacity();
		_cableStrokes.push_back({
			CableInteraction::CurveControls(CableInteraction::RouteKind::StationRack, start, finish), outerColor, innerColor });
	};

	for (std::size_t i = 0u; i < cables.size(); ++i)
		append(cables[i].Start.Position, cables[i].Finish.Position, links[i].Channel, cables[i].Finish.Available, links[i].Template);
	if (_drag)
	{
		const auto fixed = std::find_if(endpoints.begin(), endpoints.end(), [&](const auto& endpoint) {
			return _drag->MoveSource ? endpoint.PluginId == _drag->Id : endpoint.MidiChannel == _drag->Channel;
		});
		if (fixed != endpoints.end())
		{
			const auto moving = _drag->Snap ? _drag->Snap->Position : _drag->Pointer;
			const bool templateDrag = _drag->Template || (_drag->Snap && _drag->Snap->Kind == CableInteraction::EndpointKind::RackTemplate);
			append(_drag->MoveSource ? moving : fixed->Position, _drag->MoveSource ? fixed->Position : moving,
				_drag->Channel, !_drag->MoveSource || fixed->Available, templateDrag);
		}
	}
	_cableRenderer.Draw(context, _cableStrokes);
}

bool GuiVstRack::_BeginSlotMove(const TouchAction& action)
{
	if (!_model.Editable || !_model.ShowStructureControls || _model.Inactive) return false;
	const auto point = action.Position + GlobalPosition();
	const auto clip = _scroll->EffectiveContentRect({0, 0, static_cast<int>(_viewport.Width), static_cast<int>(_viewport.Height)});
	if (!clip.Contains(point)) return false;
	for (std::size_t i = 0u; i < _model.Slots.size(); ++i)
	{
		const auto button = std::static_pointer_cast<Button>(SlotButton(i));
		if (!button || !button->IsEnabled() || !button->HitTest(button->GlobalToLocal(point))) continue;
		const auto& row = _rows[i];
		vst::RackMove move{_model.OwnerScope, _model.OwnerId, row.Id, row.Ordinal, row.Ordinal, _model.Revision};
		_slotMove = SlotMove{std::move(move), {}, button, action.Position, action.Position,
			point - button->GlobalPosition(), false, action.Index, action.Touch};
		auto press = action; press.Position = button->GlobalToLocal(point);
		button->OnAction(press);
		return true;
	}
	return false;
}

void GuiVstRack::_UpdateSlotMove(Position2d point)
{
	if (!_slotMove) return;
	auto& move = *_slotMove;
	move.Pointer = point;
	if (!move.Dragging)
	{
		if (_model.TotalSlots < 2u || (std::abs(point.X - move.Start.X) <= 4 && std::abs(point.Y - move.Start.Y) <= 4)) return;
		move.Dragging = true;
		move.SourceButton->ClearPointerState(); // A drag must never open the plugin editor on release.
	}
	move.Target.reset();
	point = point + GlobalPosition();
	const auto clip = _scroll->EffectiveContentRect({0, 0, static_cast<int>(_viewport.Width), static_cast<int>(_viewport.Height)});
	for (std::size_t i = 0u; i < _model.Slots.size(); ++i)
	{
		const auto button = SlotButton(i);
		const auto p = button->GlobalPosition(); const auto size = button->GetSize();
		if (Rect2d{p.X, p.Y, p.X + static_cast<int>(size.Width), p.Y + static_cast<int>(size.Height)}
			.Intersected(clip).Contains(point)) move.Target = _rows[i].Ordinal;
	}
}

void GuiVstRack::_FinishSlotMove(const TouchAction& action)
{
	auto move = std::exchange(_slotMove, std::nullopt);
	if (!move) return;
	if (!move->Dragging)
	{
		auto release = action;
		release.Position = move->SourceButton->GlobalToLocal(action.Position + GlobalPosition());
		move->SourceButton->OnAction(release);
		return;
	}
	if (!move->Target || move->Move.Revision != _model.Revision || !_model.Editable
		|| *move->Target == move->Move.Source) return;
	move->Move.Target = *move->Target;
	Command command; command.Operation = Command::Kind::Move; command.Revision = move->Move.Revision;
	command.Identity = move->Move.PluginId; command.Ordinal = move->Move.Source; command.Move = std::move(move->Move);
	if (_submit) _submit(std::move(command));
}

void GuiVstRack::_DrawSlotMove(graphics::GlDrawContext& context)
{
	if (!_slotMove || !_slotMove->Dragging || !_cableRenderer.IsReady()) return;

	std::array<graphics::CableRenderer::Line, 8> lines;
	std::size_t count = 0u;
	const auto outline = [&](Rect2d rect, glm::vec4 color)
	{
		if (rect.IsEmpty()) return;
		const std::array<glm::vec2, 4> corners{{
			{rect.Left, rect.Bottom}, {rect.Right, rect.Bottom},
			{rect.Right, rect.Top}, {rect.Left, rect.Top}}};
		color.a *= context.Opacity();
		for (std::size_t i = 0u; i < corners.size(); ++i)
			lines[count++] = { corners[i], corners[(i + 1u) % corners.size()], color };
	};
	const auto origin = GlobalPosition();
	const auto clip = _scroll->EffectiveContentRect({0, 0, static_cast<int>(_viewport.Width), static_cast<int>(_viewport.Height)})
		.Translated({-origin.X, -origin.Y});
	if (_slotMove->Target)
		for (const auto& row : _rows)
			if (row.Ordinal == *_slotMove->Target)
			{
				const auto p = row.Buttons[0]->GlobalPosition() - origin;
				const auto size = row.Buttons[0]->GetSize();
				outline(Rect2d{p.X, p.Y, p.X + static_cast<int>(size.Width), p.Y + static_cast<int>(size.Height)}.Intersected(clip),
					{1.0f, 0.9f, 0.35f, 1.0f});
				break;
			}
	const auto p = _slotMove->Pointer - _slotMove->Offset;
	const auto size = _slotMove->SourceButton->GetSize();
	outline({p.X, p.Y, p.X + static_cast<int>(size.Width), p.Y + static_cast<int>(size.Height)},
		_slotMove->Target ? glm::vec4{0.4f, 0.85f, 1.0f, 0.85f} : glm::vec4{1.0f, 0.3f, 0.25f, 0.85f});
	_cableRenderer.DrawLines(context, std::span(lines).first(count));
}
