/**
 * @file AssetPath.cpp
 * @brief Asset path resolution (see AssetPath.hpp).
 */

#include "asset/data/AssetPath.hpp"
#include "asset/AssetStore.hpp"
#include "asset/ResourceInputArchive.hpp"
#include "asset/ResourceOutputArchive.hpp"

#include <filesystem>
#include <stdexcept>

namespace neurus
{

namespace
{

std::string utf8Path(const std::filesystem::path& path)
{
	const auto value = path.u8string();
	return {value.begin(), value.end()};
}

std::string utf8GenericPath(const std::filesystem::path& path)
{
	const auto value = path.generic_u8string();
	return {value.begin(), value.end()};
}

/** @brief True for Windows drive (C:) or absolute root (/ or \) paths. */
bool IsAbsolutePath(const std::string& path)
{
	return (!path.empty() && (path[0] == '/' || path[0] == '\\'))
		|| (path.size() > 1 && path[1] == ':');
}

} // anonymous namespace

std::filesystem::path AssetPath::Resolve() const
{
	if (m_path.empty()) return {};
	if (!m_store) return std::filesystem::u8path(ResolveAssetPath(m_path));
	const auto authored = std::filesystem::u8path(m_path);
	if (authored.is_absolute() || authored.has_root_name() || authored.has_root_directory())
	{
		if (!m_store->allowExternalPaths)
			throw std::invalid_argument("Absolute asset path is outside its store");
		return std::filesystem::weakly_canonical(authored);
	}
	const auto candidate = std::filesystem::weakly_canonical(m_store->root / authored);
	auto rootPart = m_store->root.begin();
	auto assetPart = candidate.begin();
	for (; rootPart != m_store->root.end() && assetPart != candidate.end(); ++rootPart, ++assetPart)
		if (!m_store->allowExternalPaths && *rootPart != *assetPart)
			throw std::invalid_argument("Asset path escapes its store");
	if (!m_store->allowExternalPaths && rootPart != m_store->root.end())
		throw std::invalid_argument("Asset path escapes its store");
	if (m_store->allowExternalPaths && !std::filesystem::exists(candidate))
	{
		const auto legacy = std::filesystem::u8path(ResolveAssetPath(m_path));
		if (std::filesystem::exists(legacy)) return std::filesystem::weakly_canonical(legacy);
	}
	return candidate;
}

AssetStore AssetPath::Store() const { return AssetStore(m_store); }

AssetPath AssetPath::Relative(std::string_view path) const
{
	const auto child = (std::filesystem::u8path(m_path).parent_path() /
	                    std::filesystem::u8path(std::string(path)));
	const auto childPath = utf8GenericPath(child);
	if (!m_store) return AssetPath(childPath);
	AssetPath result(m_store, childPath);
	(void)result.Resolve();
	m_store->dependencies[m_path].insert(childPath);
	return result;
}

std::string WriteStoredAsset(const cereal::JSONOutputArchive& archive, const AssetPath& path)
{
	if (const auto* output = dynamic_cast<const ResourceOutputArchive*>(&archive))
		return output->WriteAsset(path);
	return path.IsBound() ? utf8Path(path.Resolve()) : path.Path();
}

AssetPath ReadStoredAsset(const cereal::JSONInputArchive& archive, const std::string& path)
{
	if (const auto* input = dynamic_cast<const ResourceInputArchive*>(&archive))
		return input->BindAsset(path);
	return AssetPath(path);
}

std::string ResolveAssetPath(const std::string& path)
{
	if (path.empty() || IsAbsolutePath(path))
		return path;

	// Strip a leading "res/" prefix: "res/obj/sphere.obj" resolves to
	// NEURUS_RES_DIR + "obj/sphere.obj".
	std::error_code error;
	if (path.rfind("res/", 0) == 0)
	{
		std::string resolved = std::string(NEURUS_RES_DIR) + path.substr(4);
		if (std::filesystem::exists(resolved, error))
			return resolved;
	}

	// Fallback: working-directory-relative with a few up-walks (tests run
	// from build or deeper, where res/ is copied).
	for (const auto& prefix : {"", "../", "../../", "../../../"})
	{
		std::string resolved = std::string(prefix) + path;
		if (std::filesystem::exists(resolved, error))
			return resolved;
	}

	return path; // not found
}

std::string MakePortableAssetPath(const std::string& path)
{
	if (path.empty() || !IsAbsolutePath(path))
		return path;

	std::error_code ec;
	const auto resDir = std::filesystem::weakly_canonical(std::filesystem::path(NEURUS_RES_DIR), ec);
	if (ec)
		return path;

	const auto abs = std::filesystem::weakly_canonical(std::filesystem::path(path), ec);
	if (ec)
		return path;

	// Outside the res dir ("..") -> not portable, keep the absolute path.
	const auto rel = abs.lexically_relative(resDir);
	if (rel.empty() || rel.begin()->string() == "..")
		return path;

	return "res/" + rel.generic_string();
}

} // namespace neurus
