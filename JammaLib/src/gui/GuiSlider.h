#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
#include "../utils/CommonTypes.h"
#include "../actions/GuiAction.h"
#include "GuiElement.h"
#include "GuiLabel.h"
#include "ActionSender.h"
#include "ActionUndo.h"
// Forward declaration to avoid circular include (AudioMixer.h -> GuiSlider.h).
namespace audio { class AudioMixer; }

namespace gui 
{

	class GuiSliderParams : public base::GuiElementParams
	{
	public:
		static constexpr unsigned int DefaultHeight = 34u;
		static constexpr unsigned int DefaultWidth = 104u;
		static constexpr unsigned int WideWidth = 320u;
		static constexpr unsigned int DefaultMinWidth = 36u;
		static constexpr unsigned int DefaultDragWidth = 10u;
		static constexpr double RackMinDecibels = -48.0;
		static constexpr double RackMaxDecibels = 20.0;

		GuiSliderParams() : GuiSliderParams(base::GuiElementParams{})
		{
		}

		GuiSliderParams(GuiElementParams params) :
			base::GuiElementParams(params)
		{
			GuiPassThrough = false;
		}

		void ApplyFaderTextures()
		{
			Texture = "fader_back_panel";
			TextureOpacity = 0.55f;
			OverTexture = "fader_back_panel_over";
			DownTexture = "fader_back_panel_down";
			DragTexture = "fader_button";
			DragOverTexture = "fader_button_over";
			DragDownTexture = "fader_button_down";
		}

		static void ApplyPanelTextures(GuiSliderParams& params)
		{
			params.TextureShader = "texture_tinted";
			params.Texture = "rounded_but";
			params.OverTexture = "rounded_but_over";
			params.DownTexture = "rounded_but_down";
			params.OutTexture = "rounded_but_on";
			params.DragOverTexture = "yellow";
		}

		static GuiSliderParams PanelHorizontal(const std::string& dragTexture,
			unsigned int width = DefaultWidth)
		{
			GuiSliderParams params;
			ApplyPanelTextures(params);
			params.Orientation = SLIDER_HORIZONTAL;
			params.Size = { width, DefaultHeight };
			params.MinSize = { DefaultMinWidth, DefaultHeight };
			params.DragTexture = dragTexture;
			params.DragControlSize = { DefaultDragWidth, DefaultHeight };
			params.DragControlOffset = { 0, 0 };
			return params;
		}

		enum SliderOrientation
		{
			SLIDER_VERTICAL,
			SLIDER_HORIZONTAL
		};

		enum class SliderScale
		{
			Linear,
			Decibels
		};

		// Values remain linear gain; only handle travel uses decibels.
		double ValueToFraction(double value) const;
		double FractionToValue(double fraction) const;

	public:
		SliderOrientation Orientation = SLIDER_VERTICAL;
		double Min = 0.0;
		double Max = 1.0;
		SliderScale Scale = SliderScale::Linear;
		// Decibel faders reserve fraction zero for Min (normally silence).
		double MinDecibels = -60.0;
		unsigned int Steps = 0u;
		double InitValue = 0.0;
		std::string DragTexture;
		std::string DragOverTexture;
		std::string DragDownTexture;
		std::string DragOutTexture;
		utils::Position2d DragControlOffset{ 0, 0 };
		utils::Size2d DragControlSize{ 1u, 1u };
		utils::Size2d DragGap{ 0u, 0u };
		bool ScaleMarksEnabled = false;
		bool SendKnob = false;
		// Semantic default is independent of the restored initial value.
		// Missing, non-finite or out-of-range defaults disable double-click reset.
		// Reset uses the exact value; Steps quantises pointer travel only.
		std::optional<double> DefaultValue;
	};

	class GuiSlider :
		public base::GuiElement
	{
	public:
		enum class ScaleMarkKind
		{
			Endpoint,
			Unity,
			Intermediate
		};

		struct ScaleMark
		{
			int CentreY;
			double Gain;
			ScaleMarkKind Kind;
		};

		struct ScaleTrackBounds
		{
			utils::Rect2d Bounds;
			bool Valid = false;
		};

		GuiSlider(GuiSliderParams guiParams);
		static std::vector<ScaleMark> BuildScaleMarks(const GuiSliderParams& params, utils::Size2d size);
		static ScaleTrackBounds BuildScaleTrackBounds(const GuiSliderParams& params, utils::Size2d size);

	public:
		using base::GuiElement::OnAction;

		double Value() const;
		void SetValue(double value);
		void SetValue(double value, bool bypassUpdate);
		// Accept an owner result without notification, retaining the drag/undo baseline.
		void SynchronizeValueFromOwner(double value);
		void SetDragParams(utils::Position2d dragOffset,
			utils::Size2d dragSize,
			utils::Size2d dragGap);

		virtual std::string ClassName() const { return "GuiSlider"; }

		virtual	void SetSize(utils::Size2d size) override;
		void SetVisible(bool visible) override;
		void SetEnabled(bool enabled) override;
		virtual void Draw(base::DrawContext& ctx) override;
		virtual actions::ActionResult OnAction(actions::TouchAction action) override;
		virtual actions::ActionResult OnAction(actions::TouchMoveAction action) override;
		virtual bool RouteHitTest(utils::Position2d localPos) override;
		virtual std::shared_ptr<base::GuiElement> FindTopmostDescendant(utils::Position2d localPos) override;
		virtual void ApplyHoverState(bool inside) override;
		virtual void ClearPointerState() override;
		virtual bool Undo(std::shared_ptr<base::ActionUndo> undo) override;
		virtual bool Redo(std::shared_ptr<base::ActionUndo> undo) override;
		static bool IsStaleUndo(const std::shared_ptr<base::ActionUndo>& undo);

		bool DragHandleIsOverForTest() const noexcept;

		// VU meter — connects this slider to its owning AudioMixer for display.
		void SetMixer(std::shared_ptr<audio::AudioMixer> mixer);
		std::shared_ptr<audio::AudioMixer> Mixer() const { return _mixer.lock(); }
		void SetVuVisible(bool visible);
		struct StereoMeter
		{
			utils::Position2d Offset;
			unsigned int Height;
		};
		void SetStereoMeter(std::optional<StereoMeter> meter) { _stereoMeter = meter; }
		static constexpr unsigned int BalanceDiameter = 36u;
		static constexpr unsigned int BalanceHeight = BalanceDiameter + 20u;
		void SetBalanceControl(bool enabled);
		std::string BalanceText() const;
		std::uint64_t UndoEpoch() const noexcept { return _undoEpoch; }
		enum class Gesture { None, Move, Commit, Reset, Cancel, Interrupted };
		Gesture LastGesture() const { return _gesture; }
		const GuiSliderParams& ScaleParams() const { return _sliderParams; }
		void AbandonDrag();
		actions::ActionResult InterruptDrag();
		bool Dragging() const noexcept { return _isDragging; }
		void InvalidateUndoHistory() noexcept
		{
			// The owner has already accepted the old gesture. A normal pointer
			// cancellation would send its rollback to the newly bound control.
			_isDragging = false;
			++_undoEpoch;
		}

	protected:
		virtual void _InitResources(resources::ResourceLib& resourceLib, bool forceInit) override;
		virtual void _ReleaseResources() override;
		virtual bool _HitTest(utils::Position2d localPos) override;
		virtual void ApplyHoverPoint(utils::Position2d localPos) override;

		static double CalcValueOffset(GuiSliderParams params,
			utils::Size2d size,
			utils::Position2d dragPos,
			utils::Position2d initDragPos,
			double initValue);
		static utils::Position2d CalcDragPos(GuiSliderParams params, utils::Size2d size, double value);
		static unsigned int CalcDragLength(GuiSliderParams params, utils::Size2d size);
		void OnValueChange(bool bypassUpdate);
		void _EnsureScaleLayout();
		static void _BuildScaleMarks(const GuiSliderParams& params, utils::Size2d size, std::vector<ScaleMark>& marks);
		void _UpdateScaleImageWidths(unsigned int panelWidth);
		static graphics::ImageParams _MakeScaleImageParams(const std::string& texture, utils::Size2d size);
		bool _ScaleLayoutKeyMatches() const;
		void _StoreScaleLayoutKey();

	private:
		GuiSliderParams _sliderParams;
		bool _InteractionAvailable() const;
		Gesture _gesture = Gesture::None;
		bool _isDragging;
		bool _resetOnRelease = false;
		bool _clickMoved = false;
		bool _hasLastClick = false;
		bool _mouseClick = false;
		actions::TouchAction::TouchType _dragTouch = actions::TouchAction::TOUCH_MOUSE;
		int _dragIndex = 0;
		Time _clickStartTime{};
		Time _lastClickTime{};
		utils::Position2d _lastClickPos{};
		utils::Position2d _initClickPos;
		utils::Position2d _initDragPos;
		base::GuiElement _dragElement;
		graphics::Image _scaleUnityImage;
		graphics::Image _scaleEndpointImage;
		graphics::Image _scaleIntermediateImage;
		graphics::Image _scaleTrackImage;
		std::vector<ScaleMark> _scaleMarks;
		ScaleTrackBounds _scaleTrackBounds;
		bool _scaleLayoutValid;
		utils::Size2d _scaleLayoutSize;
		utils::Size2d _scaleLayoutHandleSize;
		utils::Position2d _scaleLayoutHandleOffset;
		utils::Size2d _scaleLayoutGap;
		GuiSliderParams::SliderOrientation _scaleLayoutOrientation;
		GuiSliderParams::SliderScale _scaleLayoutScale;
		double _scaleLayoutMin;
		double _scaleLayoutMax;
		double _scaleLayoutMinDecibels;
		bool _scaleLayoutEnabled;
		unsigned int _scaleImagePanelWidth;
		utils::Rect2d _scaleAppliedTrackBounds;
		bool _scaleTrackSizeApplied;
		double _valueOffset;
		double _initValue;
		std::weak_ptr<audio::AudioMixer> _mixer;
		bool _vuVisible = true; // UI owner only; never gates audio publication.
		std::optional<StereoMeter> _stereoMeter;
		bool _balanceControl = false;
		std::shared_ptr<GuiLabel> _balanceReadout;
		graphics::Image _balanceKnobImage;
		std::uint64_t _undoEpoch = 0;
	};
}
