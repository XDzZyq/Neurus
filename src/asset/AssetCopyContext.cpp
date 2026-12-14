#include "asset/AssetCopyContext.hpp"
#include "platform/PlatformFile.hpp"

#include <array>
#include <cctype>
#include <memory>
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

std::FILE* project::detail::ProjectSaveIO::CreateOutput(const std::filesystem::path& target)
{
	return platform::OpenExclusiveOutput(target);
}

void project::detail::ProjectSaveIO::CopyFile(const std::filesystem::path& source,
                                             const std::filesystem::path& target,
                                             std::FILE* output)
{
	std::ifstream input(source, std::ios::binary);
	if (!input) throw std::runtime_error("Cannot open asset: " + utf8Path(source));
	std::array<char, 65536> buffer;
	while (input.read(buffer.data(), buffer.size()) || input.gcount())
	{
		const auto size = static_cast<std::size_t>(input.gcount());
		if (std::fwrite(buffer.data(), 1, size, output) != size)
			throw std::runtime_error("Cannot write asset: " + utf8Path(target));
	}
	if (input.bad() || !input.eof()) throw std::runtime_error("Cannot read asset: " + utf8Path(source));
}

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

void AssetCopyContext::Commit() noexcept
{
	if (m_committed) return;
	m_committed = true;
	// All new paths and record payloads were prepared before replacement.
	for (auto& [field, target] : m_live)
	{
		field->m_store = std::move(target.m_store);
		field->m_path = std::move(target.m_path);
	}
	for (auto& [record, target] : m_deferred) *record = std::move(target);
}

void AssetCopyContext::Rollback() noexcept
{
	if (m_committed) return;
	m_live.clear();
	m_deferred.clear();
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
	for (auto it = m_createdDirectories.rbegin(); it != m_createdDirectories.rend(); ++it)
	{
		std::error_code error;
		std::filesystem::remove(*it, error); // Never remove a directory another writer populated.
	}
	m_created.clear();
	m_createdDirectories.clear();
	m_copied.clear();
	m_groups.clear();
	m_mixedDependencies.clear();
}

AssetPath AssetCopyContext::Copy(const AssetPath& source)
{
	if (source.empty()) return source;
	if (!source.IsBound() && !m_strict) return source;
	return CopyOne(source);
}

const AssetCopyContext::Paths& AssetCopyContext::MixedDependencies(const AssetStore& store)
{
	const auto* state = store.m_state.get();
	if (const auto found = m_mixedDependencies.find(state); found != m_mixedDependencies.end())
		return found->second;

	Paths mixed;
	if (!state->bundle.empty() && !store.SameDocument(m_destination))
	{
		// Literal includes depend on the relative layout of both endpoints.
		// Traverse in both directions so shared children and cycles get a single
		// layout, regardless of which resource the archive visits first.
		const auto bundle = state->root / state->bundle;
		const auto managed = [&](const std::filesystem::path& file) {
			const auto relative = file.lexically_relative(bundle);
			return !relative.empty() && *relative.begin() != "..";
		};
		std::unordered_map<std::filesystem::path, Paths> neighbors;
		std::vector<std::filesystem::path> pending;
		for (const auto& [parent, children] : state->dependencies)
		{
			const auto from = store.Bind(parent).Resolve();
			for (const auto& child : children)
			{
				const auto to = store.Bind(child).Resolve();
				neighbors[from].insert(to);
				neighbors[to].insert(from);
				if (managed(from) != managed(to)) pending.push_back(from);
			}
		}
		while (!pending.empty())
		{
			const auto file = std::move(pending.back());
			pending.pop_back();
			if (!mixed.insert(file).second) continue;
			const auto& adjacent = neighbors.at(file);
			pending.insert(pending.end(), adjacent.begin(), adjacent.end());
		}
	}
	return m_mixedDependencies.emplace(state, std::move(mixed)).first->second;
}

AssetPath AssetCopyContext::CopyOne(const AssetPath& source)
{
	const auto sourcePath = std::filesystem::weakly_canonical(source.Resolve());
	if (!std::filesystem::is_regular_file(sourcePath))
	{
		throw std::runtime_error("Referenced asset is unavailable: " + utf8Path(sourcePath));
	}
	const auto* mixedPaths = source.IsBound() ? &MixedDependencies(source.Store()) : nullptr;
	const bool mixed = mixedPaths && mixedPaths->contains(sourcePath);
	if (!m_strict && source.IsBound() && !mixed)
	{
		const auto inside = sourcePath.lexically_relative(m_destination.Root());
		const auto prefixRelative = m_prefix.empty() ? inside
			: inside.lexically_relative(std::filesystem::u8path(m_prefix));
		// Keep an authored tree rooted beside the document. A different
		// document's managed bundle, even in this directory, needs its own copy.
		const auto& bundle = source.m_store->bundle;
		const auto fromBundle = inside.lexically_relative(bundle);
		const bool managed = !bundle.empty() && !fromBundle.empty() && *fromBundle.begin() != "..";
		const bool authored = source.Store().Root() == m_destination.Root() && !managed
			&& !source.m_store->transient && !source.m_store->owner;
		if (!inside.empty() && *inside.begin() != ".."
		    && (authored || (!prefixRelative.empty() && *prefixRelative.begin() != "..")))
		{
			const auto key = "adopt:" + utf8GenericPath(sourcePath);
			if (const auto found = m_copied.find(key); found != m_copied.end())
				return found->second;
			auto target = m_destination.Bind(utf8GenericPath(inside));
			if (authored && std::filesystem::u8path(source.Path()).is_relative())
			{
				auto original = m_destination.Bind(source.Path());
				if (original.Resolve() == sourcePath) target = std::move(original);
			}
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
		std::vector<std::filesystem::path> missing;
		for (auto directory = parent; !std::filesystem::exists(directory);
		     directory = directory.parent_path())
			missing.push_back(directory);
		for (auto it = missing.rbegin(); it != missing.rend(); ++it)
			if (std::filesystem::create_directory(*it))
				m_createdDirectories.push_back(*it);
		for (int index = 1;; ++index)
		{
			const auto name = "source-" + std::to_string(index);
			const auto directory = destinationPath(m_destination,
				std::filesystem::u8path(m_prefix) / name);
			if (!std::filesystem::create_directory(directory)) continue;
			m_createdDirectories.push_back(directory);
			groupIt = m_groups.emplace(storeKey, name).first;
			break;
		}
	}
	const std::string& group = groupIt->second;
	std::filesystem::path subtree;
	if (source.IsBound())
	{
		const auto relative = sourcePath.lexically_relative(source.m_store->root);
		if (!relative.empty() && *relative.begin() != "..") subtree = relative;
		// Use one base per copy group: stripping the bundle on just some files
		// could alias a different file copied relative to the document root.
		if (mixed && subtree.empty())
			throw std::runtime_error("Cannot preserve dependency layout outside the store: " + utf8Path(sourcePath));
		if (mixedPaths->empty() && !source.m_store->bundle.empty() && !subtree.empty())
		{
			const auto managed = subtree.lexically_relative(source.m_store->bundle);
			if (!managed.empty() && *managed.begin() != "..") subtree = managed;
		}
	}
	if (subtree.empty())
	{
		std::string volume = utf8Path(sourcePath.root_name());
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
	std::vector<std::filesystem::path> missing;
	for (auto directory = targetPath.parent_path(); !std::filesystem::exists(directory);
	     directory = directory.parent_path())
		missing.push_back(directory);
	for (auto it = missing.rbegin(); it != missing.rend(); ++it)
		if (std::filesystem::create_directory(*it))
			m_createdDirectories.push_back(*it);
	project::detail::ProjectSaveIO defaults;
	auto& files = m_files ? *m_files : defaults;
	// Prepare the rollback entry before opening, but claim it only on exclusive creation.
	auto owned = targetPath;
	if (m_created.size() == m_created.capacity()) m_created.reserve(2 * m_created.size() + 1);
	std::unique_ptr<std::FILE, decltype(&std::fclose)> output(files.CreateOutput(targetPath), &std::fclose);
	if (!output) throw std::runtime_error("Cannot create asset: " + utf8Path(targetPath));
	m_created.push_back(std::move(owned));
	files.CopyFile(sourcePath, targetPath, output.get());
	if (std::fclose(output.release()) != 0)
		throw std::runtime_error("Cannot close asset: " + utf8Path(targetPath));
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
