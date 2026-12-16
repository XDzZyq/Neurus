#pragma once

#include "editor/events/GraphEvents.hpp"
#include "editor/operations/Operation.hpp"

namespace neurus {

/** @brief Toggles membership of the default graph created by an explicit edit. */
class CreateRenderGraphOp : public RollbackOperation
{
public:
	CreateRenderGraphOp() = default;

	explicit CreateRenderGraphOp(int uid)
		: m_uid(uid)
	{}

	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::GraphMembershipSetRequested{m_uid, m_present});
	}

	std::unique_ptr<Operation> Inverse() const override
	{
		auto inverse = std::make_unique<CreateRenderGraphOp>(m_uid);
		inverse->m_present = !m_present;
		return inverse;
	}

	std::string Label() const override { return "Create Render Graph"; }
	std::vector<int> RollbackDependentUids() const override { return m_present ? std::vector<int>{m_uid} : std::vector<int>{}; }

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("present", m_present), cereal::make_nvp("uid", m_uid));
	}

private:
	int m_uid = 0;
	bool m_present = true;
};

} // namespace neurus
