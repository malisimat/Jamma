#pragma once

#include <array>
#include <memory>
#include "Drawable.h"
#include "Sizeable.h"
#include "../resources/ResourceLib.h"
#include "GlUtils.h"

namespace graphics
{
	class ImageFullscreenParams : public base::DrawableParams
	{
	public:
		ImageFullscreenParams(base::DrawableParams drawParams,
			std::string shader) :
			base::DrawableParams(drawParams),
			Shader(shader)
		{}

	public:
		std::string Shader;
	};

	class ImageFullscreen :
		public base::Drawable
	{
	public:
		ImageFullscreen(ImageFullscreenParams params);
		~ImageFullscreen() { ReleaseResources(); }

		// Copy
		ImageFullscreen(const ImageFullscreen&) = delete;
		ImageFullscreen& operator=(const ImageFullscreen&) = delete;

		ImageFullscreen(ImageFullscreen&&) = delete;
		ImageFullscreen& operator=(ImageFullscreen&&) = delete;

	public:
		virtual void Draw(base::DrawContext& ctx) override;
		virtual void Draw3d(base::DrawContext& ctx, unsigned int numInstances, base::DrawPass pass) override;

		void SetTexture(unsigned int texture);
		void SetBlurDirection(float x, float y) { _blurDirection = { x, y }; }

	protected:
		virtual void _InitResources(resources::ResourceLib& resourceLib, bool forceInit) override;
		virtual void _ReleaseResources() override;

		bool _InitShader(resources::ResourceLib& resourceLib);
		bool _InitVertexArray();

	protected:
		const int VertexCount = 3;

		unsigned int _texture;
		std::array<float, 2> _blurDirection{ 1.0f, 0.0f };
		GLuint _vertexArray;
		std::string _shaderName;
		std::weak_ptr<resources::ShaderResource> _shader;
	};
}
