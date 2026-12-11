#pragma once

#include "asset/data/AssetPath.hpp"

#include <filesystem>
#include <memory>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace neurus
{

struct AssetStoreState
{
	std::filesystem::path root;
	bool allowExternalPaths = false;
	bool transient = false;
	std::unordered_map<std::string, std::unordered_set<std::string>> dependencies;
	~AssetStoreState();
};

using AssetDependencies = std::map<std::string, std::vector<std::string>>;

/// Shared lifetime and path policy for a project or plugin asset directory.
class AssetStore
{
public:
	AssetStore() = default;
	static AssetStore Open(std::filesystem::path root, bool allowExternalPaths = false);
	static AssetStore CreateTransient();
	AssetPath Bind(std::string path) const;
	const std::filesystem::path& Root() const;
	AssetDependencies Dependencies() const;
	void RestoreDependencies(const AssetDependencies& dependencies) const;
	explicit operator bool() const { return static_cast<bool>(m_state); }

private:
	friend class AssetPath;
	friend class AssetCopyContext;
	explicit AssetStore(std::shared_ptr<AssetStoreState> state) : m_state(std::move(state)) {}
	std::shared_ptr<AssetStoreState> m_state;
};

} // namespace neurus
