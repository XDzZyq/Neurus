#include "asset/ResourceOutputArchive.hpp"

#include "asset/AssetCopyContext.hpp"
#include "asset/data/AssetPath.hpp"

#include <stdexcept>

namespace neurus
{
namespace
{
std::string standalonePath(const AssetPath& path)
{
	if (!path.IsBound()) return path.Path();
	const auto resolved = path.Resolve().u8string();
	return {resolved.begin(), resolved.end()};
}
} // namespace

std::string WriteStoredAsset(const cereal::JSONOutputArchive& archive, const AssetPath& path)
{
	if (const auto* output = dynamic_cast<const ResourceOutputArchive*>(&archive))
		return output->WriteAsset(path);
	return standalonePath(path);
}

ResourceOutputArchive::ResourceOutputArchive(std::ostream& stream, AssetCopyContext* context)
	: cereal::JSONOutputArchive(stream), m_context(context) {}

AssetPath ResourceOutputArchive::ExportSource(const AssetPath& path, bool deferred) const
{
	if (!m_context || path.empty()) return path;
	if (deferred && !path.IsBound() && std::filesystem::u8path(path.Path()).is_relative())
		throw std::runtime_error("Cannot relocate deferred asset without a source root: " + path.Path());
	return m_context->ExportSource(path);
}

std::string ResourceOutputArchive::WriteAsset(const AssetPath& path) const
{
	if (path.empty()) return {};
	if (m_context)
	{
		const auto source = ExportSource(path, m_deferredResource);
		if (!source.IsBound() && m_deferredResource)
			throw std::runtime_error("Referenced asset is unavailable: " + path.Description());
		auto target = source.IsBound() ? m_context->CopyOne(source) : source;
		if (m_liveResource && m_context->m_files && target.IsBound())
			m_context->m_live.push_back({&path, target});
		return target.Path();
	}
	return standalonePath(path);
}
} // namespace neurus
