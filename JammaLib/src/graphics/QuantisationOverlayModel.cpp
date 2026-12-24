#include "QuantisationOverlayModel.h"

#include <algorithm>
#include <glm/ext.hpp>
#include "GlDrawContext.h"

using namespace graphics;
using utils::Timer;

QuantisationOverlayModel::QuantisationOverlayModel(const char* shaderName) :
	GuiModel(gui::GuiModelParams{})
{
	_modelParams.ModelShaders = { shaderName };
	SetVisible(false);
}

void QuantisationOverlayModel::Draw3d(base::DrawContext& ctx,
	unsigned int,
	base::DrawPass pass)
{
	if (!_overlayVisible || (_overlayAlpha <= VisibleAlpha) || (base::PASS_SCENE != pass))
		return;

	if (!SyncInstanceAttributes())
		_resourcesNeedInitialising = true;

	auto& glCtx = dynamic_cast<GlDrawContext&>(ctx);
	const auto shader = GetShader().lock();
	const auto instances = InstanceCount();
	if (!shader || _vertexArray == 0u || _numTris == 0u || instances == 0u) return;

	const auto pos = ModelPosition();
	const auto scale = ModelScale();
	glCtx.PushMvp(glm::translate(glm::mat4(1.0), glm::vec3(pos.X, pos.Y, pos.Z)));
	glCtx.PushMvp(glm::scale(glm::mat4(1.0), glm::vec3(scale, scale, scale)));

	auto highlight = 0.25f;
	if (!Timer::IsZero(_confirmedAt))
	{
		const auto elapsed = Timer::GetElapsedSeconds(_confirmedAt, Timer::GetTime());
		if (elapsed < 1.0)
			highlight = 1.0f - static_cast<float>(elapsed * 0.75);
		else
			_confirmedAt = Timer::GetZero();
	}

	glCtx.SetUniform("Highlight", highlight);
	glCtx.SetUniform("OverlayAlpha", _overlayAlpha);
	glUseProgram(shader->GetId());
	shader->SetUniforms(glCtx);

	glBindVertexArray(_vertexArray);
	glDrawArraysInstanced(GL_TRIANGLES, 0, _numTris * 3, instances);

	glBindVertexArray(0);
	glUseProgram(0);

	glCtx.PopMvp();
	glCtx.PopMvp();
}

void QuantisationOverlayModel::SetOverlayVisible(bool visible, bool confirm)
{
	_overlayVisible = visible;
	SetVisible(visible && (_overlayAlpha > VisibleAlpha));
	if (confirm)
		_confirmedAt = Timer::GetTime();
}

void QuantisationOverlayModel::SetOverlayAlpha(float alpha) noexcept
{
	_overlayAlpha = std::clamp(alpha, 0.0f, 1.0f);
	SetVisible(_overlayVisible && (_overlayAlpha > VisibleAlpha));
}

void QuantisationOverlayModel::AppendQuad(std::vector<float>& verts,
	std::vector<float>* uvs,
	float partKind,
	const glm::vec3& a,
	const glm::vec3& b,
	const glm::vec3& c,
	const glm::vec3& d)
{
	verts.push_back(a.x); verts.push_back(a.y); verts.push_back(a.z);
	verts.push_back(b.x); verts.push_back(b.y); verts.push_back(b.z);
	verts.push_back(c.x); verts.push_back(c.y); verts.push_back(c.z);

	verts.push_back(a.x); verts.push_back(a.y); verts.push_back(a.z);
	verts.push_back(c.x); verts.push_back(c.y); verts.push_back(c.z);
	verts.push_back(d.x); verts.push_back(d.y); verts.push_back(d.z);

	if (uvs)
		for (auto vertex = 0u; vertex < 6u; ++vertex)
		{
			uvs->push_back(partKind);
			uvs->push_back(0.0f);
		}
}
