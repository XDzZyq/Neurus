#include "shader/ShaderLibrary.hpp"

#include "asset/data/ShaderData.hpp"
#include "shader/ShaderCompiler.hpp"
#include "shader/RenderShader.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/ShaderGenerator.hpp"
#include "shader/ShaderParser.hpp"
#include "shader/ShaderAstBackend.hpp"
#include "shader/ShaderGraphTranslator.hpp"
#include "asset/data/shader/ShaderInterface.hpp"

#include "core/Log.hpp"

#include <glslang/SPIRV/spirv.hpp11>
#include <shaderc/shaderc.hpp>
#include <stdexcept>

namespace neurus {

// =========================================================================
// Reuse one compiler per calling thread; compilation diagnostics are mutable.
// =========================================================================

static ShaderCompiler& GetCompiler()
{
	static thread_local ShaderCompiler s_compiler;
	return s_compiler;
}

namespace {

void stripBuiltInSourceDebug(std::vector<uint32_t>& words)
{
	if (words.size() < 5 || words[0] != spv::MagicNumber)
		throw std::runtime_error("Cannot strip malformed built-in SPIR-V");
	std::vector<uint32_t> runtime(words.begin(), words.begin() + 5);
	for (size_t offset = 5; offset < words.size();)
	{
		const uint32_t count = words[offset] >> spv::WordCountShift;
		if (!count || count > words.size() - offset)
			throw std::runtime_error("Cannot strip malformed built-in SPIR-V");
		const auto op = static_cast<spv::Op>(words[offset] & spv::OpCodeMask);
		switch (op)
		{
			case spv::Op::OpSourceContinued:
			case spv::Op::OpSource:
			case spv::Op::OpSourceExtension:
			case spv::Op::OpLine:
			case spv::Op::OpNoLine:
			case spv::Op::OpModuleProcessed:
				break;
			default:
				runtime.insert(runtime.end(), words.begin() + offset, words.begin() + offset + count);
				break;
		}
		offset += count;
	}
	words = std::move(runtime);
}

ShaderUnit loadBuiltInStage(const std::string& path, ShaderType stage, const std::string& name)
{
	ShaderUnit unit;
	unit.path = path;
	std::string error;
	const auto source = ShaderData::ReadSource(path, &error);
	if (!source) throw std::runtime_error(error);
	unit.code = *source;
	// Keep source names for CPU graph sockets while preserving the build's optimization policy.
	auto& compiler = GetCompiler();
	const auto kind = stage == ShaderType::VERTEX ? shaderc_glsl_vertex_shader :
	                  stage == ShaderType::FRAGMENT ? shaderc_glsl_fragment_shader : shaderc_glsl_compute_shader;
	unit.spv = compiler.CompileGlslToSpv(unit.code, kind, "main", name, true);
	if (unit.spv.empty()) throw std::runtime_error(name + ": " + compiler.GetErrorMessage());
	unit.parsed = ReflectBuiltInShaderInterface(unit.spv, stage);
	stripBuiltInSourceDebug(unit.spv);
	return unit;
}

} // namespace

// =========================================================================
// Build-in constants (ported from OpenGL ShaderBuildIn.cpp)
// =========================================================================

static const std::unordered_map<std::string, S_Const>& GetBuildInConstantsInstance()
{
	static const std::unordered_map<std::string, S_Const> s_constants = {
		// Mathematical constants
		{
			"B_PI",
			{
				ParaType::FLOAT,           // returnType
				"B_PI",                    // name
				"3.141592653589",          // body (GLSL expression)
				{}                          // args (empty = constant, not a function)
			}
		},
		{
			"B_PIX_UV_RATIO",
			{
				ParaType::FLOAT,
				"B_PIX_UV_RATIO",
				"1.0 / textureSize(select_texture, 0)",
				{}
			}
		},

		// Colour-space / tone-mapping placeholders (empty bodies)
		{
			"B_Gamma",
			{
				ParaType::VEC3,
				"B_Gamma",
				"",
				{}
			}
		},
		{
			"B_FilmicF",
			{
				ParaType::VEC3,
				"B_FilmicF",
				"",
				{}
			}
		},
		{
			"B_FilmicV4",
			{
				ParaType::VEC3,
				"B_FilmicV4",
				"",
				{}
			}
		},
	};
	return s_constants;
}

// =========================================================================
// Public API - path resolution
// =========================================================================

std::string ShaderLibrary::ResolveShaderPath(const std::string& path)
{
	return ShaderData::ResolveSourcePath(path);
}

// =========================================================================
// Public API - shader loading
// =========================================================================

std::unique_ptr<RenderShader> ShaderLibrary::LoadRenderShader(
	const std::string& name,
	const std::string& vertPath,
	const std::string& fragPath)
{
	auto resolvedVert = ResolveShaderPath(vertPath);
	auto resolvedFrag = ResolveShaderPath(fragPath);

	auto shader = std::make_unique<RenderShader>(name, resolvedVert, resolvedFrag);
	if (!shader->ParseAndGenerate())
	{
		NEURUS_ERR("[ShaderLibrary] Failed to parse render shader '" << name << "'");
		return nullptr;
	}
	NEURUS_LOG("[ShaderLibrary] Parsed render shader '" << name << "'");
	return shader;
}

std::unique_ptr<ComputeShader> ShaderLibrary::LoadComputeShader(
	const std::string& name,
	const std::string& compPath)
{
	auto resolvedComp = ResolveShaderPath(compPath);

	auto shader = std::make_unique<ComputeShader>(name, resolvedComp);
	if (!shader->ParseAndGenerate())
	{
		NEURUS_ERR("[ShaderLibrary] Failed to parse compute shader '" << name << "'");
		return nullptr;
	}
	NEURUS_LOG("[ShaderLibrary] Parsed compute shader '" << name << "'");
	return shader;
}

std::unique_ptr<RenderShader> ShaderLibrary::LoadBuiltInRenderShader(
	const std::string& name, const std::string& vertPath, const std::string& fragPath)
{
	auto vert = loadBuiltInStage(vertPath, ShaderType::VERTEX, name + "_vert");
	auto frag = loadBuiltInStage(fragPath, ShaderType::FRAGMENT, name + "_frag");
	std::string error;
	if (!ValidateRenderShaderInterface(vert.spv, frag.spv, error))
		throw std::runtime_error(name + ": " + error);
	return std::make_unique<RenderShader>(name, std::move(vert), std::move(frag));
}

std::unique_ptr<ComputeShader> ShaderLibrary::LoadBuiltInComputeShader(
	const std::string& name, const std::string& compPath)
{
	auto shader = std::make_unique<ComputeShader>(name, compPath);
	shader->GetStage(ShaderType::COMPUTE) = loadBuiltInStage(compPath, ShaderType::COMPUTE, name);
	return shader;
}

std::optional<ShaderUnit> ShaderLibrary::LoadStageUnit(const std::string& path, ShaderType type,
                                                       std::string* outError)
{
	const auto inferred = ShaderTypeFromPath(path);
	if (!inferred || *inferred != type)
	{
		if (outError != nullptr)
		{
			*outError = "shader path is not a " + ShaderData::TypeToString(type) + " file: " + path;
		}
		return std::nullopt;
	}

	ShaderUnit unit;
	unit.path = path;
	unit.parsed = ShaderParser::ParseShaderFile(path, type);
	if (unit.parsed.IsEmpty())
	{
		if (outError != nullptr) *outError = "failed to parse shader: " + path;
		return std::nullopt;
	}
	unit.code = ShaderGenerator::Generate(unit.parsed);
	RefreshGraph(unit, type);
	return unit;
}

void ShaderLibrary::CreateGraph(ShaderUnit& unit, ShaderType stage)
{
	if (unit.graph)
		return;
	unit.parsed = ShaderParser::ParseShaderCode(unit.code, stage);
	RefreshGraph(unit, stage);
}

void ShaderLibrary::RefreshGraph(ShaderUnit& unit, ShaderType stage)
{
	if (unit.graphAuthored)
		return;
	unit.graphError.clear();
	if (unit.parsed.ast.tree.empty() || !unit.parsed.ast.error.empty())
		return;
	if (unit.graph && unit.graph->sourceTree == unit.parsed.ast.tree)
		return;
	auto result = ShaderGraphTranslator::ToGraph(unit.parsed.ast, stage);
	if (result.graph && unit.graph)
	{
		for (auto& node : result.graph->nodes)
		{
			const auto* old = unit.graph->Find(node->data.id);
			if (!old || old->data.function != node->data.function || old->data.kind != node->data.kind
				|| old->data.sourcePath != node->data.sourcePath || old->data.operation != node->data.operation
				|| old->data.type != node->data.type || old->data.value != node->data.value
				|| old->data.properties != node->data.properties) continue;
			node->data.x = old->data.x; node->data.y = old->data.y; node->data.positioned = old->data.positioned;
		}
	}
	if (!result.graph && !result.diagnostics.empty())
		unit.graphError = result.diagnostics.front();
	if (result.graph)
		unit.graph = std::move(result.graph);
}

std::vector<uint32_t> ShaderLibrary::Compile(
	const ShaderUnit& stage,
	ShaderType type,
	const std::string& debugName,
	std::string* outError)
{
	auto& compiler = GetCompiler();
	shaderc_shader_kind kind;
	switch (type)
	{
		case ShaderType::VERTEX:   kind = shaderc_glsl_vertex_shader; break;
		case ShaderType::FRAGMENT: kind = shaderc_glsl_fragment_shader; break;
		case ShaderType::COMPUTE:  kind = shaderc_glsl_compute_shader; break;
		case ShaderType::GEOMETRY: kind = shaderc_glsl_geometry_shader; break;
		default:                   kind = shaderc_glsl_vertex_shader;
	}

	auto spv = compiler.CompileGlslToSpv(stage.code, kind, "main", debugName);
	if (spv.empty() && outError != nullptr)
	{
		*outError = compiler.GetErrorMessage();
	}
	return spv;
}

std::string ShaderLibrary::GenerateEditedStructure(const ShaderUnit& unit)
{
	auto edited = unit.parsed;
	if (!edited.ast.tree.empty() || unit.code.empty())
		return ShaderGenerator::Generate(edited);

	auto before = ShaderParser::ParseShaderStructure(unit.code);
	const auto previousFields = ShaderGenerator::Generate(before);
	edited.ast = {};
	const auto editedFields = ShaderGenerator::Generate(edited);
	return ShaderAstBackend::MergeSource(unit.code, previousFields, editedFields);
}

void ShaderLibrary::CompileEditedUnit(ShaderUnit& candidate, ShaderType stage, const std::string& name, bool fromStruct)
{
	auto compiled = candidate;
	if (compiled.graphAuthored)
	{
		if (!compiled.graph)
			throw std::invalid_argument("Shader graph draft is missing");
		auto result = ShaderGraphTranslator::ToAST(*compiled.graph);
		if (!result.Ok())
			throw std::invalid_argument(result.diagnostics.empty() ? result.ast.error : result.diagnostics.front());
		compiled.code = ShaderAstBackend::Generate(result.ast);
	}
	else if (fromStruct)
		compiled.code = GenerateEditedStructure(compiled);

	// Publication needs bytecode and current CPU interface metadata from the same source.
	// Keep the caller's working artifact and draft untouched if either frontend rejects it.
	std::string error;
	compiled.spv = Compile(compiled, stage, name, &error);
	if (compiled.spv.empty())
		throw std::invalid_argument(name + " " + ShaderData::TypeToString(stage) + ": " + error);
	auto parsed = compiled.graph ? ShaderParser::ParseShaderCode(compiled.code, stage)
		: ShaderParser::ParseShaderStructure(compiled.code);
	if (!parsed.ast.error.empty())
		throw std::invalid_argument(name + " " + ShaderData::TypeToString(stage)
		    + ": cannot rebuild shader interface: " + parsed.ast.error);
	compiled.parsed = std::move(parsed);
	compiled.compileError.clear();
	compiled.graphError.clear();
	compiled.compileDirty = false;
	if (compiled.graph && !compiled.graphAuthored)
		RefreshGraph(compiled, stage);
	candidate = std::move(compiled);
}

std::unordered_map<ShaderType, std::vector<uint32_t>> ShaderLibrary::CompileAll(
	const ShaderData& shader)
{
	std::unordered_map<ShaderType, std::vector<uint32_t>> results;

	if (shader.GetType() == ShaderType::VERTEX)
	{
		results[ShaderType::VERTEX] = Compile(
			shader.GetStage(ShaderType::VERTEX), ShaderType::VERTEX, shader.GetName() + "_vert");
		results[ShaderType::FRAGMENT] = Compile(
			shader.GetStage(ShaderType::FRAGMENT), ShaderType::FRAGMENT, shader.GetName() + "_frag");
	}
	else if (shader.GetType() == ShaderType::COMPUTE)
	{
		results[ShaderType::COMPUTE] = Compile(
			shader.GetStage(ShaderType::COMPUTE), ShaderType::COMPUTE, shader.GetName());
	}

	return results;
}

const S_Const* ShaderLibrary::GetBuildInConstant(const std::string& name)
{
	const auto& constants = GetBuildInConstantsInstance();
	auto it = constants.find(name);
	return (it != constants.end()) ? &it->second : nullptr;
}

} // namespace neurus
