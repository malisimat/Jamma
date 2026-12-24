#pragma once

#include <vector>
#include <glm/vec3.hpp>
#include "../engine/Quantiser.h"
#include "QuantisationOverlayModel.h"

namespace engine
{
	class QuantisationModel :
		public graphics::QuantisationOverlayModel
	{
	public:
		struct VisualCounts
		{
			unsigned int GrainFrameCount = 0u;
			unsigned int FractionDivisionCount = 0u;
			unsigned int StepSamps = 0u;
		};

		QuantisationModel();

		void SetTiming(unsigned int seedSamps);
		void SetLoopTakeVisuals(unsigned int seedSamps, const std::vector<engine::QuantisationLoopTakeVisual>& visuals);

		static std::vector<float> BuildGateGeometry(unsigned int gateCount,
			float innerRadius,
			float outerRadius,
			float halfHeight);
		static VisualCounts ResolveVisualCounts(const engine::QuantisationLoopTakeVisual& visual) noexcept;
		static std::uint32_t VisualBoundaryOffsetSamps(
			const engine::QuantisationLoopTakeVisual& visual,
			std::uint32_t boundaryIndex, std::uint32_t divisionsPerGrain) noexcept;

	private:
		static constexpr float GateInnerRadius = 0.0f;
		static constexpr float GateOuterRadius = 180.0f;
		static constexpr float GateHalfHeight = 138.0f;
		static constexpr unsigned int MaxVisibleGates = 128u;
		static constexpr float FrameWidthFraction = 0.008f;
		static constexpr float FrameDepthFraction = 0.15f;
		static constexpr float MinVisualHalfHeight = 8.0f;
		static constexpr float MinVisualRadius = 24.0f;
		static constexpr float FramePart = 0.0f;
		static constexpr float BackingPart = 1.0f;
		static glm::vec3 GatePoint(float x, float y, float z);
		static void BuildGateMesh(std::vector<float>& verts,
			std::vector<float>* uvs,
			float innerRadius,
			float outerRadius,
			float halfHeight);
		unsigned int _seedSamps;
	};
}
