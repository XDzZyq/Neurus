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

} // namespace neurus
