#pragma once

#include "editor/events/ExportEvents.hpp"
#include "editor/operations/Operation.hpp"

#include <cereal/types/optional.hpp>
#include <cereal/types/map.hpp>
#include <cereal/types/vector.hpp>
#include <cstddef>
#include <optional>

namespace neurus::project {

template<class Archive> void serialize(Archive& ar, ExportEntry& entry)
{
	ar(CEREAL_NVP(entry.id), CEREAL_NVP(entry.uid), CEREAL_NVP(entry.type));
}

} // namespace neurus::project

namespace neurus {

class SetExportEntryOp final : public RollbackOperation
{
public:
	SetExportEntryOp() = default;
	SetExportEntryOp(std::size_t index, std::optional<project::ExportEntry> before,
	                 std::optional<project::ExportEntry> after)
		: m_index(index), m_before(std::move(before)), m_after(std::move(after)) {}
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ExportEntrySetRequested{m_index, m_before, m_after});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetExportEntryOp>(m_index, m_after, m_before);
	}
	std::string Label() const override { return "Edit Project Exports"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_index), CEREAL_NVP(m_before), CEREAL_NVP(m_after));
	}
private:
	std::size_t m_index = 0;
	std::optional<project::ExportEntry> m_before, m_after;
};

class AppendShaderExportOp final : public RollbackOperation
{
public:
	AppendShaderExportOp() = default;
	AppendShaderExportOp(int uid, std::string type, std::string name, ShaderExportArchive archive,
	                    bool present = true)
		: m_uid(uid), m_present(present), m_type(std::move(type)), m_name(std::move(name)),
		  m_archive(std::move(archive)) {}
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderExportMembershipSetRequested{
			m_uid, m_present, m_type, m_name, m_archive});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<AppendShaderExportOp>(m_uid, m_type, m_name, m_archive, !m_present);
	}
	std::string Label() const override { return "Append Shader Export"; }
	std::vector<int> RollbackDependentUids() const override { return m_present ? std::vector<int>{m_uid} : std::vector<int>{}; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_present), CEREAL_NVP(m_type),
		   CEREAL_NVP(m_name), CEREAL_NVP(m_archive));
	}
private:
	int m_uid = 0;
	bool m_present = true;
	std::string m_type, m_name;
	ShaderExportArchive m_archive;
};

class ReferenceAssetOp final : public RollbackOperation
{
public:
	ReferenceAssetOp() = default;
	ReferenceAssetOp(std::string id, ReferenceArchive archive, bool present = true)
		: m_present(present), m_id(std::move(id)), m_archive(std::move(archive)) {}
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ReferenceMembershipSetRequested{m_present, m_id, m_archive});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<ReferenceAssetOp>(m_id, m_archive, !m_present);
	}
	std::string Label() const override { return "Reference Asset"; }
	std::vector<int> RollbackDependentUids() const override
	{
		return m_present ? m_archive.uids : std::vector<int>{};
	}
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_present), CEREAL_NVP(m_id), CEREAL_NVP(m_archive));
	}
private:
	bool m_present = true;
	std::string m_id;
	ReferenceArchive m_archive;
};

class AppendAssetOp final : public RollbackOperation
{
public:
	AppendAssetOp() = default;
	explicit AppendAssetOp(ReferenceArchive archive, bool present = true)
		: m_archive(std::move(archive)), m_present(present) {}
	void Apply(OperationContext& ctx) override
	{
		try
		{
			ctx.events.Emit(editor::event::LocalAssetMembershipSetRequested{m_present, m_archive});
		}
		catch (const LocalAssetRemovalBlocked& blocked)
		{
			// The Editor/resource preflight throws this only before a removal
			// mutates anything; never treat other Apply failures as retryable.
			throw ReplayRefused(blocked.what());
		}
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<AppendAssetOp>(m_archive, !m_present);
	}
	std::string Label() const override { return "Append Asset"; }
	std::vector<int> RollbackDependentUids() const override
	{
		return m_present ? m_archive.uids : std::vector<int>{};
	}
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_archive), CEREAL_NVP(m_present));
	}
private:
	ReferenceArchive m_archive;
	bool m_present = true;
};

class SetExternalIdentityOp final : public RollbackOperation
{
public:
	SetExternalIdentityOp() = default;
	SetExternalIdentityOp(int uid, std::string before, std::string after, ReferenceArchive archive = {},
	                      bool firstDemand = false, bool restoreDeferred = false)
		: m_uid(uid), m_before(std::move(before)), m_after(std::move(after)),
		  m_archive(std::move(archive)), m_firstDemand(firstDemand),
		  m_restoreDeferred(restoreDeferred) {}
	const std::vector<int>& ClosureUids() const { return m_archive.uids; }
	std::optional<int> RollbackDependentUid() const override
	{
		return !m_before.empty() && m_after.empty() ? std::optional<int>{m_uid} : std::nullopt;
	}
	std::vector<int> RollbackDependentUids() const override
	{
		if (!RollbackDependentUid()) return {};
		auto uids = m_archive.uids;
		uids.push_back(m_uid);
		return uids;
	}
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ExternalIdentitySetRequested{
			m_uid, m_before.empty() ? m_after : m_before, m_archive, m_after.empty(), m_restoreDeferred});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetExternalIdentityOp>(m_uid, m_after, m_before, m_archive);
	}
	std::unique_ptr<Operation> Compensation() const override
	{
		return std::make_unique<SetExternalIdentityOp>(m_uid, m_after, m_before,
			m_archive, false, m_firstDemand);
	}
	std::string Label() const override { return "Make Local"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_before), CEREAL_NVP(m_after), CEREAL_NVP(m_archive));
	}
private:
	int m_uid = 0;
	std::string m_before, m_after;
	ReferenceArchive m_archive;
	bool m_firstDemand = false; // Only the original operation can compensate first demand.
	bool m_restoreDeferred = false; // Transient compensation state, never serialized.
};

} // namespace neurus
