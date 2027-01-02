#pragma once

#include <bitset>
#include <functional>
#include <optional>
#include "GuiRack.h"
#include "../engine/FreezeOperation.h"
#include "../actions/KeyAction.h"
#include "GuiVstRack.h"
#include "RuntimeDialogs.h"
#include "../vst/VstEditorWindowManager.h"

namespace gui
{
	// Window-thread presentation/gestures. Engine membership and slot access use
	// Scene's existing off-callback lock; native dialogs/editors never hold it.
	class VstRackControls
	{
	public:
		struct Host
		{
			std::mutex& Mutex;
			const std::vector<std::shared_ptr<engine::Station>>& Stations;
			vst::VstEditorWindowManager& Editors;
			std::function<bool()> EditsEnabled;
			std::function<void()> Commit;
			std::function<std::wstring()> PickPlugin;
			std::function<RuntimeDialogDecision(std::string, std::string, std::string)> Confirm;
			std::function<void(const std::wstring&)> ShowError;
			std::function<void(std::string)> Feedback;
			GuiPopupManager* Popups = nullptr;
			std::function<void(std::string)> HoverStatus;
			std::function<bool()> TimingEditable;
			// Synchronous window-thread edit with audio drained by SessionControl.
			std::function<bool(const std::function<bool()>&)> EditProgramFx;
		};

		bool FreezeBusy() const { return _freeze.Busy(); }
		explicit VstRackControls(Host host) : _host(std::move(host)) {}
		~VstRackControls();
		std::optional<actions::ActionResult> OnKeyboard(const actions::KeyAction& action, base::SelectDepth depth,
			const std::shared_ptr<base::GuiElement>& hovering, const std::vector<std::shared_ptr<engine::Station>>& stations);
		std::shared_ptr<engine::Station> ExpandedStation() const;
		bool ConsumeTemplateRelease(const actions::KeyAction& action);
		void ResetTemplateKeys() noexcept { _templateKeys.reset(); }
		bool HandleTemplateShortcut(const actions::KeyAction& action);
		bool UpdateLocked(base::SelectDepth depth, const glm::mat4& projection, utils::Size2d viewport, bool visible);
		const std::shared_ptr<base::GuiElement>& StationViews() const noexcept { return _stationViews; }
		std::shared_ptr<GuiVstRack> LiveView(const std::shared_ptr<engine::Station>& station) const;
		void VisitStationViews(const std::function<void(GuiVstRack&)>& visit) const;
		void Pump();
		void Reset();

	private:
		struct Target
		{
			std::shared_ptr<engine::Station> Station;
			std::shared_ptr<engine::LoopTake> Take;
			std::shared_ptr<engine::Loop> Loop;
			std::string PluginId;
			std::optional<base::SelectDepth> LiveDepth;
			std::shared_ptr<midi::MidiLoop> Stream;
		};
		struct Intent
		{
			Target Owner;
			base::Action::Modifiers Modifiers;
			std::optional<GuiVstRack::Command> RackCommand;
		};
		struct PendingLoad
		{
			Target Owner;
			std::wstring Path;
		};
		struct TemplateLoad
		{
			std::weak_ptr<engine::Station> Station;
			std::shared_ptr<vst::RackGroupLoadResult> Result;
			unsigned int StationNumber;
			bool OpenInstrument = true;
			std::weak_ptr<vst::IVstPlugin> RemovedPlugin;
		};
		class StationRackPanel;
		enum class TemplateEdit { Open, Mode, Store, Add, Slot, Move, Audio, Midi, Channel, SelectNoMidiChannels, SelectAllMidiChannels };
		struct TemplateIntent
		{
			std::weak_ptr<engine::Station> Station;
			TemplateEdit Edit;
			GuiVstRack::Command Slot;
			std::optional<io::JamFile::VstRackMode> Mode;
			std::optional<GuiVstRack::TemplateChannel> Channel;
		};
		bool _AvailableLocked(const Target& target) const;
		std::vector<vst::VstRackSlot> _SlotsLocked(const Target& target) const;
		static vst::VstRackSlot _GroupSlot(const std::vector<io::JamFile::VstEntry>& entries,
			const std::shared_ptr<vst::VstChain>& chain, std::size_t index);
		bool _PresentStationPanelLocked(const std::shared_ptr<engine::Station>& station, base::SelectDepth depth,
			const glm::mat4& projection, utils::Size2d viewport, bool visible);
		void _PresentLiveLocked(const std::shared_ptr<engine::Station>& station, base::SelectDepth depth, GuiVstRack& view);
		void _PresentTemplateLocked(const std::shared_ptr<engine::Station>& station, StationRackPanel& panel);
		void _PumpTemplateEditor(const TemplateIntent& intent);
		void _PumpTemplateLoads();
		void _PumpTemplateWrite(const Intent& intent);
		void _PumpGroup(const Intent& intent);
		void _Feedback(std::string message) const;
		struct Confirmation
		{
			Intent Captured;
			vst::VstRackSlot Slot;
			std::uint64_t RackRevision;
			RuntimeDialogDecision Decision;
		};
		void _RequestConfirmation(const Intent& intent, vst::VstRackSlot slot, std::uint64_t revision,
			std::string title, std::string message, std::string accept);
		void _CompleteConfirmation();
		void _ShowError(const std::wstring& message) const;
		vst::VstRackSlot _SlotLocked(const Target& target) const;
		bool _LoadLocked(const Target& target, const std::wstring& path);
		bool _UnloadLocked(const Target& target, const std::string& identity);
		void _PresentLocked(const std::shared_ptr<GuiRack>& rack, Target target, const std::string& label);
		void _PresentChildLocked(const std::shared_ptr<GuiRack>& rack, const Target& target, const std::string& label);
		void _PumpStream(const Intent& intent, const std::function<bool()>& valid);
		void _PumpChild(const Intent& intent);
		void _PresentStationLocked(const std::shared_ptr<engine::Station>& station);
		void _PumpStation(const Intent& intent);
		using Freeze = engine::FreezeOperation;
		static Freeze::Scope _Scope(const Target& owner)
			{ return {owner.Station.get(), owner.Take.get(), owner.Loop.get(), owner.Stream.get()}; }
		void _FreezeModel(const Target& owner, GuiVstRack::Model& model) const;
		void _PumpFreeze(const Intent& intent);
		Freeze _freeze;
		Host _host;
		// UI thread only. An intent owns the exact hierarchy before any modal pump.
		std::optional<Intent> _intent;
		std::optional<Confirmation> _confirmation;
		std::vector<PendingLoad> _loads;
		std::vector<TemplateLoad> _templateLoads;
		std::bitset<9> _templateKeys;
		std::shared_ptr<base::GuiElement> _stationViews = std::make_shared<base::GuiElement>(base::GuiElementParams{});
		std::vector<std::shared_ptr<StationRackPanel>> _stationPanels;
		std::optional<TemplateIntent> _templateIntent;
		bool _busy = false;
		std::shared_ptr<int> _lifetime = std::make_shared<int>(0);
	};
}
