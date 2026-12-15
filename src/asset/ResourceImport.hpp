#pragma once

#include <unordered_map>
#include <functional>
#include <memory>
#include <vector>

namespace neurus
{
class ResourceManager;
class AssetCopyContext;

struct ResourceImportResult
{
	int rootUid = 0;
	std::unordered_map<int, int> uidMap;
	std::vector<int> createdUids;
};

struct ResourceImportClosure
{
	std::shared_ptr<class UID> root;
	std::vector<int> createdUids;
};

/// Canonical source identity for a document-local UID; keeps its pinned pool alive.
struct ResourceImportSource
{
	std::shared_ptr<const ResourceManager> pool;
	int uid = 0;
};
using ResourceImportCanonical = std::function<ResourceImportSource(const ResourceManager&, int)>;

/// Copy one resource and its dependency closure into another pool with fresh UIDs.
/// AssetCopyContext commits copied assets only after all resources are usable.
ResourceImportResult ImportResources(ResourceManager& destination, const ResourceManager& source,
	int rootUid, AssetCopyContext& assets);

/// Canonicalize external aliases before traversal; child UIDs are local to the
/// defining pool. A source-document identity is the pool address plus its UID.
ResourceImportResult ImportResources(ResourceManager& destination, const ResourceManager& source,
	int rootUid, AssetCopyContext& assets, const ResourceImportCanonical& canonical);

/// Import into a transient asset store for callers without a persistent project store.
ResourceImportResult ImportResources(ResourceManager& destination, const ResourceManager& source,
	int rootUid);
ResourceImportResult ImportResources(ResourceManager& destination, const ResourceManager& source,
	int rootUid, const ResourceImportCanonical& canonical);
/// Build an unpooled root for a reserved deferred UID; register only its dependencies.
ResourceImportClosure ImportResourceClosure(ResourceManager& destination, const ResourceManager& source,
	int rootUid, const ResourceImportCanonical& canonical);
} // namespace neurus
