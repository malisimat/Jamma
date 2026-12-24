#pragma once

#include <memory>
#include <gl/glew.h>
#include <gl/gl.h>

#include <string>

namespace resources
{
	enum Type
	{
		NONE = 0,
		TEXTURE = 1,
		SHADER = 2,
		WAV = 3,
		CUBEMAP = 4
	};

	class Resource
	{
	public:
		Resource(std::string name) : _name(name) {}

	public:
		virtual Type GetType() const { return NONE; }
		virtual GLuint GetId() const { return 0; }
		virtual void Release() {}

	protected:
		std::string _name;
	};
}
