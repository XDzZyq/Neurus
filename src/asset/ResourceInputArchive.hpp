/**
 * @file ResourceInputArchive.hpp
 * @brief JSON input archive that carries the pool used to resolve resource references.
 */

#pragma once

#include <cereal/archives/json.hpp>
#include "asset/AssetStore.hpp"

#include <utility>

namespace neurus
{

class IResourceLookup;

/// JSON input archive carrying the lookup for one pooled resource load.
class ResourceInputArchive final : public cereal::JSONInputArchive
{
public:
	ResourceInputArchive(std::istream& stream, const IResourceLookup& pool,
	                     AssetStore assets = {}, bool metadataOnly = false);

	const IResourceLookup& Pool() const { return m_pool; }
	const AssetStore& Assets() const { return m_assets; }
	bool MetadataOnly() const { return m_metadataOnly; }
	AssetPath BindAsset(std::string path) const { return m_assets.Bind(std::move(path)); }

private:
	const IResourceLookup& m_pool;
	AssetStore m_assets;
	bool m_metadataOnly = false;
};

/// Skip file decoding and compilation while reconstructing an export snapshot.
inline bool ShouldLoadResourceContent(const cereal::JSONInputArchive& archive)
{
	const auto* resource = dynamic_cast<const ResourceInputArchive*>(&archive);
	return !resource || !resource->MetadataOnly();
}

} // namespace neurus
