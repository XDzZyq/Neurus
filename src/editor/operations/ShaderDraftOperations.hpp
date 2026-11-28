#pragma once

#include "editor/operations/Operation.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "asset/data/shader/ShaderUnit.hpp"

namespace neurus {

class SetShaderDraftOp : public Operation
{
public:
	SetShaderDraftOp() = default;
	SetShaderDraftOp(int uid, ShaderType stage, ShaderUnit before, ShaderUnit after)
		: m_uid(uid), m_stage(stage), m_before(std::move(before)), m_after(std::move(after)) {}
	void Apply(OperationContext& ctx) override { ctx.events.Emit(ShaderDraftChanged{m_uid, m_stage, m_after}); }
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetShaderDraftOp>(m_uid, m_stage, m_after, m_before);
	}
	std::string Label() const override { return "Edit Shader Draft"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_stage), CEREAL_NVP(m_before), CEREAL_NVP(m_after));
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	ShaderUnit m_before, m_after;
};

} // namespace neurus
