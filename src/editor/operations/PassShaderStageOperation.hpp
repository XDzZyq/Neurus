#pragma once

#include "asset/data/shader/ShaderUnit.hpp"
#include "core/Serialize.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "editor/operations/Operation.hpp"

namespace neurus {

/// History owns only the stage transition, never a pending compiler request.
struct ShaderStageTransition
{
	int uid = 0;
	ShaderType stage{};
	ShaderUnit before, after;
	bool portsChanged = false;
	bool noOp = false;
};

/// A replayable snapshot at the original position of the stage edit.
class SetPassShaderStageOp : public RollbackOperation
{
public:
	SetPassShaderStageOp() = default;
	explicit SetPassShaderStageOp(std::shared_ptr<ShaderStageTransition> value) : m_value(std::move(value)) {}

	bool IsNoOp() const override { return m_value->noOp; }
	std::optional<int> MutatedResourceUid() const override { return m_value->uid; }
	void Apply(OperationContext& ctx) override
	{
		if (!IsNoOp())
			ctx.events.Emit(editor::event::PassShaderStageSetRequested{
				m_value->uid, m_value->stage, m_value->after, m_value->portsChanged});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		auto inverse = std::make_shared<ShaderStageTransition>(*m_value);
		std::swap(inverse->before, inverse->after);
		return std::make_unique<SetPassShaderStageOp>(std::move(inverse));
	}
	std::string Label() const override { return "Edit Pass Shader Stage"; }

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("m_uid", m_value->uid), cereal::make_nvp("m_stage", m_value->stage),
		   cereal::make_nvp("m_before", m_value->before), cereal::make_nvp("m_after", m_value->after),
		   cereal::make_nvp("m_portsChanged", m_value->portsChanged));
		archive::Optional(ar, cereal::make_nvp("beforeSpv", m_value->before.spv),
		                  cereal::make_nvp("afterSpv", m_value->after.spv));
		ar(cereal::make_nvp("beforeDirty", m_value->before.compileDirty),
		   cereal::make_nvp("afterDirty", m_value->after.compileDirty));
	}

private:
	std::shared_ptr<ShaderStageTransition> m_value = std::make_shared<ShaderStageTransition>();
};

} // namespace neurus
