/**
 * @file ShaderRegistration.cpp
 * @brief Cereal polymorphic registration for pooled shaders.
 *
 * Registers the concrete RenderShader and ComputeShader leaves of the
 * asset-layer ShaderData base, so the ResourceManager pool can serialize
 * pooled shaders by type name. ShaderData is abstract and is deliberately
 * not registered.
 */

#include <algorithm>
#include <cstdint>
#include <cereal/archives/json.hpp>
#include <nlohmann/json.hpp>
#include "asset/ResourceType.hpp"

#include "core/UID.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/NeuralShader.hpp"
#include "shader/RenderShader.hpp"

namespace
{
bool ValidNeuralManifestPayload(const nlohmann::ordered_json& value)
{
	if (!value.is_object())
		return false;
	if (!value.contains("nullopt") || !value["nullopt"].is_boolean())
		return false;
	if (value["nullopt"].get<bool>())
		return !value.contains("data");
	if (!value.contains("data") || !value.at("data").is_object())
		return false;
	const auto& data = value.at("data");
	if (!data.contains("inputs") || !data.at("inputs").is_array()
	    || !data.contains("outputs") || !data.at("outputs").is_array()
	    || data.at("outputs").empty())
		return false;
	const auto inRange = [](const nlohmann::ordered_json& number, int min, int max, int& out) {
		if (!number.is_number_integer())
			return false;
		if (number.is_number_unsigned())
		{
			const auto raw = number.get<std::uint64_t>();
			if (raw > static_cast<std::uint64_t>(max))
				return false;
			out = static_cast<int>(raw);
			return out >= min;
		}
		const auto raw = number.get<std::int64_t>();
		if (raw < min || raw > max)
			return false;
		out = static_cast<int>(raw);
		return true;
	};
	const auto validPort = [&inRange](const nlohmann::ordered_json& port) {
		if (!port.is_object())
			return false;
		int kind = 0;
		int format = 0;
		int usage = 0;
		if (!port.contains("kind") || !inRange(port.at("kind"), 0,
		        static_cast<int>(neurus::NeuralPortKind::Buffer), kind)
		    || !port.contains("format") || !inRange(port.at("format"), 0,
		        static_cast<int>(neurus::GraphFormat::R32Sfloat), format)
		    || !port.contains("usage") || !inRange(port.at("usage"), 0,
		        static_cast<int>(neurus::GraphUsage::DepthSampled), usage))
			return false;
		(void)kind;
		(void)format;
		(void)usage;
		for (const auto* key : {"name", "type", "modelDType", "storageDType"})
		{
			if (!port.contains(key) || !port.at(key).is_string())
				return false;
		}
		if (!port.contains("shape") || !port.at("shape").is_array())
			return false;
		for (const auto& dimension : port.at("shape"))
		{
			if (!dimension.is_object() || !dimension.contains("index")
			    || !dimension.contains("data"))
				return false;
			int index = 0;
			if (!inRange(dimension.at("index"), 0, 1, index))
				return false;
			if (index == 0 && !dimension.at("data").is_number_integer())
				return false;
			if (index == 1 && !dimension.at("data").is_string())
				return false;
		}
		return true;
	};
	for (const auto& port : data.at("inputs"))
		if (!validPort(port))
			return false;
	for (const auto& port : data.at("outputs"))
		if (!validPort(port))
			return false;
	return true;
}

bool ValidShaderPayloadTypes(const nlohmann::ordered_json& value)
{
	if (value.is_array())
	{
		return std::all_of(value.begin(), value.end(), ValidShaderPayloadTypes);
	}
	if (!value.is_object())
		return true;
	for (const auto& [name, child] : value.items())
	{
		if ((name == "m_name" || name == "m_code" || name == "m_compiledCode" || name == "m_vertPath" || name == "m_fragPath"
			|| name == "m_compPath" || name == "path" || name == "code"
			|| name == "shaderGraph" || name == "graphError") && !child.is_string())
			return false;
		if (name == "graphAuthored" && !child.is_boolean()) return false;
		if (name == "neuralManifest" && !ValidNeuralManifestPayload(child)) return false;
		if (name == "parsed" && !child.is_object())
			return false;
		if (name == "stages")
		{
			if (!child.is_array()) return false;
			for (const auto& stage : child)
				if (!stage.is_object() || !stage.contains("key") || !stage["key"].is_number_integer()
					|| !stage.contains("value") || !stage["value"].is_object()) return false;
		}
		if (name == "m_defaults")
		{
			if (!child.is_array()) return false;
			for (const auto& entry : child)
				if (!entry.is_object() || !entry.contains("name") || !entry["name"].is_string()
					|| !entry.contains("type") || !entry["type"].is_string()
					|| !entry.contains("value") || !entry["value"].is_string()) return false;
		}
		if (!ValidShaderPayloadTypes(child))
			return false;
	}
	return true;
}

bool UsableShader(const neurus::UID& resource)
{
	const auto& shader = static_cast<const neurus::ShaderData&>(resource);
	return shader.IsValid() || shader.HasGraphDraft();
}

bool UsableComputeShader(const neurus::UID& resource)
{
	const auto& shader = static_cast<const neurus::ComputeShader&>(resource);
	const auto* stage = shader.FindStage(neurus::ShaderType::COMPUTE);
	// Inline shaders are authored documents. Retain an unfinished edit so its
	// graph owner can show diagnostics and the user can repair it after reload.
	return UsableShader(resource) || (stage && stage->path.empty()
	    && (!stage->code.empty() || !stage->parsed.IsEmpty()));
}

bool ValidShaderRecord(const nlohmann::ordered_json& data)
{
	return data.contains("stages") && ValidShaderPayloadTypes(data);
}

bool ValidNeuralRecord(const nlohmann::ordered_json& data)
{
	return ValidShaderRecord(data);
}

bool UsableNeuralShader(const neurus::UID& resource)
{
	const auto& shader = static_cast<const neurus::NeuralShader&>(resource);
	const auto* unit = shader.FindStage(neurus::ShaderType::NEURAL);
	return unit && (!unit->code.empty() || !unit->m_compiledCode.empty());
}

using AssetFields = neurus::ResourceTypeRegistration::AssetFields;
using AssetSources = neurus::ResourceTypeRegistration::AssetSources;
using Json = nlohmann::ordered_json;

AssetFields StoredShaderAssets(const Json& data)
{
	AssetFields fields;
	for (const auto* name : {"m_compPath", "m_vertPath", "m_fragPath"})
		if (const auto it = data.find(name); it != data.end() && it->is_string() && !it->get<std::string>().empty())
			fields.emplace(name, it->get<std::string>());
	for (const auto& stage : data.at("stages"))
	{
		const auto& path = stage.at("value").at("path");
		if (path.is_string() && !path.get<std::string>().empty())
			fields.emplace("stage:" + std::to_string(stage.at("key").get<int>()), path.get<std::string>());
	}
	return fields;
}

void AddStageSources(AssetSources& sources, const neurus::ShaderData& shader)
{
	for (const auto stage : {neurus::ShaderType::VERTEX, neurus::ShaderType::FRAGMENT,
		neurus::ShaderType::COMPUTE, neurus::ShaderType::GEOMETRY, neurus::ShaderType::NEURAL})
		if (const auto* unit = shader.FindStage(stage); unit && !unit->path.empty())
			sources.emplace("stage:" + std::to_string(static_cast<int>(stage)), unit->path);
}

AssetSources ComputeSourceAssets(const neurus::UID& resource)
{
	const auto& shader = static_cast<const neurus::ComputeShader&>(resource);
	AssetSources sources{{"m_compPath", shader.SourcePath()}};
	AddStageSources(sources, shader);
	return sources;
}

AssetSources RenderSourceAssets(const neurus::UID& resource)
{
	const auto& shader = static_cast<const neurus::RenderShader&>(resource);
	AssetSources sources{{"m_vertPath", shader.VertexSourcePath()}, {"m_fragPath", shader.FragmentSourcePath()}};
	AddStageSources(sources, shader);
	return sources;
}
} // namespace

// --- Derived shader registration (concrete leaves only) ---
NEURUS_REGISTER_RESOURCE_TYPE(RenderShader, 1, ValidShaderRecord, UsableShader,
	"m_name", {}, StoredShaderAssets, RenderSourceAssets)
NEURUS_REGISTER_RESOURCE_TYPE(ComputeShader, 1, ValidShaderRecord, UsableComputeShader,
	"m_name", {}, StoredShaderAssets, ComputeSourceAssets)
NEURUS_REGISTER_RESOURCE_TYPE(NeuralShader, 1, ValidNeuralRecord, UsableNeuralShader, "m_name")

// --- Polymorphic relations (UID base -> shader leaves) ---
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::RenderShader)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::ComputeShader)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::NeuralShader)

CEREAL_REGISTER_DYNAMIC_INIT(neurus_shader_types)
