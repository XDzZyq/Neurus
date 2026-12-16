#include "asset/PinnedResourceSession.hpp"

#include "asset/Project.hpp"
#include "asset/AssetCopyContext.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/ResourceImport.hpp"
#include "asset/ResourceInputArchive.hpp"
#include "asset/ResourceOutputArchive.hpp"
#include "asset/ResourceType.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/components/ExportComponent.hpp"
#include "asset/components/ResourceComponent.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>
#include <utility>

namespace neurus {

struct PinnedResourceSession::State
{
	std::map<std::string, PinnedResourceDocument> documents;
	std::map<std::string, PinnedResourceExport> exports;
	std::map<std::string, std::shared_ptr<ResourceManager>> pools;
	std::vector<std::string> chain;
	std::set<std::pair<std::string, int>> resolving;
};

PinnedResourceSession::PinnedResourceSession(std::vector<PinnedResourceDocument> documents,
	std::vector<PinnedResourceExport> exports) : m_state(std::make_shared<State>())
{
	for (auto& document : documents)
	{
		const auto key = document.revision;
		if (!m_state->documents.emplace(key, std::move(document)).second)
			throw std::invalid_argument("Duplicate pinned document revision");
	}
	for (auto& entry : exports)
	{
		const auto key = entry.qualifiedId;
		if (!m_state->exports.emplace(key, std::move(entry)).second)
			throw std::invalid_argument("Duplicate pinned export ID");
	}
}

std::shared_ptr<ResourceManager> PinnedResourceSession::DocumentPool(const std::string& revision)
{
	if (const auto found = m_state->pools.find(revision); found != m_state->pools.end())
		return found->second;
	const auto document = m_state->documents.find(revision);
	if (document == m_state->documents.end() || !document->second.snapshot || !document->second.path.IsBound())
		throw ExternalResolutionError("Pinned source document is unavailable: " + revision);
	auto pool = std::make_shared<ResourceManager>();
	std::weak_ptr<PinnedResourceSession> weak = shared_from_this();
	pool->SetExternalResolver([weak](int uid, std::type_index type, const std::string& qualifiedId) {
		const auto session = weak.lock();
		if (!session) throw ExternalResolutionError("Pinned source session expired: " + qualifiedId);
		return session->Resolve(uid, type, qualifiedId);
	});
	pool->SetImportSourceLookup([weak, pool = std::weak_ptr<ResourceManager>(pool)](int uid) {
		const auto session = weak.lock();
		const auto source = pool.lock();
		if (!session || !source) throw ExternalResolutionError("Pinned source session expired");
		return session->Canonical(*source, uid);
	});
	project::ExportComponent exports(*pool);
	project::Project project;
	project.Register<project::ResourceComponent>(*pool);
	project.Register<project::ExportComponent>(exports);
	project.Load(document->second.path, *document->second.snapshot);
	// Validate the immutable catalog index against the ordinary project exports.
	for (const auto& [id, entry] : m_state->exports)
	{
		if (entry.revision != revision) continue;
		const auto separator = entry.qualifiedId.find(':');
		if (separator == std::string::npos || std::none_of(exports.Entries().begin(), exports.Entries().end(),
			[&](const auto& value) { return entry.qualifiedId.substr(separator + 1) == value.id &&
				entry.uid == value.uid && entry.type == value.type; }))
			throw ExternalResolutionError("Pinned export is absent from source document: " + entry.qualifiedId);
	}
	m_state->pools.emplace(revision, pool);
	return pool;
}

void PinnedResourceSession::ValidateDocument(const std::string& revision)
{
	// Project loads ResourceComponent and ExportComponent structurally from the
	// immutable snapshot; registered resource bodies remain deferred.
	(void)DocumentPool(revision);
}

PinnedResourceSession::Root PinnedResourceSession::Open(const std::string& qualifiedId,
	const std::string& expectedType)
{
	const auto found = m_state->exports.find(qualifiedId);
	if (found == m_state->exports.end()) throw ExternalResolutionError("Plugin export is unavailable: " + qualifiedId);
	const auto& entry = found->second;
	if (!expectedType.empty() && entry.type != expectedType && !(expectedType == "shader" &&
		(entry.type == "neurus::ComputeShader" || entry.type == "neurus::RenderShader")))
		throw ExternalResolutionError("Plugin export has incompatible type: " + qualifiedId);
	const auto pool = DocumentPool(entry.revision);
	const auto key = std::pair{entry.revision, entry.uid};
	if (!m_state->resolving.insert(key).second)
		throw ExternalResolutionError(qualifiedId + ": cyclic external resource dependency");
	m_state->chain.push_back(qualifiedId);
	try
	{
		if (!pool->Get(entry.uid))
			throw ExternalResolutionError(qualifiedId + ": source resource is unavailable");
	}
	catch (const std::exception& error)
	{
		const std::string message = error.what();
		m_state->chain.pop_back();
		m_state->resolving.erase(key);
		if (dynamic_cast<const ExternalResolutionError*>(&error)) throw;
		throw ExternalResolutionError(qualifiedId + ": " + message);
	}
	m_state->chain.pop_back();
	m_state->resolving.erase(key);
	return {pool, entry.uid, entry.type};
}

void PinnedResourceSession::Bind(ResourceManager& resources)
{
	std::weak_ptr<PinnedResourceSession> weak = shared_from_this();
	resources.SetExternalResolver([weak](int uid, std::type_index type, const std::string& qualifiedId) {
		const auto session = weak.lock();
		if (!session) throw ExternalResolutionError("Pinned source session expired: " + qualifiedId);
		return session->Resolve(uid, type, qualifiedId);
	});
	resources.SetImportSourceLookup([weak, &resources](int uid) {
		const auto session = weak.lock();
		if (!session) throw ExternalResolutionError("Pinned source session expired");
		if (resources.ExternalId(uid).empty()) return ResourceImportSource{{}, uid};
		return session->Canonical(resources, uid);
	});
	resources.SetExternalClosureResolver([weak](ResourceManager& destination, int,
		std::type_index type, const std::string& qualifiedId) -> ResourceManager::ExternalClosure {
		const auto session = weak.lock();
		if (!session) throw ExternalResolutionError("Pinned source session expired: " + qualifiedId);
		const auto* registered = ResourceTypeRegistration::Find(type);
		if (!registered) throw ExternalResolutionError("Unknown reference type: " + qualifiedId);
		const auto source = session->Open(qualifiedId, registered->name);
		auto closure = ImportResourceClosure(destination, *source.resources, source.uid,
			[session](const ResourceManager& pool, int uid) { return session->Canonical(pool, uid); });
		return {std::move(closure.root), std::move(closure.createdUids)};
	});
}

ResourceImportSource PinnedResourceSession::Canonical(const ResourceManager& source, int uid)
{
	const auto external = source.ExternalId(uid);
	if (external.empty())
	{
		for (const auto& [revision, pool] : m_state->pools)
			if (pool.get() == &source) return {pool, uid};
		throw ExternalResolutionError("Source document is not in the pinned session");
	}
	const auto found = m_state->exports.find(external);
	if (found == m_state->exports.end())
		throw ExternalResolutionError(external + ": provider export is unavailable");
	const auto& entry = found->second;
	const auto* registered = ResourceTypeRegistration::Find(entry.type);
	if (!registered || source.RegisteredTypeName(uid) != entry.type)
		throw ExternalResolutionError(external + ": declared type does not match requested resource type");
	const auto pool = DocumentPool(entry.revision);
	if (!pool->Contains(entry.uid) || pool->RegisteredTypeName(entry.uid) != entry.type ||
	    !pool->ExternalId(entry.uid).empty())
		throw ExternalResolutionError(external + ": source resource is missing or has an incompatible type");
	return {pool, entry.uid};
}

std::shared_ptr<UID> PinnedResourceSession::Resolve(int, std::type_index type,
	const std::string& qualifiedId)
{
	const auto found = m_state->exports.find(qualifiedId);
	const auto fail = [&](const std::string& reason) -> std::shared_ptr<UID> {
		std::ostringstream chain;
		for (const auto& parent : m_state->chain) chain << parent << " -> ";
		chain << qualifiedId << ": " << reason;
		throw ExternalResolutionError(chain.str());
	};
	if (found == m_state->exports.end()) return fail("provider export is unavailable");
	const auto& entry = found->second;
	const auto* registered = ResourceTypeRegistration::Find(entry.type);
	if (!registered || registered->type != type)
		return fail("declared type does not match requested resource type");
	const auto key = std::pair{entry.revision, entry.uid};
	if (!m_state->resolving.insert(key).second) return fail("cyclic external resource dependency");
	m_state->chain.push_back(qualifiedId);
	try
	{
		const auto pool = DocumentPool(entry.revision);
		const auto source = pool->Get(entry.uid);
		const auto* sourceResource = source.get();
		if (!sourceResource || std::type_index(typeid(*sourceResource)) != type)
			throw std::runtime_error("source resource is missing or has an incompatible type");
		if (!pool->ExternalId(entry.uid).empty())
			throw std::runtime_error("source export unexpectedly resolves through an external record");
		// A foreign pool's live object cannot be attached to another pool. A
		// resolver must provide an unpooled copy through the ordinary archives.
		AssetCopyContext copies(AssetStore::CreateTransient(), {}, true);
		std::ostringstream output;
		{
			ResourceOutputArchive archive(output, &copies);
			if (const auto* shader = dynamic_cast<const ShaderData*>(source.get()))
				shader->PrepareSourceExport(archive);
			registered->WriteBody(archive, *source);
		}
		auto copy = registered->Create();
		std::istringstream input(output.str());
		ResourceInputArchive archive(input, *pool, copies.Destination());
		registered->ReadBody(archive, *copy);
		copies.Commit();
		m_state->chain.pop_back();
		m_state->resolving.erase(key);
		return copy;
	}
	catch (const ExternalResolutionError&)
	{
		m_state->chain.pop_back();
		m_state->resolving.erase(key);
		throw;
	}
	catch (const std::exception& error)
	{
		const std::string message = error.what();
		std::ostringstream chain;
		for (const auto& parent : m_state->chain) chain << parent << " -> ";
		chain << message;
		m_state->chain.pop_back();
		m_state->resolving.erase(key);
		throw ExternalResolutionError(chain.str());
	}
}

} // namespace neurus
