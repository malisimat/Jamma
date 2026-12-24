#pragma once

#include <iostream>
#include <map>
#include <vector>
#include <any>
#include <optional>
#include <span>
#include <glm/glm.hpp>
#include "../utils/CommonTypes.h"
#include "../utils/VecUtils.h"
#include "DrawContext.h"
#include <gl/glew.h>
#include <gl/gl.h>
#include "glm/glm.hpp"
#include "glm/ext.hpp"

namespace graphics
{
	class GlDrawContext :
		public base::DrawContext
	{
	public:
		struct PixelReadback
		{
			bool HasValue = false;
			unsigned int ObjectId = 0;
		};

		GlDrawContext(utils::Size2d size, ContextTarget target);
		~GlDrawContext();
		GlDrawContext(const GlDrawContext&) = delete;
		GlDrawContext& operator=(const GlDrawContext&) = delete;

	public:
		auto GetContextType() -> base::DrawContext::ContextType
		{
			return ContextType::OPENGL;
		}

		void Initialise() override;
		void Bind() override;
		unsigned int GetTexture() const;
		unsigned int GetPixel(utils::Position2d pos) override;
		PixelReadback GetPixelAsync(utils::Position2d pos);
		const std::vector<unsigned char> GetPixels() const;

		std::optional<std::any> GetUniform(std::string name);
		void SetUniform(const std::string& name, std::any val);

		// Render owner only. Replaced per Scene pass under _sceneMutex, cleared
		// before leaving that pass. No engine/model/audio state is changed.
		void SetGroupPreview(bool active, glm::vec3 tint,
			std::map<std::vector<unsigned int>, bool> members, bool dimNonMembers = true)
		{
			_groupPreviewActive = active;
			_groupPreviewTint = tint;
			_groupPreviewMembers = std::move(members);
			_groupPreviewDimNonMembers = dimNonMembers;
		}
		float GroupPreview(const std::vector<unsigned int>& path) const
		{
			if (!_groupPreviewActive) return 0.0f;
			const auto found = _groupPreviewMembers.find(path);
			return found != _groupPreviewMembers.end() && found->second ? 1.0f : _groupPreviewDimNonMembers ? -1.0f : 0.0f;
		}
		void ApplyGroupPreview(const std::vector<unsigned int>& path)
		{
			SetUniform("GroupPreview", GroupPreview(path));
			SetUniform("GroupPreviewTint", _groupPreviewTint);
		}

		void PushMvp(const glm::mat4 mat) noexcept;
		void PopMvp() noexcept;
		void ClearMvp() noexcept;
		glm::mat4 ModelViewProjection() const noexcept;
		static glm::mat4 ComposeMatrices(std::span<const glm::mat4> matrices) noexcept;
		void PushScissorRect(utils::Position2d pos, utils::Size2d size) override;
		void PopScissorRect() override;
		utils::Position2d ProjectScreen(utils::Position3d pos);

	protected:
		static unsigned int _CreateFrameBuffer(utils::Size2d size, ContextTarget target);
		void _ApplyScissorState() noexcept;

		struct ScissorRect
		{
			int X;
			int Y;
			int Width;
			int Height;
		};

		static ScissorRect _IntersectScissorRect(const ScissorRect& a, const ScissorRect& b) noexcept;

	private:
		const std::string _MvpUniformName = "MVP";

		std::map<std::string, std::any> _uniforms;
		bool _groupPreviewActive = false;
		bool _groupPreviewDimNonMembers = true;
		glm::vec3 _groupPreviewTint{1.0f};
		std::map<std::vector<unsigned int>, bool> _groupPreviewMembers;
		std::vector<glm::mat4> _mvp;
		std::vector<ScissorRect> _scissorStack;
		unsigned int _frameBuffer;
		unsigned int _texture;
		unsigned int _pickReadbackPbos[2];
		unsigned int _pickReadbackIndex;
		bool _pickReadbackPrimed;
	};
}
