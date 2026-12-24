#include "QuantisationDivisionModel.h"

#include <algorithm>
#include <cmath>
#include "glm/ext.hpp"
#include "QuantisationModel.h"
#include "../midi/MidiQuantisation.h"
#include "../../include/Constants.h"

using namespace engine;

void QuantisationDivisionModel::BuildDivisionMesh(std::vector<float>& verts, std::vector<float>& uvs)
{
	constexpr float xMin = -1.0f;
	constexpr float xMax = 1.0f;
	constexpr float yMin = -StripHalfHeight;
	constexpr float yMax = StripHalfHeight;
	constexpr float zMin = StripOuterRadius - 1.0f;
	constexpr float zMax = StripOuterRadius + 2.0f;

	AppendQuad(verts, &uvs, 0.0f,
		glm::vec3(xMin, yMin, zMax),
		glm::vec3(xMax, yMin, zMax),
		glm::vec3(xMax, yMax, zMax),
		glm::vec3(xMin, yMax, zMax));
	AppendQuad(verts, &uvs, 0.0f,
		glm::vec3(xMax, yMin, zMin),
		glm::vec3(xMin, yMin, zMin),
		glm::vec3(xMin, yMax, zMin),
		glm::vec3(xMax, yMax, zMin));
	AppendQuad(verts, &uvs, 0.0f,
		glm::vec3(xMin, yMax, zMin),
		glm::vec3(xMin, yMax, zMax),
		glm::vec3(xMax, yMax, zMax),
		glm::vec3(xMax, yMax, zMin));
	AppendQuad(verts, &uvs, 0.0f,
		glm::vec3(xMax, yMin, zMin),
		glm::vec3(xMax, yMin, zMax),
		glm::vec3(xMin, yMin, zMax),
		glm::vec3(xMin, yMin, zMin));
	AppendQuad(verts, &uvs, 0.0f,
		glm::vec3(xMax, yMin, zMax),
		glm::vec3(xMax, yMin, zMin),
		glm::vec3(xMax, yMax, zMin),
		glm::vec3(xMax, yMax, zMax));
	AppendQuad(verts, &uvs, 0.0f,
		glm::vec3(xMin, yMin, zMin),
		glm::vec3(xMin, yMin, zMax),
		glm::vec3(xMin, yMax, zMax),
		glm::vec3(xMin, yMax, zMin));
}

QuantisationDivisionModel::QuantisationDivisionModel() :
	QuantisationOverlayModel("quantisation_division")
{
	std::vector<float> verts;
	std::vector<float> uvs;
	BuildDivisionMesh(verts, uvs);
	SetGeometry(std::move(verts), std::move(uvs));
}

void QuantisationDivisionModel::SetLoopTakeVisuals(const std::vector<engine::QuantisationLoopTakeVisual>& visuals)
{
	std::vector<float> transforms;
	std::vector<float> bands;
	std::vector<float> fillHalfWidths;
	std::vector<float> midiColours;
	transforms.reserve(visuals.size() * 16u);
	bands.reserve(visuals.size() * 8u);
	fillHalfWidths.reserve(visuals.size() * 8u);

	for (const auto& visual : visuals)
	{
		const auto counts = QuantisationModel::ResolveVisualCounts(visual);
		auto divisionCount = counts.FractionDivisionCount;
		if (0u == divisionCount)
			continue;

		const auto totalDivisionCount = divisionCount;
		divisionCount = std::clamp(divisionCount, 1u, MaxVisibleDivisions);

		const auto angleStep = static_cast<float>(constants::TWOPI) / static_cast<float>(divisionCount);
		const auto centerAngleOffset = angleStep * 0.25f;
		const auto fillHalfWidth = std::clamp(
			StripOuterRadius * std::tan(angleStep * 0.25f),
			6.0f,
			StripOuterRadius * 0.45f);
		const auto loopIndexAngle = std::fmod(
			static_cast<float>(constants::TWOPI * visual.LoopIndexFrac),
			static_cast<float>(constants::TWOPI));
		const auto phaseOffsetAngle = static_cast<float>(constants::TWOPI)
			* (static_cast<float>(visual.PhaseOffsetSamps)
				/ static_cast<float>(visual.LoopLengthSamps));
		const auto phaseOffset = loopIndexAngle + phaseOffsetAngle;
		const auto heightScale = std::max(visual.HalfHeight, MinVisualHalfHeight) / StripHalfHeight;
		const auto radiusScale = std::max(visual.Radius, MinVisualRadius) / StripOuterRadius;

		for (auto division = 0u; division < divisionCount; ++division)
		{
			const auto boundaryIndex = static_cast<std::uint32_t>(
				static_cast<std::uint64_t>(division) * totalDivisionCount / divisionCount);
			// Align strip edges to the actual quant-grid lines: each strip starts at
			// a division boundary and extends halfway toward the next boundary.
			const auto boundaryAngle = visual.UseAbsoluteLocalGrid
				? loopIndexAngle + static_cast<float>(constants::TWOPI)
					* static_cast<float>(QuantisationModel::VisualBoundaryOffsetSamps(
						visual, boundaryIndex, midi::MidiQuantisation::Divisor(visual.Fraction)))
					/ static_cast<float>(visual.LoopLengthSamps)
				: phaseOffset + (angleStep * static_cast<float>(division));
			transforms.push_back(boundaryAngle + centerAngleOffset);
			transforms.push_back(visual.YCenter);
			transforms.push_back(heightScale);
			transforms.push_back(radiusScale);
			bands.push_back(static_cast<float>(division % 2u));
			fillHalfWidths.push_back(fillHalfWidth);
			midiColours.push_back(visual.ContainsMidiLoops ? 1.0f : 0.0f);
		}
	}

	const auto instanceCount = static_cast<unsigned int>(bands.size());
	SetInstanceAttributes({
		{ 3u, 4u, std::move(transforms) },
		{ 4u, 1u, std::move(bands) },
		{ 5u, 1u, std::move(fillHalfWidths) },
		{ 6u, 1u, std::move(midiColours) }
	}, instanceCount);
}
