#include "asset/ResourceImport.hpp"

#include "asset/AssetCopyContext.hpp"
#include "asset/AssetStore.hpp"
#include "asset/ResourceManager.hpp"

#include "asset/ResourceInputArchive.hpp"
#include "asset/ResourceOutputArchive.hpp"
#include "asset/ResourceType.hpp"

#include <cereal/archives/json.hpp>

#include <functional>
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
class ImportLookup final : public IResourceLookup
{
public:
	explicit ImportLookup(std::function<std::shared_ptr<UID>(int)> resolve)
		: m_resolve(std::move(resolve)) {}

	std::shared_ptr<UID> Get(int id) const override { return m_resolve(id); }
	bool Contains(int id) const override { return static_cast<bool>(m_resolve(id)); }
	std::shared_ptr<UID> GetByName(std::type_index, const std::string&) const override
	{
		throw std::logic_error("Name lookup is unavailable during resource import");
	}
	std::string SetName(int, const std::string&) override
	{
		throw std::logic_error("Resource import lookup cannot rename resources");
	}
	void ForEachUID(const std::function<void(const std::shared_ptr<UID>&)>&) const override
	{
		throw std::logic_error("Resource enumeration is unavailable during import");
	}
	void ForEachOfType(std::type_index,
		const std::function<void(const std::shared_ptr<UID>&)>&) const override
	{
		throw std::logic_error("Resource enumeration is unavailable during import");
	}

private:
	std::function<std::shared_ptr<UID>(int)> m_resolve;
};

} // namespace

ResourceImportResult ImportResources(ResourceManager& targetPool, const ResourceManager& sourcePool,
	int rootUid, AssetCopyContext& assets)
{
	if (&sourcePool == &targetPool)
		throw std::invalid_argument("Resource import requires a separate source pool");
	ResourceImportResult result;
	std::vector<int> created;
	std::unordered_set<int> loading;
	std::function<std::shared_ptr<UID>(int)> copy;
	ImportLookup lookup([&copy](int id) { return copy(id); });
	copy = [&](int sourceUid) -> std::shared_ptr<UID>
	{
		if (sourceUid <= 0 || !sourcePool.Contains(sourceUid))
			throw std::runtime_error("Missing imported resource UID " + std::to_string(sourceUid));
		if (const auto found = result.uidMap.find(sourceUid); found != result.uidMap.end())
			return targetPool.Get(found->second);
		if (!loading.insert(sourceUid).second)
			throw std::runtime_error("Cyclic resource dependency at UID " + std::to_string(sourceUid));
		try
		{
			const auto source = sourcePool.Get(sourceUid);
			if (!source)
				throw std::runtime_error("Could not load imported resource UID " + std::to_string(sourceUid));
			const auto* type = ResourceTypeRegistration::Find(typeid(*source));
			if (!type)
				throw std::runtime_error("Unregistered imported resource type at UID " + std::to_string(sourceUid));
			std::ostringstream output;
			{
				ResourceOutputArchive archive(output, &assets);
				type->WriteBody(archive, *source);
			}
			auto destination = type->Create();
			if (!destination || std::type_index(typeid(*destination)) != type->type)
				throw std::runtime_error("Invalid factory for imported resource UID " + std::to_string(sourceUid));
			const int destinationUid = targetPool.Register(destination);
			created.push_back(destinationUid);
			std::istringstream input(output.str());
			ResourceInputArchive archive(input, lookup, assets.Destination());
			type->ReadBody(archive, *destination);
			if (!IsUsableResource(*destination))
				throw std::runtime_error("Imported resource is unusable at UID " + std::to_string(sourceUid));
			if (!type->name_field.empty())
			{
				std::string name = sourcePool.RegisteredName(sourceUid);
				if (name.empty()) name = type->ReadName(*source);
				WriteResourceName(*destination, targetPool.SetName(destinationUid, name));
			}
			result.uidMap.emplace(sourceUid, destinationUid);
			loading.erase(sourceUid);
			return destination;
		}
		catch (...)
		{
			loading.erase(sourceUid);
			throw;
		}
	};
	try
	{
		result.rootUid = copy(rootUid)->GetObjectID();
		assets.Commit();
		return result;
	}
	catch (...)
	{
		for (auto it = created.rbegin(); it != created.rend(); ++it) targetPool.Remove(*it);
		assets.Rollback();
		throw;
	}
}

ResourceImportResult ImportResources(ResourceManager& destination, const ResourceManager& source,
	int rootUid)
{
	AssetCopyContext assets(AssetStore::CreateTransient(), {}, true);
	return ImportResources(destination, source, rootUid, assets);
}

} // namespace neurus
