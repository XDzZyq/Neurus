#pragma once

#include "asset/data/AssetPath.hpp"

#include <filesystem>
#include <memory>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace neurus
{

enum class AssetAccess { Package, Project };

struct AssetStoreState
{
	AssetStoreState(std::filesystem::path directory, std::filesystem::path boundary,
	                std::filesystem::path managed = {}, bool temporary = false,
	                std::shared_ptr<AssetStoreState> lifetime = {})
		: root(std::move(directory)), packageRoot(std::move(boundary)), bundle(std::move(managed)),
		  owner(std::move(lifetime)), transient(temporary) {}
	const std::filesystem::path root;
	const std::filesystem::path packageRoot; // Empty only for unrestricted project files.
	const std::filesystem::path bundle;
	const std::shared_ptr<AssetStoreState> owner;
	const bool transient;
	std::size_t dependencyRevision = 0;
	std::unordered_map<std::string, std::unordered_set<std::string>> dependencies;
	~AssetStoreState();
};

using AssetDependencies = std::map<std::string, std::vector<std::string>>;

/// Shared lifetime and path policy for a project or plugin asset directory.
class AssetStore
{
public:
	AssetStore() = default;
	static AssetStore Open(std::filesystem::path directory, AssetAccess access = AssetAccess::Package);
	static AssetStore CreateTransient();
	AssetPath Bind(std::string path) const;
	const std::filesystem::path& Root() const;
	/// Rebase on the declaring file while retaining the enclosing package policy.
	AssetStore DeclaringDocument(std::filesystem::path document) const;
	/// Identify the managed subtree without claiming other authored directories.
	AssetStore ForDocument(std::filesystem::path bundle) const;
	bool SameDocument(const AssetStore& other) const;
	bool IsDocumentBundle(const std::filesystem::path& directory) const
	{
		return m_state && !m_state->bundle.empty() && directory == m_state->bundle;
	}
	AssetDependencies Dependencies() const;
	void RecordLoadedDependency(const AssetPath& parent, const AssetPath& child) const;
	void RestoreDependencies(const AssetDependencies& dependencies) const;
	explicit operator bool() const { return static_cast<bool>(m_state); }

private:
	friend class AssetPath;
	friend class AssetCopyContext;
	explicit AssetStore(std::shared_ptr<AssetStoreState> state) : m_state(std::move(state)) {}
	std::shared_ptr<AssetStoreState> m_state;
};

/// Shared by the lazy loader and its metadata-only export callback.
struct DeferredAssetRecord
{
	std::shared_ptr<const std::string> payload;
	AssetStore store;
};

} // namespace neurus
