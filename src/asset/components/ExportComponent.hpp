#pragma once

#include "asset/Serializable.hpp"
#include "asset/ResourceManager.hpp"

#include <memory>
#include <string>
#include <vector>

namespace neurus { class ResourceManager; }

namespace neurus::project
{

struct ExportEntry
{
	std::string id;
	int uid = 0;
	std::string type;
	bool operator==(const ExportEntry&) const = default;
};

/// Editor-owned export state. Project components only bind to it; no project
/// wrapper owns its records, so rebuilding a wrapper does not discard edits.
struct ExportState
{
	std::vector<ExportEntry> entries;
	std::shared_ptr<ResourceManager::ExportGuard> guard;
	bool validationCopy = false;
	/// Copies are validation scratch: they do not borrow the authoritative guard.
	ExportState() = default;
	ExportState(const ExportState& other) : entries(other.entries), validationCopy(true) {}
	ExportState& operator=(const ExportState& other)
	{
		if (this != &other) entries = other.entries;
		return *this;
	}
};

class ExportComponent final : public Serializable
{
public:
	explicit ExportComponent(ResourceManager& resources);
	ExportComponent(ResourceManager& resources, ExportState& state);
	/// Copies bind the same state; useful when registering an existing component.
	ExportComponent(const ExportComponent&) = default;

	const char* Key() const noexcept override { return "proj_exports"; }
	void Save(cereal::JSONOutputArchive& ar) const override;
	void LoadJson(const std::string& object) override;

	void Mark(int uid, std::string id);
	bool Unmark(const std::string& id);
	void Retarget(const std::string& id, int uid);
	/// Bind authoritative state after validated edits; scratch copies remain unbound.
	void BindProtection();
	const std::vector<ExportEntry>& Entries() const noexcept { return m_state->entries; }
	ExportState& State() noexcept { return *m_state; }

private:
	ResourceManager* m_resources;
	std::shared_ptr<ExportState> m_owned;
	ExportState* m_state;
	std::string TypeOf(int uid) const;
	void SyncGuard();
};

} // namespace neurus::project
