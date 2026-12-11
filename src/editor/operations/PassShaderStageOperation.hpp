#pragma once

#include "core/Serialize.hpp"
#include "editor/ShaderDraft.hpp"
#include "editor/operations/GraphOperation.hpp"

namespace neurus {

/// A completed stage transition, or a deferred domain-owned completion record.
class SetPassShaderStageOp : public GraphOperation
{
public:
	SetPassShaderStageOp() = default;
	explicit SetPassShaderStageOp(std::shared_ptr<ShaderDraft> draft) : m_value(std::move(draft)) {}

	bool IsNoOp() const override { return m_value->noOp; }
	void Apply(OperationContext& ctx) override
	{
		if (!IsNoOp())
			ctx.events.Emit(editor::event::PassShaderStageSetRequested{
				m_value->uid, m_value->stage, m_value->after, m_value->portsChanged});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		auto inverse = std::make_shared<ShaderDraft>(*m_value);
		std::swap(inverse->before, inverse->after);
		inverse->source.reset();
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
	std::shared_ptr<ShaderDraft> m_value = std::make_shared<ShaderDraft>();
};

} // namespace neurus
