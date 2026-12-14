/**
 * @file ResourcePoolArchive.cpp
 * @brief Writes the resource pool as next_uid plus typed {key, type, data} records.
 */

#include "asset/ResourceManager.hpp"
#include "asset/AssetCopyContext.hpp"
#include "asset/ResourceOutputArchive.hpp"
#include "asset/ResourceType.hpp"

#include <cereal/archives/json.hpp>
#include <nlohmann/json.hpp>
#include <sstream>

namespace neurus
{
namespace
{

using Json = nlohmann::ordered_json;

/// Resolve snapshot references without loading or removing deferred source entries.
class SnapshotLookup final : public IResourceLookup
{
public:
	explicit SnapshotLookup(const ResourceManager& source) : m_source(source)
	{
		for (const int id : source.RegisteredIds())
		{
			const auto record = source.ArchivedRecord(id);
			if (!record) continue;
			const auto entry = Json::parse(*record);
			const auto* type = ResourceTypeRegistration::Find(entry.at("type").get_ref<const std::string&>());
			if (!type)
				throw cereal::Exception("Unknown deferred resource type for UID " + std::to_string(id));
			m_temporary.RegisterDeferred(id, type->type, type->Create, record,
				[this, id](UID& resource) { return m_source.ExportSnapshot(id, resource, *this); });
		}
	}

	std::shared_ptr<UID> Get(int id) const override
	{
		if (auto live = m_source.GetLive(id)) return live;
		if (auto snapshot = m_temporary.Get(id)) return snapshot;
		if (m_source.Contains(id))
			throw std::runtime_error("Could not reconstruct deferred export dependency at UID " +
				std::to_string(id));
		return nullptr;
	}
	bool Contains(int id) const override
	{
		return static_cast<bool>(m_source.GetLive(id)) || m_temporary.Contains(id);
	}
	std::shared_ptr<UID> GetByName(std::type_index, const std::string&) const override
	{
		throw std::logic_error("Name lookup is unavailable during resource export");
	}
	std::string SetName(int, const std::string&) override
	{
		throw std::logic_error("Resource export lookup cannot rename resources");
	}
	void ForEachUID(const std::function<void(const std::shared_ptr<UID>&)>&) const override
	{
		throw std::logic_error("Resource enumeration is unavailable during export");
	}
	void ForEachOfType(std::type_index,
		const std::function<void(const std::shared_ptr<UID>&)>&) const override
	{
		throw std::logic_error("Resource enumeration is unavailable during export");
	}

private:
	const ResourceManager& m_source;
	ResourceManager m_temporary;
};

// Emit retained fields into the current cereal node, preserving JSON numbers,
// object key order, nulls and empty containers.
void writeJson(cereal::JSONOutputArchive& ar, const Json& value)
{
	switch (value.type())
	{
	case Json::value_t::object:
		ar.startNode();
		for (const auto& [key, child] : value.items())
		{
			ar.setNextName(key.c_str());
			writeJson(ar, child);
		}
		ar.finishNode();
		break;
	case Json::value_t::array:
		ar.startNode();
		ar.makeArray();
		for (const auto& child : value)
			writeJson(ar, child);
		ar.finishNode();
		break;
	case Json::value_t::string:
		ar(value.get_ref<const std::string&>());
		break;
	case Json::value_t::boolean:
		ar(value.get<bool>());
		break;
	case Json::value_t::number_unsigned:
		ar(value.get<uint64_t>());
		break;
	case Json::value_t::number_integer:
		ar(value.get<int64_t>());
		break;
	case Json::value_t::number_float:
		ar(value.get<double>());
		break;
	case Json::value_t::null:
		ar(nullptr);
		break;
	default:
		throw std::runtime_error("Unsupported JSON value in a pooled resource");
	}
}

} // namespace

void ResourceManager::save(cereal::JSONOutputArchive& ar) const
{
	std::unique_ptr<SnapshotLookup> snapshots;
	auto* output = dynamic_cast<ResourceOutputArchive*>(&ar);
	auto* copies = output ? output->m_context : nullptr;
	if (output)
		snapshots = std::make_unique<SnapshotLookup>(*this);
	ar(cereal::make_nvp("next_uid", res_nextId));
	ar.setNextName("resources_");
	ar.startNode();
	ar.makeArray();
	for (const int id : RegisteredIds())
	{
		if (const auto record = ArchivedRecord(id))
		{
			auto entry = Json::parse(*record);
			const auto* type = ResourceTypeRegistration::Find(entry.at("type").get_ref<const std::string&>());
			if (!type)
				throw cereal::Exception("Unknown deferred resource type for UID " + std::to_string(id));
			// Export metadata into a separate record so the lazy loader can adopt
			// the exact published paths without retaining the temporary object.
			if (snapshots)
			{
				const auto backing = res_deferred.at(id).backing;
				std::shared_ptr<UID> snapshot;
				try { snapshot = snapshots->Get(id); }
				catch (const std::exception&) { snapshot.reset(); }
				if (snapshot && std::type_index(typeid(*snapshot)) == type->type)
				{
					if (copies && copies->m_files && backing)
					{
						std::ostringstream buffer;
						{
							ResourceOutputArchive metadata(buffer, copies);
							metadata.m_deferredResource = true;
							metadata(cereal::make_nvp("key", id), cereal::make_nvp("type", type->name));
							type->WriteBody(metadata, *snapshot);
						}
						const auto saved = Json::parse(buffer.str());
						auto payload = std::make_shared<const std::string>(saved.dump());
						writeJson(ar, saved);
						copies->m_deferred.push_back({backing, {std::move(payload), copies->Destination()}});
						continue;
					}
					ar.startNode();
					ar(cereal::make_nvp("key", id), cereal::make_nvp("type", type->name));
					type->WriteBody(ar, *snapshot);
					ar.finishNode();
					continue;
				}
				if (copies && backing && !backing->store.SameDocument(copies->Destination()))
					throw std::runtime_error("Cannot relocate unreadable deferred UID " + std::to_string(id));
			}
			const auto name = RegisteredName(id);
			if (!type->name_field.empty() && !name.empty())
			{
				auto& data = entry.at("data");
				auto& fields = type->name_depth == 0 ? data : data.at("value0");
				fields[type->name_field] = name;
			}
			writeJson(ar, entry);
			continue;
		}

		const auto resource = Get(id);
		if (!resource) continue;
		const UID& object = *resource;
		const auto* type = ResourceTypeRegistration::Find(typeid(object));
		if (!type)
			throw cereal::Exception("Unregistered pooled resource type for UID " + std::to_string(id));
		ar.startNode();
		ar(cereal::make_nvp("key", id), cereal::make_nvp("type", type->name));
		if (output) output->m_liveResource = true;
		type->WriteBody(ar, object);
		if (output) output->m_liveResource = false;
		ar.finishNode();
	}
	ar.finishNode();
}

} // namespace neurus
