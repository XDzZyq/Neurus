#pragma once

#include "asset/AssetStore.hpp"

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
	void Commit() { m_committed = true; }
	void Rollback() noexcept;

private:
	AssetPath CopyOne(const AssetPath& source);
	AssetStore m_destination;
	std::string m_prefix;
	bool m_strict = false;
	bool m_committed = false;
	std::unordered_map<std::string, AssetPath> m_copied;
	std::unordered_map<const AssetStoreState*, std::string> m_groups;
	std::vector<std::filesystem::path> m_created;
	std::vector<std::filesystem::path> m_createdGroups;
	std::vector<std::pair<std::string, std::string>> m_addedDependencies;
};

} // namespace neurus
