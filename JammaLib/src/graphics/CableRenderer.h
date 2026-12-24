#pragma once

#include <array>
#include <memory>
#include <span>
#include <glm/vec2.hpp>
#include <glm/vec4.hpp>

namespace resources
{
	class ResourceLib;
	class ShaderResource;
}

namespace graphics
{
	class GlDrawContext;

	class CableRenderer
	{
	public:
		using Curve = std::array<glm::vec2, 4>;
		static constexpr int CurveVertexCount = 24;

		struct Stroke
		{
			Curve Controls;
			glm::vec4 Outer;
			glm::vec4 Inner;
		};

		struct Line
		{
			glm::vec2 Start;
			glm::vec2 Finish;
			glm::vec4 Color;
		};

		CableRenderer() = default;
		~CableRenderer();
		CableRenderer(const CableRenderer&) = delete;
		CableRenderer& operator=(const CableRenderer&) = delete;

		void InitResources(resources::ResourceLib& resources);
		void ReleaseResources();
		bool IsReady() const;
		void Draw(GlDrawContext& context, std::span<const Stroke> strokes) const;
		void DrawLines(GlDrawContext& context, std::span<const Line> lines) const;

	private:
		template<typename Batch>
		void _Draw(GlDrawContext& context, std::size_t count, int vertexCount,
			std::span<const float> widths, Batch batch) const;

		// cable.vert has 64 vec4 control points, with four per instance.
		static constexpr std::size_t _BatchSize = 16u;
		std::weak_ptr<resources::ShaderResource> _shader;
		unsigned int _vertexArray = 0u;
	};
}
