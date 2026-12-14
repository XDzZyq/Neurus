/**
 * @file Project.cpp
 * @brief Registration-based serializer implementation.
 */

#include "asset/Project.hpp"
#include "asset/AssetCopyContext.hpp"
#include "asset/AssetStore.hpp"
#include "asset/ResourceOutputArchive.hpp"
#include "asset/detail/ProjectSaveIO.hpp"

#include <chrono>
#include <fstream>
#include <map>
#include <stdexcept>

#include <cereal/archives/json.hpp>
#include <cereal/types/vector.hpp>
#include <nlohmann/json.hpp>

#include "core/Log.hpp"

namespace neurus::project
{
namespace
{
// Reserve an exclusively owned staging directory beside the destination. A
// directory reservation also lets cleanup remove only files from this attempt.
struct StagedDocument
{
	std::filesystem::path directory;
	std::filesystem::path path;

	explicit StagedDocument(const std::filesystem::path& destination)
	{
		for (int attempt = 0; attempt < 100; ++attempt)
		{
			const auto candidate = destination.parent_path() /
				(".neurus-stage-" +
				 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
				 "-" + std::to_string(attempt));
			if (!std::filesystem::create_directory(candidate)) continue;
			directory = candidate;
			path = directory / "document.json";
			return;
		}
		const auto utf8 = destination.u8string();
		throw std::runtime_error("Failed to reserve project staging directory: " + std::string(utf8.begin(), utf8.end()));
	}

	~StagedDocument()
	{
		if (directory.empty()) return;
		std::error_code error;
		std::filesystem::remove(path, error);
		std::filesystem::remove(directory, error);
	}
};
} // namespace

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
	detail::ProjectSaveIO files;
	detail::SaveProjectFile(*this, path, files);
}

void detail::SaveProjectFile(const Project& project, const std::string& path, ProjectSaveIO& files)
{
	const auto document = std::filesystem::absolute(std::filesystem::u8path(path));
	StagedDocument staging(document);
	std::ofstream os(staging.path, std::ios::binary);
	if (!os.is_open())
	{
		throw std::runtime_error("Failed to create project file: " + path);
	}

	const auto filename = document.filename().generic_u8string();
	const auto bundle = std::string(filename.begin(), filename.end()) + ".assets";
	const auto destination = AssetStore::Open(document.parent_path()).ForDocument(std::filesystem::u8path(bundle));
	AssetCopyContext assets(destination, bundle);
	assets.m_files = &files;
	{
		ResourceOutputArchive archive(os, &assets);
		archive(cereal::make_nvp("project", project));
	}
	files.Flush(os);
	if (!os) throw std::runtime_error("Failed to flush project file: " + path);
	files.Close(os);
	if (os.fail()) throw std::runtime_error("Failed to close project file: " + path);
	// Assets have already been written to exclusively created, non-clobbering
	// groups. Keep their rollback scope alive until the JSON becomes visible.
	files.Replace(staging.path, document);
	assets.Commit();

	NEURUS_LOG("[Project] Saved to " << path);
}

void Project::Load(const std::string& path)
{
	const auto document = std::filesystem::absolute(std::filesystem::u8path(path));
	const auto filename = document.filename().generic_u8string();
	Load(AssetStore::Open(document.parent_path(), AssetAccess::Project).Bind(
		std::string(filename.begin(), filename.end())));
}

void Project::Load(const AssetPath& document)
{
	if (!document.IsBound()) return Load(document.Path());
	const auto resolved = document.Resolve();
	std::ifstream is(resolved);
	if (!is.is_open())
	{
		throw std::runtime_error("Failed to open project file: " + document.Path());
	}

	const nlohmann::ordered_json parsed = nlohmann::ordered_json::parse(is);
	Load(document, parsed);
}

void Project::Load(const AssetPath& document, const nlohmann::ordered_json& parsed)
{
	if (!document.IsBound())
	{
		const auto path = std::filesystem::absolute(std::filesystem::u8path(document.Path()));
		const auto filename = path.filename().generic_u8string();
		const auto bound = AssetStore::Open(path.parent_path(), AssetAccess::Project).Bind(
			std::string(filename.begin(), filename.end()));
		return Load(bound, parsed);
	}
	const auto store = document.Store().DeclaringDocument(std::filesystem::u8path(document.Path()));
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
		store.RestoreDependencies(dependencies);
	}
	// Components keep their own recovery policy, but never share parser state.
	// A malformed graph/config must not make later UI or history data disappear.
	for (auto& component : m_components)
	{
		nlohmann::ordered_json isolated = nlohmann::ordered_json::object();
		if (const auto value = project.find(component->Key()); value != project.end())
			isolated[component->Key()] = *value;
		component->LoadJson(isolated.dump(), store);
	}

	NEURUS_LOG("[Project] Loaded from " << document.Path());
}

} // namespace neurus::project
