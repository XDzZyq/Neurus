#include "asset/ShaderExportArchive.hpp"

#include "asset/AssetCopyContext.hpp"
#include "asset/ResourceOutputArchive.hpp"
#include "asset/ResourceType.hpp"
#include "asset/data/ShaderData.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <set>
#include <sstream>
#include <stdexcept>

namespace neurus {
namespace {

std::string utf8(const std::filesystem::path& path)
{
	const auto value = path.generic_u8string();
	return {value.begin(), value.end()};
}

std::filesystem::path checkedFile(const std::string& path)
{
	if (path.empty() || path.find('\0') != std::string::npos)
		throw std::invalid_argument("Shader export has an invalid file path");
	const auto file = std::filesystem::u8path(path);
	if (file.is_absolute() || file.has_root_name() || file.has_root_directory())
		throw std::invalid_argument("Shader export file must be relative to its owned store");
	const auto normalized = file.lexically_normal();
	if (normalized.empty() || normalized == "." || normalized != file || *normalized.begin() == ".."
	    || std::any_of(file.begin(), file.end(), [](const auto& part) { return part == ".." || part == "."; }))
		throw std::invalid_argument("Shader export file escapes its owned store");
	return normalized;
}

void validate(const ShaderExportArchive& archive)
{
	std::set<std::string> paths;
	for (const auto& file : archive.files)
	{
		checkedFile(file.path);
		if (!paths.insert(file.path).second)
			throw std::invalid_argument("Duplicate shader export file");
	}
	for (const auto& file : archive.files)
	{
		auto parent = std::filesystem::u8path(file.path).parent_path();
		while (!parent.empty())
		{
			if (paths.contains(utf8(parent)))
				throw std::invalid_argument("Shader export file overlaps a directory");
			parent = parent.parent_path();
		}
	}
	const auto body = nlohmann::ordered_json::parse(archive.record);
	const auto checkSource = [&](const std::string& path) {
		if (!path.empty() && (checkedFile(path), !paths.contains(path)))
			throw std::invalid_argument("Shader export source is missing from its owned closure");
	};
	// Walk the ordinary archive's asset fields without encoding stage-array layout.
	const std::function<void(const nlohmann::ordered_json&)> inspect = [&](const nlohmann::ordered_json& value) {
		if (value.is_array())
			for (const auto& child : value) inspect(child);
		else if (value.is_object())
			for (const auto& [key, child] : value.items())
			{
				if (key == "path" || key == "m_compPath" || key == "m_vertPath" || key == "m_fragPath")
					checkSource(child.get<std::string>());
				else inspect(child);
			}
	};
	inspect(body.at("data"));
	for (const auto& [parent, children] : archive.dependencies)
	{
		checkedFile(parent);
		if (!paths.contains(parent)) throw std::invalid_argument("Missing shader export dependency parent");
		for (const auto& child : children)
		{
			checkedFile(child);
			if (!paths.contains(child)) throw std::invalid_argument("Missing shader export dependency");
		}
	}
}

} // namespace

ShaderExportArchive CaptureShaderExport(const ShaderData& shader, const ResourceTypeRegistration& type)
{
	const auto owned = AssetStore::CreateTransient();
	AssetCopyContext copies(owned, {}, true);
	std::ostringstream stream;
	{
		ResourceOutputArchive output(stream, &copies);
		shader.PrepareSourceExport(output);
		type.WriteBody(output, shader);
	}
	ShaderExportArchive archive;
	archive.record = stream.str();
	for (const auto& entry : std::filesystem::recursive_directory_iterator(owned.Root()))
	{
		if (entry.is_symlink()) throw std::invalid_argument("Shader export closure contains a link");
		if (!entry.is_regular_file()) continue;
		const auto relative = utf8(entry.path().lexically_relative(owned.Root()));
		checkedFile(relative);
		std::ifstream input(entry.path(), std::ios::binary);
		if (!input) throw std::runtime_error("Cannot read owned shader export file");
		archive.files.push_back({relative,
			std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>{})});
		if (input.bad()) throw std::runtime_error("Cannot read owned shader export file");
	}
	archive.dependencies = owned.Dependencies();
	validate(archive);
	copies.Commit();
	return archive;
}

AssetStore MaterializeShaderExport(const ShaderExportArchive& archive)
{
	validate(archive); // No writes until all paths and dependencies are checked.
	const auto store = AssetStore::CreateTransient();
	for (const auto& file : archive.files)
	{
		const auto target = store.Root() / checkedFile(file.path);
		std::filesystem::create_directories(target.parent_path());
		std::ofstream output(target, std::ios::binary | std::ios::trunc);
		output.write(file.contents.data(), static_cast<std::streamsize>(file.contents.size()));
		output.flush();
		if (!output) throw std::runtime_error("Cannot materialize owned shader export file");
	}
	store.RestoreDependencies(archive.dependencies);
	return store;
}

} // namespace neurus
