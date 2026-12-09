#include "shader/ShaderParser.hpp"
#include "shader/ShaderAstBackend.hpp"
#include "shader/ShaderGenerator.hpp"
#include "asset/data/ShaderData.hpp"

#include <nlohmann/json.hpp>

namespace neurus {
namespace {
using Json = nlohmann::json;

std::vector<S_IO> Fields(const Json& fields)
{
	std::vector<S_IO> result;
	for (const auto& field : fields)
	{
		auto type = field.at("type").get<std::string>();
		result.push_back({0, field.at("name"), ShaderStruct::ParseType(type), type});
	}
	return result;
}

std::pair<uint32_t, uint32_t> Layout(const std::string& type)
{
	if (type == "float" || type == "int" || type == "uint" || type == "bool") return {4, 4};
	if (type == "double") return {8, 8};
	if (type == "vec2" || type == "ivec2" || type == "uvec2" || type == "bvec2") return {8, 8};
	if (type == "vec3" || type == "ivec3" || type == "uvec3" || type == "bvec3") return {12, 16};
	if (type == "vec4" || type == "ivec4" || type == "uvec4" || type == "bvec4") return {16, 16};
	if (type == "mat2") return {16, 8};
	if (type == "mat3") return {48, 16};
	if (type == "mat4") return {64, 16};
	return {0, 1};
}

float ScalarValue(const std::string& text)
{
	if (text == "true") return 1.0f;
	if (text == "false") return 0.0f;
	try { return std::stof(text); } catch (const std::exception&) { return 0.0f; }
}
} // namespace

ShaderStruct ShaderParser::ParseShaderFile(const std::string& filepath, ShaderType type)
{
	std::string error;
	const auto source = ShaderData::ReadSource(filepath, &error);
	if (!source)
	{
		ShaderStruct result;
		result.ast.error = std::move(error);
		return result;
	}
	return ParseShaderCode(*source, type);
}

namespace {
ShaderStruct ProjectStructure(const std::string& source, bool includeAST)
{
	ShaderStruct result;
	try
	{
		ShaderAST document;
		if (includeAST)
		{
			document = ShaderAstBackend::Parse(source);
			if (!document.error.empty())
			{
				result.ast = std::move(document);
				return result;
			}
		}
		const auto metadata = Json::parse(includeAST
			? ShaderAstBackend::Reflect(document) : ShaderAstBackend::ReflectSource(source));
		result.version = metadata.value("version", 0);
		result.extensions = metadata.at("extensions").get<std::vector<std::string>>();
		const auto& local = metadata.at("local_size");
		if (local.contains("local_size_x"))
			result.SetLocalSize(local.value("local_size_x", 1u), local.value("local_size_y", 1u), local.value("local_size_z", 1u));
		for (const auto& s : metadata.at("structs"))
		{
			const auto name = s.at("name").get<std::string>();
			ShaderStruct::ADD_TYPE(name);
			result.struct_def_list.push_back({0, name, Fields(s.at("fields")), {}});
		}
		for (const auto& block : metadata.at("blocks"))
		{
			const auto& q = block.at("qualifiers");
			if (q.value("push_constant", false))
			{
				result.push_constants_var = block.at("variable");
				uint32_t offset = 0;
				for (const auto& field : block.at("fields"))
				{
					const auto type = field.at("type").get<std::string>();
					const auto [size, alignment] = Layout(type);
					offset = field.at("qualifiers").value("offset", ((offset + alignment - 1) / alignment) * alignment);
					result.SetPushConstant(field.at("name"), offset, size, type);
					offset += size;
				}
			}
			else
			{
				S_StructDef value{q.value("binding", 0), block.at("name"), Fields(block.at("fields")), block.at("variable")};
				if (q.value("Buffer", false)) result.SB_list.push_back(std::move(value));
				else if (q.value("Uniform", false)) result.ubuffer_list.push_back(std::move(value));
			}
		}
		for (const auto& variable : metadata.at("variables"))
		{
			const auto& q = variable.at("qualifiers");
			const auto name = variable.at("name").get<std::string>();
			const auto typeName = variable.at("type").get<std::string>();
			const auto type = ShaderStruct::ParseType(typeName);
			const int count = variable.value("count", 1);
			const auto initial = variable.value("value", std::string{});
			const auto interpName = q.value("interpolation", std::string{});
			const auto interp = interpName == "Flat" ? Interp::Flat : interpName == "NoPerspective" ? Interp::Noperspective : Interp::Smooth;
			if (q.contains("location") && (q.value("In", false) || q.value("Out", false)))
			{
				auto& list = q.value("In", false) ? result.AB_list : result.pass_list;
				list.push_back({q.at("location"), name, type, typeName, interp});
			}
			else if (q.contains("constant_id"))
				result.spec_constants.push_back({q.at("constant_id"), name, type, ScalarValue(initial)});
			else if (q.value("Uniform", false))
			{
				std::string qualifiers, format;
				if (q.value("ReadOnly", false)) qualifiers = "readonly";
				if (q.value("WriteOnly", false)) qualifiers += qualifiers.empty() ? "writeonly" : " writeonly";
				for (const auto& [key, value] : q.items())
					if (value.is_boolean() && value.get<bool>() && (key.starts_with("rgba") || key.starts_with("rg") || key == "r8" || key.starts_with("r16") || key.starts_with("r32"))) format = key;
				result.SetUni(type, count, name, q.value("binding", -1), qualifiers, typeName, format);
			}
			else if (q.value("In", false)) result.SetInp(type, count, name);
			else if (q.value("Out", false)) result.SetOut(type, count, name);
			else if (q.value("Const", false)) {
				result.SetConst(type, name + ShaderStruct::ParseCount(count), initial);
				result.const_list.back().returnTypeName = typeName;
			}
			else result.SetVar(typeName, name, count);
		}
		for (const auto& function : metadata.at("functions"))
		{
			if (function.at("name") == "main") { result.Main = function.at("body"); continue; }
			Args args;
			for (const auto& arg : function.at("args"))
			{
				const auto type = arg.at("type").get<std::string>();
				args.emplace_back(ShaderStruct::ParseType(type), arg.at("name").get<std::string>(), type);
			}
			result.DefFunc(ShaderStruct::ParseType(function.at("type").get<std::string>()), function.at("name"), function.at("body"), args);
			result.func_list.back().returnTypeName = function.at("type");
		}
		if (includeAST)
		{
			document.legacySource = ShaderGenerator::Generate(result);
			result.ast = std::move(document);
		}
		result.is_struct_changed = false;
	}
	catch (const std::exception& error)
	{
		result.Reset(); result.ast.error = error.what();
	}
	return result;
}
} // namespace

ShaderStruct ShaderParser::ParseShaderCode(const std::string& source, ShaderType /*type*/)
{
	return ProjectStructure(source, true);
}

ShaderStruct ShaderParser::ParseShaderStructure(const std::string& source)
{
	return ProjectStructure(source, false);
}
} // namespace neurus
