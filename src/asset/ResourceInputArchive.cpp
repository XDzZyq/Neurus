/**
 * @file ResourceInputArchive.cpp
 * @brief Implementation of ResourceInputArchive.
 */

#include "asset/ResourceInputArchive.hpp"

#include <utility>

namespace neurus
{

ResourceInputArchive::ResourceInputArchive(std::istream& stream, const IResourceLookup& pool,
	                                       AssetStore assets, bool metadataOnly)
	: cereal::JSONInputArchive(stream), m_pool(pool), m_assets(std::move(assets)),
	  m_metadataOnly(metadataOnly)
{
}

} // namespace neurus
