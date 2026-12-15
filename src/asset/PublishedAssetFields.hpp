#pragma once

#include "asset/ResourceType.hpp"
#include "asset/data/ShaderData.hpp"

#include <nlohmann/json.hpp>

namespace neurus::detail
{
inline ResourceTypeRegistration::AssetFields StoredAssetFields(
	const ResourceTypeRegistration& type, const nlohmann::ordered_json& data)
{
	if (type.StoredAssets) return type.StoredAssets(data);
	ResourceTypeRegistration::AssetFields fields;
	if (type.name != "neurus::ComputeShader" && type.name != "neurus::RenderShader") return fields;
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

inline ResourceTypeRegistration::AssetSources SourceAssetFields(const ResourceTypeRegistration& type,
	const UID& resource)
{
	ResourceTypeRegistration::AssetSources sources;
	if (type.SourceAssets) sources = type.SourceAssets(resource);
	if (const auto* shader = dynamic_cast<const ShaderData*>(&resource))
	{
		// Concrete source fields come from registration; stage paths are separate
		// slots, keyed by stage rather than unordered-map iteration order.
		for (const auto stage : {ShaderType::VERTEX, ShaderType::FRAGMENT, ShaderType::COMPUTE, ShaderType::GEOMETRY})
			if (const auto* unit = shader->FindStage(stage); unit && !unit->path.empty())
				sources.emplace("stage:" + std::to_string(static_cast<int>(stage)), unit->path);
	}
	return sources;
}
} // namespace neurus::detail
