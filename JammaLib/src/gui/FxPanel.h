#pragma once

#include "VstRackControls.h"
#include "../audio/AudioHost.h"

namespace gui
{
	// Window-owned controls. Picking a module and opening an editor can pump
	// messages, so defer native work and validate the revision again on return.
	class FxPanel final : public base::GuiElement
	{
	public:
		FxPanel(VstRackControls::Host host, audio::AudioHost& audio);
		using GuiElement::OnAction;
		actions::ActionResult OnAction(actions::GuiAction action) override;
		void UpdateLocked(base::SelectDepth depth, utils::Size2d viewport, bool visible);
		void Pump();
		void Reset();
	private:
		void _InitReceivers() override;
		std::shared_ptr<GuiButton> _Button(std::string text, int x, int y, unsigned int width);
		std::shared_ptr<GuiSlider> _Slider(unsigned int index, int x);
		VstRackControls::Host _host;
		audio::AudioHost& _audio;
		std::shared_ptr<GuiButton> _toggle, _confirm, _zero, _status;
		std::shared_ptr<GuiSlider> _send, _trim;
		std::shared_ptr<GuiVstRack> _view;
		std::vector<std::weak_ptr<engine::Station>> _selected;
		std::vector<io::JamFile::VstEntry> _entries;
		std::optional<GuiVstRack::Command> _intent;
		std::uint64_t _revision = 1;
		bool _open = false;
	};
}
