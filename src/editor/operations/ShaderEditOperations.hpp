#pragma once

#include "editor/operations/Operation.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "asset/data/shader/ShaderStructSerialize.hpp"

#include <cereal/types/utility.hpp>

namespace neurus {

/// Stores only changed authoring fields; graph topology/layout survive history replay.
class PatchShaderDraftOp : public Operation
{
public:
	PatchShaderDraftOp() = default;
	PatchShaderDraftOp(int uid, ShaderType stage, std::string forward, std::string backward)
		: m_uid(uid), m_stage(stage), m_forward(std::move(forward)), m_backward(std::move(backward)) {}
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderDraftPatchRequested{m_uid, m_stage, m_forward});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<PatchShaderDraftOp>(m_uid, m_stage, m_backward, m_forward);
	}
	std::string Label() const override { return "Edit Shader"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_stage), CEREAL_NVP(m_forward), CEREAL_NVP(m_backward));
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	std::string m_forward, m_backward;
};

/// Replaces only source text; one typing gesture records one operation.
class SetShaderCodeOp : public Operation
{
public:
	SetShaderCodeOp() = default;
	SetShaderCodeOp(int uid, ShaderType stage, std::string before, std::string after)
		: m_uid(uid), m_stage(stage), m_before(std::move(before)), m_after(std::move(after)) {}
	void Apply(OperationContext& ctx) override { ctx.events.Emit(editor::event::ShaderCodeSetRequested{m_uid, m_stage, m_after}); }
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetShaderCodeOp>(m_uid, m_stage, m_after, m_before);
	}
	std::string Label() const override { return "Edit Shader"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_stage), CEREAL_NVP(m_before), CEREAL_NVP(m_after));
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	std::string m_before, m_after;
};

/// Restores one addressed property, including coupled type metadata when needed.
class SetShaderFieldOp : public Operation
{
public:
	SetShaderFieldOp() = default;
	SetShaderFieldOp(int uid, ShaderType stage, ShaderSection section, int index, int subIndex,
	                      std::string field, ShaderFieldValue before, ShaderFieldValue after)
		: m_uid(uid), m_stage(stage), m_section(section), m_index(index), m_subIndex(subIndex),
		  m_field(std::move(field)), m_before(std::move(before)), m_after(std::move(after)) {}
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderFieldSetRequested{m_uid, m_stage, m_section, m_index, m_subIndex, m_field, m_after});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetShaderFieldOp>(
			m_uid, m_stage, m_section, m_index, m_subIndex, m_field, m_after, m_before);
	}
	std::string Label() const override { return "Edit Shader"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_stage), CEREAL_NVP(m_section), CEREAL_NVP(m_index),
		   CEREAL_NVP(m_subIndex), CEREAL_NVP(m_field), CEREAL_NVP(m_before), CEREAL_NVP(m_after));
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	ShaderSection m_section{};
	int m_index = 0, m_subIndex = -1;
	std::string m_field;
	ShaderFieldValue m_before, m_after;
};

/// Inserts/removes exactly one element without replacing its enclosing container.
class InsertShaderElementOp : public Operation
{
public:
	InsertShaderElementOp() = default;
	InsertShaderElementOp(int uid, ShaderType stage, ShaderSection section, int parentIndex,
	                          int index, ShaderElement element, bool insert = true)
		: m_uid(uid), m_stage(stage), m_section(section), m_parentIndex(parentIndex), m_index(index),
		  m_element(std::move(element)), m_insert(insert) {}
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderElementSetRequested{
			m_uid, m_stage, m_section, m_parentIndex, m_index, m_element, m_insert});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<InsertShaderElementOp>(
			m_uid, m_stage, m_section, m_parentIndex, m_index, m_element, !m_insert);
	}
	std::string Label() const override { return "Edit Shader"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_stage), CEREAL_NVP(m_section), CEREAL_NVP(m_parentIndex),
		   CEREAL_NVP(m_index), CEREAL_NVP(m_element), CEREAL_NVP(m_insert));
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	ShaderSection m_section{};
	int m_parentIndex = -1, m_index = 0;
	ShaderElement m_element;
	bool m_insert = true;
};

} // namespace neurus
