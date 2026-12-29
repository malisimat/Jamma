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
		void UpdateLocked(base::SelectDepth depth, utils::Size2d viewport, bool visible, bool painting);
		void FlushLocked();
		void Pump();
		void Reset();
		void SelectLocked(base::SelectDepth depth);
		void Prefer(const std::shared_ptr<base::GuiElement>& source);
	private:
		void _InitReceivers() override;
		std::shared_ptr<GuiButton> _Button(std::string text, int x, int y, unsigned int width);
		std::shared_ptr<GuiSlider> _Slider(unsigned int index, int x);
		VstRackControls::Host _host;
		audio::AudioHost& _audio;
		midi::PerformanceKnobs& _knobs;
		std::array<std::shared_ptr<GuiButton>, 4> _jobs;
		std::array<std::shared_ptr<GuiSlider>, 4> _controls;
		std::shared_ptr<GuiButton> _edit, _notice;
		std::array<std::shared_ptr<GuiButton>, 7> _assign;
		bool _editing = false;
		unsigned _row = 0;
		std::shared_ptr<GuiButton> _kill, _master, _bypass, _depth;
		std::weak_ptr<base::GuiElement> _reference;
		std::array<std::weak_ptr<vst::IVstPlugin>, 4> _refreshAttempts{};
		std::array<unsigned, 4> _refreshIds{};
		bool _killPending = false, _changed = false, _routed = false;
		std::shared_ptr<GuiButton> _activity, _wire, _back, _live, _latency;
		void _ClearTail();
		void _ApplyLocked(const actions::GuiAction& action);
		struct PendingAction { actions::GuiAction Action; std::uint64_t Revision; };
		std::vector<PendingAction> _pending;
		std::uint64_t _displayed = 0;
		std::shared_ptr<GuiButton> _toggle, _confirm, _zero, _status;
		std::shared_ptr<GuiSlider> _send, _trim;
		std::shared_ptr<GuiVstRack> _view;
		engine::SendSelection _selection;
		std::vector<io::JamFile::VstEntry>& _entries;
		std::optional<GuiVstRack::Command> _intent;
		std::array<std::optional<std::vector<io::JamFile::VstEntry>>, 2> _repair;
		std::uint64_t _revision = 1;
		bool _open = false, _masterOpen = false;
	};
}
