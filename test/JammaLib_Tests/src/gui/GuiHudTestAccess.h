#pragma once
#include "base/DrawContext.h"
#include "gui/GuiHudTriggerCard.h"
#include "gui/GuiScrollPanel.h"
namespace gui
{
	class GuiHudTestAccess
	{
	public:
		static void SetSocketIcons(GuiHud& hud, std::shared_ptr<GuiHudSocket> station, std::shared_ptr<GuiHudSocket> plug)
		{
			hud._stationSocketIcon = std::move(station);
			hud._cableEndIcon = std::move(plug);
		}
		static void SetSubmitRigEdit(GuiHud& hud, std::function<bool(const io::RigFile&)> submit)
		{ hud._submitRigEdit = std::move(submit); }
		static utils::Position2d Grip(const GuiHud& hud, size_t index)
		{ return hud._triggerCards.at(index)->Grip()->GlobalPosition() + utils::Position2d{11, 11}; }
		static std::weak_ptr<GuiButton> GripOwner(const GuiHud& hud, size_t index)
		{ return hud._triggerCards.at(index)->Grip(); }
		static int Scroll(const GuiHud& hud) { return hud._triggerScroll->ScrollOffset(); }
		static void AddTrigger(GuiHud& hud) { hud._AddTrigger(); }
		static std::shared_ptr<GuiButton> TriggerClose(GuiHud& hud, std::size_t index)
		{ return hud._triggerCards.at(index)->_close; }
		static void CableFrame(GuiHud& hud)
		{
			base::DrawContext context({1200u, 800u}, base::DrawContext::SCREEN);
			hud._DrawCables(context);
		}
		static void SetCableElapsed(GuiHud& hud, std::chrono::milliseconds elapsed)
		{ hud._lastCableFrame = std::chrono::steady_clock::now() - elapsed; }
		static void ReadCableGeometry(const GuiHud& hud,
			std::vector<CableInteraction::Endpoint>& endpoints, std::vector<CableInteraction::Cable>& cables)
		{
			const auto& presentation = hud._PresentedCables();
			endpoints = presentation.Endpoints;
			cables = presentation.Cables;
		}
		static std::size_t CableGeometryGeneration(const GuiHud& hud) { return hud._cablePresentation.Generation; }
		static const auto& CableStrokes(const GuiHud& hud) { return hud._cableStrokes; }
		static void MarkCableCache(GuiHud& hud)
		{ hud._cableStrokes.push_back({ {}, {}, {9.0f, 0.0f, 0.0f, 0.0f} }); }
		static std::chrono::steady_clock::time_point LastCableFrame(const GuiHud& hud) { return hud._lastCableFrame; }
		static void EditedCableReveal(GuiHud& hud, std::chrono::steady_clock::time_point until)
		{ hud._editedCableTrigger = 0u; hud._cableEditRevealUntil = until; hud._cablesDirty = true; }
		static std::optional<utils::Position2d> CableMonitorCenter(GuiHud& hud, unsigned int channel)
		{
			hud._LayoutCableMonitors();
			for (const auto& control : hud._cableMonitors._controls)
			{
				if (control.Channel != channel) continue;
				const auto& bounds = control.Bounds;
				return utils::Position2d{(bounds.Left + bounds.Right) / 2, (bounds.Bottom + bounds.Top) / 2};
			}
			return std::nullopt;
		}
	};
}
