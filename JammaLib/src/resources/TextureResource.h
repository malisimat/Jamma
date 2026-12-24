#pragma once

#include <string>
#include <iostream>
#include <optional>
#include <gl/glew.h>
#include <gl/gl.h>
#include "Resource.h"
#include "../utils/ImageUtils.h"

namespace resources
{
	class TextureResource : public Resource
	{
	public:
		TextureResource(std::string name,
			GLuint texture,
			unsigned int width,
			unsigned int height,
			bool isNinePatch,
			unsigned int borderX,
			unsigned int borderY);
		~TextureResource();

		// Delete the copy constructor/assignment
		TextureResource(const TextureResource&) = delete;
		TextureResource& operator=(const TextureResource&) = delete;

		TextureResource(TextureResource&&) = delete;
		TextureResource& operator=(TextureResource&&) = delete;

		virtual Type GetType() const override { return TEXTURE; }
		virtual GLuint GetId() const override { return _texture; }
		virtual void Release() override;

		unsigned int Width() const { return _width; }
		unsigned int Height() const { return _height; }
		bool IsNinePatch() const { return _isNinePatch; }
		unsigned int BorderX() const { return _borderX; }
		unsigned int BorderY() const { return _borderY; }

		static std::optional<std::tuple<GLuint, unsigned int, unsigned int>> Load(std::string fileName);

	private:
		unsigned int _width;
		unsigned int _height;
		GLuint _texture;
		bool _isNinePatch;
		unsigned int _borderX;
		unsigned int _borderY;
	};
}
