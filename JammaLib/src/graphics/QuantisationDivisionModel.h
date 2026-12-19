#pragma once

#include <vector>
#include <glm/vec3.hpp>
#include "../engine/Quantiser.h"
#include "QuantisationOverlayModel.h"

namespace engine
{
	class QuantisationDivisionModel :
		public graphics::QuantisationOverlayModel
	{
	public:
		QuantisationDivisionModel();

		void SetLoopTakeVisuals(const std::vector<engine::QuantisationLoopTakeVisual>& visuals);

	private:
		static constexpr float StripOuterRadius = 180.0f;
		static constexpr float StripHalfHeight = 138.0f;
		static constexpr float MinVisualHalfHeight = 8.0f;
		static constexpr float MinVisualRadius = 24.0f;
		static constexpr unsigned int MaxVisibleDivisions = 256u;
		static void BuildDivisionMesh(std::vector<float>& verts, std::vector<float>& uvs);
	};
}
