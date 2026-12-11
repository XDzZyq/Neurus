/**
 * @file RenderShader.cpp
 * @brief Implementation of CPU-only RenderShader with parse->generate flow.
 *
 * Implements the parse->generate pipeline via ShaderParser and ShaderGenerator.
 * ShaderLibrary compiles generated GLSL to SPIR-V on the CPU. Vulkan shader
 * modules and GPU pipelines remain renderer-owned.
 */

#include "shader/RenderShader.hpp"

#include "shader/ShaderLibrary.hpp"
#include "asset/data/shader/ShaderInterface.hpp"
#include "shader/ShaderParser.hpp"
#include "shader/ShaderGenerator.hpp"
#include "core/Log.hpp"

namespace neurus {

// =========================================================================
// Constructor
// =========================================================================

RenderShader::RenderShader(std::string name, std::string vertPath, std::string fragPath)
	: ShaderData(std::move(name))
	, sh_vertPath(std::move(vertPath))
	, sh_fragPath(std::move(fragPath))
{
	sh_stages[ShaderType::VERTEX]   = ShaderUnit{sh_vertPath, {}, {}};
	sh_stages[ShaderType::FRAGMENT] = ShaderUnit{sh_fragPath, {}, {}};
	NEURUS_LOG("[RenderShader] Created '" << sh_name << "'");
}

RenderShader::RenderShader(std::string name, ShaderUnit vert, ShaderUnit frag)
	: ShaderData(std::move(name))
	, sh_vertPath(vert.path)
	, sh_fragPath(frag.path)
{
	sh_stages[ShaderType::VERTEX]   = std::move(vert);
	sh_stages[ShaderType::FRAGMENT] = std::move(frag);
	NEURUS_LOG("[RenderShader] Created '" << sh_name << "' from resolved stages");
}

void RenderShader::ReloadContent()
{
	if (sh_vertPath.empty() && sh_fragPath.empty()
	    && sh_stages[ShaderType::VERTEX].path.empty()
	    && sh_stages[ShaderType::FRAGMENT].path.empty())
		return;   // identity shell (empty paths)

	if (sh_stages[ShaderType::VERTEX].path.empty()) sh_stages[ShaderType::VERTEX].path = sh_vertPath;
	if (sh_stages[ShaderType::FRAGMENT].path.empty()) sh_stages[ShaderType::FRAGMENT].path = sh_fragPath;
	ParseAndGenerate();
}

bool RenderShader::CompileToSpv(std::string* outError)
{
	sh_errorMessage.clear();
	if (outError != nullptr) outError->clear();
	std::vector<std::pair<ShaderType, ShaderUnit>> graphStages;
	for (auto type : {ShaderType::VERTEX, ShaderType::FRAGMENT})
	{
		if (!HasStage(type)) continue;
		auto& unit = GetStage(type);
		if (!unit.graphAuthored || !unit.spv.empty()) continue;
		try
		{
			auto compiled = unit;
			ShaderLibrary::CompileEditedUnit(compiled, type, sh_name, false);
			compiled.BumpVersion();
			graphStages.emplace_back(type, std::move(compiled));
		}
		catch (const std::exception& failure)
		{
			unit.compileError = failure.what();
			unit.graphError = failure.what();
			sh_errorMessage = failure.what();
			if (outError) *outError = sh_errorMessage;
			return false;
		}
	}
	// Validate every uncompiled stage before changing either runtime artifact.
	for (auto type : {ShaderType::VERTEX, ShaderType::FRAGMENT})
	{
		if (!HasStage(type)) continue;
		auto& unit = GetStage(type);
		if (!unit.spv.empty()) continue; // Keep runtime-only defaults free of authoring data.
		if (unit.graphAuthored && unit.spv.empty()) continue; // validated in the unpublished candidate above
		// Validate source syntax before compiling; retain an AST only for an existing graph.
		if (unit.parsed.ast.tree.empty() && !unit.code.empty())
			unit.parsed.ast = unit.graph ? ShaderParser::ParseShaderCode(unit.code, type).ast
				: ShaderParser::ParseShaderStructure(unit.code).ast;
		if (!unit.parsed.ast.error.empty())
		{
			unit.compileError = "Cannot rebuild shader interface: " + unit.parsed.ast.error;
			sh_errorMessage = unit.compileError;
			if (outError != nullptr) *outError = sh_errorMessage;
			return false;
		}
	}
	for (auto& [type, unit] : graphStages) GetStage(type) = std::move(unit);
	bool allOk = true;
	for (auto type : {ShaderType::VERTEX, ShaderType::FRAGMENT})
	{
		if (!HasStage(type)) continue;
		auto& unit = GetStage(type);
		if (!unit.spv.empty()) continue; // idempotent: stage already compiled
		if (unit.code.empty()) continue; // identity shell (no content to compile)

		std::string stageError;
		unit.spv = ShaderLibrary::Compile(unit, type, sh_name, &stageError);
		if (unit.spv.empty())
		{
			NEURUS_ERR("[RenderShader] CompileToSpv failed for '" << sh_name
			           << "' stage " << TypeToString(type));
			if (outError != nullptr && outError->empty())
			{
				*outError = stageError.empty() ? "shader compile failed" : stageError;
			}
			allOk = false;
			continue;
		}
		// Saved editable IR can differ from source; pair this artifact with the code actually compiled.
		unit.BumpVersion();
	}

	if (allOk && !GetVertex().spv.empty() && !GetFragment().spv.empty())
	{
		allOk = ValidateRenderShaderInterface(GetVertex().spv, GetFragment().spv, sh_errorMessage);
		if (!allOk)
		{
			NEURUS_ERR("[RenderShader] '" << sh_name << "': " << sh_errorMessage);
			if (outError != nullptr) *outError = sh_errorMessage;
		}
	}
	if (!allOk)
	{
		// A partially compiled or incompatible pair must never appear GPU-ready.
		GetVertex().spv.clear();
		GetFragment().spv.clear();
	}
	else
		BumpVersion();
	return allOk;
}

// =========================================================================
// Shader interface - ParseAndGenerate
// =========================================================================

bool RenderShader::ParseAndGenerate()
{
	sh_errorMessage.clear();

	// -- Parse vertex --
	{
		auto& vertUnit = sh_stages[ShaderType::VERTEX];
		const auto source = ReadSource(vertUnit.path, &sh_errorMessage);
		if (!source) return false;
		vertUnit.parsed = ShaderParser::ParseShaderCode(*source, ShaderType::VERTEX);
		if (vertUnit.parsed.IsEmpty())
		{
			sh_errorMessage = "Failed to parse vertex shader: " + vertUnit.path.Path();
			NEURUS_ERR("[RenderShader] " << sh_errorMessage);
			return false;
		}
		vertUnit.code = ShaderGenerator::Generate(vertUnit.parsed);
		vertUnit.graphAuthored = false;
		ShaderLibrary::RefreshGraph(vertUnit, ShaderType::VERTEX);
	}

	// -- Parse fragment --
	{
		auto& fragUnit = sh_stages[ShaderType::FRAGMENT];
		const auto source = ReadSource(fragUnit.path, &sh_errorMessage);
		if (!source) return false;
		fragUnit.parsed = ShaderParser::ParseShaderCode(*source, ShaderType::FRAGMENT);
		if (fragUnit.parsed.IsEmpty())
		{
			sh_errorMessage = "Failed to parse fragment shader: " + fragUnit.path.Path();
			NEURUS_ERR("[RenderShader] " << sh_errorMessage);
			return false;
		}
		fragUnit.code = ShaderGenerator::Generate(fragUnit.parsed);
		fragUnit.graphAuthored = false;
		ShaderLibrary::RefreshGraph(fragUnit, ShaderType::FRAGMENT);
	}

	NEURUS_LOG("[RenderShader] '" << sh_name << "' parsed and generated");
	return true;
}

// =========================================================================
// Path accessors
// =========================================================================

const std::string& RenderShader::GetVertPath() const { return sh_vertPath.Path(); }
const std::string& RenderShader::GetFragPath() const { return sh_fragPath.Path(); }

// =========================================================================
// Recompile
// =========================================================================

bool RenderShader::Recompile(ShaderType type)
{
	if (type != ShaderType::VERTEX && type != ShaderType::FRAGMENT)
	{
		NEURUS_ERR("[RenderShader] Recompile: unsupported type");
		return false;
	}

	auto& unit = sh_stages[type];
	const auto source = ReadSource(unit.path, &sh_errorMessage);
	if (!source) return false;
	unit.parsed = ShaderParser::ParseShaderCode(*source, type);
	if (unit.parsed.IsEmpty())
	{
		sh_errorMessage = "Failed to re-parse: " + unit.path.Path();
		NEURUS_ERR("[RenderShader] " << sh_errorMessage);
		return false;
	}
	unit.code = ShaderGenerator::Generate(unit.parsed);
	unit.graphAuthored = false;
	ShaderLibrary::RefreshGraph(unit, type);
	NEURUS_LOG("[RenderShader] Recompiled '" << sh_name << "' stage " << TypeToString(type));
	return true;
}

} // namespace neurus
