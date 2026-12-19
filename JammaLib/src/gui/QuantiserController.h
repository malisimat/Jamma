#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "../actions/ActionResult.h"
#include "../actions/TouchAction.h"
#include "../actions/TouchMoveAction.h"
#include "../base/Jammable.h"
#include "../graphics/CtrlHandleOverlay.h"
#include "../midi/MidiQuantisation.h"
#include "../utils/CommonTypes.h"
#include "../utils/Timer.h"

namespace base { class GuiElement; }
namespace engine
{
	class Loop;
	class LoopTake;
	class Quantiser;
	class Station;
}
namespace midi { class MidiLoop; }

namespace gui
{
	struct QuantisationInteractionContext
	{
		utils::Position2d CursorPos{};
		utils::Size2d ViewportSize{};
		base::SelectDepth SelectDepth = base::SelectDepth::DEPTH_STATION;
		std::vector<unsigned char> HoverPath;
		std::vector<unsigned char> HoverPath3d;
		std::vector<std::shared_ptr<midi::MidiLoop>> SelectedMidiLoops;
		std::shared_ptr<midi::MidiLoop> HoveredMidiLoop;
		std::vector<std::shared_ptr<engine::Loop>> SelectedAudioLoops;
		std::shared_ptr<engine::Loop> HoveredAudioLoop;
		bool LoopDepthHasAudioTarget = false;
		unsigned int SampleRate = 0u;
	};

	class QuantiserController
	{
	public:
		using ChildResolver = std::function<std::shared_ptr<base::GuiElement>(const std::vector<unsigned char>& path)>;

		QuantiserController(graphics::CtrlHandleOverlay& overlay,
			engine::Quantiser& quantisation,
			const std::vector<std::shared_ptr<engine::Station>>& stations);

		// Caller retains the Scene lock through target traversal. No view escapes.
		QuantisationInteractionContext InteractionContextLocked(utils::Position2d cursor, utils::Size2d viewport,
			base::SelectDepth depth, std::vector<unsigned char> hover, std::vector<unsigned char> hover3d, unsigned int sampleRate) const;
		void OnCtrlModifierChanged(bool held,
			Time now,
			const QuantisationInteractionContext& context,
			const ChildResolver& childResolver);
		void RefreshOverlay(const QuantisationInteractionContext& context,
			const ChildResolver& childResolver);
		void Tick(Time now);
		bool OwnsPointer() const noexcept { return _isMidiPhaseDragging || _isFractionDragging; }
		void CancelInteraction(bool resetModifier = false);
		float PanelAlpha() const noexcept { return _overlay.Alpha(); }
		bool EditModeActive() const noexcept { return _ctrlHandleHeld || OwnsPointer(); }
		void SetFeedbackSink(std::function<void(const std::string&)> sink) { _feedbackSink = std::move(sink); }

		std::optional<actions::ActionResult> TryHandleTouchAction(actions::TouchAction action,
			unsigned int sampleRate,
			bool ctrlModifier,
			const QuantisationInteractionContext& context,
			const ChildResolver& childResolver);
		std::optional<actions::ActionResult> TryHandleTouchMove(actions::TouchMoveAction action,
			unsigned int sampleRate);

	private:
		enum class MidiPhaseDragTargetKind : std::uint8_t
		{
			Global,
			Station,
			LoopTake,
			MidiLoop,
			AudioLoop
		};

		struct MidiPhaseDragTarget
		{
			MidiPhaseDragTargetKind Kind = MidiPhaseDragTargetKind::Global;
			std::shared_ptr<engine::Station> StationRef;
			std::shared_ptr<engine::LoopTake> TakeRef;
			std::vector<std::shared_ptr<engine::Station>> StationTargets;
			std::vector<std::shared_ptr<engine::LoopTake>> TakeTargets;
			std::vector<std::shared_ptr<midi::MidiLoop>> MidiTargets;
			std::vector<std::shared_ptr<engine::Loop>> AudioTargets;
		};

		struct CtrlOverlayContext
		{
			utils::Position2d Anchor{};
			int VisibleButtonCount = 1;
			std::vector<unsigned char> HoverPath;
			base::SelectDepth SelectDepth = base::SelectDepth::DEPTH_STATION;
		};

		void _CaptureContext(const QuantisationInteractionContext& context,
			const ChildResolver& childResolver);
		float _CtrlHandleAlpha(Time now) const;
		void _ApplyCtrlHandleAlpha(float alpha);
		int _VisibleButtonCount(const QuantisationInteractionContext& context) const;
		base::SelectDepth _SelectDepth(const QuantisationInteractionContext& context) const noexcept;
		std::shared_ptr<base::GuiElement> _HoverElement(const QuantisationInteractionContext& context,
			const ChildResolver& childResolver) const;
		void _ApplyOverlayScopes(const QuantisationInteractionContext& context,
			const ChildResolver& childResolver);
		std::shared_ptr<engine::Station> _StationFromElement(const std::shared_ptr<base::GuiElement>& element) const;
		std::vector<std::shared_ptr<engine::Station>> _SelectedStations() const;
		std::vector<std::shared_ptr<engine::LoopTake>> _SelectedLoopTakes(base::SelectDepth depth) const;
		std::vector<std::shared_ptr<engine::LoopTake>> _AllLocalLoopTakes() const;
		std::vector<std::shared_ptr<engine::LoopTake>> _LoopTakesForStations(const std::vector<std::shared_ptr<engine::Station>>& stations) const;
		bool _IsPhaseGlobalTarget(const QuantisationInteractionContext& context,
			const ChildResolver& childResolver) const;
		bool _IsDivisionGlobalTarget(const QuantisationInteractionContext& context,
			const ChildResolver& childResolver) const;

		actions::ActionResult _BeginMidiPhaseDrag(actions::TouchAction action,
			const QuantisationInteractionContext& context,
			const ChildResolver& childResolver);
		actions::ActionResult _UpdateMidiPhaseDrag(actions::TouchMoveAction action,
			unsigned int sampleRate);
		actions::ActionResult _EndMidiPhaseDrag(actions::TouchAction action,
			unsigned int sampleRate);

		actions::ActionResult _BeginFractionDrag(actions::TouchAction action,
			const QuantisationInteractionContext& context,
			const ChildResolver& childResolver);
		actions::ActionResult _UpdateFractionDrag(actions::TouchMoveAction action);
		actions::ActionResult _EndFractionDrag();

		void _ForEachTake(const std::function<void(const std::shared_ptr<engine::Station>& station,
			const std::shared_ptr<engine::LoopTake>& take)>& visit) const;
		std::shared_ptr<engine::Station> _StationForTake(const std::shared_ptr<engine::LoopTake>& take) const;
		std::shared_ptr<engine::LoopTake> _TakeForLoop(const std::shared_ptr<engine::Loop>& loop) const;
		std::shared_ptr<engine::LoopTake> _TakeFromElement(const std::shared_ptr<base::GuiElement>& element) const;
		std::vector<std::shared_ptr<engine::LoopTake>> _ResolveFractionDragTargets(const QuantisationInteractionContext& context,
			const ChildResolver& childResolver) const;
		MidiPhaseDragTarget _ResolveMidiPhaseDragTarget(
			const QuantisationInteractionContext& context,
			const ChildResolver& childResolver) const;
		std::int32_t _MidiPhaseOffsetForTarget(const MidiPhaseDragTarget& target) const noexcept;
		void _SetMidiPhaseOffsetForTarget(const MidiPhaseDragTarget& target,
			std::int32_t offsetSamps) noexcept;

		graphics::CtrlHandleOverlay& _overlay;
		engine::Quantiser& _quantisation;
		const std::vector<std::shared_ptr<engine::Station>>& _stations;

		bool _ctrlHandleHeld = false;
		Time _ctrlHandleReleasedAt;
		float _transitionStartAlpha = 0.0f;
		MidiPhaseDragTarget _capturedPhaseTarget;
		std::vector<std::shared_ptr<engine::LoopTake>> _capturedFractionTargets;
		bool _capturedDivisionGlobal = true;
		std::vector<std::shared_ptr<midi::MidiLoop>> _capturedMidiTargets;
		std::vector<std::shared_ptr<midi::MidiLoop>> _fractionMidiTargets;
		std::shared_ptr<engine::LoopTake> _OwnerForMidiLoop(const std::shared_ptr<midi::MidiLoop>& loop) const;
		unsigned int _feedbackSampleRate = 0u;
		std::function<void(const std::string&)> _feedbackSink;
		void _ShowPhaseFeedback(unsigned int sampleRate);
		void _ShowFractionFeedback();
		std::optional<CtrlOverlayContext> _ctrlOverlayContext;
		bool _hasShiftClick = false;
		Time _lastShiftClick{};
		utils::Position2d _lastShiftClickPosition{};
		bool _isMidiPhaseDragging = false;
		utils::Position2d _midiPhaseDragStartPosition;
		std::int32_t _midiPhaseDragStartOffsetSamps = 0;
		MidiPhaseDragTarget _midiPhaseDragTarget;
		bool _isFractionDragging = false;
		int _fractionDragStartY = 0;
		std::vector<std::shared_ptr<engine::LoopTake>> _fractionDragTargets;
		midi::MidiQuantisationFraction _fractionDragStartFraction;
		bool _fractionDragMoved = false;
	};
}
