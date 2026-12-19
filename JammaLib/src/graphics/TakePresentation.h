#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <span>
#include <vector>
#include "../base/Jammable.h"
#include "StationModel.h"

namespace audio { class AudioMixer; }
namespace engine { class Loop; class LoopTake; }
namespace midi { class MidiLoop; struct MidiQuantisationSettings; }

namespace graphics
{
	// Owns the take's decorative core and uses short-lived views of child models.
	// LoopTake supplies structural membership, published playheads and grid settings.
	class TakePresentation
	{
	public:
		using AudioLoops = std::span<const std::shared_ptr<engine::Loop>>;
		using MidiLoops = std::span<const std::shared_ptr<midi::MidiLoop>>;

		struct AudioLayer
		{
			AudioLoops Loops;
			std::span<const std::shared_ptr<audio::AudioMixer>> Mixers;

			float ChannelGain(std::size_t index) const noexcept;
		};

		struct Material
		{
			std::array<AudioLayer, 2> AudioLayers; // Published front first, staged back second.
			MidiLoops Midi;
			float TakeGain;
		};

		struct CoreFrame
		{
			utils::Position3d Position;
			float Scale;
			unsigned int Height;
			base::SelectDepth Depth;
			std::vector<unsigned int> OwnerId;
			bool Selected;
			bool Hovered;
			bool Muted;
			bool Visible;
		};

		static constexpr utils::Size2d LoopGap{6, 6};

		void Arrange(AudioLoops backLoops, MidiLoops midiLoops, utils::Size2d size, unsigned int takeHeight);
		void PrepareSceneGeometry(const Material& material, unsigned int takeHeight);
		static void RotateMidiModels(MidiLoops publishedLoops, double phase);
		void DrawCore(base::DrawContext& ctx, base::DrawPass pass, const Material& material, const CoreFrame& frame);
		CameraBounds CameraBoundsInParent(const Material& material, float parentScale,
			utils::Position3d position, float scale) const;
		void SetParentScale(AudioLoops frontLoops, float scale) noexcept;

		void InitResources(resources::ResourceLib& resourceLib, bool forceInit);
		void ReleaseResources();

		static engine::QuantisationLoopTakeVisual FillQuantisationVisual(engine::QuantisationLoopTakeVisual visual,
			const midi::MidiQuantisationSettings& settings, unsigned int takeHeight) noexcept;
		static std::vector<engine::QuantisationLoopTakeVisual> QuantisationVisualsFor(
			std::span<const std::shared_ptr<engine::LoopTake>> takes);

	private:
		static constexpr float _BandHeightFraction = 0.94f;
		static void _SetGrid(engine::QuantisationLoopTakeVisual& visual,
			const midi::MidiQuantisationSettings& settings) noexcept;

		TakeCoreModel _core;
		float _parentScale = 1.0f;
	};
}
