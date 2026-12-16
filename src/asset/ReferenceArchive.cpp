#include "asset/ReferenceArchive.hpp"

#include "asset/AssetCopyContext.hpp"
#include "asset/ResourceInputArchive.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/ResourceOutputArchive.hpp"
#include "asset/ResourceType.hpp"
#include "asset/PublishedAssetFields.hpp"
#include "asset/data/ShaderData.hpp"
#include "core/IResourceLookup.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

namespace neurus {
namespace detail {

std::string EncodeReferenceBytes(const std::string& bytes)
{
	static constexpr char digits[] = "0123456789abcdef";
	if (bytes.size() > bytes.max_size() / 2)
		throw std::length_error("Reference file is too large to encode");
	std::string encoded;
	encoded.reserve(bytes.size() * 2);
	for (const unsigned char byte : bytes)
	{
		encoded.push_back(digits[byte >> 4]);
		encoded.push_back(digits[byte & 15]);
	}
	return encoded;
}

std::string DecodeReferenceBytes(const std::string& encoded, std::uint64_t size)
{
	if (size > std::numeric_limits<std::size_t>::max() / 2 ||
		encoded.size() != static_cast<std::size_t>(size) * 2)
		throw std::invalid_argument("Reference file encoding has an invalid length");
	const auto nibble = [](char digit) -> unsigned char {
		if (digit >= '0' && digit <= '9') return static_cast<unsigned char>(digit - '0');
		if (digit >= 'a' && digit <= 'f') return static_cast<unsigned char>(digit - 'a' + 10);
		throw std::invalid_argument("Reference file encoding contains a non-hex digit");
	};
	std::string bytes;
	bytes.reserve(static_cast<std::size_t>(size));
	for (std::size_t index = 0; index < encoded.size(); index += 2)
		bytes.push_back(static_cast<char>((nibble(encoded[index]) << 4) | nibble(encoded[index + 1])));
	return bytes;
}

} // namespace detail
namespace {

std::filesystem::path checkedPath(const std::string& path)
{
	if (path.empty() || path.find('\0') != std::string::npos)
		throw std::invalid_argument("Reference archive has an invalid file path");
	const auto file = Utf8AssetPath(path);
	if (file.is_absolute() || file.has_root_name() || file.has_root_directory() ||
		file.lexically_normal() != file ||
		std::any_of(file.begin(), file.end(), [](const auto& part) { return part == "." || part == ".."; }))
		throw std::invalid_argument("Reference archive file escapes its owned store");
	return file;
}

std::string utf8(const std::filesystem::path& path)
{
	const auto bytes = path.generic_u8string();
	return {bytes.begin(), bytes.end()};
}

void validate(const ReferenceArchive& archive)
{
	if (archive.rootUid <= 0 || archive.uids.empty())
		throw std::invalid_argument("Reference archive has no root");
	std::set<int> ids;
	for (const int uid : archive.uids)
		if (uid <= 0 || !ids.insert(uid).second)
			throw std::invalid_argument("Reference archive contains duplicate or invalid UIDs");
	if (!ids.contains(archive.rootUid) || archive.records.size() != ids.size())
		throw std::invalid_argument("Reference archive records do not match its closure");
	std::set<std::string> paths;
	for (const auto& file : archive.files)
	{
		checkedPath(file.path);
		if (!paths.insert(file.path).second)
			throw std::invalid_argument("Duplicate reference archive file");
	}
	for (const auto& path : paths)
	{
		auto parent = Utf8AssetPath(path).parent_path();
		while (!parent.empty())
		{
			if (paths.contains(utf8(parent)))
				throw std::invalid_argument("Reference archive file overlaps a directory");
			parent = parent.parent_path();
		}
	}
	for (const auto& [parent, children] : archive.dependencies)
	{
		if (!paths.contains(parent)) throw std::invalid_argument("Missing reference dependency parent");
		for (const auto& child : children)
			if (!paths.contains(child)) throw std::invalid_argument("Missing reference dependency file");
	}
	std::set<int> records;
	for (const auto& record : archive.records)
	{
		const auto* type = ResourceTypeRegistration::Find(record.type);
		if (!ids.contains(record.uid) || !records.insert(record.uid).second ||
			!type || record.body.empty())
			throw std::invalid_argument("Invalid reference archive resource record");
		if (!type->StoredAssets) continue;
		const auto body = nlohmann::ordered_json::parse(record.body);
		for (const auto& [slot, path] : type->StoredAssets(body.at("data")))
			if (!path.empty() && !paths.contains(utf8(checkedPath(path))))
				throw std::invalid_argument("Reference archive asset slot is not an owned file: " + slot);
	}
}

AssetStore materialize(const ReferenceArchive& archive)
{
	const auto store = AssetStore::CreateTransient();
	for (const auto& file : archive.files)
	{
		const auto path = store.Root() / checkedPath(file.path);
		std::filesystem::create_directories(path.parent_path());
		std::ofstream output(path, std::ios::binary | std::ios::trunc);
		output.write(file.contents.data(), static_cast<std::streamsize>(file.contents.size()));
		output.flush();
		if (!output) throw std::runtime_error("Cannot materialize reference archive file");
	}
	store.RestoreDependencies(archive.dependencies);
	return store;
}

} // namespace

namespace {
ReferenceArchive capture(const ResourceManager& resources, int rootUid,
	const std::vector<int>& uids, bool externalRoot)
{
	ReferenceArchive archive;
	archive.rootUid = rootUid;
	archive.uids = uids;
	const auto store = AssetStore::CreateTransient();
	AssetCopyContext copies(store, {}, true);
	for (const int uid : uids)
	{
		if (!resources.Contains(uid) || (!resources.ExternalId(uid).empty() &&
			!(externalRoot && uid == rootUid)))
			throw std::invalid_argument("Reference capture requires local owned UIDs");
		const auto object = resources.Get(uid);
		if (!object) throw std::runtime_error("Missing reference closure UID " + std::to_string(uid));
		const auto* resource = object.get();
		const auto* type = ResourceTypeRegistration::Find(typeid(*resource));
		if (!type) throw std::invalid_argument("Unregistered reference closure type");
		std::ostringstream stream;
		{
			ResourceOutputArchive output(stream, &copies);
			if (const auto* shader = dynamic_cast<const ShaderData*>(object.get()))
				shader->PrepareSourceExport(output);
			type->WriteBody(output, *object);
		}
		std::string name = resources.RegisteredName(uid);
		if (name.empty() && !type->name_field.empty()) name = type->ReadName(*object);
		archive.records.push_back({uid, type->name, std::move(name), stream.str()});
	}
	if (std::find(uids.begin(), uids.end(), rootUid) == uids.end())
		throw std::invalid_argument("Reference capture root is outside its closure");
	for (const auto& entry : std::filesystem::recursive_directory_iterator(store.Root()))
	{
		if (entry.is_symlink()) throw std::invalid_argument("Reference capture contains a link");
		if (!entry.is_regular_file()) continue;
		const auto relative = utf8(entry.path().lexically_relative(store.Root()));
		checkedPath(relative);
		std::ifstream input(entry.path(), std::ios::binary);
		if (!input) throw std::runtime_error("Cannot read reference archive file");
		archive.files.push_back({relative,
			std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>{})});
		if (input.bad()) throw std::runtime_error("Cannot read reference archive file");
	}
	archive.dependencies = store.Dependencies();
	validate(archive);
	copies.Commit();
	return archive;
}

class TracedLookup final : public IResourceResolver
{
public:
	TracedLookup(const ResourceManager& pool, std::vector<int>& references)
		: m_pool(pool), m_references(references) {}
	std::shared_ptr<UID> Get(int uid) const override
	{
		if (!m_pool.Contains(uid))
			throw std::invalid_argument("Reference body uses an unowned dependency UID");
		m_references.push_back(uid);
		auto value = m_pool.Get(uid);
		if (!value) throw std::invalid_argument("Reference body uses an unavailable dependency UID");
		return value;
	}
private:
	const ResourceManager& m_pool;
	std::vector<int>& m_references;
};

class CanonicalLookup final : public IResourceResolver
{
public:
	CanonicalLookup(const ResourceManager& pool, const std::map<int, int>& mapping)
		: m_pool(pool), m_mapping(mapping) {}
	std::shared_ptr<UID> Get(int uid) const override
	{
		const auto found = m_mapping.find(uid);
		if (found == m_mapping.end())
			throw std::invalid_argument("Reference body uses an unowned dependency UID");
		auto value = m_pool.Get(found->second);
		if (!value) throw std::invalid_argument("Reference body uses an unavailable dependency UID");
		return value;
	}
private:
	const ResourceManager& m_pool;
	const std::map<int, int>& m_mapping;
};

struct ArchivedPool
{
	ResourceManager resources;
	std::map<int, std::vector<int>> edges;
	AssetStore store;

	ArchivedPool(const ReferenceArchive& archive)
		: store(materialize(archive))
	{
		for (const auto& record : archive.records)
		{
			const auto* type = ResourceTypeRegistration::Find(record.type);
			const auto body = std::make_shared<const std::string>(record.body);
			resources.RegisterDeferred(record.uid, type->type, type->Create, {},
				[this, type, body, source = record.uid](UID& object) {
					std::istringstream stream(*body);
					TracedLookup lookup(resources, edges[source]);
					ResourceInputArchive input(stream, lookup, store);
					type->ReadBody(input, object);
					return IsUsableResource(object);
				});
			if (!record.name.empty()) resources.SetName(record.uid, record.name);
		}
	}
};

// Follow typed resolver requests from the root, not registration order or
// destination-assigned names. Reading occurs only in isolated pools.
std::map<int, int> referenceMapping(ArchivedPool& current, ArchivedPool& saved,
	const ReferenceArchive& source, const ReferenceArchive& history)
{
	std::map<int, int> mapping;
	std::set<int> matched;
	const auto visit = [&](int uid, int historical, const auto& self) -> void {
		if (const auto found = mapping.find(uid); found != mapping.end())
		{
			if (found->second != historical)
				throw std::invalid_argument("Reference alias differs from history");
			return;
		}
		if (!matched.insert(historical).second ||
			source.uids.end() == std::find(source.uids.begin(), source.uids.end(), uid) ||
			history.uids.end() == std::find(history.uids.begin(), history.uids.end(), historical) ||
			current.resources.RegisteredTypeName(uid) != saved.resources.RegisteredTypeName(historical))
			throw std::invalid_argument("Reference dependency differs from history");
		mapping.emplace(uid, historical);
		if (!current.resources.Get(uid) || !saved.resources.Get(historical))
			throw std::invalid_argument("Reference dependency is unavailable");
		const auto& children = current.edges[uid];
		const auto& historicalChildren = saved.edges[historical];
		if (children.size() != historicalChildren.size())
			throw std::invalid_argument("Reference dependency traversal differs from history");
		for (size_t i = 0; i < children.size(); ++i)
			self(children[i], historicalChildren[i], self);
	};
	visit(source.rootUid, history.rootUid, visit);
	if (mapping.size() != source.uids.size() || matched.size() != history.uids.size())
		throw std::invalid_argument("Reference closure contains unvisited dependencies");
	return mapping;
}

// Compare a freshly demanded closure against history before changing any UID
// or external identity. Map roots by owned UID and registered field, then map
// include children by their relative position to their respective parents.
std::vector<int> matchedClosure(const ReferenceArchive& current, const ReferenceArchive& saved)
{
	using Json = nlohmann::ordered_json;
	if (current.rootUid != saved.rootUid || current.uids.size() != saved.uids.size() ||
		current.records.size() != saved.records.size() ||
		current.files.size() != saved.files.size())
		throw std::invalid_argument("Materialized reference differs from archived closure");
	ArchivedPool currentPool(current), savedPool(saved);
	const auto uidMap = referenceMapping(currentPool, savedPool, current, saved);
	std::map<std::string, std::string> fileMap;
	std::set<std::string> matchedFiles;
	const auto mapFile = [&](const std::string& source, const std::string& target,
		const auto& self) -> void
	{
		if (const auto found = fileMap.find(source); found != fileMap.end())
		{
			if (found->second != target)
				throw std::invalid_argument("Reference asset layout differs from history");
			return;
		}
		const auto currentFile = std::find_if(current.files.begin(), current.files.end(),
			[&](const auto& file) { return file.path == source; });
		const auto savedFile = std::find_if(saved.files.begin(), saved.files.end(),
			[&](const auto& file) { return file.path == target; });
		if (currentFile == current.files.end() || savedFile == saved.files.end() ||
			currentFile->contents != savedFile->contents || !matchedFiles.insert(target).second)
			throw std::invalid_argument("Reference asset bytes or ownership differ from history");
		fileMap.emplace(source, target);
		const auto sourceEdges = current.dependencies.find(source);
		const auto targetEdges = saved.dependencies.find(target);
		const auto empty = std::vector<std::string>{};
		const auto& children = sourceEdges == current.dependencies.end() ? empty : sourceEdges->second;
		const auto& oldChildren = targetEdges == saved.dependencies.end() ? empty : targetEdges->second;
		if (children.size() != oldChildren.size())
			throw std::invalid_argument("Reference asset dependencies differ from history");
		std::map<std::filesystem::path, std::string> relativeChildren;
		for (const auto& child : oldChildren)
		{
			const auto relative = Utf8AssetPath(child).lexically_relative(
				Utf8AssetPath(target).parent_path());
			if (relative.empty() || relative.is_absolute() || !relativeChildren.emplace(relative, child).second)
				throw std::invalid_argument("Reference asset include layout differs from history");
		}
		for (const auto& child : children)
		{
			const auto relative = Utf8AssetPath(child).lexically_relative(
				Utf8AssetPath(source).parent_path());
			const auto found = relativeChildren.find(relative);
			if (found == relativeChildren.end())
				throw std::invalid_argument("Reference asset include layout differs from history");
			self(child, found->second, self);
		}
	};
	const auto relativeAsset = [](const AssetPath& path, const AssetStore& store) {
		const auto resolved = path.Resolve().lexically_relative(store.Root());
		if (resolved.empty() || resolved.is_absolute() || *resolved.begin() == "..")
			throw std::invalid_argument("Reference body uses an unowned asset");
		return utf8(resolved);
	};
	for (const auto& [uid, historical] : uidMap)
	{
		const auto* type = ResourceTypeRegistration::Find(currentPool.resources.RegisteredTypeName(uid));
		const auto source = currentPool.resources.Get(uid);
		const auto target = savedPool.resources.Get(historical);
		if (!type || !source || !target)
			throw std::invalid_argument("Reference asset owner is unavailable");
		const auto currentSlots = detail::SourceAssetFields(*type, *source);
		const auto savedSlots = detail::SourceAssetFields(*type, *target);
		if (currentSlots.size() != savedSlots.size())
			throw std::invalid_argument("Reference asset slots differ from history");
		for (const auto& [slot, path] : currentSlots)
		{
			const auto found = savedSlots.find(slot);
			if (found == savedSlots.end() || path.empty() != found->second.empty())
				throw std::invalid_argument("Reference asset slots differ from history");
			if (!path.empty()) mapFile(relativeAsset(path, currentPool.store),
				relativeAsset(found->second, savedPool.store), mapFile);
		}
	}
	if (fileMap.size() != current.files.size() || matchedFiles.size() != saved.files.size())
		throw std::invalid_argument("Reference closure contains unmapped owned files");
	AssetDependencies remappedDependencies;
	for (const auto& [parent, children] : current.dependencies)
	{
		auto& mapped = remappedDependencies[fileMap.at(parent)];
		for (const auto& child : children) mapped.push_back(fileMap.at(child));
		std::sort(mapped.begin(), mapped.end());
	}
	AssetDependencies oldDependencies = saved.dependencies;
	for (auto& [parent, children] : oldDependencies) std::sort(children.begin(), children.end());
	if (remappedDependencies != oldDependencies)
		throw std::invalid_argument("Reference asset dependencies differ from history");
	const auto normalizePaths = [&](Json& json, const auto& self) -> void {
		if (json.is_array())
		{
			for (auto& value : json) self(value, self);
			return;
		}
		if (!json.is_object()) return;
		for (auto it = json.begin(); it != json.end(); ++it)
		{
			auto& value = it.value();
			if (value.is_string())
			{
				const auto path = Utf8AssetPath(value.get<std::string>());
				if (path.is_absolute())
				{
					const auto relative = path.lexically_relative(currentPool.store.Root());
					if (!relative.empty() && *relative.begin() != "..")
					{
						const auto mapped = fileMap.find(utf8(relative));
						if (mapped == fileMap.end())
							throw std::invalid_argument("Reference body uses an unowned asset");
						// Match the resolved native path written by ResourceOutputArchive, not the generic file key.
						const auto resolved = savedPool.store.Bind(mapped->second).Resolve().u8string();
						value = std::string(resolved.begin(), resolved.end());
					}
				}
			}
			else self(value, self);
		}
	};
	const auto findRecord = [](const ReferenceArchive& archive, int uid) -> const ReferenceRecord& {
		const auto found = std::find_if(archive.records.begin(), archive.records.end(),
			[&](const auto& record) { return record.uid == uid; });
		if (found == archive.records.end()) throw std::invalid_argument("Missing archived reference record");
		return *found;
	};
	for (const auto& record : current.records)
	{
		const auto& old = findRecord(saved, uidMap.at(record.uid));
		if (record.type != old.type)
			throw std::invalid_argument("Reference resource type differs from history");
		const auto* type = ResourceTypeRegistration::Find(record.type);
		const auto historical = savedPool.resources.Get(old.uid);
		if (!historical) throw std::invalid_argument("Archived reference resource is unavailable");
		auto canonical = type->Create();
		{
			std::istringstream stream(record.body);
			CanonicalLookup lookup(savedPool.resources, uidMap);
			ResourceInputArchive input(stream, lookup, currentPool.store, true);
			type->ReadBody(input, *canonical);
		}
		// The destination pool assigns display labels independently of provider
		// identities. Normalize only the registered name field, never arbitrary
		// authored strings in resource bodies.
		if (!type->name_field.empty())
			WriteResourceName(*canonical, type->ReadName(*historical));
		std::ostringstream actual, expected;
		{
			ResourceOutputArchive output(actual, nullptr);
			type->WriteBody(output, *canonical);
		}
		{
			ResourceOutputArchive output(expected, nullptr);
			type->WriteBody(output, *historical);
		}
		auto body = Json::parse(actual.str());
		normalizePaths(body, normalizePaths);
		if (body != Json::parse(expected.str()))
			throw std::invalid_argument("Reference resource body differs from history: " + record.type);
	}
	std::vector<int> reordered;
	reordered.reserve(current.uids.size());
	for (const int oldUid : saved.uids)
	{
		const auto match = std::find_if(uidMap.begin(), uidMap.end(),
			[&](const auto& pair) { return pair.second == oldUid; });
		if (match == uidMap.end()) throw std::invalid_argument("Missing historical reference dependency");
		reordered.push_back(match->first);
	}
	return reordered;
}
} // namespace

ReferenceArchive CaptureReference(const ResourceManager& resources, int rootUid,
	const std::vector<int>& uids)
{
	return capture(resources, rootUid, uids, false);
}

ReferenceArchive CaptureLocalization(const ResourceManager& resources, int rootUid)
{
	if (resources.ExternalId(rootUid).empty() || !resources.GetLive(rootUid))
		throw std::invalid_argument("Localization requires a materialized external root");
	const auto uids = resources.ReferenceClosureUids(rootUid);
	if (uids.empty())
		throw std::invalid_argument("Localization requires a destination-owned reference closure");
	for (const int uid : uids)
		if (uid != rootUid && !resources.IsTransientDependency(uid))
			throw std::invalid_argument("Localization closure has an unowned dependency");
	return capture(resources, rootUid, uids, true);
}

void ApplyLocalization(ResourceManager& resources, const ReferenceArchive& archive,
	const std::string& qualifiedId, bool local, bool restoreDeferred)
{
	validate(archive);
	if (!ResourceManager::IsQualifiedExternalId(qualifiedId))
		throw std::invalid_argument("Invalid localization qualified ID");
	if (restoreDeferred)
	{
		if (local || resources.ExternalId(archive.rootUid) != qualifiedId)
			throw std::invalid_argument("Cannot defer a localized or unrelated resource");
		const auto current = resources.ReferenceClosureUids(archive.rootUid);
		if (!current.empty() && current != archive.uids)
			throw std::invalid_argument("Cannot defer a different reference closure");
		resources.ResetReferenceToDeferred(archive.rootUid);
		return;
	}
	const auto existing = resources.ReferenceClosureUids(archive.rootUid);
	if (local && !existing.empty() && resources.ExternalId(archive.rootUid) == qualifiedId)
	{
		// Capture has no effect on the live pool or its assets. Reject changed
		// resources before rekeying even when their current UIDs already match.
		const auto matched = matchedClosure(CaptureLocalization(resources, archive.rootUid), archive);
		for (size_t i = 0; i < matched.size(); ++i)
			if (matched[i] != archive.uids[i] && resources.Contains(archive.uids[i]) &&
				std::find(existing.begin(), existing.end(), archive.uids[i]) == existing.end())
				throw std::invalid_argument("Historical reference UID is occupied");
		if (existing != archive.uids || matched != existing)
			resources.RekeyReferenceClosure(archive.rootUid, archive.uids, matched);
		std::vector<std::pair<int, std::string>> labels;
		for (const auto& record : archive.records)
			if (!record.name.empty()) labels.emplace_back(record.uid, record.name);
		resources.RestoreReferenceNames(archive.rootUid, labels);
	}
	if (!resources.ReferenceClosureUids(archive.rootUid).empty() &&
		resources.ReferenceClosureUids(archive.rootUid) == archive.uids)
	{
		for (const auto& record : archive.records)
			if (resources.RegisteredTypeName(record.uid) != record.type || !resources.GetLive(record.uid))
				throw std::invalid_argument("Localization closure UID has a different type or is not materialized");
		if (local && resources.ExternalId(archive.rootUid) == qualifiedId)
			resources.SetExternalIdentity(archive.rootUid, {});
		else if (!local && resources.ExternalId(archive.rootUid).empty())
			resources.SetExternalIdentity(archive.rootUid, qualifiedId);
		else if (resources.ExternalId(archive.rootUid) != (local ? "" : qualifiedId))
			throw std::invalid_argument("Localization root has a different external identity");
		return;
	}
	if (!local)
	{
		if (resources.Contains(archive.rootUid))
		{
			if (!resources.ExternalId(archive.rootUid).empty())
				throw std::invalid_argument("Cannot restore reference over an unrelated external root");
			if (!existing.empty() && existing != archive.uids)
				throw std::invalid_argument("Cannot restore reference over a different local closure");
			for (const auto& record : archive.records)
				if (!resources.Contains(record.uid) || resources.RegisteredTypeName(record.uid) != record.type)
					throw std::invalid_argument("Local closure type differs from archived reference");
			// Ordinary saved local records may still be deferred after reopen. Load
			// every exact UID before marking; no external provider is involved.
			for (const int uid : archive.uids)
				if (!resources.Get(uid))
					throw std::invalid_argument("Cannot materialize archived local reference UID");
			resources.SetExternalIdentity(archive.rootUid, qualifiedId);
			try { resources.MarkReferenceClosure(archive.rootUid, qualifiedId, archive.uids); }
			catch (...) { resources.SetExternalIdentity(archive.rootUid, {}); throw; }
			return;
		}
		RestoreReference(resources, archive, qualifiedId);
		return;
	}
	if (resources.ExternalId(archive.rootUid) != qualifiedId)
		throw std::invalid_argument("Localization root is not the requested external resource");
	if (resources.GetLive(archive.rootUid))
		throw std::invalid_argument("Cannot replace a live reference with a different localization closure");
	const auto* rootType = ResourceTypeRegistration::Find(resources.RegisteredTypeName(archive.rootUid));
	const auto savedType = std::find_if(archive.records.begin(), archive.records.end(),
		[&](const auto& record) { return record.uid == archive.rootUid; });
	if (!rootType || savedType == archive.records.end() || rootType->name != savedType->type)
		throw std::invalid_argument("Deferred localization root type differs from archived type");
	for (const int uid : archive.uids)
		if (uid != archive.rootUid && resources.Contains(uid))
			throw std::invalid_argument("Archived localization dependency UID is occupied");
	// Validate every archived body and owned file before changing the deferred
	// root; the isolated pool never consults a provider.
	{
		ResourceManager probe;
		RestoreReference(probe, archive, qualifiedId);
	}
	const auto name = resources.RegisteredName(archive.rootUid);
	if (!resources.Remove(archive.rootUid)) throw std::runtime_error("Cannot replace deferred reference");
	try
	{
		RestoreReference(resources, archive, qualifiedId);
		resources.SetExternalIdentity(archive.rootUid, {});
	}
	catch (...)
	{
		if (resources.Contains(archive.rootUid)) resources.Remove(archive.rootUid);
		resources.RegisterExternal(archive.rootUid, rootType->type, qualifiedId);
		if (!name.empty()) resources.SetName(archive.rootUid, name);
		throw;
	}
}

namespace {
void restoreOwned(ResourceManager& resources, const ReferenceArchive& archive,
	const std::string& qualifiedId)
{
	validate(archive);
	if (!qualifiedId.empty() && !ResourceManager::IsQualifiedExternalId(qualifiedId))
		throw std::invalid_argument("Invalid reference qualified ID");
	for (const int uid : archive.uids)
		if (resources.Contains(uid))
			throw std::invalid_argument("Reference UID already exists: " + std::to_string(uid));
	const auto store = materialize(archive);
	std::vector<int> registered;
	try
	{
		for (const auto& record : archive.records)
		{
			const auto* type = ResourceTypeRegistration::Find(record.type);
			const auto body = std::make_shared<const std::string>(record.body);
			resources.RegisterDeferred(record.uid, type->type, type->Create, {},
				[&resources, type, body, store, uid = record.uid](UID& object) {
					std::istringstream stream(*body);
					ResourceInputArchive input(stream, resources, store);
					type->ReadBody(input, object);
					if (const auto name = resources.RegisteredName(uid); !name.empty())
						WriteResourceName(object, name);
					return IsUsableResource(object);
				});
			registered.push_back(record.uid);
			if (!record.name.empty()) resources.SetName(record.uid, record.name);
		}
		for (const int uid : archive.uids)
			if (!resources.Get(uid))
				throw std::runtime_error("Cannot restore reference closure UID " + std::to_string(uid));
		if (!qualifiedId.empty())
		{
			resources.SetExternalIdentity(archive.rootUid, qualifiedId);
			resources.MarkReferenceClosure(archive.rootUid, qualifiedId, archive.uids);
			std::vector<std::pair<int, std::string>> labels;
			for (const auto& record : archive.records)
				if (!record.name.empty()) labels.emplace_back(record.uid, record.name);
			resources.RestoreReferenceNames(archive.rootUid, labels);
		}
	}
	catch (...)
	{
		if (resources.Contains(archive.rootUid) && !resources.ReferenceClosureUids(archive.rootUid).empty())
			resources.Remove(archive.rootUid);
		else for (auto it = registered.rbegin(); it != registered.rend(); ++it)
			if (resources.Contains(*it)) resources.Remove(*it);
		throw;
	}
}
} // namespace

void RestoreReference(ResourceManager& resources, const ReferenceArchive& archive,
	const std::string& qualifiedId)
{
	if (!ResourceManager::IsQualifiedExternalId(qualifiedId))
		throw std::invalid_argument("Invalid reference qualified ID");
	restoreOwned(resources, archive, qualifiedId);
}

void RestoreLocalAsset(ResourceManager& resources, const ReferenceArchive& archive)
{
	restoreOwned(resources, archive, {});
}

void RemoveLocalAsset(ResourceManager& resources, const ReferenceArchive& archive)
{
	for (const auto& record : archive.records)
		if (resources.RegisteredTypeName(record.uid) != record.type)
			throw std::invalid_argument("Local asset UID " + std::to_string(record.uid) +
				" differs from archived resource type");
	validate(archive);
	resources.PreflightLocalRemoval(archive.uids);
	for (auto it = archive.uids.rbegin(); it != archive.uids.rend(); ++it)
		if (!resources.Remove(*it))
			throw std::runtime_error("Cannot remove local asset UID " + std::to_string(*it));
}

void RemoveReference(ResourceManager& resources, int rootUid)
{
	if (resources.Contains(rootUid)) resources.PreflightReferenceRemoval(rootUid);
	if (!resources.Contains(rootUid) || !resources.Remove(rootUid))
		throw std::invalid_argument("Cannot remove reference root UID " + std::to_string(rootUid));
}

} // namespace neurus
