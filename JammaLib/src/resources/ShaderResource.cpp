#include "ShaderResource.h"
#include <fstream>
#include <sstream>
#include "../utils/GlUtils.h"
#include "../utils/StringUtils.h"
#include "../graphics/GlDeleteQueue.h"
#include "glm/gtc/type_ptr.hpp"

using namespace resources;
using namespace graphics;

ShaderResource::ShaderResource(std::string name,
	GLuint shaderProgram,
	std::vector<std::string> uniforms) :
	Resource(name),
	_shaderProgram(shaderProgram)
{
	glUseProgram(shaderProgram);
	InitUniforms(uniforms);
	glUseProgram(0);
}

ShaderResource::~ShaderResource()
{
	Release();
}

std::optional<GLuint> ShaderResource::Load(const std::string& vertFilePath, const std::string& fragFilePath)
{
	auto res = true;
	auto shaderProgram = glCreateProgram();

	res &= AddStageFromFile(shaderProgram, vertFilePath, GL_VERTEX_SHADER);
	res &= AddStageFromFile(shaderProgram, fragFilePath, GL_FRAGMENT_SHADER);

	if (!res)
	{
		graphics::GlDeleteQueue::DeleteProgram(shaderProgram);
		return std::nullopt;
	}

	glLinkProgram(shaderProgram);

	GLint glResult;
	glGetProgramiv(shaderProgram, GL_LINK_STATUS, &glResult);

	if (GL_FALSE == glResult)
	{
		graphics::GlDeleteQueue::DeleteProgram(shaderProgram);
		return std::nullopt;
	}

	return shaderProgram;
}

void ShaderResource::Release()
{
	graphics::GlDeleteQueue::DeleteProgram(_shaderProgram);
	_shaderProgram = 0;
}

void ShaderResource::SetUniforms(GlDrawContext& ctx)
{
	for (const auto& [name, location] : _uniforms)
	{
		if (name == "MVP")
		{
			const auto mvp = ctx.ModelViewProjection();
			glUniformMatrix4fv(location, 1, GL_FALSE, glm::value_ptr(mvp));
			continue;
		}
		if (name == "Opacity")
		{
			glUniform1f(location, ctx.Opacity());
			continue;
		}

		const auto uniform = ctx.GetUniform(name);
		if (!uniform) continue;

		const auto& value = *uniform;
		if (const auto* integer = std::any_cast<int>(&value))
			glUniform1i(location, *integer);
		else if (const auto* unsignedInteger = std::any_cast<unsigned int>(&value))
			glUniform1i(location, *unsignedInteger);
		else if (const auto* scalar = std::any_cast<float>(&value))
			glUniform1f(location, *scalar);
		else if (const auto* vector3 = std::any_cast<glm::vec3>(&value))
			glUniform3f(location, vector3->x, vector3->y, vector3->z);
		else if (const auto* vector4 = std::any_cast<glm::vec4>(&value))
			glUniform4f(location, vector4->x, vector4->y, vector4->z, vector4->w);
		else if (const auto* matrix = std::any_cast<glm::mat4>(&value))
			glUniformMatrix4fv(location, 1, GL_FALSE, glm::value_ptr(*matrix));
		else if (const auto* stack = std::any_cast<std::vector<glm::mat4>>(&value))
		{
			const auto combined = GlDrawContext::ComposeMatrices(*stack);
			glUniformMatrix4fv(location, 1, GL_FALSE, glm::value_ptr(combined));
		}
	}
}

void ShaderResource::InitUniforms(std::vector<std::string> uniforms)
{
	_uniforms.clear();

	for (auto uniform : uniforms) {
		auto uniformLoc = glGetUniformLocation(_shaderProgram, uniform.c_str());

		if (uniformLoc >= 0)
			_uniforms[uniform] = uniformLoc;
	}
}

bool ShaderResource::AddStageFromFile(GLuint shaderProgram, const std::string& filePath, GLenum shaderType)
{
	std::ifstream f;
	f.open(utils::DecodeUtf8(filePath), std::ios::in | std::ios::binary);

	if (!f.is_open())
	{
		std::cout << "[LOAD] Failed to open "
			<< (shaderType == GL_VERTEX_SHADER ? "vertex" : "fragment")
			<< " shader file: " << filePath << std::endl;
		return false;
	}

	std::stringstream buffer;
	buffer << f.rdbuf();

	auto shader = glCreateShader(shaderType);
	if (0 == shader)
	{
		std::cout << "[LOAD] glCreateShader failed" << std::endl;
		return false;
	}

	auto shaderStr = buffer.str();
	const char* code = shaderStr.c_str();
	glShaderSource(shader, 1, (const GLchar**)&code, NULL);
	glCompileShader(shader);

	GLint status;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &status);

	if (GL_FALSE == status)
	{
		std::string msg("Compile failure in ");
		msg += shaderType == GL_VERTEX_SHADER ? "vertex" : "fragment";
		msg += " shader '" + filePath + "':\n";

		GLint infoLogLength;
		glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &infoLogLength);
		auto strInfoLog = new char[infoLogLength + 1];
		glGetShaderInfoLog(shader, infoLogLength, NULL, strInfoLog);
		msg += strInfoLog;
		delete[] strInfoLog;

		std::cout << "[LOAD] " << msg << std::endl;

		glDeleteShader(shader);
		return false;
	}

	utils::GlUtils::CheckError("ShaderResource::AddStageFromFile");

	glAttachShader(shaderProgram, shader);
	glDeleteShader(shader);

	return true;
}
