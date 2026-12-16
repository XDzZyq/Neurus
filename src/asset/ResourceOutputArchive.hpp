#pragma once

#include <cereal/archives/json.hpp>

#include <string>

namespace neurus
{
class AssetPath;
class AssetCopyContext;

/// JSON output archive that can copy referenced files into a destination store.
class ResourceOutputArchive final : public cereal::JSONOutputArchive
{
public:
	ResourceOutputArchive(std::ostream& stream, AssetCopyContext* context = nullptr);
	std::string WriteAsset(const AssetPath& path) const;
	AssetPath ExportSource(const AssetPath& path, bool deferred) const;
	const AssetCopyContext* AssetCopies() const { return m_context; }

private:
	friend class ResourceManager;
	// Only persistent fields owned by the live pool participate in publication.
	bool m_liveResource = false;
	bool m_deferredResource = false;
	AssetCopyContext* m_context;
};
} // namespace neurus
