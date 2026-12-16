#pragma once

#include "asset/ResourceType.hpp"

namespace neurus::detail
{
inline ResourceTypeRegistration::AssetFields StoredAssetFields(
	const ResourceTypeRegistration& type, const nlohmann::ordered_json& data)
{
	return type.StoredAssets ? type.StoredAssets(data) : ResourceTypeRegistration::AssetFields{};
}

inline ResourceTypeRegistration::AssetSources SourceAssetFields(const ResourceTypeRegistration& type,
	const UID& resource)
{
	return type.SourceAssets ? type.SourceAssets(resource) : ResourceTypeRegistration::AssetSources{};
}
} // namespace neurus::detail
