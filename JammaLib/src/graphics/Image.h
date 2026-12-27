#pragma once

#include <array>
#include <atomic>
#include <memory>
#include "Drawable.h"
#include "Sizeable.h"
#include "../resources/ResourceLib.h"
#include "GlUtils.h"
#include "NinePatchImage.h"

namespace graphics
{
	class ImageParams :
		public base::DrawableParams,
		public base::SizeableParams
	{
	public:
		ImageParams(base::DrawableParams drawParams,
			base::SizeableParams sizeParams,
			std::string shader,
			bool rot90, bool flipH, bool flipV, float opacity = 1.0f) :
			base::DrawableParams(drawParams),
			base::SizeableParams(sizeParams),
			Rot90(rot90),
			FlipH(flipH),
			FlipV(flipV),
			Shader(shader),
			Opacity(opacity)
		{}

	public:
		bool Rot90;
		bool FlipH;
		bool FlipV;
		std::string Shader;
		float Opacity;
		bool Procedural() const noexcept { return Shader == "colour" || Shader == "rack_freeze"; }
	};

	class Image :
		public base::Drawable,
		public base::Sizeable
	{
	public:
		Image(ImageParams params);
		~Image() { ReleaseResources(); }

		// Copy
		Image(const Image&) = delete;
		Image& operator=(const Image&) = delete;

		Image(Image&&) = delete;
		Image& operator=(Image&&) = delete;

	public:
		virtual void SetSize(utils::Size2d size) override;
		virtual void Draw(base::DrawContext& ctx) override;
		virtual void Draw3d(base::DrawContext& ctx, unsigned int numInstances, base::DrawPass pass) override;

	protected:
		virtual void _InitResources(resources::ResourceLib& resourceLib, bool forceInit) override;
		virtual void _ReleaseResources() override;

		bool _InitTexture(resources::ResourceLib& resourceLib);
		bool _InitShader(resources::ResourceLib& resourceLib);
		bool _InitVertexArray();
		void _SyncVertexBuffer();

	protected:
		static constexpr int VertexCountQuad = 6;
		static constexpr int VertexCountNinePatch = 54;
		static constexpr int UvFloatsPerVertex = 2;
		static constexpr int VertsPerCell = 6;
		static constexpr int CellsPerAxis = 3;

		GLuint _vertexArray;
		GLuint _vertexBuffer[2];
		ImageParams _imageParams;
		int _vertexCount;
		bool _isNinePatch;
		unsigned int _borderX;
		unsigned int _borderY;
		unsigned int _texWidth;
		unsigned int _texHeight;
		std::atomic<bool> _vertexBufferDirty;
		std::atomic<unsigned int> _pendingWidth;
		std::atomic<unsigned int> _pendingHeight;
		std::weak_ptr<resources::TextureResource> _texture;
		// Optional <texture>_tintmask resource; resolved only during resource init.
		std::weak_ptr<resources::TextureResource> _tintMask;
		std::weak_ptr<resources::ShaderResource> _shader;
	};
}
