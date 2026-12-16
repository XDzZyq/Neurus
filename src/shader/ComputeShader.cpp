/**
 * @file ComputeShader.cpp
 * @brief Implementation of the CPU-only parse->generate pipeline for compute shaders.
 */

#include "shader/ComputeShader.hpp"

#include "shader/ShaderLibrary.hpp"
#include "shader/ShaderParser.hpp"

#include "core/Log.hpp"

#include <algorithm>

namespace neurus {

// =========================================================================
// Construction
// =========================================================================

ComputeShader::ComputeShader(std::string name, std::string compPath)
	: ShaderData(std::move(name))
	, sh_compPath(std::move(compPath))
{
	sh_stages[ShaderType::COMPUTE] = ShaderUnit{sh_compPath, {}, {}};
	NEURUS_LOG("[ComputeShader] Created '" << sh_name << "'");
}

// =========================================================================
// Shader interface
// =========================================================================

bool ComputeShader::ParseAndGenerate()
{
	sh_errorMessage.clear();

	auto& unit = sh_stages[ShaderType::COMPUTE];
	const auto source = ReadSource(unit.path, &sh_errorMessage);
	if (!source)
		return false;

	const auto stage = ShaderType::COMPUTE;
	auto parsed = unit.graph ? ShaderParser::ParseShaderCode(*source, stage)
		: ShaderParser::ParseShaderStructure(*source);
	if (!parsed.ast.error.empty() || parsed.IsEmpty())
	{
		sh_errorMessage = "Failed to parse compute shader: " + unit.path.Path();
		NEURUS_ERR("[ComputeShader] " << sh_errorMessage);
		return false;
	}
	unit.code = *source;
	unit.parsed = std::move(parsed);
	unit.graphAuthored = false;
	if (unit.graph)
		ShaderLibrary::RefreshGraph(unit, stage);

	NEURUS_LOG("[ComputeShader] '" << sh_name << "' parsed and generated");
	return true;
}

void ComputeShader::ReloadContent()
{
	auto& unit = sh_stages[ShaderType::COMPUTE];
	if (unit.path.empty()) unit.path = sh_compPath;
	if (unit.path.empty()) return;
	ParseAndGenerate();
}

bool ComputeShader::CompileToSpv()
{
	auto& unit = sh_stages[ShaderType::COMPUTE];
	if (!unit.spv.empty() && unit.parsed.ast.tree.empty()) return true;
	if (unit.graphAuthored && unit.spv.empty())
	{
		try
		{
			auto compiled = unit;
			ShaderLibrary::CompileEditedUnit(compiled, ShaderType::COMPUTE, sh_name, false);
			unit = std::move(compiled);
			unit.BumpVersion();
			BumpVersion();
			return true;
		}
		catch (const std::exception& failure)
		{
			unit.compileError = failure.what();
			unit.graphError = failure.what();
			return false;
		}
	}
	// Validate source syntax before compiling; retain an AST only for an existing graph.
	if (unit.parsed.ast.tree.empty() && !unit.code.empty())
		unit.parsed.ast = unit.graph ? ShaderParser::ParseShaderCode(unit.code, ShaderType::COMPUTE).ast
			: ShaderParser::ParseShaderStructure(unit.code).ast;
	if (!unit.spv.empty()) return true;
	if (unit.code.empty())
	{
		unit.compileError = "Compute shader source is empty";
		return false;
	}

	if (!unit.parsed.ast.error.empty())
	{
		unit.compileError = "Cannot rebuild shader interface: " + unit.parsed.ast.error;
		return false;
	}
	unit.compileError.clear();
	unit.spv = ShaderLibrary::Compile(unit, ShaderType::COMPUTE, sh_name, &unit.compileError);
	if (unit.spv.empty())
	{
		NEURUS_ERR("[ComputeShader] CompileToSpv failed for '" << sh_name << "'");
		return false;
	}
	// Keep saved editable IR intact while reconstructing metadata for the compiled source.
	unit.BumpVersion();
	BumpVersion();
	return true;
}

// =========================================================================
// Compute-specific API
// =========================================================================

void ComputeShader::GetWorkgroupSize(uint32_t& x, uint32_t& y, uint32_t& z) const
{
	const auto& s = sh_stages.at(ShaderType::COMPUTE).parsed;
	x = s.local_size_x;
	y = s.local_size_y;
	z = s.local_size_z;
}

bool ComputeShader::Recompile()
{
	return ParseAndGenerate();
}

// =========================================================================
// Default uniform configurations (ported from OpenGL ComputeShader)
// =========================================================================

void ComputeShader::SetDefault(const std::string& name, int value)
{
	sh_defaults.erase(
		std::remove_if(sh_defaults.begin(), sh_defaults.end(),
			[&](const Default& d) { return d.name == name; }),
		sh_defaults.end());
	sh_defaults.push_back({name, "int", std::to_string(value)});
}

void ComputeShader::SetDefault(const std::string& name, float value)
{
	sh_defaults.erase(
		std::remove_if(sh_defaults.begin(), sh_defaults.end(),
			[&](const Default& d) { return d.name == name; }),
		sh_defaults.end());
	sh_defaults.push_back({name, "float", std::to_string(value)});
}

void ComputeShader::SetDefault(const std::string& name, bool value)
{
	sh_defaults.erase(
		std::remove_if(sh_defaults.begin(), sh_defaults.end(),
			[&](const Default& d) { return d.name == name; }),
		sh_defaults.end());
	sh_defaults.push_back({name, "bool", value ? "true" : "false"});
}

} // namespace neurus
