#pragma once

#include <unordered_map>

namespace neurus
{
class ResourceManager;
class AssetCopyContext;

struct ResourceImportResult
{
	int rootUid = 0;
	std::unordered_map<int, int> uidMap;
};

/// Copy one resource and its dependency closure into another pool with fresh UIDs.
/// AssetCopyContext commits copied assets only after all resources are usable.
ResourceImportResult ImportResources(ResourceManager& destination, const ResourceManager& source,
	int rootUid, AssetCopyContext& assets);

/// Import into a transient asset store for callers without a persistent project store.
ResourceImportResult ImportResources(ResourceManager& destination, const ResourceManager& source,
	int rootUid);
} // namespace neurus
