/**
 * @file ResourceManager.cpp
 * @brief Implementation of ResourceManager non-template members.
 */

#include "asset/ResourceManager.hpp"
#include "asset/ResourceType.hpp"
#include "asset/ResourceImport.hpp"
#include "asset/ReferenceArchive.hpp"
#include "asset/AssetCopyContext.hpp"
#include "asset/AssetStore.hpp"
#include "asset/PinnedResourceSession.hpp"
#include "asset/ResourceInputArchive.hpp"
#include "asset/ResourceOutputArchive.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"

#include <algorithm>
#include <cereal/archives/json.hpp>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace neurus
{

std::shared_ptr<ResourceManager::ExportGuard> ResourceManager::CreateExportGuard()
{
	auto guard = std::make_shared<ExportGuard>();
	guard->owner = res_guardIdentity;
	res_exportGuards.push_back(guard);
	return guard;
}

bool ResourceManager::OwnsExportGuard(const std::shared_ptr<ExportGuard>& guard) const
{
	return guard && !guard->owner.expired() &&
		!guard->owner.owner_before(res_guardIdentity) && !res_guardIdentity.owner_before(guard->owner);
}

void ResourceManager::UpdateExportGuard(const std::shared_ptr<ExportGuard>& guard, const std::vector<int>& ids)
{
	if (!OwnsExportGuard(guard)) throw std::invalid_argument("Export guard belongs to another resource pool");
	std::unordered_set<int> updated(ids.begin(), ids.end());
	for (int id : updated)
		if (!Contains(id)) throw std::invalid_argument("Missing export target UID " + std::to_string(id));
	guard->ids.swap(updated);
}

bool ResourceManager::IsExported(int id) const
{
	for (auto it = res_exportGuards.begin(); it != res_exportGuards.end(); )
	{
		if (auto guard = it->lock())
		{
			if (guard->ids.contains(id)) return true;
			++it;
		}
		else it = res_exportGuards.erase(it);
	}
	return false;
}

int ResourceManager::Register(std::shared_ptr<UID> obj)
{
	if (res_nextId == std::numeric_limits<int>::max())
		throw std::overflow_error("Resource UID allocator exhausted");
	return RegisterAt(res_nextId, obj);
}

int ResourceManager::RegisterAt(int id, const std::shared_ptr<UID>& object)
{
	if (!object || !object->m_membership.expired())
		throw std::runtime_error("Registration requires an unpooled object");
	const UID& resource = *object;
	IndexType(id, typeid(resource));
	try
	{
		res_live.emplace(id, object);
	}
	catch (...)
	{
		EraseResource(id);
		throw;
	}
	object->m_membership = res_entries.at(id).membership;
	return id;
}

void ResourceManager::RegisterDeferred(int id, std::type_index type, std::function<std::shared_ptr<UID>()> loader,
                                       std::shared_ptr<const std::string> archivedRecord, std::function<bool(UID&)> populate,
                                       std::function<bool(UID&, const IResourceResolver&)> exportSnapshot,
                                       std::shared_ptr<DeferredAssetRecord> backing)
{
	if (!loader)
		throw std::invalid_argument("Missing resource loader for UID " + std::to_string(id));
	IndexType(id, type);
	try
	{
		res_deferred.emplace(id, DeferredResource{std::move(loader), std::move(archivedRecord),
			std::move(populate), std::move(exportSnapshot), std::move(backing)});
	}
	catch (...)
	{
		EraseResource(id);
		throw;
	}
}

bool ResourceManager::IsQualifiedExternalId(const std::string& qualifiedId)
{
	const auto colon = qualifiedId.find(':');
	const auto validPart = [](const std::string& part, bool nameSpace)
	{
		if (part.empty() || !((part.front() >= 'a' && part.front() <= 'z') ||
			(part.front() >= 'A' && part.front() <= 'Z') || (nameSpace && part.front() == '_')))
			return false;
		return std::all_of(part.begin(), part.end(), [](unsigned char ch) {
			return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
				(ch >= '0' && ch <= '9') || ch == '_';
		});
	};
	return colon != std::string::npos && validPart(qualifiedId.substr(0, colon), true) &&
		validPart(qualifiedId.substr(colon + 1), false);
}

void ResourceManager::RegisterExternal(int id, std::type_index type, std::string qualifiedId)
{
	if (!IsQualifiedExternalId(qualifiedId))
		throw std::invalid_argument("Invalid qualified external resource ID: " + qualifiedId);
	// Reserve the identity before registering the deferred factory; roll back
	// if the UID or its type cannot be registered.
	const bool inserted = res_external.emplace(id, std::move(qualifiedId)).second;
	if (!inserted) throw std::runtime_error("External resource UID already exists: " + std::to_string(id));
	try
	{
		RegisterDeferred(id, type, [this, id, type]
		{
			const auto& qualified = res_external.at(id);
			if (!res_externalResolver)
				throw ExternalResolutionError("External resource " + qualified + " at UID " +
					std::to_string(id) + " is unavailable: no resolver is bound");
			std::shared_ptr<UID> object;
			try { object = res_externalResolver(id, type, qualified); }
			catch (const ExternalResolutionError& error)
			{
				if (std::string(error.what()).find(qualified) != std::string::npos) throw;
				throw ExternalResolutionError(qualified + " -> " + error.what());
			}
			catch (const std::exception& error)
			{
				throw ExternalResolutionError(qualified + " -> " + error.what());
			}
			if (!object)
				throw ExternalResolutionError("External resource " + qualified + " at UID " +
					std::to_string(id) + " is unavailable");
			return object;
		});
	}
	catch (...)
	{
		res_external.erase(id);
		throw;
	}
}

void ResourceManager::SetExternalResolver(ExternalResolver resolver)
{
	res_externalResolver = std::move(resolver);
}

void ResourceManager::SetExternalClosureResolver(ExternalClosureResolver resolver)
{
	res_externalClosureResolver = std::move(resolver);
}

void ResourceManager::SetImportSourceLookup(std::function<ResourceImportSource(int)> lookup)
{
	res_importSourceLookup = std::move(lookup);
}

ResourceImportSource ResourceManager::ImportSource(int id) const
{
	return res_importSourceLookup ? res_importSourceLookup(id) : ResourceImportSource{{}, id};
}

std::string ResourceManager::ExternalId(int id) const
{
	const auto found = res_external.find(id);
	return found == res_external.end() ? std::string{} : found->second;
}

bool ResourceManager::IsReadOnly(int id) const
{
	if (!Contains(id)) return false;
	if (!ExternalId(id).empty()) return true;
	const auto found = res_referenceDependents.find(id);
	return found != res_referenceDependents.end() && !ExternalId(found->second).empty();
}

bool ResourceManager::IsTransientDependency(int uid) const
{
	const auto found = res_referenceDependents.find(uid);
	return found != res_referenceDependents.end() && Contains(uid) &&
		!ExternalId(found->second).empty();
}

std::vector<int> ResourceManager::ReferenceClosureUids(int rootUid) const
{
	const auto found = res_referenceClosures.find(rootUid);
	if (found == res_referenceClosures.end() || !Contains(rootUid)) return {};
	std::vector<int> result;
	result.reserve(found->second.dependencies.size() + 1);
	result.push_back(rootUid);
	result.insert(result.end(), found->second.dependencies.begin(), found->second.dependencies.end());
	return result;
}

void ResourceManager::RekeyReferenceClosure(int rootUid, const std::vector<int>& historicalUids,
	const std::vector<int>& currentUids)
{
	const auto found = res_referenceClosures.find(rootUid);
	const auto sourceUids = currentUids.empty() ? ReferenceClosureUids(rootUid) : currentUids;
	if (found == res_referenceClosures.end() || ExternalId(rootUid).empty() ||
		historicalUids.size() != found->second.dependencies.size() + 1 ||
		historicalUids.front() != rootUid || sourceUids.size() != historicalUids.size() ||
		sourceUids.front() != rootUid)
		throw std::invalid_argument("Cannot rekey an unrelated reference closure");
	const std::set<int> existing(found->second.dependencies.begin(), found->second.dependencies.end());
	if (std::set<int>(sourceUids.begin() + 1, sourceUids.end()) != existing)
		throw std::invalid_argument("Rekey source is not the current closure");
	std::unordered_map<int, int> remap;
	std::unordered_set<int> occupied(historicalUids.begin(), historicalUids.end());
	if (occupied.size() != historicalUids.size())
		throw std::invalid_argument("Duplicate historical reference UID");
	for (size_t i = 0; i < found->second.dependencies.size(); ++i)
	{
		const int current = sourceUids[i + 1];
		const int desired = historicalUids[i + 1];
		if (desired < 1 || desired == std::numeric_limits<int>::max() ||
			!Contains(current) || !GetLive(current) || res_deferred.contains(current) ||
			res_referenceDependents.find(current) == res_referenceDependents.end() ||
			res_referenceDependents.at(current) != rootUid || IsExported(current) ||
			(Contains(desired) && desired != rootUid &&
				std::find(found->second.dependencies.begin(), found->second.dependencies.end(), desired) == found->second.dependencies.end()))
			throw std::invalid_argument("Historical reference UID is occupied or unowned");
		remap.emplace(current, desired);
	}
	if (occupied.contains(rootUid) &&
		std::find(historicalUids.begin() + 1, historicalUids.end(), rootUid) != historicalUids.end())
		throw std::invalid_argument("Historical reference dependency collides with root");
	if (IsExported(rootUid)) throw std::invalid_argument("Exported reference cannot be rekeyed");
	// Construct the complete new index state before changing any membership. No
	// graph or resource pointer is replaced, even for a mounted graph member.
	auto entries = res_entries;
	auto live = res_live;
	auto names = res_nameById;
	auto byType = res_idsByType;
	auto byName = res_namesByType;
	auto dependents = res_referenceDependents;
	auto dependencies = found->second.dependencies;
	for (const auto& [oldUid, newUid] : remap)
	{
		entries.erase(oldUid);
		live.erase(oldUid);
		dependents.erase(oldUid);
		if (const auto named = names.find(oldUid); named != names.end()) names.erase(named);
	}
	for (const auto& [oldUid, newUid] : remap)
	{
		const auto& original = res_entries.at(oldUid);
		entries.emplace(newUid, Entry{original.type, std::make_shared<const int>(newUid)});
		live.emplace(newUid, res_live.at(oldUid));
		dependents.emplace(newUid, rootUid);
		if (const auto named = res_nameById.find(oldUid); named != res_nameById.end())
			names.emplace(newUid, named->second);
		if (const auto named = res_nameById.find(oldUid); named != res_nameById.end())
			byName.at(original.type).at(named->second.name) = newUid;
	}
	for (auto& [type, ids] : byType)
		for (int& uid : ids)
			if (const auto mapped = remap.find(uid); mapped != remap.end()) uid = mapped->second;
	dependencies.assign(historicalUids.begin() + 1, historicalUids.end());
	res_entries.swap(entries);
	res_live.swap(live);
	res_nameById.swap(names);
	res_idsByType.swap(byType);
	res_namesByType.swap(byName);
	res_referenceDependents.swap(dependents);
	found->second.dependencies.swap(dependencies);
	for (const auto& [oldUid, newUid] : remap)
		res_live.at(newUid)->m_membership = res_entries.at(newUid).membership;
	if (auto graph = std::dynamic_pointer_cast<RenderGraphData>(GetLive(rootUid)))
		graph->RemapMemberUids(remap);
	res_nextId = std::max(res_nextId, *std::max_element(historicalUids.begin(), historicalUids.end()) + 1);
}

void ResourceManager::RestoreReferenceNames(int rootUid,
	const std::vector<std::pair<int, std::string>>& labels)
{
	if (ExternalId(rootUid).empty() || ReferenceClosureUids(rootUid).empty())
		throw std::invalid_argument("Reference labels require a materialized external closure");
	const auto closure = ReferenceClosureUids(rootUid);
	std::unordered_set<int> targets;
	std::unordered_set<int> displaced;
	std::unordered_set<std::string> requested;
	std::unordered_map<int, std::string> targetNames;
	std::unordered_map<int, std::string> displacedNames;
	for (const auto& [uid, label] : labels)
	{
		if (!targets.insert(uid).second)
			throw std::invalid_argument("Duplicate reference label UID");
		targetNames.emplace(uid, RegisteredName(uid));
	}
	for (const auto& [uid, label] : labels)
	{
		if (std::find(closure.begin(), closure.end(), uid) == closure.end() || !GetLive(uid))
			throw std::invalid_argument("Reference label target is not owned");
	}
	for (const auto& [uid, label] : labels)
	{
		if (label.empty()) continue;
		const auto type = res_entries.at(uid).type;
		const auto* registration = ResourceTypeRegistration::Find(type);
		if (!registration || registration->name_field.empty())
			throw std::invalid_argument("Reference label has no registered name field");
		if (!requested.insert(registration->name + "\n" + label).second)
			throw std::invalid_argument("Duplicate archived reference label");
		const auto names = res_namesByType.find(type);
		if (names == res_namesByType.end()) continue;
		const auto occupant = names->second.find(label);
		if (occupant == names->second.end() || occupant->second == uid || targets.contains(occupant->second))
			continue;
		const int other = occupant->second;
		const int owner = IsTransientDependency(other) ? res_referenceDependents.at(other) : other;
		if (ExternalId(owner).empty() || IsExported(other) || !GetLive(other))
			continue; // Authored local names retain priority.
		displaced.insert(other);
		displacedNames.emplace(other, RegisteredName(other));
	}
	try
	{
		for (const int uid : displaced) EraseName(uid);
		for (const int uid : targets) EraseName(uid);
		for (const auto& [uid, label] : labels)
			if (!label.empty())
				WriteResourceName(*GetLive(uid), SetName(uid, label));
		for (const int uid : displaced)
		{
			const auto* type = ResourceTypeRegistration::Find(res_entries.at(uid).type);
			std::string base = type->ReadName(*GetLive(uid));
			const auto dot = base.rfind('.');
			if (dot != std::string::npos && base.size() - dot == 4 &&
				std::all_of(base.begin() + dot + 1, base.end(), [](unsigned char ch) { return ch >= '0' && ch <= '9'; }))
				base.erase(dot);
			WriteResourceName(*GetLive(uid), SetName(uid, base));
		}
		for (const auto& [uid, label] : labels)
			if (!label.empty() && RegisteredName(uid) != label)
			{
				const auto type = res_entries.at(uid).type;
				const auto names = res_namesByType.find(type);
				if (names != res_namesByType.end() && names->second.contains(label))
				{
					const int other = names->second.at(label);
					if (other != uid && !targets.contains(other) && !displaced.contains(other))
						continue; // Authored locals own their labels.
				}
				throw std::invalid_argument("Could not restore reference display label");
			}
	}
	catch (...)
	{
		for (const int uid : targets) EraseName(uid);
		for (const int uid : displaced) EraseName(uid);
		for (const auto& [uid, name] : targetNames)
			if (!name.empty()) WriteResourceName(*GetLive(uid), SetName(uid, name));
		for (const auto& [uid, name] : displacedNames)
			if (!name.empty()) WriteResourceName(*GetLive(uid), SetName(uid, name));
		throw;
	}
}

void ResourceManager::ResetReferenceToDeferred(int rootUid)
{
	const auto external = ExternalId(rootUid);
	const auto type = res_entries.find(rootUid);
	if (external.empty() || type == res_entries.end() || IsExported(rootUid))
		throw std::invalid_argument("Cannot defer a non-external or protected reference root");
	const auto exactType = type->second.type;
	const auto name = RegisteredName(rootUid);
	if (!Remove(rootUid)) throw std::runtime_error("Could not remove reference closure");
	RegisterExternal(rootUid, exactType, external);
	if (!name.empty()) SetName(rootUid, name);
}

void ResourceManager::MarkReferenceClosure(int rootUid, const std::string& externalId,
	const std::vector<int>& createdUids)
{
	if (!IsQualifiedExternalId(externalId) || !Contains(rootUid) || !GetLive(rootUid) ||
		ExternalId(rootUid) != externalId || IsExported(rootUid) ||
		res_referenceClosures.contains(rootUid) || res_referenceDependents.contains(rootUid))
		throw std::invalid_argument("Invalid reference closure root or external identity");
	std::unordered_set<int> unique;
	for (const int uid : createdUids)
	{
		if (!unique.insert(uid).second || !Contains(uid) || !GetLive(uid) || IsExported(uid) ||
			res_referenceClosures.contains(uid) || res_referenceDependents.contains(uid) ||
			(uid != rootUid && !ExternalId(uid).empty()))
			throw std::invalid_argument("Reference closure contains an invalid or shared UID " + std::to_string(uid));
	}
	if (!unique.contains(rootUid))
		throw std::invalid_argument("Reference closure does not contain its root UID");
	std::vector<int> dependencies;
	dependencies.reserve(createdUids.size() - 1);
	for (const int uid : createdUids)
		if (uid != rootUid) dependencies.push_back(uid);
	res_referenceClosures.emplace(rootUid, ReferenceClosure{externalId, std::move(dependencies)});
	for (const int uid : createdUids)
		if (uid != rootUid) res_referenceDependents.emplace(uid, rootUid);
}

void ResourceManager::RestoreForeignNodeLocalization(int id, LocalizedClosure& closure)
{
	const auto* saved = dynamic_cast<const RenderGraphNodeData*>(closure.previous.get());
	auto* node = dynamic_cast<RenderGraphNodeData*>(GetLive(id).get());
	if (!saved || !node) throw std::logic_error("Localized node snapshot type changed");
	if (const auto* pass = node->Pass(); !pass || !pass->shader ||
		GetLive(pass->shader->GetObjectID()) != pass->shader.shared() ||
		std::find(closure.dependencies.begin(), closure.dependencies.end(),
			pass->shader->GetObjectID()) == closure.dependencies.end())
		throw std::invalid_argument("Cannot restore reference after editing its local shader dependency");
	for (const int dependency : closure.dependencies)
		if (!Contains(dependency) || IsExported(dependency))
			throw std::logic_error("Localized resource dependency is still exported");
	// Incoming links must be rejected before either the payload or the owned
	// dependencies change. These UIDs are local during localization.
	// The node survives; only its outgoing link is replaced by the saved payload.
	const std::unordered_set<int> removing(closure.dependencies.begin(), closure.dependencies.end());
	PreflightIncomingReferences(removing, id);
	node->payload = saved->payload;
	for (auto it = closure.dependencies.rbegin(); it != closure.dependencies.rend(); ++it)
		if (!Remove(*it))
			throw std::logic_error("Localized resource dependency is still exported");
}

void ResourceManager::PrepareForeignNodeLocalization(int id, RenderGraphNodeData& node)
{
	if (!res_importSourceLookup)
		throw std::invalid_argument("Cannot localize node without a pinned dependency source at UID " +
			std::to_string(id));
	const auto identity = ImportSource(id);
	if (!identity.pool || identity.pool.get() == this)
		throw std::invalid_argument("Cannot localize node without a separate defining pool at UID " +
			std::to_string(id));
	const auto imported = ImportResources(*this, *identity.pool, identity.uid);
	try
	{
		const auto copy = Get<RenderGraphNodeData>(imported.rootUid);
		if (!copy || !copy->Pass() || !copy->Pass()->shader ||
			GetLive(copy->Pass()->shader->GetObjectID()) != copy->Pass()->shader.shared())
			throw std::runtime_error("Localized node has an incomplete resource closure");
		auto previous = std::make_shared<RenderGraphNodeData>();
		previous->payload = node.payload;
		auto dependencies = imported.createdUids;
		dependencies.erase(std::remove(dependencies.begin(), dependencies.end(), imported.rootUid),
			dependencies.end());
		res_localizedClosures.emplace(id, LocalizedClosure{ExternalId(id), previous,
			std::move(dependencies)});
		node.payload = copy->payload;
		Remove(imported.rootUid);
	}
	catch (...)
	{
		for (auto it = imported.createdUids.rbegin(); it != imported.createdUids.rend(); ++it)
			Remove(*it);
		throw;
	}
}

void ResourceManager::SetExternalIdentity(int id, const std::string& qualifiedId)
{
	const auto entry = res_entries.find(id);
	const auto live = GetLive(id);
	if (entry == res_entries.end() || !live)
		throw std::invalid_argument("External identity requires a live pooled resource at UID " +
			std::to_string(id));
	const auto* registered = ResourceTypeRegistration::Find(entry->second.type);
	if (!registered || std::type_index(typeid(*live)) != registered->type)
		throw std::invalid_argument("External identity requires an exact registered resource type at UID " +
			std::to_string(id));
	if (ExternalId(id) == qualifiedId) return;
	if (res_referenceDependents.contains(id))
		throw std::invalid_argument("Cannot change identity of a reference closure dependency");
	if (const auto found = res_referenceClosures.find(id); found != res_referenceClosures.end())
	{
		if (!qualifiedId.empty() && qualifiedId != found->second.external)
			throw std::invalid_argument("Cannot restore a reference under a different external ID");
		if (IsExported(id)) throw std::invalid_argument("Exported reference cannot change identity");
		const auto closure = ReferenceClosureUids(id);
		if (closure.size() != found->second.dependencies.size() + 1)
			throw std::invalid_argument("Reference closure root is missing");
		for (auto it = closure.begin() + 1; it != closure.end(); ++it)
			if (!Contains(*it) || !GetLive(*it) || IsExported(*it) || !ExternalId(*it).empty() ||
				res_referenceDependents.find(*it) == res_referenceDependents.end() ||
				res_referenceDependents.at(*it) != id)
				throw std::invalid_argument("Reference closure dependency is missing or no longer owned");
		if (qualifiedId.empty()) res_external.erase(id);
		else res_external.insert_or_assign(id, qualifiedId);
		return;
	}
	if (!qualifiedId.empty())
	{
		if (!IsQualifiedExternalId(qualifiedId))
			throw std::invalid_argument("Invalid qualified external resource ID: " + qualifiedId);
		if (IsExported(id))
			throw std::invalid_argument("Exported resource cannot become external at UID " + std::to_string(id));
		if (const auto found = res_localizedClosures.find(id); found != res_localizedClosures.end())
		{
			if (qualifiedId != found->second.external)
				throw std::invalid_argument("Cannot restore localization under a different external ID");
			RestoreForeignNodeLocalization(id, found->second);
			res_localizedClosures.erase(found);
		}
		res_external.insert_or_assign(id, qualifiedId);
	}
	else
	{
		if (res_external.contains(id))
		{
			if (IsExported(id))
				throw std::invalid_argument("Exported resource cannot be localized while its export is active");
			if (const auto* shader = dynamic_cast<const ShaderData*>(GetLive(id).get()))
			{
				for (const auto shaderType : {ShaderType::VERTEX, ShaderType::FRAGMENT,
					ShaderType::COMPUTE, ShaderType::GEOMETRY})
					if (const auto* stage = shader->FindStage(shaderType); stage && !stage->path.empty())
					{
						std::error_code error;
						if (!stage->path.IsBound() || !std::filesystem::is_regular_file(stage->path.Resolve(), error))
							throw std::invalid_argument("Cannot localize shader without owned source at UID " +
								std::to_string(id));
					}
			}
			if (auto* node = dynamic_cast<RenderGraphNodeData*>(GetLive(id).get()))
			{
				if (const auto* pass = node->Pass(); pass && pass->shader &&
					GetLive(pass->shader->GetObjectID()) != pass->shader.shared())
					PrepareForeignNodeLocalization(id, *node);
			}
			if (const auto* graph = dynamic_cast<const RenderGraphData*>(GetLive(id).get()))
			{
				for (const auto& member : graph->members)
					if (member && GetLive(member.id()) != member.shared())
						throw std::invalid_argument("Cannot localize graph with foreign member at UID " +
							std::to_string(id));
			}
		}
		res_external.erase(id);
	}
}

std::shared_ptr<UID> ResourceManager::GetLive(int id) const
{
	auto live = res_live.find(id);
	return live == res_live.end() ? nullptr : live->second;
}

std::shared_ptr<UID> ResourceManager::Get(int id) const
{
	if (auto live = GetLive(id))
		return live;
	auto deferred = res_deferred.find(id);
	if (deferred == res_deferred.end())
		return nullptr;
	auto& record = deferred->second;
	if (record.loading)
		throw std::runtime_error("Cyclic resource dependency at UID " + std::to_string(id));

	record.loading = true;
	const auto load = record.load;
	const auto populate = record.populate;
	const bool backed = static_cast<bool>(record.archivedRecord || record.backing);
	std::shared_ptr<UID> object;
	std::vector<int> importedDependencies;
	bool attached = false;
	bool closureMarked = false;
	bool rootNameAdded = false;
	try
	{
		const auto type = res_entries.at(id).type;
		if (res_externalClosureResolver && res_external.contains(id))
		{
			auto closure = res_externalClosureResolver(*const_cast<ResourceManager*>(this), id,
				type, res_external.at(id));
			object = std::move(closure.root);
			importedDependencies = std::move(closure.dependencies);
		}
		else object = load();
		if (object)
		{
			const UID& resource = *object;
			if (!object->m_membership.expired() || std::type_index(typeid(resource)) != type)
				throw std::runtime_error("Deferred resource has invalid membership or type");
			object->m_membership = res_entries.at(id).membership;
			attached = true;
		}
		if (!object || (populate && !populate(*object)))
		{
			if (res_external.contains(id))
				throw std::runtime_error("External resource " + res_external.at(id) +
					" at UID " + std::to_string(id) + " could not be resolved");
			if (!backed)
				throw std::runtime_error("Deferred resource could not be loaded");
			if (IsExported(id))
			{
				if (attached) object->m_membership.reset();
				res_deferred.at(id).loading = false;
				return nullptr;
			}
			res_deferred.at(id).loading = false;
			EraseResource(id);
			return nullptr;
		}
		res_live.emplace(id, object);
		if (res_externalClosureResolver && res_external.contains(id))
		{
			std::vector<int> closure{id};
			closure.insert(closure.end(), importedDependencies.begin(), importedDependencies.end());
			const_cast<ResourceManager*>(this)->MarkReferenceClosure(id, res_external.at(id), closure);
			closureMarked = true;
			if (const auto* registration = ResourceTypeRegistration::Find(type);
				registration && !registration->name_field.empty() && !res_nameById.contains(id))
			{
				const auto name = registration->ReadName(*object);
				if (!name.empty())
				{
					rootNameAdded = true;
					WriteResourceName(*object, const_cast<ResourceManager*>(this)->SetName(id, name));
				}
			}
		}
		res_deferred.erase(id);
		return object;
	}
	catch (...)
	{
		if (rootNameAdded) EraseName(id);
		res_live.erase(id);
		if (attached) object->m_membership.reset();
		if (closureMarked)
		{
			auto* mutablePool = const_cast<ResourceManager*>(this);
			mutablePool->res_referenceClosures.erase(id);
			for (const int dependency : importedDependencies)
				mutablePool->res_referenceDependents.erase(dependency);
		}
		for (auto it = importedDependencies.rbegin(); it != importedDependencies.rend(); ++it)
			if (Contains(*it)) const_cast<ResourceManager*>(this)->Remove(*it);
		res_deferred.at(id).loading = false;
		throw;
	}
}

std::shared_ptr<UID> ResourceManager::GetByName(std::type_index type, const std::string& name) const
{
	auto names = res_namesByType.find(type);
	if (names == res_namesByType.end())
		return nullptr;

	auto entry = names->second.find(name);
	if (entry == names->second.end())
		return nullptr;

	return Get(entry->second);
}

std::string ResourceManager::SetName(int id, const std::string& name)
{
	auto metadata = res_entries.find(id);
	if (metadata == res_entries.end())
		return std::string{};

	// Drop the previous name first: renaming to the name the object already
	// owns then finds it free and stays a no-op instead of gaining a suffix.
	EraseName(id);

	const std::type_index type = metadata->second.type;
	const std::string unique = UniqueName(type, name);
	res_namesByType[type][unique] = id;
	res_nameById.insert_or_assign(id, NameEntry{type, unique});
	return unique;
}

std::string ResourceManager::RegisteredName(int id) const
{
	const auto found = res_nameById.find(id);
	return found == res_nameById.end() ? std::string{} : found->second.name;
}

std::string ResourceManager::RegisteredTypeName(int id) const
{
	const auto found = res_entries.find(id);
	if (found == res_entries.end()) return {};
	const auto* registration = ResourceTypeRegistration::Find(found->second.type);
	return registration ? registration->name : std::string{};
}

std::vector<int> ResourceManager::RegisteredIds() const
{
	std::vector<int> ids;
	ids.reserve(Size());
	for (const auto& entry : res_entries)
		ids.push_back(entry.first);
	return ids;
}

std::shared_ptr<const std::string> ResourceManager::ArchivedRecord(int id) const
{
	const auto found = res_deferred.find(id);
	if (found == res_deferred.end()) return nullptr;
	const auto& record = found->second;
	return record.backing ? record.backing->payload : record.archivedRecord;
}

void ResourceManager::SeedPublishedAssets(int uid, std::string type, const AssetStore& document,
	const std::map<std::string, std::string>& slots)
{
	if (!Contains(uid) || RegisteredTypeName(uid) != type || !ExternalId(uid).empty() || slots.empty()) return;
	PublishedAssets hint{std::move(type), document, {}};
	for (const auto& [key, path] : slots)
	{
		if (path.empty()) continue;
		const auto authored = std::filesystem::u8path(path);
		const auto relative = authored.lexically_normal();
		if (relative.is_absolute() || relative.empty() || relative != authored) continue;
		auto first = relative.begin();
		if (first == relative.end() || first->extension() != ".assets") continue;
		auto next = first;
		if (++next == relative.end()) continue;
		if (!document || document.Root().empty()) continue;
		try
		{
			if (!document.SameDocument(document.ForDocument(*first))) continue;
			auto bound = document.Bind(path);
			const auto resolved = bound.Resolve();
			const auto inside = resolved.lexically_relative(document.Root());
			if (inside.empty() || *inside.begin() == "..") continue;
			hint.slots.emplace(key, std::move(bound));
		}
		catch (const std::exception&) { continue; }
	}
	if (!hint.slots.empty()) res_publishedAssets.insert_or_assign(uid, std::move(hint));
}

bool ResourceManager::ExportSnapshot(int id, UID& resource, const IResourceResolver& lookup) const
{
	const auto found = res_deferred.find(id);
	if (found == res_deferred.end()) return false;
	const auto exportSnapshot = found->second.exportSnapshot;
	return exportSnapshot && exportSnapshot(resource, lookup);
}

void ResourceManager::ForEachUID(const std::function<void(const std::shared_ptr<UID>&)>& fn) const
{
	for (int id : RegisteredIds())
		if (auto resource = Get(id))
			fn(resource);
}

void ResourceManager::ForEachOfType(
	std::type_index type,
	const std::function<void(const std::shared_ptr<UID>&)>& fn) const
{
	auto tracked = res_idsByType.find(type);
	if (tracked == res_idsByType.end())
	{
		// Base types (UID, ObjectID) are never indexed - that would duplicate
		// every id. Fall back to the pool and let the typed template filter.
		ForEachUID(fn);
		return;
	}

	const auto ids = tracked->second;
	for (int id : ids)
		if (auto resource = Get(id))
			fn(resource);
}

bool ResourceManager::Remove(int id)
{
	if (!CanRemove(id)) return false;
	if (!EraseResource(id)) return false;
	if (auto found = res_referenceClosures.find(id); found != res_referenceClosures.end())
	{
		auto dependencies = std::move(found->second.dependencies);
		res_referenceClosures.erase(found);
		for (auto it = dependencies.rbegin(); it != dependencies.rend(); ++it)
		{
			res_referenceDependents.erase(*it);
			if (Contains(*it)) Remove(*it);
		}
	}
	res_referenceDependents.erase(id);
	if (auto found = res_localizedClosures.find(id); found != res_localizedClosures.end())
	{
		auto dependencies = std::move(found->second.dependencies);
		res_localizedClosures.erase(found);
		for (auto it = dependencies.rbegin(); it != dependencies.rend(); ++it)
			if (Contains(*it)) Remove(*it);
	}
	return true;
}

bool ResourceManager::CanRemove(int id) const
{
	if (!Contains(id) || IsExported(id) || res_referenceDependents.contains(id)) return false;
	if (auto found = res_referenceClosures.find(id); found != res_referenceClosures.end())
		for (const int dependency : found->second.dependencies)
			if (IsExported(dependency)) return false;
	return true;
}

void ResourceManager::PreflightLocalRemoval(const std::vector<int>& uids) const
{
	const std::unordered_set<int> removing(uids.begin(), uids.end());
	if (removing.size() != uids.size() || removing.empty())
		throw std::invalid_argument("Invalid local resource closure");
	for (const int uid : uids)
	{
		if (!Contains(uid))
			throw std::invalid_argument("Missing local asset UID " + std::to_string(uid));
		if (!CanRemove(uid) || !ExternalId(uid).empty())
			throw LocalAssetRemovalBlocked("Cannot remove protected local asset UID " + std::to_string(uid));
		if (res_deferred.contains(uid) && res_deferred.at(uid).loading)
			throw std::logic_error("Cannot remove loading local asset UID " + std::to_string(uid));
	}
	PreflightIncomingReferences(removing);
}

void ResourceManager::PreflightReferenceRemoval(int rootUid) const
{
	if (!Contains(rootUid) || ExternalId(rootUid).empty() ||
	    res_referenceDependents.contains(rootUid))
		throw std::invalid_argument("Reference removal requires an external root UID " +
			std::to_string(rootUid));
	const auto owned = ReferenceClosureUids(rootUid);
	std::unordered_set<int> removing(owned.begin(), owned.end());
	if (removing.empty()) removing.insert(rootUid); // Unresolved deferred root.
	if (const auto closure = res_referenceClosures.find(rootUid);
	    closure != res_referenceClosures.end())
	{
		if (closure->second.external != ExternalId(rootUid) ||
		    owned.size() != closure->second.dependencies.size() + 1 ||
		    removing.size() != owned.size())
			throw std::invalid_argument("Reference closure identity does not match its root");
		for (const int uid : closure->second.dependencies)
		{
			if (!Contains(uid) ||
			    !ExternalId(uid).empty() ||
			    res_referenceDependents.find(uid) == res_referenceDependents.end() ||
			    res_referenceDependents.at(uid) != rootUid)
				throw std::invalid_argument("Invalid reference-owned UID " + std::to_string(uid));
		}
	}
	for (const auto& [uid, owner] : res_referenceDependents)
		if (owner == rootUid && !removing.contains(uid))
			throw std::invalid_argument("Reference root has an unlisted owned UID " + std::to_string(uid));
	for (const int uid : removing)
	{
		if (IsExported(uid))
			throw LocalAssetRemovalBlocked("Cannot remove protected reference UID " + std::to_string(uid));
		if (const auto deferred = res_deferred.find(uid);
		    deferred != res_deferred.end() && deferred->second.loading)
			throw LocalAssetRemovalBlocked("Cannot remove loading reference UID " + std::to_string(uid));
	}
	PreflightIncomingReferences(removing);
}

void ResourceManager::PreflightIncomingReferences(const std::unordered_set<int>& removing, int replacedOwner) const
{
	using Json = nlohmann::ordered_json;
	for (const int owner : RegisteredIds())
	{
		if (owner == replacedOwner || removing.contains(owner)) continue;
		const auto* registered = ResourceTypeRegistration::Find(res_entries.at(owner).type);
		if (!registered) throw std::runtime_error("Unregistered pooled resource UID " + std::to_string(owner));
		if (!registered->References) continue;
		Json data;
		if (const auto record = ArchivedRecord(owner))
		{
			const auto entry = Json::parse(*record);
			if (!entry.contains("data")) continue;
			data = entry.at("data");
		}
		else if (const auto live = GetLive(owner))
		{
			std::ostringstream stream;
			{
				ResourceOutputArchive archive(stream);
				registered->WriteBody(archive, *live);
			}
			data = Json::parse(stream.str()).at("data");
		}
		else if (!ExternalId(owner).empty())
			continue; // An unresolved external record has no local body to inspect.
		else
			throw std::runtime_error("Cannot inspect pooled resource UID " + std::to_string(owner));
		for (const int referenced : registered->References(data))
			if (removing.contains(referenced))
				throw LocalAssetRemovalBlocked("Resource UID " + std::to_string(referenced) +
					" is referenced by pooled UID " + std::to_string(owner));
	}
}

bool ResourceManager::EraseResource(int id) const
{
	const auto type = res_entries.find(id);
	if (type == res_entries.end())
		return false;
	const auto deferred = res_deferred.find(id);
	if (deferred != res_deferred.end() && deferred->second.loading)
		throw std::logic_error("Cannot remove a loading resource: " + std::to_string(id));
	if (IsExported(id)) return false;

	EraseName(id);
	auto tracked = res_idsByType.find(type->second.type);
	std::erase(tracked->second, id);
	if (tracked->second.empty())
		res_idsByType.erase(tracked);
	res_entries.erase(type);
	res_external.erase(id);
	res_deferred.erase(id);
	res_live.erase(id);
	return true;
}

void ResourceManager::Clear()
{
	for (const auto& entry : res_deferred)
		if (entry.second.loading)
			throw std::logic_error("Cannot clear the resource pool during a lookup");
	res_deferred.clear();
	res_live.clear();
	res_publishedAssets.clear();
	res_namesByType.clear();
	res_nameById.clear();
	res_idsByType.clear();
	res_entries.clear();
	res_external.clear();
	res_referenceClosures.clear();
	res_referenceDependents.clear();
	res_localizedClosures.clear();
	for (auto& weak : res_exportGuards)
		if (auto guard = weak.lock()) guard->ids.clear();
}

std::string ResourceManager::UniqueName(std::type_index type, const std::string& base) const
{
	const std::string stem = base.empty() ? std::string("Object") : base;

	auto names = res_namesByType.find(type);
	if (names == res_namesByType.end() || names->second.count(stem) == 0)
		return stem;

	// "Stem.001", "Stem.002", ... - the first free suffix wins.
	for (int i = 1;; ++i)
	{
		std::string index = std::to_string(i);
		if (index.size() < 3)
			index.insert(0, 3 - index.size(), '0');

		std::string candidate = stem + "." + index;
		if (names->second.count(candidate) == 0)
			return candidate;
	}
}

void ResourceManager::IndexType(int id, std::type_index type)
{
	if (id < 1 || id == std::numeric_limits<int>::max())
		throw std::out_of_range("Invalid resource UID");
	if (!res_entries.emplace(id, Entry{type, std::make_shared<const int>(id)}).second)
		throw std::runtime_error("Resource UID already exists: " + std::to_string(id));
	try
	{
		res_idsByType[type].push_back(id);
	}
	catch (...)
	{
		res_entries.erase(id);
		throw;
	}
	res_nextId = std::max(res_nextId, id + 1);
}

void ResourceManager::RaiseNextId(int next)
{
	if (next < 1)
		throw std::out_of_range("Invalid next resource UID");
	res_nextId = std::max(res_nextId, next);
}

void ResourceManager::EraseName(int id) const
{
	auto entry = res_nameById.find(id);
	if (entry == res_nameById.end())
		return;

	auto names = res_namesByType.find(entry->second.type);
	if (names != res_namesByType.end())
		names->second.erase(entry->second.name);
	res_nameById.erase(entry);
}

} // namespace neurus
