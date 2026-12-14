#pragma once

#include "plugin/PluginCatalog.hpp"

#include <filesystem>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace neurus::plugin
{

struct PluginPaths
{
	std::filesystem::path storeRoot;
	std::filesystem::path pythonExecutable;
	std::filesystem::path helperScript;
	std::filesystem::path environmentRoot;
	std::filesystem::path cliExecutable;
};

/** @brief Build-configured helper and shared environment with the user's plugin store. */
PluginPaths DefaultPluginPaths();

struct LifecycleResult
{
	bool success = false;
	std::string code;
	std::string message;
	std::string reportJson;
};

/** @brief Owns the installed plugin catalog and coordinates explicit lifecycle actions. */
class PluginManager
{
public:
	explicit PluginManager(PluginPaths paths);
	~PluginManager();
	PluginManager(const PluginManager&) = delete;
	PluginManager& operator=(const PluginManager&) = delete;
	PluginManager(PluginManager&&) = delete;
	PluginManager& operator=(PluginManager&&) = delete;

	/** @brief Pins the shared environment before embedded Python starts. */
	void BeginRuntimeLease();
	/** @brief Releases the environment after embedded Python has shut down. */
	void EndRuntimeLease();

	/** @brief Returns a copy of the current descriptor generation. */
	CatalogSnapshot Snapshot() const;
	/** @brief Finds an enabled contribution in the current descriptor generation. */
	std::optional<ResolvedContribution> Find(const std::string& nameSpace,
	                                          ContributionKind kind,
	                                          const std::string& id) const;
	/** @brief Returns an installed descriptor, including disabled plugins. */
	std::optional<PluginDescriptor> Info(const std::string& nameSpace) const;

	LifecycleResult Install(const std::filesystem::path& source);
	LifecycleResult Update(const std::string& nameSpace, const std::filesystem::path& source);
	LifecycleResult Enable(const std::string& nameSpace);
	LifecycleResult Disable(const std::string& nameSpace);
	LifecycleResult Uninstall(const std::string& nameSpace);
	LifecycleResult Sync();
	LifecycleResult Validate(const std::filesystem::path& source, bool staticOnly = false);
	/** @brief Queues an explicit lifecycle request for the next process start. */
	LifecycleResult Schedule(const std::string& action, const std::string& nameSpace = {},
	                         const std::filesystem::path& source = {});
	/** @brief Applies requests queued by the user before acquiring the runtime lease. */
	LifecycleResult ApplyPending();
	/** @brief Reloads the registry without installing packages or dependencies. */
	void Refresh();

	/** @brief Resolves a declared package asset without allowing escape from its root. */
	static std::filesystem::path ResolveAssetPath(const std::filesystem::path& packageRoot,
	                                               const std::filesystem::path& relativePath);
	/** @brief Resolves a declared package directory without allowing root escape. */
	static std::filesystem::path ResolveDirectoryPath(const std::filesystem::path& packageRoot,
	                                                   const std::filesystem::path& relativePath);

private:
	LifecycleResult Run(const std::vector<std::string>& arguments, bool refresh);
	PluginPaths m_paths;
	CatalogSnapshot m_snapshot;
	std::unordered_set<std::string> m_restartRequired;
	std::unordered_set<std::string> m_seenPython;
	std::unordered_map<std::string, std::pair<std::string, std::vector<Library>>> m_librarySnapshots;
	std::filesystem::path m_leasePath;
};

} // namespace neurus::plugin
