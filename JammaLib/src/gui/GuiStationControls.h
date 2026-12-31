#pragma once
#include "GuiButton.h"
#include "CableInteraction.h"
#include "../engine/StationManagement.h"
#include <glm/mat4x4.hpp>
#include <functional>
#include <ranges>

namespace gui
{
	// Window/render owner only. Stable station identities survive layout/index changes.
	class GuiStationControls
	{
	public:
		static constexpr unsigned int CancelRemovalControlIndex = 8401u;
		static constexpr unsigned int DeleteRemovalControlIndex = 8402u;
		static constexpr unsigned int CancelTakeDitchControlIndex = 8403u;
		static constexpr unsigned int ConfirmTakeDitchControlIndex = 8404u;
		struct Intent
		{
			bool Prepend = false;
			std::shared_ptr<engine::Station> Remove;
			std::shared_ptr<engine::Station> TakeStation;
			std::shared_ptr<engine::LoopTake> Take;
			std::shared_ptr<engine::Loop> Audio;
			std::shared_ptr<midi::MidiLoop> Midi;
			bool ChooseMidi = false;
		};
		void Update(const std::vector<std::shared_ptr<engine::Station>>& stations,
			const glm::mat4& view, utils::Size2d viewport, bool ctrl,
			bool stationDitchVisible, bool takeDitchVisible, bool enabled, bool loopVisible = false)
		{
			_enabled = enabled;
			_binsVisible = ctrl;
			if (!ctrl) CancelBinPress();
			const auto locals = engine::StationManagement::LocalCount(stations);
			std::vector<Control> next;
			const auto add = [&](utils::Position3d p, Intent intent, bool bin, bool active, int offset = 0, const std::string& label = {})
			{
				const auto projected = CableInteraction::ProjectAnchor(view * glm::vec4(p.X, p.Y, p.Z, 1.0f), viewport);
				if (!projected) return;
				// Keep real camera-projected anchors, including offscreen endpoints.
				const int x = static_cast<int>(projected->x), y = static_cast<int>(projected->y);
				auto old = std::find_if(_controls.begin(), _controls.end(), [&](const auto& c) {
					return c.Bin == bin && c.Action.Remove == intent.Remove &&
						c.Action.TakeStation == intent.TakeStation && c.Action.Take == intent.Take &&
						c.Action.Audio == intent.Audio && c.Action.Midi == intent.Midi &&
						c.Action.ChooseMidi == intent.ChooseMidi && c.Action.Prepend == intent.Prepend; });
				auto button = old == _controls.end() ? MakeButton(bin) : old->Button;
				if (old == _controls.end() && _resources)
					button->InitResources(*_resources, false);
				const int half = bin ? 24 : 32;
				button->SetPosition({x - half + offset, y - half});
				if (!label.empty()) button->SetText(label);
				button->SetEnabled(enabled && active);
				next.push_back({button, intent, bin});
			};
			std::shared_ptr<engine::Station> first, last;
			for (const auto& station : stations)
				if (station && !station->IsRemote())
				{
					if (!first) first = station;
					last = station;
					if (ctrl && stationDitchVisible && station->GetGuiRack()->MasterControlsVisible())
					{
						auto p = station->TopCapModelPosition(); p.Y += 65.0f;
						add(p, {false, station, {}, {}}, true, locals > 1u);
						if (!next.empty() && next.back().Action.Remove == station)
							if (auto label = station->GetGuiRack()->StationLabel())
								next.back().Button->SetPosition(label->BinPosition(next.back().Button->Position()));
					}
					if (ctrl && (takeDitchVisible || loopVisible))
					{
						const auto stationPosition = station->PresentationModelPosition();
						const auto stationScale = static_cast<float>(station->ModelScale());
						for (const auto& take : station->GetLoopTakes())
						{
							if (!take || !take->IsVisible() || !take->GetGuiRack()->MasterControlsVisible()) continue;
							auto p = stationPosition + take->ModelPosition() * utils::Position3d{stationScale, stationScale, stationScale};
							p.Y += 65.0f * stationScale;
							const bool active = !take->IsCaptureCancelled();
							if (!loopVisible) { add(p, {false, {}, station, take}, true, active); continue; }
							const auto& streams = take->GetMidiLoops();
							const auto count = static_cast<int>(take->GetLoops().size()) + !streams.empty();
							int offset = (1 - count) * 25;
							unsigned channel = 0;
							for (const auto& loop : take->GetLoops())
							{
								if (loop) add(p, {false, {}, station, take, loop}, true, active, offset, std::to_string(++channel));
								offset += 50;
							}
							if (!streams.empty())
								add(p, {false, {}, station, take, {}, streams.size() == 1 ? streams.front() : nullptr,
									streams.size() > 1}, true, active, offset, "M");
						}
					}
				}
			if (first)
			{
				auto left = first->PresentationModelPosition(); left.X -= 600.0f;
				auto right = last->PresentationModelPosition(); right.X += 600.0f;
				add(left, {true, {}, {}, {}}, false, locals < io::JamFile::MaxStations);
				add(right, {false, {}, {}, {}}, false, locals < io::JamFile::MaxStations);
			}
			if (_pressed && std::none_of(next.begin(), next.end(), [&](const auto& current) {
				return current.Button == _pressed->Button;
			}))
				Cancel();
			for (auto& old : _controls)
				if (std::none_of(next.begin(), next.end(), [&](const auto& current) { return current.Button == old.Button; }))
					old.Button->ReleaseResources();
			_controls = std::move(next);
		}
		void InitResources(resources::ResourceLib& resources)
		{ _resources = &resources; for (auto& c : _controls) c.Button->InitResources(resources, false); }
		void Draw(base::DrawContext& ctx)
	{
		for (auto& c : _controls)
		{
			if (c.Bin && !_binsVisible) continue;
			auto opacity = ctx.WithOpacity(c.Button->IsEnabled() ? 1.0f : 0.35f);
			c.Button->Draw(ctx);
		}
	}
		bool Touch(actions::TouchAction action, const std::function<void(Intent)>& activate,
			const std::function<void()>& finalStation = {})
		{
			if (_cancelledRelease)
			{
				_cancelledRelease = false;
				if (action.State == actions::TouchAction::TOUCH_UP) return true;
			}
			if (_pressed)
			{
				auto pressed = *_pressed;
				if (action.State == actions::TouchAction::TOUCH_UP)
				{
					const bool inside = HitButton(*pressed.Button, pressed.Button->ParentToLocal(action.Position));
					pressed.Button->ClearPointerState(); _pressed.reset();
					if (_enabled && inside && pressed.Button->IsEnabled()) activate(pressed.Action);
					else if (_enabled && inside && pressed.Action.Remove && finalStation) finalStation();
				}
				return true;
			}
			// Later controls are drawn on top at intersecting projections.
			for (auto& c : _controls | std::views::reverse)
				if ((!c.Bin || _binsVisible) && HitButton(*c.Button, c.Button->ParentToLocal(action.Position)))
				{
					if (action.State == actions::TouchAction::TOUCH_DOWN && action.Index == 0)
					{
						c.Button->OnAction(c.Button->ParentToLocal(action));
						_pressed = c;
					}
					return true;
				}
			return false;
		}
		bool Move(actions::TouchMoveAction action)
		{
			if (_pressed) { if (!action.MouseButtonsDown) Cancel(); return true; }
			bool hit = false;
			for (auto& c : _controls | std::views::reverse)
			{
				if (hit || (c.Bin && !_binsVisible)) { c.Button->ApplyHoverState(false); continue; }
				c.Button->OnAction(c.Button->ParentToLocal(action));
				hit = HitButton(*c.Button, c.Button->ParentToLocal(action.Position));
			}
			return hit;
		}
		void CancelBinPress() { _binsVisible = false; if (_pressed && _pressed->Bin) { _cancelledRelease = true; Cancel(); } }
		void Cancel() { if (_pressed) { _cancelledRelease = true; _pressed->Button->ClearPointerState(); } _pressed.reset(); }
		void ReleaseResources() { Cancel(); for (auto& c : _controls) c.Button->ReleaseResources(); _resources = nullptr; }
	private:
		static bool HitButton(const GuiButton& button, utils::Position2d position)
	{
		// Disabled controls still own their rectangle; clicks cannot reach selection underneath.
		const auto size = button.GetSize();
		return position.X >= 0 && position.Y >= 0 && position.X < static_cast<int>(size.Width) && position.Y < static_cast<int>(size.Height);
	}
	static std::shared_ptr<GuiButton> MakeButton(bool bin)
		{
			auto p = GuiButtonParams::PanelButton(bin ? 48u : 64u);
			p.Size.Height = p.Size.Width; p.MinSize = p.Size;
			p.TextureShader = "texture";
			p.Texture = bin ? "station_bin" : "plus";
			p.OverTexture = p.Texture + "_over"; p.DownTexture = p.Texture + "_down";
			if (!bin) p.OutTexture = "plus_down_out";
			return std::make_shared<GuiButton>(p);
		}
		struct Control { std::shared_ptr<GuiButton> Button; Intent Action; bool Bin; };
		std::vector<Control> _controls;
		std::optional<Control> _pressed;
		resources::ResourceLib* _resources = nullptr; // Render-thread resource owner.
		bool _enabled = true;
		bool _binsVisible = false;
		bool _cancelledRelease = false;
	};
}
