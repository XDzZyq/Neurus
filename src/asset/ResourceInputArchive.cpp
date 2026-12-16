/**
 * @file ResourceInputArchive.cpp
 * @brief Implementation of ResourceInputArchive.
 */

#include "asset/ResourceInputArchive.hpp"

#include <utility>

namespace neurus
{

AssetPath ReadStoredAsset(const cereal::JSONInputArchive& archive, const std::string& path)
{
	if (const auto* input = dynamic_cast<const ResourceInputArchive*>(&archive))
		return input->BindAsset(path);
	return AssetPath(path);
}

AssetPath ResourceInputArchive::BindAsset(std::string path) const
{
	auto asset = m_assets.Bind(std::move(path));
	// Embedded source can bypass file I/O, but not the document's access policy.
	if (asset.IsBound()) (void)asset.Resolve();
	return asset;
}

ResourceInputArchive::ResourceInputArchive(std::istream& stream, const IResourceResolver& pool,
	                                       AssetStore assets, bool metadataOnly)
	: cereal::JSONInputArchive(stream), m_pool(pool), m_assets(std::move(assets)),
	  m_metadataOnly(metadataOnly)
{
}

} // namespace neurus
