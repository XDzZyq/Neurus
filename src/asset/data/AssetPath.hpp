/**
 * @file AssetPath.hpp
 * @brief Asset path resolution helper (asset layer).
 *
 * A bound path is relative to its declaring document, never to a search path.
 */

#pragma once

#include <string>
#include <filesystem>
#include <memory>
#include <string_view>
#include <utility>

namespace cereal { class JSONInputArchive; class JSONOutputArchive; }

namespace neurus
{

/// Construct a native filesystem path from UTF-8 bytes on every platform.
inline std::filesystem::path Utf8AssetPath(std::string_view value)
{
	return std::filesystem::path(std::u8string(value.begin(), value.end()));
}

struct AssetStoreState;
class AssetStore;
class AssetPath;
std::string WriteStoredAsset(const cereal::JSONOutputArchive& archive, const AssetPath& path);
AssetPath ReadStoredAsset(const cereal::JSONInputArchive& archive, const std::string& path);

/// An authored path, optionally bound to a shared package or project store.
class AssetPath
{
public:
	AssetPath() = default;
	AssetPath(std::string path) : m_path(std::move(path)) {}
	AssetPath(const char* path) : m_path(path ? path : "") {}
	const std::string& Path() const { return m_path; }
	std::filesystem::path Resolve() const;
	std::string Description() const;
	AssetStore Store() const;
	AssetPath Relative(std::string_view path) const;
	bool IsBound() const { return static_cast<bool>(m_store); }
	bool empty() const { return m_path.empty(); }
	void clear() { m_path.clear(); m_store.reset(); }
	/// Equal spelling and shared resolution identity, not filesystem equivalence.
	bool operator==(const AssetPath& other) const
	{
		return m_path == other.m_path && m_store == other.m_store;
	}

	template<class Archive> std::string save_minimal(const Archive& ar) const
	{
		return WriteStoredAsset(ar, *this);
	}
	template<class Archive> void load_minimal(const Archive& ar, const std::string& path)
	{
		*this = ReadStoredAsset(ar, path);
	}

private:
	friend class AssetStore;
	friend class AssetCopyContext;
	AssetPath(std::shared_ptr<AssetStoreState> store, std::string path)
		: m_store(std::move(store)), m_path(std::move(path)) {}
	// Saving can relocate the backing file without editing the owning resource.
	mutable std::shared_ptr<AssetStoreState> m_store;
	mutable std::string m_path;
};


/**
 * @brief Maps explicitly named application resources to their configured directory.
 * @param path "res/..." relative path, CWD-relative path, or absolute path.
 * @return The configured location for res/... or the input unchanged.
 */
std::string ResolveAssetPath(const std::string& path);

/**
 * @brief Converts a path into the portable form stored in project files.
 * @param path Absolute path (e.g. from a file dialog) or already-relative path.
 * @return "res/..." when @p path lies under the res dir, otherwise @p path
 *         unchanged.
 * @note Inverse of ResolveAssetPath for files inside the res dir.
 */
std::string MakePortableAssetPath(const std::string& path);

} // namespace neurus
