/**
 * @file AssetPath.cpp
 * @brief Asset path resolution (see AssetPath.hpp).
 */

#include "asset/data/AssetPath.hpp"
#include "asset/AssetStore.hpp"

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
	if (m_path.find('\0') != std::string::npos)
		throw std::invalid_argument("Asset path contains a null character");
	if (!m_store) return std::filesystem::u8path(ResolveAssetPath(m_path));
	const auto authored = std::filesystem::u8path(m_path);
	const auto& boundary = m_store->packageRoot;
	if (!boundary.empty() && authored.has_root_path())
		throw std::invalid_argument("Absolute asset path is outside its package: " + Description());
	const auto candidate = std::filesystem::weakly_canonical(m_store->root / authored);
	if (!boundary.empty())
	{
		const auto relative = candidate.lexically_relative(boundary);
		if (relative.empty() || *relative.begin() == "..")
			throw std::invalid_argument("Asset path escapes its package: " + Description());
	}
	return candidate;
}

std::string AssetPath::Description() const
{
	if (!m_store || m_store->bundle.empty()) return m_path;
	auto document = m_store->root / m_store->bundle;
	document.replace_extension();
	return m_path + " (document: " + utf8Path(document) + ")";
}

AssetStore AssetPath::Store() const { return AssetStore(m_store); }

AssetPath AssetPath::Relative(std::string_view path) const
{
	const auto child = (std::filesystem::u8path(m_path).parent_path() /
	                    std::filesystem::u8path(std::string(path)));
	// Normalize redundant segments only when they name the same file. Folding
	// '..' before resolving symlinks can conceal a package escape.
	AssetPath result(m_store, utf8GenericPath(child));
	const auto normal = child.lexically_normal();
	if (m_store && child != normal)
	{
		const auto resolved = result.Resolve();
		if (std::filesystem::weakly_canonical(m_store->root / normal) == resolved)
			return AssetPath(m_store, utf8GenericPath(normal));
	}
	return result;
}

std::string ResolveAssetPath(const std::string& path)
{
	if (path.empty() || IsAbsolutePath(path))
		return path;

	// Strip a leading "res/" prefix: "res/obj/sphere.obj" resolves to
	// NEURUS_RES_DIR + "obj/sphere.obj".
	if (path.rfind("res/", 0) == 0)
		return std::string(NEURUS_RES_DIR) + path.substr(4);
	return path;
}

std::string MakePortableAssetPath(const std::string& path)
{
	if (path.empty() || !IsAbsolutePath(path))
		return path;

	std::error_code ec;
	const auto resDir = std::filesystem::weakly_canonical(std::filesystem::u8path(NEURUS_RES_DIR), ec);
	if (ec)
		return path;

	const auto abs = std::filesystem::weakly_canonical(std::filesystem::u8path(path), ec);
	if (ec)
		return path;

	// Outside the res dir ("..") -> not portable, keep the absolute path.
	const auto rel = abs.lexically_relative(resDir);
	if (rel.empty() || *rel.begin() == "..")
		return path;

	return "res/" + utf8GenericPath(rel);
}

} // namespace neurus
