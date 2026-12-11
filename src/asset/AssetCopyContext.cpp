#include "asset/AssetCopyContext.hpp"

#include <cctype>
#include <stdexcept>
#include <utility>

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

std::filesystem::path destinationPath(const AssetStore& destination,
	                                  const std::filesystem::path& relative)
{
	if (relative.is_absolute() || relative.has_root_name() || relative.has_root_directory())
		throw std::invalid_argument("Asset copy destination must be relative");
	const auto root = destination.Root();
	const auto path = std::filesystem::weakly_canonical(root / relative);
	auto rootPart = root.begin();
	auto pathPart = path.begin();
	for (; rootPart != root.end() && pathPart != path.end(); ++rootPart, ++pathPart)
		if (*rootPart != *pathPart)
			throw std::invalid_argument("Asset copy destination escapes its store");
	if (rootPart != root.end())
		throw std::invalid_argument("Asset copy destination escapes its store");
	return path;
}
} // namespace

AssetCopyContext::AssetCopyContext(AssetStore destination, std::string relativePrefix, bool strict)
	: m_destination(std::move(destination)), m_prefix(std::move(relativePrefix)), m_strict(strict)
{
	if (!m_destination) throw std::invalid_argument("Asset copy destination is unbound");
	if (!m_prefix.empty()) (void)destinationPath(m_destination, std::filesystem::u8path(m_prefix));
}

AssetCopyContext::~AssetCopyContext()
{
	Rollback();
}

void AssetCopyContext::Rollback() noexcept
{
	if (m_committed) return;
	for (const auto& [parent, child] : m_addedDependencies)
	{
		const auto found = m_destination.m_state->dependencies.find(parent);
		if (found != m_destination.m_state->dependencies.end())
			found->second.erase(child);
	}
	m_addedDependencies.clear();
	for (auto it = m_created.rbegin(); it != m_created.rend(); ++it)
	{
		std::error_code error;
		std::filesystem::remove(*it, error);
	}
	for (auto it = m_createdGroups.rbegin(); it != m_createdGroups.rend(); ++it)
	{
		std::error_code error;
		const auto group = std::filesystem::weakly_canonical(*it, error);
		if (!error && group.parent_path() == std::filesystem::weakly_canonical(
			m_destination.Root() / std::filesystem::u8path(m_prefix), error) && !error)
			std::filesystem::remove_all(group, error);
	}
	m_created.clear();
	m_createdGroups.clear();
	m_copied.clear();
	m_groups.clear();
}

AssetPath AssetCopyContext::Copy(const AssetPath& source)
{
	if (source.empty()) return source;
	if (!source.IsBound() && !m_strict) return source;
	return CopyOne(source);
}

AssetPath AssetCopyContext::CopyOne(const AssetPath& source)
{
	const auto sourcePath = std::filesystem::weakly_canonical(source.Resolve());
	if (!std::filesystem::is_regular_file(sourcePath))
	{
		if (!m_strict && source.IsBound())
		{
			if (source.Store().Root() == m_destination.Root()) return source;
			return AssetPath(utf8Path(sourcePath));
		}
		throw std::runtime_error("Referenced asset is unavailable: " + sourcePath.string());
	}
	if (!m_strict && source.IsBound())
	{
		const auto inside = sourcePath.lexically_relative(m_destination.Root());
		const auto prefixRelative = m_prefix.empty() ? inside
			: inside.lexically_relative(std::filesystem::u8path(m_prefix));
		if (!inside.empty() && inside.begin()->string() != ".."
		    && !prefixRelative.empty() && prefixRelative.begin()->string() != "..")
		{
			const auto key = "adopt:" + utf8GenericPath(sourcePath);
			if (const auto found = m_copied.find(key); found != m_copied.end())
				return found->second;
			auto target = m_destination.Bind(utf8GenericPath(inside));
			m_copied.emplace(key, target);
			const auto found = source.m_store->dependencies.find(source.m_path);
			if (found != source.m_store->dependencies.end())
				for (const auto& child : std::vector<std::string>(found->second.begin(), found->second.end()))
				{
					const auto copied = Copy(AssetPath(source.m_store, child));
					if (copied.IsBound())
						if (target.m_store->dependencies[target.m_path].insert(copied.m_path).second)
							m_addedDependencies.emplace_back(target.m_path, copied.m_path);
				}
			return target;
		}
	}
	const auto storeKey = source.m_store.get();
	auto groupIt = m_groups.find(storeKey);
	if (groupIt == m_groups.end())
	{
		const auto parent = destinationPath(m_destination, std::filesystem::u8path(m_prefix));
		std::filesystem::create_directories(parent);
		const std::string stem = source.IsBound() ? "source-" : "legacy-";
		for (int index = 1;; ++index)
		{
			const auto name = stem + std::to_string(index);
			const auto directory = destinationPath(m_destination,
				std::filesystem::u8path(m_prefix) / name);
			if (!std::filesystem::create_directory(directory)) continue;
			m_createdGroups.push_back(directory);
			groupIt = m_groups.emplace(storeKey, name).first;
			break;
		}
	}
	const std::string& group = groupIt->second;
	std::filesystem::path subtree;
	if (source.IsBound())
	{
		const auto relative = sourcePath.lexically_relative(source.m_store->root);
		if (!relative.empty() && relative.begin()->string() != "..") subtree = relative;
	}
	if (subtree.empty())
	{
		std::string volume = sourcePath.root_name().string();
		for (char& character : volume)
			if (!std::isalnum(static_cast<unsigned char>(character))) character = '_';
		if (volume.empty()) volume = "root";
		subtree = std::filesystem::path("external") / volume / sourcePath.relative_path();
	}
	const auto key = group + ":" + utf8GenericPath(sourcePath);
	if (const auto found = m_copied.find(key); found != m_copied.end()) return found->second;
	auto relative = std::filesystem::u8path(m_prefix) / group / subtree;
	auto target = m_destination.Bind(utf8GenericPath(relative));
	auto targetPath = destinationPath(m_destination, relative);
	std::filesystem::create_directories(targetPath.parent_path());
	m_created.push_back(targetPath);
	std::filesystem::copy_file(sourcePath, targetPath);
	m_copied.emplace(key, target);
	if (source.IsBound())
	{
		const auto found = source.m_store->dependencies.find(source.m_path);
		if (found != source.m_store->dependencies.end())
			for (const auto& child : std::vector<std::string>(found->second.begin(), found->second.end()))
			{
				const auto copied = CopyOne(AssetPath(source.m_store, child));
				if (copied.IsBound() &&
				    target.m_store->dependencies[target.m_path].insert(copied.m_path).second)
					m_addedDependencies.emplace_back(target.m_path, copied.m_path);
			}
	}
	return target;
}

} // namespace neurus
