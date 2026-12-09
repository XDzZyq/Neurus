/**
 * @file ShaderParser.hpp
 * @brief glsl-lang AST parser and Vulkan shader structure projection.
 *
 * Architecture:
 * - Static-only class - ParseShaderCode() / ParseShaderFile() are the entry points.
 * - Populates ShaderStruct (Task 3) which is consumed by code generation (Task 8).
 * - Handles both render (vertex + fragment) and compute shaders.
 *
 * @note No OpenGL headers, no Qt, no Editor/UI dependencies.
 */

#pragma once

#include "asset/data/shader/ShaderStruct.hpp"
#include "asset/data/shader/ShaderStage.hpp"

#include <string>

namespace neurus {

/**
 * @brief Stateless GLSL parser that populates a ShaderStruct IR from source.
 *
 * All methods are static; the class has no instance state.
 */
class ShaderParser
{
public:
	ShaderParser() = delete;
	~ShaderParser() = delete;

	/**
	 * @brief Reads a GLSL file from disk and parses it into a ShaderStruct.
	 *
	 * @param filepath Path to the GLSL source file (.vert.glsl, .frag.glsl, .comp.glsl, .geom.glsl).
	 * @param type     Expected shader stage (VERTEX / FRAGMENT / COMPUTE / GEOMETRY).
	 * @return Populated ShaderStruct; empty on error (check IsEmpty()).
	 */
	static ShaderStruct ParseShaderFile(const std::string& filepath, ShaderType type);

	/**
	 * @brief Parses a GLSL source string into a ShaderStruct IR.
	 *
	 * @param source GLSL source text.
	 * @param type   Shader stage - disambiguates layout(input) vs layout(output).
	 * @return Populated ShaderStruct; empty on error (check IsEmpty()).
	 */
	static ShaderStruct ParseShaderCode(const std::string& source, ShaderType type);

	/// Project editable fields without retaining an AST or graph.
	static ShaderStruct ParseShaderStructure(const std::string& source);

	// -- DEPRECATED compatibility overloads --

	/** @deprecated Use ParseShaderFile(path, type) which returns ShaderStruct by value. */
	inline static bool ParseShaderFile(const std::string& filepath, ShaderType type, ShaderStruct& out)
	{
		out = ParseShaderFile(filepath, type);
		return !out.IsEmpty();
	}

	/** @deprecated Use ParseShaderCode(source, type) which returns ShaderStruct by value. */
	inline static bool ParseShaderCode(const std::string& source, ShaderType type, ShaderStruct& out)
	{
		out = ParseShaderCode(source, type);
		return !out.IsEmpty();
	}

};

} // namespace neurus
