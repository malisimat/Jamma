#pragma once

#include <vector>
#include <glm/vec3.hpp>
#include "../gui/GuiModel.h"
#include "../utils/Timer.h"

namespace graphics
{
	class QuantisationOverlayModel : public gui::GuiModel
	{
	public:
		void Draw3d(base::DrawContext& ctx, unsigned int numInstances, base::DrawPass pass) override;
		void SetOverlayVisible(bool visible, bool confirm);
		void SetOverlayAlpha(float alpha) noexcept;
		bool OverlayVisible() const noexcept { return _overlayVisible; }

	protected:
		explicit QuantisationOverlayModel(const char* shaderName);
		static void AppendQuad(std::vector<float>& verts, std::vector<float>* uvs, float partKind,
			const glm::vec3& a, const glm::vec3& b, const glm::vec3& c, const glm::vec3& d);

	private:
		static constexpr float VisibleAlpha = 0.001f;
		bool _overlayVisible = false;
		float _overlayAlpha = 0.0f;
		Time _confirmedAt = utils::Timer::GetZero();
	};
}
