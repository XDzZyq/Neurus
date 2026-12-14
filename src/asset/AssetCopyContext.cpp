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

// A literal include names a location, not a file identity. Keep directory
// aliases in the exported tree; only Resolve() authorizes the actual read.
std::filesystem::path layoutPath(const AssetPath& source)
{
	const auto authored = source.Store().Root() / std::filesystem::u8path(source.Path());
	const auto normalized = authored.lexically_normal();
	if (normalized != authored)
	{
		// The filesystem follows a symlink before processing '..'. A copied
		// directory cannot reproduce that traversal. Check each endpoint before
		// using its normalized spelling as a graph node or deduplication key.
		const auto resolved = source.Resolve();
		std::error_code error;
		if (std::filesystem::weakly_canonical(normalized, error) != resolved || error)
			throw std::runtime_error("Cannot copy asset '" + source.Description()
				+ "': normalizing its path changes the source. Use a direct path without symlink parent traversal.");
	}
	return normalized;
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
	m_exportStores.clear();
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
		{
			found->second.erase(child);
			if (found->second.empty()) m_destination.m_state->dependencies.erase(found);
		}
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
	m_exportStores.clear();
	m_external = {};
}

AssetPath AssetCopyContext::ExportSource(const AssetPath& path)
{
	if (path.empty()) return {};
	if (!path.IsBound())
	{
		// Newly selected files have no declaring document. Collect existing
		// files into managed storage; retain unresolved editable references.
		const auto file = path.Resolve();
		if (!m_strict && !std::filesystem::is_regular_file(file))
		{
			const auto authored = std::filesystem::u8path(path.Path());
			if (authored.is_absolute()) return path;
			// A new, unresolved relative reference is editable only in place.
			// Never reinterpret it against a different document directory.
			if (std::filesystem::canonical(std::filesystem::current_path()) == m_destination.Root()
			    && !std::filesystem::exists(file) && !std::filesystem::exists(m_destination.Root() / authored))
				return path;
			throw std::runtime_error("Cannot relocate missing relative asset: " + path.Description());
		}
		if (!m_external) m_external = AssetStore::Open(m_destination.Root(), AssetAccess::Project);
		return m_external.Bind(utf8GenericPath(std::filesystem::absolute(file)));
	}
	const auto& key = path.m_store;
	auto& snapshot = m_exportStores[key];
	if (!snapshot) snapshot = path.Store().ForDocument(key->bundle);
	return snapshot.Bind(path.Path());
}

AssetPath AssetCopyContext::Copy(const AssetPath& source)
{
	if (source.empty()) return source;
	const auto exported = ExportSource(source);
	if (!exported.IsBound()) return exported;
	return CopyOne(exported);
}

const AssetCopyContext::Layout& AssetCopyContext::DependencyLayout(const AssetStore& store)
{
	const auto* state = store.m_state.get();
	if (const auto found = m_mixedDependencies.find(state); found != m_mixedDependencies.end()
	    && found->second.revision == state->dependencyRevision)
		return found->second;

	Layout layout{state->dependencyRevision, {}, {}};
	if (!state->dependencies.empty())
	{
		// Literal includes depend on the relative layout of both endpoints.
		// Traverse in both directions so shared children and cycles get a single
		// layout, regardless of which resource the archive visits first.
		const auto bundle = state->root / state->bundle;
		const auto inside = [](const auto& file, const auto& directory) {
			const auto relative = file.lexically_relative(directory);
			return !relative.empty() && *relative.begin() != "..";
		};
		const bool relocating = !state->bundle.empty() && !store.SameDocument(m_destination);
		std::unordered_map<std::filesystem::path, Paths> neighbors;
		std::vector<std::filesystem::path> mixed, external;
		for (const auto& [parent, children] : state->dependencies)
		{
			const auto from = layoutPath(store.Bind(parent));
			for (const auto& child : children)
			{
				const auto to = layoutPath(store.Bind(child));
				neighbors[from].insert(to);
				neighbors[to].insert(from);
				if (relocating && inside(from, bundle) != inside(to, bundle)) mixed.push_back(from);
				if (state->packageRoot.empty() && (!inside(from, state->root) || !inside(to, state->root)))
					external.push_back(from);
			}
		}
		const auto collect = [&](auto& pending, Paths& files) {
			while (!pending.empty())
			{
				const auto file = std::move(pending.back());
				pending.pop_back();
				if (!files.insert(file).second) continue;
				const auto& adjacent = neighbors.at(file);
				pending.insert(pending.end(), adjacent.begin(), adjacent.end());
			}
		};
		collect(mixed, layout.mixed);
		collect(external, layout.external);
	}
	return m_mixedDependencies.insert_or_assign(state, std::move(layout)).first->second;
}

AssetPath AssetCopyContext::CopyOne(const AssetPath& source)
{
	const auto sourcePath = source.Resolve();
	const auto authoredPath = layoutPath(source);
	if (!std::filesystem::is_regular_file(sourcePath))
	{
		// A missing authored reference remains editable if its base does not
		// change. Never allow a missing managed file or import to pass through.
		if (!m_strict && source.Store().Root() == m_destination.Root()
		    && source.m_store->packageRoot.empty() && !source.m_store->bundle.empty()
		    && std::filesystem::u8path(source.Path()).is_relative())
		{
			const auto relative = sourcePath.lexically_relative(source.Store().Root() / source.m_store->bundle);
			const auto local = sourcePath.lexically_relative(m_destination.Root());
			if (!local.empty() && *local.begin() != ".." && !relative.empty()
			    && *relative.begin() == ".." && !std::filesystem::exists(sourcePath))
				return m_destination.Bind(source.Path());
		}
		throw std::runtime_error("Referenced asset is unavailable: " + source.Description() + " at " + utf8Path(sourcePath));
	}
	const auto& layout = DependencyLayout(source.Store());
	const bool external = source.m_store == m_external.m_state || layout.external.contains(authoredPath);
	if (!m_strict && !external && !layout.mixed.contains(authoredPath))
	{
		const auto inside = authoredPath.lexically_relative(m_destination.Root());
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
			const auto key = "adopt:" + utf8GenericPath(authoredPath);
			if (const auto found = m_copied.find(key); found != m_copied.end())
				return found->second;
			auto target = m_destination.Bind(utf8GenericPath(inside));
			if (authored && std::filesystem::u8path(source.Path()).is_relative())
			{
				auto original = m_destination.Bind(source.Path());
				if (original.Resolve() == sourcePath) target = std::move(original);
			}
			if (target.Resolve() != sourcePath)
				throw std::runtime_error("Cannot preserve authored asset location: " + source.Description());
			m_copied.emplace(key, target);
			const auto found = source.m_store->dependencies.find(source.m_path);
			if (found != source.m_store->dependencies.end())
				for (const auto& child : std::vector<std::string>(found->second.begin(), found->second.end()))
				{
					const auto copied = CopyOne(AssetPath(source.m_store, child));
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
	if (!external)
	{
		const auto& root = source.m_store->packageRoot.empty() ? source.m_store->root : source.m_store->packageRoot;
		const auto relative = authoredPath.lexically_relative(root);
		if (!relative.empty() && *relative.begin() != "..") subtree = relative;
		// Use one base per copy group: stripping the bundle on just some files
		// could alias a different file copied relative to the document root.
		if (layout.mixed.empty() && !source.m_store->bundle.empty() && !subtree.empty())
		{
			const auto managed = subtree.lexically_relative(source.m_store->bundle);
			if (!managed.empty() && *managed.begin() != "..") subtree = managed;
		}
	}
	if (subtree.empty())
	{
		std::string volume = utf8Path(authoredPath.root_name());
		for (char& character : volume)
			if (!std::isalnum(static_cast<unsigned char>(character))) character = '_';
		if (volume.empty()) volume = "root";
		subtree = std::filesystem::path("external") / volume / authoredPath.relative_path();
	}
	const auto key = group + ":" + utf8GenericPath(authoredPath);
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
