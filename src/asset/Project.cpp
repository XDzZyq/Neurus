/**
 * @file Project.cpp
 * @brief Registration-based serializer implementation.
 */

#include "asset/Project.hpp"
#include "asset/AssetCopyContext.hpp"
#include "asset/AssetStore.hpp"
#include "asset/ResourceOutputArchive.hpp"

#include <fstream>
#include <map>
#include <stdexcept>

#include <cereal/archives/json.hpp>
#include <cereal/types/vector.hpp>
#include <nlohmann/json.hpp>

#include "core/Log.hpp"

namespace neurus::project
{

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------

void Project::SaveAssetDependencies(cereal::JSONOutputArchive& ar) const
{
	const auto* output = dynamic_cast<ResourceOutputArchive*>(&ar);
	if (!output || !output->AssetCopies()) return;
	const auto dependencies = output->AssetCopies()->Destination().Dependencies();
	if (dependencies.empty()) return;
	ar.setNextName("asset_dependencies");
	ar.startNode();
	ar.makeArray();
	for (const auto& [path, children] : dependencies)
	{
		ar.startNode();
		ar(cereal::make_nvp("path", path), cereal::make_nvp("dependencies", children));
		ar.finishNode();
	}
	ar.finishNode();
}

void Project::Save(const std::string& path) const
{
	const auto document = std::filesystem::absolute(std::filesystem::u8path(path));
	std::ofstream os(document);
	if (!os.is_open())
	{
		throw std::runtime_error("Failed to create project file: " + path);
	}

	const auto filename = document.filename().generic_u8string();
	AssetCopyContext assets(AssetStore::Open(document.parent_path()),
		                     std::string(filename.begin(), filename.end()) + ".assets");
	{
		ResourceOutputArchive archive(os, &assets);
		archive(cereal::make_nvp("project", *this));
	}
	if (!os) throw std::runtime_error("Failed to write project file: " + path);
	assets.Commit();

	NEURUS_LOG("[Project] Saved to " << path);
}

void Project::Load(const std::string& path)
{
	const auto document = std::filesystem::absolute(std::filesystem::u8path(path));
	const auto filename = document.filename().generic_u8string();
	Load(AssetStore::Open(document.parent_path(), true).Bind(
		std::string(filename.begin(), filename.end())));
}

void Project::Load(const AssetPath& document)
{
	if (!document.IsBound()) return Load(document.Path());
	const auto resolved = document.Resolve();
	std::ifstream is(resolved);
	if (!is.is_open())
	{
		throw std::runtime_error("Failed to open project file: " + resolved.string());
	}

	const nlohmann::ordered_json parsed = nlohmann::ordered_json::parse(is);
	const auto& project = parsed.at("project");
	if (!project.is_object())
		throw std::runtime_error("Project root must be an object");
	if (const auto metadata = project.find("asset_dependencies"); metadata != project.end())
	{
		if (!metadata->is_array())
			throw std::runtime_error("Project asset_dependencies must be an array");
		AssetDependencies dependencies;
		for (const auto& record : *metadata)
		{
			if (!record.is_object())
				throw std::runtime_error("Project asset dependency record must be an object");
			const auto path = record.at("path").get<std::string>();
			const auto children = record.at("dependencies").get<std::vector<std::string>>();
			if (!dependencies.emplace(path, children).second)
				throw std::runtime_error("Duplicate project asset dependency path: " + path);
		}
		document.Store().RestoreDependencies(dependencies);
	}
	// Components keep their own recovery policy, but never share parser state.
	// A malformed graph/config must not make later UI or history data disappear.
	for (auto& component : m_components)
	{
		nlohmann::ordered_json isolated = nlohmann::ordered_json::object();
		if (const auto value = project.find(component->Key()); value != project.end())
			isolated[component->Key()] = *value;
		component->LoadJson(isolated.dump(), document.Store());
	}

	NEURUS_LOG("[Project] Loaded from " << resolved.string());
}

} // namespace neurus::project
