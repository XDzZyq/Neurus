#include "asset/ResourceImport.hpp"

#include "asset/AssetCopyContext.hpp"
#include "asset/AssetStore.hpp"
#include "asset/ResourceManager.hpp"

#include "asset/ResourceInputArchive.hpp"
#include "asset/ResourceOutputArchive.hpp"
#include "asset/ResourceType.hpp"
#include "asset/data/ShaderData.hpp"

#include <cereal/archives/json.hpp>

#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>
#include <vector>

namespace neurus
{
namespace
{

/// Resolve archived source identities only through the current import map.
class ImportLookup final : public IResourceResolver
{
public:
	explicit ImportLookup(std::function<std::shared_ptr<UID>(int)> resolve)
		: m_resolve(std::move(resolve)) {}

	std::shared_ptr<UID> Get(int id) const override { return m_resolve(id); }

private:
	std::function<std::shared_ptr<UID>(int)> m_resolve;
};

} // namespace

static ResourceImportResult ImportResourcesImpl(ResourceManager& targetPool, const ResourceManager& sourcePool,
	int rootUid, AssetCopyContext& assets, const ResourceImportCanonical& canonical,
	std::shared_ptr<UID>* detachedRoot)
{
	if (&sourcePool == &targetPool)
		throw std::invalid_argument("Resource import requires a separate source pool");
	ResourceImportResult result;
	using Key = std::pair<const ResourceManager*, int>;
	std::map<Key, int> copied;
	std::set<Key> loading;
	std::vector<std::string> chain;
	std::function<std::shared_ptr<UID>(const ResourceManager&, int)> copy;
	copy = [&](const ResourceManager& consumer, int consumerUid) -> std::shared_ptr<UID>
	{
		if (consumerUid <= 0 || !consumer.Contains(consumerUid))
			throw std::runtime_error("Missing imported resource UID " + std::to_string(consumerUid));
		ResourceImportSource identity;
		try { identity = canonical ? canonical(consumer, consumerUid) : consumer.ImportSource(consumerUid); }
		catch (const std::exception& error)
		{
			std::string message;
			for (const auto& parent : chain) message += parent + " -> ";
			throw std::runtime_error(message + error.what());
		}
		const auto& definingPool = identity.pool ? *identity.pool : consumer;
		const int sourceUid = identity.uid;
		const Key key{&definingPool, sourceUid};
		const auto alias = Key{&consumer, consumerUid};
		if (const auto found = copied.find(key); found != copied.end())
		{
			copied.insert_or_assign(alias, found->second);
			if (&consumer == &sourcePool) result.uidMap.insert_or_assign(consumerUid, found->second);
			return targetPool.Get(found->second);
		}
		if (!loading.insert(key).second)
			throw std::runtime_error("Cyclic resource dependency at UID " + std::to_string(sourceUid));
		const auto external = consumer.ExternalId(consumerUid);
		if (!external.empty()) chain.push_back(external);
		try
		{
			const auto source = definingPool.Get(sourceUid);
			if (!source)
				throw std::runtime_error("Could not load imported resource UID " + std::to_string(sourceUid));
			const auto* sourceResource = source.get();
			const auto* type = ResourceTypeRegistration::Find(typeid(*sourceResource));
			if (!type)
				throw std::runtime_error("Unregistered imported resource type at UID " + std::to_string(sourceUid));
			std::ostringstream output;
			{
				ResourceOutputArchive archive(output, &assets);
				if (const auto* shader = dynamic_cast<const ShaderData*>(source.get()))
					shader->PrepareSourceExport(archive);
				type->WriteBody(archive, *source);
			}
			auto destination = type->Create();
			const auto* destinationResource = destination.get();
			if (!destinationResource || std::type_index(typeid(*destinationResource)) != type->type)
				throw std::runtime_error("Invalid factory for imported resource UID " + std::to_string(sourceUid));
			const bool isRoot = detachedRoot && &consumer == &sourcePool && consumerUid == rootUid;
			const int destinationUid = isRoot ? 0 : targetPool.Register(destination);
			if (!isRoot) result.createdUids.push_back(destinationUid);
			std::istringstream input(output.str());
			ImportLookup lookup([&](int id) { return copy(definingPool, id); });
			ResourceInputArchive archive(input, lookup, assets.Destination());
			type->ReadBody(archive, *destination);
			if (!IsUsableResource(*destination))
				throw std::runtime_error("Imported resource is unusable at UID " + std::to_string(sourceUid));
			if (!type->name_field.empty())
			{
				std::string name = definingPool.RegisteredName(sourceUid);
				if (name.empty()) name = type->ReadName(*source);
				if (isRoot) WriteResourceName(*destination, name);
				else WriteResourceName(*destination, targetPool.SetName(destinationUid, name));
			}
			if (isRoot) *detachedRoot = destination;
			else
			{
				copied.emplace(key, destinationUid);
				copied.insert_or_assign(alias, destinationUid);
				if (&consumer == &sourcePool) result.uidMap.insert_or_assign(consumerUid, destinationUid);
			}
			loading.erase(key);
			if (!external.empty()) chain.pop_back();
			return destination;
		}
		catch (...)
		{
			loading.erase(key);
			if (!external.empty()) chain.pop_back();
			throw;
		}
	};
	try
	{
		const auto root = copy(sourcePool, rootUid);
		result.rootUid = detachedRoot ? 0 : root->GetObjectID();
		assets.Commit();
		return result;
	}
	catch (...)
	{
		for (auto it = result.createdUids.rbegin(); it != result.createdUids.rend(); ++it) targetPool.Remove(*it);
		assets.Rollback();
		throw;
	}
}

ResourceImportResult ImportResources(ResourceManager& targetPool, const ResourceManager& sourcePool,
	int rootUid, AssetCopyContext& assets, const ResourceImportCanonical& canonical)
{
	return ImportResourcesImpl(targetPool, sourcePool, rootUid, assets, canonical, nullptr);
}

ResourceImportClosure ImportResourceClosure(ResourceManager& destination, const ResourceManager& source,
	int rootUid, const ResourceImportCanonical& canonical)
{
	AssetCopyContext assets(AssetStore::CreateTransient(), {}, true);
	std::shared_ptr<UID> root;
	auto result = ImportResourcesImpl(destination, source, rootUid, assets, canonical, &root);
	return {std::move(root), std::move(result.createdUids)};
}

ResourceImportResult ImportResources(ResourceManager& destination, const ResourceManager& source,
	int rootUid, AssetCopyContext& assets)
{
	return ImportResources(destination, source, rootUid, assets, {});
}

ResourceImportResult ImportResources(ResourceManager& destination, const ResourceManager& source,
	int rootUid)
{
	AssetCopyContext assets(AssetStore::CreateTransient(), {}, true);
	return ImportResources(destination, source, rootUid, assets);
}

ResourceImportResult ImportResources(ResourceManager& destination, const ResourceManager& source,
	int rootUid, const ResourceImportCanonical& canonical)
{
	AssetCopyContext assets(AssetStore::CreateTransient(), {}, true);
	return ImportResources(destination, source, rootUid, assets, canonical);
}

} // namespace neurus
