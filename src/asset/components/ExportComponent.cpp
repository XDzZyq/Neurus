#include "asset/components/ExportComponent.hpp"

#include "asset/ResourceManager.hpp"
#include "asset/ResourceType.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <unordered_set>

namespace neurus::project
{
namespace
{
std::string Canonical(const std::string& id)
{
	if (id.empty() || !((id[0] >= 'A' && id[0] <= 'Z') || (id[0] >= 'a' && id[0] <= 'z')))
		throw std::invalid_argument("Invalid export ID: " + id);
	std::string key;
	key.reserve(id.size());
	for (const unsigned char ch : id)
	{
		if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
		      (ch >= '0' && ch <= '9') || ch == '_'))
			throw std::invalid_argument("Invalid export ID: " + id);
		key.push_back(ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : static_cast<char>(ch));
	}
	return key;
}
} // namespace

ExportComponent::ExportComponent(ResourceManager& resources)
	: m_resources(&resources), m_owned(std::make_shared<ExportState>()), m_state(m_owned.get())
{
	BindProtection();
}

ExportComponent::ExportComponent(ResourceManager& resources, ExportState& state)
	: m_resources(&resources), m_state(&state)
{
	if (!state.validationCopy) BindProtection();
}

void ExportComponent::SyncGuard()
{
	if (!m_state->guard) return;
	std::vector<int> ids;
	ids.reserve(m_state->entries.size());
	for (const auto& entry : m_state->entries) ids.push_back(entry.uid);
	m_resources->UpdateExportGuard(m_state->guard, ids);
}

void ExportComponent::BindProtection()
{
	if (m_state->guard && !m_resources->OwnsExportGuard(m_state->guard))
		throw std::invalid_argument("Export state guard belongs to another resource pool");
	if (!m_state->guard) m_state->guard = m_resources->CreateExportGuard();
	SyncGuard();
}

std::string ExportComponent::TypeOf(int uid) const
{
	if (m_resources->IsReadOnly(uid))
		throw std::invalid_argument("External resource UID " + std::to_string(uid) +
			" cannot be a local export root");
	const auto type = m_resources->RegisteredTypeName(uid);
	if (type.empty())
		throw std::invalid_argument("Missing or unregistered export target UID " + std::to_string(uid));
	return type;
}

void ExportComponent::Mark(int uid, std::string id)
{
	const auto key = Canonical(id);
	for (const auto& existing : m_state->entries)
		if (Canonical(existing.id) == key)
			throw std::invalid_argument("Duplicate export ID: " + id + " conflicts with " + existing.id);
	const auto type = TypeOf(uid);
	m_state->entries.push_back({std::move(id), uid, type});
	SyncGuard();
}

bool ExportComponent::Unmark(const std::string& id)
{
	const auto key = Canonical(id);
	auto& entries = m_state->entries;
	const auto found = std::find_if(entries.begin(), entries.end(), [&](const auto& entry) {
		return Canonical(entry.id) == key;
	});
	if (found == entries.end()) return false;
	entries.erase(found);
	SyncGuard();
	return true;
}

void ExportComponent::Retarget(const std::string& id, int uid)
{
	const auto key = Canonical(id);
	auto& entries = m_state->entries;
	const auto found = std::find_if(entries.begin(), entries.end(), [&](const auto& entry) {
		return Canonical(entry.id) == key;
	});
	if (found == entries.end()) throw std::invalid_argument("Missing export ID: " + id);
	const auto type = TypeOf(uid);
	found->uid = uid;
	found->type = type;
	SyncGuard();
}

void ExportComponent::Save(cereal::JSONOutputArchive& ar) const
{
	if (m_state->entries.empty()) return;
	std::unordered_set<std::string> ids;
	ar.setNextName(Key());
	ar.startNode();
	ar.setNextName("exports");
	ar.startNode();
	ar.makeArray();
	for (const auto& entry : m_state->entries)
	{
		if (!ids.insert(Canonical(entry.id)).second)
			throw std::runtime_error("Duplicate export ID: " + entry.id);
		const auto type = TypeOf(entry.uid);
		if (entry.type != type)
			throw std::runtime_error("Export " + entry.id + " type mismatch for UID " + std::to_string(entry.uid));
		ar.startNode();
		ar(cereal::make_nvp("id", entry.id), cereal::make_nvp("uid", entry.uid),
		   cereal::make_nvp("type", entry.type));
		ar.finishNode();
	}
	ar.finishNode();
	ar.finishNode();
}

void ExportComponent::LoadJson(const std::string& object)
{
	const auto parsed = nlohmann::ordered_json::parse(object);
	std::vector<ExportEntry> incoming;
	const auto component = parsed.find(Key());
	if (component != parsed.end())
	{
		if (!component->is_object() || !component->contains("exports") || !component->at("exports").is_array())
			throw std::runtime_error("Invalid proj_exports: expected exports array");
		std::unordered_set<std::string> ids;
		for (const auto& item : component->at("exports"))
		{
			if (!item.is_object() || item.size() != 3 || !item.contains("id") || !item.contains("uid") ||
			    !item.contains("type") || !item.at("id").is_string() || !item.at("uid").is_number_integer() ||
			    !item.at("type").is_string())
				throw std::runtime_error("Invalid proj_exports export record");
			const std::string id = item.at("id").get<std::string>();
			const auto key = Canonical(id);
			if (!ids.insert(key).second)
				throw std::runtime_error("Duplicate export ID: " + id);
			const auto& uidField = item.at("uid");
			if (uidField.is_number_unsigned() && uidField.get<uint64_t>() > static_cast<uint64_t>(std::numeric_limits<int>::max()))
				throw std::runtime_error("Invalid export " + id + " UID");
			const auto uidValue = uidField.get<int64_t>();
			if (uidValue <= 0 || uidValue > std::numeric_limits<int>::max())
				throw std::runtime_error("Invalid export " + id + " UID");
			const int uid = static_cast<int>(uidValue);
			const std::string type = item.at("type").get<std::string>();
			if (!ResourceTypeRegistration::Find(type))
				throw std::runtime_error("Export " + id + " has unknown type " + type);
			const std::string actual = m_resources->RegisteredTypeName(uid);
			if (!m_resources->ExternalId(uid).empty())
				throw std::runtime_error("Export " + id + " cannot target external UID " +
					std::to_string(uid));
			if (actual.empty())
				throw std::runtime_error("Export " + id + " missing target UID " + std::to_string(uid));
			if (actual != type)
				throw std::runtime_error("Export " + id + " type mismatch: " + type + " != " + actual);
			incoming.push_back({id, uid, type});
		}
	}
	m_state->entries = std::move(incoming);
	BindProtection();
}
} // namespace neurus::project
