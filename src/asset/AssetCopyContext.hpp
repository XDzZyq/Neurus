#pragma once

#include "asset/AssetStore.hpp"
#include "asset/detail/ProjectSaveIO.hpp"

#include <filesystem>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace neurus
{

/// One transactional file-copy scope for an imported resource closure.
class AssetCopyContext
{
public:
	explicit AssetCopyContext(AssetStore destination, std::string relativePrefix = {}, bool strict = false);
	~AssetCopyContext();
	AssetCopyContext(const AssetCopyContext&) = delete;
	AssetCopyContext& operator=(const AssetCopyContext&) = delete;
	AssetPath Copy(const AssetPath& source);
	const AssetStore& Destination() const { return m_destination; }
	void Commit() noexcept;
	void Rollback() noexcept;

private:
	friend class ResourceOutputArchive;
	friend class ResourceManager;
	struct LiveBinding
	{
		const AssetPath* field;
		AssetPath target;
	};
	struct DeferredBinding
	{
		std::shared_ptr<DeferredAssetRecord> record;
		DeferredAssetRecord target;
	};
	std::vector<LiveBinding> m_live;
	std::vector<DeferredBinding> m_deferred;
	friend void project::detail::SaveProjectFile(const project::Project&, const std::string&,
	                                            project::detail::ProjectSaveIO&);
	project::detail::ProjectSaveIO* m_files = nullptr;
	// Files connected to managed assets across the bundle boundary must move
	// together, even when an authored include is serialized first.
	using Paths = std::unordered_set<std::filesystem::path>;
	struct Layout { std::size_t revision; Paths mixed; Paths external; };
	const Layout& DependencyLayout(const AssetStore& store);
	std::unordered_map<const AssetStoreState*, Layout> m_mixedDependencies;
	// Discovery belongs to the save transaction, never the source pool.
	std::unordered_map<std::shared_ptr<AssetStoreState>, AssetStore> m_exportStores;
	AssetStore m_external;
	AssetPath ExportSource(const AssetPath& path);
	AssetPath CopyOne(const AssetPath& source);
	AssetStore m_destination;
	std::string m_prefix;
	bool m_strict = false;
	bool m_committed = false;
	std::unordered_map<std::string, AssetPath> m_copied;
	std::unordered_map<const AssetStoreState*, std::string> m_groups;
	std::vector<std::filesystem::path> m_created;
	std::vector<std::filesystem::path> m_createdDirectories;
	std::vector<std::pair<std::string, std::string>> m_addedDependencies;
};

} // namespace neurus
