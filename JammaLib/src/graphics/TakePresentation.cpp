#include "TakePresentation.h"

#include <algorithm>
#include <limits>
#include <cstdint>
#include <glm/gtc/matrix_transform.hpp>

#include "GlDrawContext.h"
#include "LoopModel.h"
#include "MidiModel.h"
#include "../audio/AudioMixer.h"
#include "../engine/LoopTake.h"
#include "../midi/MidiLoop.h"
#include "../midi/MidiQuantisation.h"

namespace graphics
{
	float TakePresentation::AudioLayer::ChannelGain(std::size_t index) const noexcept
	{
		return index < Mixers.size() && Mixers[index] ? static_cast<float>(Mixers[index]->UnmutedLevel()) : 1.0f;
	}

	void TakePresentation::Arrange(AudioLoops backLoops, MidiLoops midiLoops, utils::Size2d size, unsigned int takeHeight)
	{
		const auto hasMidiModel = std::any_of(midiLoops.begin(), midiLoops.end(),
			[](const auto& loop) { return loop && loop->Model(); });
		// Every MIDI stream in a take uses the same ring.
		const auto rings = static_cast<unsigned int>(backLoops.size()) + (hasMidiModel ? 1u : 0u);
		if (rings == 0u) return;

		const int gapX = static_cast<int>(LoopGap.Width);
		const int gapY = static_cast<int>(LoopGap.Height);
		const utils::Size2d loopSize{
			static_cast<unsigned int>((std::max)(1, static_cast<int>(size.Width) - 2 * gapX)),
			static_cast<unsigned int>((std::max)(1, static_cast<int>(size.Height) - 2 * gapY))
		};

		const auto scaleOffset = (0.4 / static_cast<double>(rings)) * 0.5;
		constexpr double ringStep = 0.1;
		auto ring = 0u;
		for (const auto& loop : backLoops)
		{
			loop->SetPosition({gapX + (static_cast<int>(loopSize.Width) * static_cast<int>(loop->LoopChannel())), gapY});
			loop->SetSize(loopSize);
			loop->SetModelPosition({0.0f, 0.0f, 0.0f});
			loop->SetModelScale(1.0 + (ring * ringStep) - scaleOffset);
			loop->SetPickerLayoutHeight(static_cast<float>(loopSize.Height));
			++ring;
		}
		for (const auto& loop : midiLoops)
			if (const auto model = loop ? loop->Model() : nullptr)
			{
				model->SetModelPosition({0.0f, 0.0f, 0.0f});
				model->SetModelScale(1.0 + (ring * ringStep) - scaleOffset);
				model->SetSceneLayout(static_cast<float>(takeHeight) * _BandHeightFraction / static_cast<float>(model->ModelScale()), {});
			}
	}

	void TakePresentation::PrepareSceneGeometry(const Material& material, unsigned int takeHeight)
	{
		for (const auto& layer : material.AudioLayers)
			for (std::size_t i = 0; i < layer.Loops.size(); ++i)
				layer.Loops[i]->SetMasterVisualScale(material.TakeGain * layer.ChannelGain(i) * _parentScale);

		// One fit for both audio layers keeps relative channel levels.
		float largestHalfHeight = 0.0f;
		for (const auto& layer : material.AudioLayers)
			for (std::size_t i = 0; i < layer.Loops.size(); ++i)
				if (const auto& loop = layer.Loops[i]; loop && loop->Model())
				{
					const auto parentGain = layer.ChannelGain(i) * material.TakeGain * _parentScale;
					largestHalfHeight = (std::max)(largestHalfHeight, loop->UnfittedVisualHalfHeight(parentGain));
				}
		const auto bandHeight = static_cast<float>(takeHeight) * _BandHeightFraction;
		const auto heightScale = engine::LoopModel::FitSceneHeight(largestHalfHeight, bandHeight);
		for (const auto& layer : material.AudioLayers)
			for (const auto& loop : layer.Loops)
				if (const auto model = loop ? loop->Model() : nullptr) model->SetSceneHeightScale(heightScale);

		// Apply the note snapshots before choosing a shared pitch mapping.
		MidiModel::PitchRange range;
		for (const auto& loop : material.Midi)
			if (const auto model = loop ? loop->Model() : nullptr)
			{
				const auto stream = model->PrepareSceneGeometry();
				if (!stream.Empty())
				{
					range.Low = (std::min)(range.Low, stream.Low);
					range.High = (std::max)(range.High, stream.High);
				}
			}
		for (const auto& loop : material.Midi)
			if (const auto model = loop ? loop->Model() : nullptr)
				model->SetSceneLayout(bandHeight / static_cast<float>(model->ModelScale()), range);
	}

	void TakePresentation::RotateMidiModels(MidiLoops publishedLoops, double phase)
	{
		for (const auto& loop : publishedLoops)
			if (const auto model = loop ? loop->Model() : nullptr) model->SetLoopIndexFrac(phase);
	}

	void TakePresentation::DrawCore(base::DrawContext& ctx, base::DrawPass pass, const Material& material,
		const CoreFrame& frame)
	{
		for (const auto& loop : material.Midi)
			if (const auto model = loop ? loop->Model() : nullptr) model->SetMuted(frame.Muted);

		float nearest = std::numeric_limits<float>::max();
		for (const auto& loop : material.AudioLayers.front().Loops)
			if (const auto model = loop ? loop->Model() : nullptr)
			{
				// The published mesh radius includes remote-loop scaling.
				nearest = (std::min)(nearest, model->SceneInnerRadius() * static_cast<float>(loop->ModelScale()));
			}
		for (const auto& loop : material.Midi)
			if (const auto model = loop ? loop->Model() : nullptr)
				nearest = (std::min)(nearest, model->SceneInnerRadius());
		const auto radius = TakeCoreModel::OuterRadius(nearest == std::numeric_limits<float>::max() ? 40.0f : nearest);
		_core.SetLayout(radius, (std::min)(5.0f, static_cast<float>(frame.Height) * 0.08f), frame.Depth == base::DEPTH_LOOP);
		_core.SetState(frame.OwnerId, frame.Selected, frame.Hovered, frame.Muted);
		_core.SetVisible((frame.Depth == base::DEPTH_LOOPTAKE || frame.Depth == base::DEPTH_LOOP) && radius > 0.0f);

		if (frame.Visible && pass == base::PASS_SCENE)
		{
			auto& glCtx = dynamic_cast<GlDrawContext&>(ctx);
			const auto pos = frame.Position;
			glCtx.PushMvp(glm::translate(glm::mat4(1.0f), glm::vec3(pos.X, pos.Y, pos.Z)));
			glCtx.PushMvp(glm::scale(glm::mat4(1.0f), glm::vec3(frame.Scale)));
			_core.Draw3d(ctx, 1u, pass);
			glCtx.PopMvp();
			glCtx.PopMvp();
		}
	}

	CameraBounds TakePresentation::CameraBoundsInParent(const Material& material, float parentScale,
		utils::Position3d position, float scale) const
	{
		CameraBounds bounds;
		for (const auto& layer : material.AudioLayers)
			for (std::size_t i = 0; i < layer.Loops.size(); ++i)
				if (const auto& loop = layer.Loops[i]; loop && loop->IsVisible())
					bounds.Include(loop->CameraBoundsInParent(material.TakeGain * layer.ChannelGain(i) * parentScale));
		for (const auto& loop : material.Midi)
			if (const auto model = loop ? loop->Model() : nullptr; model && model->IsVisible())
				bounds.Include(model->CameraLocalBounds().Transformed(model->ModelPosition(),
					static_cast<float>(model->ModelScale())));
		if (_core.IsVisible()) bounds.Include(_core.CameraLocalBounds());
		return bounds.Transformed(position, scale);
	}

	void TakePresentation::SetParentScale(AudioLoops frontLoops, float scale) noexcept
	{
		_parentScale = (std::max)(0.0f, scale);
		for (const auto& loop : frontLoops)
			if (loop) loop->SetMasterVisualScale(_parentScale);
	}

	void TakePresentation::InitResources(resources::ResourceLib& resourceLib, bool forceInit)
	{
		_core.InitResources(resourceLib, forceInit);
	}

	void TakePresentation::ReleaseResources()
	{
		_core.ReleaseResources();
	}

	void TakePresentation::_SetGrid(engine::QuantisationLoopTakeVisual& visual,
		const midi::MidiQuantisationSettings& settings) noexcept
	{
		visual.GrainSamps = settings.GrainSamps;
		visual.PhaseOffsetSamps = settings.PhaseOffsetSamps;
		visual.GridIntervalSamps = static_cast<std::uint32_t>(settings.GridInterval());
		visual.GridBaseDivisions = static_cast<std::uint32_t>(settings.GridDivisions() /
			midi::MidiQuantisation::Divisor(settings.Fraction));
		visual.GridOriginSamps = settings.HasRemoteGrid() ? settings.RemoteOriginSamps : 0;
	}

	engine::QuantisationLoopTakeVisual TakePresentation::FillQuantisationVisual(engine::QuantisationLoopTakeVisual visual,
		const midi::MidiQuantisationSettings& settings, unsigned int takeHeight) noexcept
	{
		_SetGrid(visual, settings);
		// Fractional remote cells need not divide a locally recorded loop.
		if (visual.GrainSamps > 0u)
			visual.LoopGrains = static_cast<std::uint32_t>(
				(visual.LoopLengthSamps + visual.GrainSamps - 1u) / visual.GrainSamps);
		visual.HalfHeight = (std::max)(8.0f, static_cast<float>(takeHeight) * 0.45f);
		return visual;
	}

	std::vector<engine::QuantisationLoopTakeVisual> TakePresentation::QuantisationVisualsFor(
		std::span<const std::shared_ptr<engine::LoopTake>> takes)
	{
		std::vector<engine::QuantisationLoopTakeVisual> visuals;
		visuals.reserve(takes.size());
		for (const auto& take : takes)
		{
			if (!take) continue;
			const auto visual = take->QuantisationVisual();
			if (!visual) continue;
			const auto& midiLoops = take->GetMidiLoops();
			if (midiLoops.empty())
			{
				visuals.push_back(*visual);
				continue;
			}
			// Each stream draws its own grid in the same station-local take band.
			for (const auto& loop : midiLoops)
			{
				if (!loop || !loop->Model()) continue;
				auto streamVisual = *visual;
				const auto settings = take->SnapshotMidiLoopQuantisation(loop);
				streamVisual.LoopLengthSamps = loop->LoopLengthSamps();
				streamVisual.Fraction = settings.Fraction;
				_SetGrid(streamVisual, settings);
				visuals.push_back(streamVisual);
			}
		}
		return visuals;
	}
}
