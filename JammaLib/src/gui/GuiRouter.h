#pragma once

#include <memory>
#include <optional>
#include <functional>
#include <vector>
#include "GuiElement.h"
#include "GuiLabel.h"
#include "ActionReceiver.h"
#include "../actions/GuiAction.h"
#include "../resources/ResourceLib.h"
#include "GlUtils.h"
#include "../audio/StereoLinks.h"

namespace gui
{
	class GuiRouterParams :
		public base::GuiElementParams
	{
	public:
		static constexpr unsigned int BusWidth = 42u;
		static constexpr unsigned int BusGap = 8u;

		enum GuiRouterChannelType
		{
			CHANNEL_DEVICE,
			CHANNEL_FADER,
			CHANNEL_BUS
		};

		GuiRouterParams() : GuiRouterParams(base::GuiElementParams{})
		{
		}

		GuiRouterParams(base::GuiElementParams guiParams) :
			base::GuiElementParams(guiParams)
		{
			GuiPassThrough = false;
		}

		static GuiRouterParams RackRouter(unsigned int width, unsigned int height,
			unsigned int inputSpacing,
			unsigned int inputSize)
		{
			GuiRouterParams params;
			params.Size = { width, height };
			params.MinSize = params.Size;
			params.InputType = CHANNEL_BUS;
			params.OutputType = CHANNEL_DEVICE;
			params.InputSpacing = inputSpacing;
			params.InputSize = inputSize;
			params.OutputSpacing = BusWidth + BusGap;
			params.OutputSize = BusWidth;
			params.Texture = "router";
			params.PinTexture = "";
			params.LinkTexture = "";
			params.DeviceInactiveTexture = "rounded_but";
			params.DeviceActiveTexture = "rounded_but_on";
			params.ChannelInactiveTexture = "rounded_but";
			params.ChannelActiveTexture = "rounded_but_on";
			params.OverTexture = "rounded_but_over";
			params.DownTexture = "rounded_but_down";
			params.HighlightTexture = "rounded_but_over";
			params.LineShader = "colour";
			return params;
		}

	public:
		GuiRouterChannelType InputType = CHANNEL_BUS;
		GuiRouterChannelType OutputType = CHANNEL_BUS;
		unsigned int InputSpacing = BusWidth + BusGap;
		unsigned int InputSize = BusWidth;
		unsigned int OutputSpacing = BusWidth + BusGap;
		unsigned int OutputSize = BusWidth;
		std::string PinTexture;
		std::string LinkTexture;
		std::string DeviceInactiveTexture;
		std::string DeviceActiveTexture;
		std::string ChannelInactiveTexture;
		std::string ChannelActiveTexture;
		std::string HighlightTexture;
		std::string LineShader;
		std::weak_ptr<base::ActionReceiver> Receiver;
	};

	class GuiRouter :
		public base::GuiElement
	{
	public:
		class GuiRouterChannelParams :
			public base::GuiElementParams
		{
		public:
			static constexpr int LabelInset = 2;

			GuiRouterChannelParams(base::GuiElementParams guiParams,
				unsigned int channel,
				bool isInput,
				GuiRouterParams::GuiRouterChannelType type) :
				base::GuiElementParams(guiParams),
				Channel(channel),
				IsInput(isInput),
				ChannelType(type),
				ActiveTexture(""),
				HighlightTexture("")
			{
				GuiPassThrough = false;
			}

			static GuiRouterChannelParams Build(base::GuiElementParams guiParams,
				unsigned int channel,
				bool isInput,
				GuiRouterParams::GuiRouterChannelType type)
			{
				return GuiRouterChannelParams(guiParams, channel, isInput, type);
			}

		public:
			unsigned int Channel;
			bool IsInput;
			GuiRouterParams::GuiRouterChannelType ChannelType;
			std::string ActiveTexture;
			std::string HighlightTexture;
		};

		class GuiRouterChannel :
			public base::GuiElement
		{
		public:
			GuiRouterChannel(GuiRouterChannelParams params);

		public:
			virtual void Draw(base::DrawContext& ctx) override;
			virtual actions::ActionResult OnAction(actions::TouchAction action) override;

			unsigned int Channel() const { return _params.Channel; }
			bool IsActive() const { return _isActive; }
			void SetActive(bool active) { _isActive = active; }
			utils::Position2d SocketPosition() const;
			void ApplyHoverState(bool inside) override;
			void ClearPointerState() override;
		private:
			class Socket;
			std::shared_ptr<Socket> _socket;
		public:

		protected:
			graphics::Image& _CurrentTexture() override;
			virtual void _InitResources(resources::ResourceLib& resourceLib, bool forceInit) override;

		protected:
			bool _isActive;
			graphics::Image _activeTexture;
			graphics::Image _highlightTexture;
			graphics::Image _activeDownTexture;
			std::shared_ptr<GuiLabel> _label;
			GuiRouterChannelParams _params;
		};

	public:
		GuiRouter(GuiRouterParams guiParams,
			unsigned int numInputs,
			unsigned int numOutputs);

	public:
		static const unsigned int StringToChan(std::string id);
		static const std::string ChanToString(unsigned int chan);

		virtual void Draw(base::DrawContext& ctx) override;
		virtual actions::ActionResult OnAction(actions::TouchAction action) override;
		virtual actions::ActionResult OnAction(actions::TouchMoveAction action) override;

		void ClearPointerState() override;
		void ApplyHoverPoint(utils::Position2d localPos) override;
		void ApplyHoverState(bool inside) override;
		std::shared_ptr<base::GuiElement> FindTopmostDescendant(utils::Position2d localPos) override;

		unsigned int NumInputs() const;
		unsigned int NumOutputs() const;
		void SetNumInputs(unsigned int num);
		void SetNumOutputs(unsigned int num);
		bool AddRoute(unsigned int inputChan, unsigned int outputChan);
		bool RemoveRoute(unsigned int inputChan, unsigned int outputChan);
		void ClearRoutes();
		const std::vector<std::pair<unsigned int, unsigned int>>& Routes() const { return _routes; }
		void SetReceiver(std::weak_ptr<base::ActionReceiver> receiver);
		using RouteEdit = std::function<std::optional<std::vector<std::pair<unsigned int, unsigned int>>>(
			const std::vector<std::pair<unsigned int, unsigned int>>&, bool, unsigned int, unsigned int, bool)>;
		void SetRouteEditHandler(RouteEdit handler);
		bool InvalidDrop() const { return _invalidDrop; }
	void SetStereoLinks(const audio::StereoLinks& links) { _stereoLinks = links; }

	protected:
		static unsigned int _GetChannelPos(unsigned int index, unsigned int spacing);

		virtual void _InitReceivers() override;
		virtual void _InitResources(resources::ResourceLib& resourceLib, bool forceInit) override;
		virtual void _ReleaseResources() override;
		virtual bool _HitTest(utils::Position2d localPos) override;

		unsigned int _CalcChannelSpacingY() const;
		GuiRouterChannelParams _GetChannelParams(unsigned int index,
			bool isInput,
			GuiRouterParams::GuiRouterChannelType type);
		bool _InitShader(resources::ResourceLib& resourceLib);
		bool _InitVertexArray();
		void _DrawLines(base::DrawContext& ctx) const;
		std::shared_ptr<GuiRouterChannel> _NearbyChannel(utils::Position2d point, bool inputsOnly, bool outputsOnly) const;
		void _UpdateSocketHover(utils::Position2d point);

	protected:
		static const unsigned int _MaxRoutes;
		static const int _WireYOffset;

		GLuint _vertexArray;
		GLuint _vertexBuffer;
		std::optional<utils::Position2d> _hoverPoint;
		bool _invalidDrop = false;
		bool _isDragging;
		bool _isDraggingInput;
		unsigned int _initDragChannel;
		utils::Position2d _currentDragPos;
		GuiRouterParams _routerParams;
		std::vector<std::shared_ptr<GuiRouterChannel>> _inputs;
		std::vector<std::shared_ptr<GuiRouterChannel>> _outputs;
		std::vector<std::pair<unsigned int, unsigned int>> _routes;
		std::weak_ptr<resources::ShaderResource> _lineShader;
		RouteEdit _routeEditHandler;
	audio::StereoLinks _stereoLinks;

	private:
		void _SetNumChannels(unsigned int num, bool isInput);
		void _RemoveChannelRoutes(unsigned int channel, bool isInput);
	};
}
