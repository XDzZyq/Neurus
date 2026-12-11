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
	const AssetCopyContext* AssetCopies() const { return m_context; }

private:
	AssetCopyContext* m_context;
};
} // namespace neurus
