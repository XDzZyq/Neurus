/**
 * @file ResourceComponent.cpp
 * @brief ResourceManager pool persistence (see ResourceComponent.hpp).
 */

#include "asset/components/ResourceComponent.hpp"

#include "core/Log.hpp"
#include "core/ProjectMetadata.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/ResourceInputArchive.hpp"
#include "asset/ResourceType.hpp"
#include "asset/PublishedAssetFields.hpp"
#include "asset/PinnedResourceSession.hpp"

// Force-link the polymorphic registration TUs (static libraries) so the pool's
// UID-derived types are registered before serialization runs.
#include "scene/registrations/TypeRegistration.hpp"
#include "asset/registrations/DataRegistration.hpp"

#include <nlohmann/json.hpp>

#include <limits>
#include <sstream>
#include <stdexcept>
#include <map>
#include <memory>
#include <string>
#include <utility>

namespace neurus::project
{

namespace
{

using Json = nlohmann::ordered_json;

struct ResourceRecord
{
	const ResourceTypeRegistration* type;
	std::string name;
	std::string payload;
	std::string external;
	ResourceTypeRegistration::AssetFields assets;
};

std::pair<int, ResourceRecord> readRecord(const Json& entry)
{
	if (!entry.is_object())
		throw std::runtime_error("resource record must be an object");
	if (entry.contains("value") && !entry.contains("data"))
		throw std::runtime_error("legacy {key, value} resource record is not supported");
	const auto& key = entry.at("key");
	if (!key.is_number_integer() || key < 1 || key >= std::numeric_limits<int>::max())
		throw std::runtime_error("invalid resource UID");
	const auto& type_name = entry.at("type").get_ref<const std::string&>();
	const auto* type = ResourceTypeRegistration::Find(type_name);
	if (!type)
		throw std::runtime_error("unknown resource type: " + type_name);
	const bool hasData = entry.contains("data");
	const bool hasExternal = entry.contains("external");
	if (!metadata::ValidResourceBodyShape(entry.size(), hasData, hasExternal))
		throw std::runtime_error("resource record requires exactly one data or external field");
	if (hasData)
	{
		const auto& data = entry.at("data");
		if (!data.is_object() || (type->ValidPayload && !type->ValidPayload(data)))
			throw std::runtime_error("invalid pooled resource payload");
	}
	else if (!entry.at("external").is_string())
		throw std::runtime_error("external resource ID must be a string");
	else if (!ResourceManager::IsQualifiedExternalId(entry.at("external").get_ref<const std::string&>()))
		throw std::runtime_error("invalid qualified external resource ID: " +
			entry.at("external").get<std::string>());

	std::string name;
	if (hasData && !type->name_field.empty())
	{
		const auto& data = entry.at("data");
		const auto& fields = type->name_depth == 0 ? data : data.at("value0");
		if (!fields.is_object())
			throw std::runtime_error("invalid pooled name fields");
		name = fields.contains(type->name_field)
			? fields.at(type->name_field).get<std::string>()
			: type->DefaultName();
	}
	return {key.get<int>(), {type, std::move(name), entry.dump(),
		hasExternal ? entry.at("external").get<std::string>() : std::string{},
		hasData ? detail::StoredAssetFields(*type, entry.at("data"))
			: ResourceTypeRegistration::AssetFields{}}};
}

void registerRecord(ResourceManager& pool, int id, ResourceRecord& record,
	                AssetStore assetStore)
{
	auto backing = std::make_shared<DeferredAssetRecord>(DeferredAssetRecord{
		std::make_shared<const std::string>(std::move(record.payload)), std::move(assetStore)});
	auto restore = [&pool, id, backing, type = record.type]
		(UID& resource, const IResourceResolver& lookup, bool metadataOnly)
	{
		try
		{
			std::istringstream stream(*backing->payload);
			ResourceInputArchive archive(stream, lookup, backing->store, metadataOnly);
			type->ReadBody(archive, resource);
			if (!metadataOnly && !IsUsableResource(resource))
			{
				NEURUS_ERR("[ResourceComponent] UID " << id << " is not usable; dropping it from the project");
				return false;
			}
			WriteResourceName(resource, pool.RegisteredName(id));
			return true;
		}
		catch (const std::exception& error)
		{
			if (dynamic_cast<const ExternalResolutionError*>(&error)) throw;
			NEURUS_ERR("[ResourceComponent] Could not restore UID " << id << ": " << error.what());
			return false;
		}
	};
	auto populate = [restore, &pool](UID& resource) { return restore(resource, pool, false); };
	auto snapshot = [restore](UID& resource, const IResourceResolver& lookup)
		{ return restore(resource, lookup, true); };
	pool.RegisterDeferred(id, record.type->type, record.type->Create, {},
		std::move(populate), std::move(snapshot), std::move(backing));
}

} // namespace

ResourceComponent::ResourceComponent(ResourceManager& resources, AssetStore assetStore)
	: m_resources(resources), m_assetStore(std::move(assetStore))
{
}

void ResourceComponent::Save(cereal::JSONOutputArchive& ar) const
{
	ar(cereal::make_nvp("m_resources", m_resources));
}

void ResourceComponent::LoadJson(const std::string& object)
{
	LoadJson(object, m_assetStore);
}

void ResourceComponent::LoadJson(const std::string& object, const AssetStore& store)
{
	// Parse before touching the pool: a corrupt file must fail the open rather
	// than leave the document empty.
	auto document = Json::parse(object);
	const auto pool = document.find("m_resources");
	if (pool == document.end())
		throw std::runtime_error("Project has no resource pool (m_resources)");
	if (!pool->is_object())
		throw std::runtime_error("Resource pool (m_resources) must be an object");
	if (!pool->contains("resources_") || !(*pool)["resources_"].is_array())
		throw std::runtime_error("Resource pool has no resources_ array");

	std::map<int, ResourceRecord> records;
	int index = 0;
	for (const auto& entry : pool->at("resources_"))
	{
		try
		{
			auto [id, record] = readRecord(entry);
			if (!records.try_emplace(id, std::move(record)).second)
				throw std::runtime_error("duplicate resource UID " + std::to_string(id));
		}
		catch (const std::exception& error)
		{
			std::string identity;
			if (entry.is_object() && entry.contains("key") && entry.at("key").is_number_integer() &&
			    entry.contains("type") && entry.at("type").is_string())
				identity = " UID " + entry.at("key").dump() + " type " + entry.at("type").get<std::string>();
			throw std::runtime_error(
				"Unreadable resource record #" + std::to_string(index) + identity + ": " + error.what());
		}
		++index;
	}

	// A fresh key must stay above every saved key, so a removed or rejected key
	// can never be handed out again after this document is reopened.
	const int floor = records.empty() ? 1 : records.rbegin()->first + 1;
	const auto nextUidValue = pool->find("next_uid");
	if (nextUidValue == pool->end() || !nextUidValue->is_number_integer())
		throw std::runtime_error(
			"Resource pool next_uid must be an integer of at least " + std::to_string(floor));
	const auto nextUid = nextUidValue->get<Json::number_integer_t>();
	if (nextUid < floor || nextUid > std::numeric_limits<int>::max())
		throw std::runtime_error(
			"Resource pool next_uid must be an integer of at least " + std::to_string(floor));

	// Every record validated; only now replace the pool.
	m_resources.Clear();

	// Claim names in ascending UID order without loading any of the objects.
	for (auto& [id, record] : records)
	{
		if (!record.external.empty())
			m_resources.RegisterExternal(id, record.type->type, record.external);
		else registerRecord(m_resources, id, record, store);
		if (record.external.empty() && !record.type->name_field.empty())
			m_resources.SetName(id, record.name);
		if (!record.assets.empty())
			m_resources.SeedPublishedAssets(id, record.type->name, store, record.assets);
	}
	m_resources.RaiseNextId(static_cast<int>(nextUid));
}

} // namespace neurus::project
