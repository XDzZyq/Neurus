/**
 * @file ResourcePoolArchive.cpp
 * @brief Writes the resource pool as next_uid plus typed {key, type, data} records.
 */

#include "asset/ResourceManager.hpp"
#include "asset/AssetCopyContext.hpp"
#include "asset/ResourceOutputArchive.hpp"
#include "asset/ResourceType.hpp"
#include "asset/data/ShaderData.hpp"

#include <cereal/archives/json.hpp>
#include <nlohmann/json.hpp>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace neurus
{
namespace
{

using Json = nlohmann::ordered_json;

/// Resolve snapshot references without loading or removing deferred source entries.
class SnapshotLookup final : public IResourceResolver
{
public:
	SnapshotLookup(const ResourceManager& source, const std::vector<int>& ids) : m_source(source)
	{
		for (const int id : ids)
		{
			if (!source.ExternalId(id).empty())
			{
				// Metadata-only snapshots need the exact type and UID of an
				// external dependency, never its provider body. Keep the stand-in
				// entirely inside this isolated lookup.
				const auto* type = ResourceTypeRegistration::Find(source.RegisteredTypeName(id));
				if (!type)
					throw cereal::Exception("Unknown external resource type for UID " + std::to_string(id));
				m_temporary.RegisterDeferred(id, type->type, type->Create);
				continue;
			}
			const auto record = source.ArchivedRecord(id);
			if (!record) continue;
			const auto entry = Json::parse(*record);
			const auto* type = ResourceTypeRegistration::Find(entry.at("type").get_ref<const std::string&>());
			if (!type)
				throw cereal::Exception("Unknown deferred resource type for UID " + std::to_string(id));
			m_types.emplace(id, type);
			m_temporary.RegisterDeferred(id, type->type, type->Create, record,
				[this, id](UID& resource) { return m_source.ExportSnapshot(id, resource, *this); });
		}
	}

	std::shared_ptr<UID> Prepared(int id) const { return m_temporary.GetLive(id); }
	const ResourceTypeRegistration* Type(int id) const { return m_types.at(id); }

	std::shared_ptr<UID> Get(int id) const override
	{
		if (!m_source.ExternalId(id).empty())
			return m_temporary.Get(id);
		if (auto live = m_source.GetLive(id)) return live;
		if (auto snapshot = m_temporary.Get(id)) return snapshot;
		if (m_source.Contains(id))
			throw std::runtime_error("Could not reconstruct deferred export dependency at UID " +
				std::to_string(id));
		return nullptr;
	}

private:
	const ResourceManager& m_source;
	ResourceManager m_temporary;
	std::unordered_map<int, const ResourceTypeRegistration*> m_types;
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
	const auto ids = RegisteredIds();
	if (output)
	{
		snapshots = std::make_unique<SnapshotLookup>(*this, ids);
		// An include discovered by the last shader can change the layout of
		// the first. Retain metadata in the snapshot pool for the write pass.
		for (const int id : ids)
		{
			if (IsReadOnly(id) && ExternalId(id).empty()) continue;
			if (!ExternalId(id).empty()) continue;
			const bool deferred = static_cast<bool>(ArchivedRecord(id));
			auto resource = GetLive(id);
			if (deferred)
			{
				try { resource = snapshots->Get(id); }
				catch (const std::exception&) { resource.reset(); }
			}
			else if (!resource && copies)
				throw std::runtime_error("Cannot export deferred UID without metadata: " + std::to_string(id));
			if (const auto* shader = dynamic_cast<const ShaderData*>(resource.get()))
				shader->PrepareSourceExport(*output, deferred);
		}
	}
	ar(cereal::make_nvp("next_uid", res_nextId));
	ar.setNextName("resources_");
	ar.startNode();
	ar.makeArray();
	for (const int id : ids)
	{
		if (IsReadOnly(id) && ExternalId(id).empty()) continue;
		if (const auto external = ExternalId(id); !external.empty())
		{
			ar.startNode();
			ar(cereal::make_nvp("key", id), cereal::make_nvp("type", RegisteredTypeName(id)),
				cereal::make_nvp("external", external));
			ar.finishNode();
			continue;
		}
		if (const auto record = ArchivedRecord(id))
		{
			// Export metadata into a separate record so the lazy loader can adopt
			// the exact published paths without retaining the temporary object.
			if (snapshots)
			{
				const auto* type = snapshots->Type(id);
				const auto backing = res_deferred.at(id).backing;
				const auto snapshot = snapshots->Prepared(id);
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
			auto entry = Json::parse(*record);
			const auto* type = ResourceTypeRegistration::Find(entry.at("type").get_ref<const std::string&>());
			if (!type)
				throw cereal::Exception("Unknown deferred resource type for UID " + std::to_string(id));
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
