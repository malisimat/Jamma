#include "CableRenderer.h"

#include <algorithm>
#include <utility>
#include <glm/gtc/type_ptr.hpp>
#include "GlDeleteQueue.h"
#include "GlDrawContext.h"
#include "../resources/ResourceLib.h"
#include "../resources/ShaderResource.h"

using namespace graphics;

CableRenderer::~CableRenderer()
{
	ReleaseResources();
}

void CableRenderer::InitResources(resources::ResourceLib& resources)
{
	_shader.reset();
	if (const auto resource = resources.GetResource("cable"))
		_shader = std::dynamic_pointer_cast<resources::ShaderResource>(resource->lock());

	// cable.vert generates its positions from gl_VertexID and gl_InstanceID.
	// A core context still requires a bound VAO for draws without attributes.
	if (!_shader.expired() && !_vertexArray)
		glGenVertexArrays(1, &_vertexArray);
}

void CableRenderer::ReleaseResources()
{
	if (_vertexArray)
		GlDeleteQueue::DeleteVertexArrays(1, &_vertexArray);
	_vertexArray = 0u;
	_shader.reset();
}

bool CableRenderer::IsReady() const
{
	const auto shader = _shader.lock();
	return _vertexArray && shader && shader->GetId();
}

template<typename Batch>
void CableRenderer::_Draw(GlDrawContext& context, std::size_t count, int vertexCount,
	std::span<const float> widths, Batch batch) const
{
	if (count == 0u || !_vertexArray)
		return;
	const auto shader = _shader.lock();
	if (!shader || !shader->GetId())
		return;

	const auto program = shader->GetId();
	glUseProgram(program);
	const auto mvp = context.ModelViewProjection();
	glUniformMatrix4fv(glGetUniformLocation(program, "MVP"), 1, GL_FALSE, glm::value_ptr(mvp));
	glUniform1f(glGetUniformLocation(program, "Opacity"), context.Opacity());
	glUniform1i(glGetUniformLocation(program, "SegmentCount"), vertexCount);
	const auto pointsUniform = glGetUniformLocation(program, "CableControlPoints");
	const auto colorsUniform = glGetUniformLocation(program, "CableColors");
	const auto countUniform = glGetUniformLocation(program, "CableCount");

	GLfloat previousWidth = 1.0f;
	glGetFloatv(GL_LINE_WIDTH, &previousWidth);
	glBindVertexArray(_vertexArray);
	std::array<glm::vec4, _BatchSize * 4u> points;
	std::array<glm::vec4, _BatchSize> colors;
	for (std::size_t pass = 0u; pass < widths.size(); ++pass)
	{
		glLineWidth(widths[pass]);
		for (std::size_t first = 0u; first < count; first += _BatchSize)
		{
			const auto size = std::min(_BatchSize, count - first);
			for (std::size_t i = 0u; i < size; ++i)
			{
				const auto [curve, color] = batch(first + i, pass);
				for (std::size_t point = 0u; point < curve.size(); ++point)
					points[i * curve.size() + point] = { curve[point], 0.0f, 0.0f };
				colors[i] = color;
			}
			const auto instances = static_cast<GLsizei>(size);
			glUniform4fv(pointsUniform, instances * 4, glm::value_ptr(points.front()));
			glUniform4fv(colorsUniform, instances, glm::value_ptr(colors.front()));
			glUniform1i(countUniform, instances);
			glDrawArraysInstanced(vertexCount == 2 ? GL_LINES : GL_LINE_STRIP, 0, vertexCount, instances);
		}
	}
	glBindVertexArray(0);
	glLineWidth(previousWidth);
	glUseProgram(0);
}

void CableRenderer::Draw(GlDrawContext& context, std::span<const Stroke> strokes) const
{
	constexpr std::array widths{ 6.5f, 3.2f };
	_Draw(context, strokes.size(), CurveVertexCount, widths, [strokes](std::size_t index, std::size_t pass)
	{
		const auto& stroke = strokes[index];
		return std::pair{ stroke.Controls, pass == 0u ? stroke.Outer : stroke.Inner };
	});
}

void CableRenderer::DrawLines(GlDrawContext& context, std::span<const Line> lines) const
{
	constexpr std::array widths{ 2.0f };
	_Draw(context, lines.size(), 2, widths, [lines](std::size_t index, std::size_t)
	{
		const auto& line = lines[index];
		return std::pair{ Curve{ line.Start, line.Start, line.Finish, line.Finish }, line.Color };
	});
}
