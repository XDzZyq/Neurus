#pragma once

#include "asset/AssetStore.hpp"
#include "asset/PinnedResourceSession.hpp"
#include "plugin/PluginCatalog.hpp"

#include <map>
#include <string>
#include <vector>

namespace neurus {

class ResourceManager;

// Internal catalog adapter shared by live editor binding and staged validation.
inline std::string PluginLibraryRevision(const plugin::PluginDescriptor& descriptor,
	const plugin::Library& library)
{
	const auto path = library.source.generic_u8string();
	return descriptor.nameSpace + ":" + descriptor.version + ":" +
		descriptor.manifestDigest + ":" + std::string(path.begin(), path.end());
}

inline PinnedResourceDocument PluginLibraryDocument(const plugin::PluginDescriptor& descriptor,
	const plugin::Library& library, const std::string& revision)
{
	const auto path = library.source.generic_u8string();
	return {revision, AssetStore::Open(descriptor.packageRoot).Bind(
		std::string(path.begin(), path.end())), library.document};
}

inline std::vector<PinnedResourceExport> PluginLibraryExports(const plugin::PluginDescriptor& descriptor,
	const plugin::Library& library, const std::string& revision)
{
	std::vector<PinnedResourceExport> exports;
	for (const auto& entry : descriptor.exports)
		if (entry.source == library.source)
			exports.push_back({entry.id, entry.type, entry.uid, revision});
	return exports;
}

} // namespace neurus
