#pragma once

#include <functional>
#include <utility>
#include <glm/common.hpp>
#include "GuiButton.h"

namespace gui
{
	class GuiHudSocket : public base::GuiElement
	{
	public:
		GuiHudSocket(utils::Position2d position, unsigned int size, const glm::vec3& tint) :
			GuiElement(_Params(position, size, tint)), _tint(tint)
		{
		}

		void SetHighlighted(bool highlighted)
		{
			_highlighted = highlighted;
		}

		void SetTint(const glm::vec3& tint)
		{
			_tint = tint;
			_guiParams.TintColor = tint;
		}

		void Draw(base::DrawContext& ctx) override
		{
			const auto previousTint = _guiParams.TintColor;
			if (_highlighted)
				_guiParams.TintColor = glm::min(_tint * 1.35f + glm::vec3(0.08f), glm::vec3(1.0f));
			GuiElement::Draw(ctx);
			_guiParams.TintColor = previousTint;
		}

	private:
		static base::GuiElementParams _Params(utils::Position2d position, unsigned int size, const glm::vec3& tint)
		{
			base::GuiElementParams params;
			params.Position = position;
			params.Size = { size, size };
			params.MinSize = params.Size;
			params.Texture = size <= 10u ? "hud_socket_cable" : "hud_socket_fat";
			params.TextureShader = "texture_tinted";
			params.TintColor = tint;
			params.GuiPassThrough = true;
			return params;
		}

		glm::vec3 _tint;
		bool _highlighted = false;
	};

	class GuiHudActionButton : public GuiButton
	{
	public:
		GuiHudActionButton(GuiButtonParams params, std::function<void()> callback) :
			GuiButton(_Params(std::move(params))), _callback(std::move(callback)) {}
		void ClearPointerState() override
		{
			GuiButton::ClearPointerState();
			_pressed = false;
		}

		void Draw(base::DrawContext& ctx) override
		{
			const auto previousTint = _guiParams.TintColor;
			_guiParams.TintColor = IsEnabled() ? previousTint : previousTint * 0.38f;
			GuiButton::Draw(ctx);
			_guiParams.TintColor = previousTint;
		}

		actions::ActionResult OnAction(actions::TouchAction action) override
		{
			if (!IsEnabled() || !IsVisible())
			{
				_pressed = false;
				return actions::ActionResult::NoAction();
			}
			auto result = GuiButton::OnAction(action);
			if (action.State == actions::TouchAction::TOUCH_DOWN && result.IsEaten)
			{
				_pressed = true;
				result.ActiveElement = std::static_pointer_cast<base::GuiElement>(shared_from_this());
			}
			else if (action.State == actions::TouchAction::TOUCH_UP)
			{
				const bool invoke = _pressed && result.IsEaten && HitTest(action.Position);
				_pressed = false;
				if (invoke && _callback)
					_callback();
			}
			return result;
		}

	private:
		static GuiButtonParams _Params(GuiButtonParams params)
		{
			if (params.TextureShader != "colour") params.TextureShader = "texture_tinted";
			return params;
		}

		std::function<void()> _callback;
		bool _pressed = false;
	};
}
