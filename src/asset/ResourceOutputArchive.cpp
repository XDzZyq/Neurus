#include "asset/ResourceOutputArchive.hpp"

#include "asset/AssetCopyContext.hpp"
#include "asset/data/AssetPath.hpp"

namespace neurus
{
ResourceOutputArchive::ResourceOutputArchive(std::ostream& stream, AssetCopyContext* context)
	: cereal::JSONOutputArchive(stream), m_context(context) {}

std::string ResourceOutputArchive::WriteAsset(const AssetPath& path) const
{
	if (path.empty()) return {};
	if (m_context) return m_context->Copy(path).Path();
	if (!path.IsBound()) return path.Path();
	const auto resolved = path.Resolve().u8string();
	return {resolved.begin(), resolved.end()};
}
} // namespace neurus
