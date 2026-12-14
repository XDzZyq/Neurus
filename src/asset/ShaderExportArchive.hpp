#pragma once

#include "asset/AssetStore.hpp"

#include <cereal/cereal.hpp>
#include <cereal/types/map.hpp>
#include <cereal/types/vector.hpp>
#include <string>
#include <vector>

namespace neurus {

class ShaderData;
class ResourceTypeRegistration;

struct ShaderExportFile
{
	std::string path;
	std::string contents;
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(path), CEREAL_NVP(contents));
	}
};

struct ShaderExportArchive
{
	std::string record;
	std::vector<ShaderExportFile> files;
	AssetDependencies dependencies;
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(record), CEREAL_NVP(files), CEREAL_NVP(dependencies));
	}
};

/// Snapshot a shader and its complete source/include closure through resource archives.
ShaderExportArchive CaptureShaderExport(const ShaderData& shader, const ResourceTypeRegistration& type);
/// Validate every serialized path before writing; returned store owns all replay files.
AssetStore MaterializeShaderExport(const ShaderExportArchive& archive);

} // namespace neurus
