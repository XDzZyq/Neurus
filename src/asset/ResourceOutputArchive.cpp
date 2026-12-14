#include "asset/ResourceOutputArchive.hpp"

#include "asset/AssetCopyContext.hpp"
#include "asset/data/AssetPath.hpp"

#include <stdexcept>

namespace neurus
{
ResourceOutputArchive::ResourceOutputArchive(std::ostream& stream, AssetCopyContext* context)
	: cereal::JSONOutputArchive(stream), m_context(context) {}

std::string ResourceOutputArchive::WriteAsset(const AssetPath& path) const
{
	if (path.empty()) return {};
	if (m_context)
	{
		if (m_deferredResource && !path.IsBound() && std::filesystem::u8path(path.Path()).is_relative())
			throw std::runtime_error("Cannot relocate deferred asset without a source root: " + path.Path());
		auto target = m_deferredResource && !path.IsBound() ? m_context->CopyOne(path) : m_context->Copy(path);
		if (m_liveResource && m_context->m_files && target.IsBound())
			m_context->m_live.push_back({&path, target});
		return target.Path();
	}
	if (!path.IsBound()) return path.Path();
	const auto resolved = path.Resolve().u8string();
	return {resolved.begin(), resolved.end()};
}
} // namespace neurus
