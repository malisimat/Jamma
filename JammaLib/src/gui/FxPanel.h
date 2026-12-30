#pragma once

#include "VstRackControls.h"
#include "../midi/PerformanceKnobs.h"
#include "../audio/AudioHost.h"

namespace gui
{
	// Window-owned controls. Picking a module and opening an editor can pump
	// messages, so defer native work and validate the revision again on return.
	class FxPanel final : public base::GuiElement
	{
	public:
		FxPanel(VstRackControls::Host host, audio::AudioHost& audio, midi::PerformanceKnobs& knobs);
		using GuiElement::OnAction;
		actions::ActionResult OnAction(actions::GuiAction action) override;
		void UpdateLocked(base::SelectDepth depth, utils::Size2d viewport, bool visible, bool painting,
			int left = 0, int right = 0);
		void FlushLocked();
		void Pump();
		void Reset();
		void SelectLocked(base::SelectDepth depth);
		void Prefer(const std::shared_ptr<base::GuiElement>& source);
		bool ConsumeKeyRelease(const actions::KeyAction& action);
		void ResetKeys() { _held.reset(); }
		bool HandleKeyLocked(const actions::KeyAction& action, bool fresh);
		std::string Feedback(base::GuiElement* target) const;
		bool Expanded() const { return _frame->IsVisible(); }
	private:
		void _InitReceivers() override;
		void _SetExpanded(bool open);
		void _UpdateView(bool master, utils::Size2d viewport);
		void _ClearTail();
		void _AdjustLocked(int delta);
		void _ActivateLocked();
		std::string _Hint() const;
		void _Notify(std::string message);
		class SendBinding;
		void _BindSend(const std::shared_ptr<GuiSlider>& knob, const std::shared_ptr<audio::SendGain>& gain,
			std::string_view label);
		void _UpdateSends();
		struct PendingSend { std::weak_ptr<audio::SendGain> Gain; float Value; };
		std::vector<PendingSend> _pending;

		VstRackControls::Host _host;
		audio::AudioHost& _audio;
		midi::PerformanceKnobs& _knobs;
		std::weak_ptr<base::GuiElement> _reference;
		std::array<std::weak_ptr<vst::IVstPlugin>, 4> _refreshAttempts{};
		std::array<unsigned, 4> _refreshIds{};
		bool _killPending = false;
		std::shared_ptr<GuiToggle> _handle;
		std::shared_ptr<GuiPanel> _frame;
		std::array<std::shared_ptr<GuiVstRack>, 2> _views;
		class OutputFader;
		std::shared_ptr<OutputFader> _output;
		std::shared_ptr<GuiLabel> _outputLabel, _outputLevel;
		std::vector<io::JamFile::VstEntry>& _entries;
		struct Intent { bool Master; GuiVstRack::Command Command; };
		std::optional<Intent> _intent;
		std::array<std::optional<std::vector<io::JamFile::VstEntry>>, 2> _repair;
		std::uint64_t _revision = 1;
		enum class Control { Global, Master, Timing, Target, Kill, K1, K2, K3, K4, Back, Count };
		Control _control = Control::Global;
		std::optional<unsigned> _assignment;
		std::bitset<256> _held;
		std::string _message, _lastStatus;
		std::chrono::steady_clock::time_point _until{};
	};
}
