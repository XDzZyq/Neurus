#pragma once

#include "editor/operations/Operation.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "asset/data/shader/ShaderStructSerialize.hpp"

#include <cereal/types/utility.hpp>
#include <cereal/types/map.hpp>
#include <cereal/types/optional.hpp>
#include <cereal/types/vector.hpp>

namespace neurus {

template<class Archive> void serialize(Archive& ar, ShaderValueSocket& value)
{
	ar(value.id, value.type, value.semantic, value.defaultValue, value.effect,
	   value.sourceStorage, value.sourceDeclaration);
}

template<class Archive> void serialize(Archive& ar, ShaderComputationNode& value)
{
	ar(value.id, value.function, value.region, value.label, value.kind,
	   value.operation, value.type, value.value, value.member, value.variableTag, value.sourcePath,
	   value.syntax, value.properties, value.x, value.y, value.width, value.positioned, value.editable);
}

template<class Archive> void serialize(Archive& ar, ShaderGraphSocketValue& value)
{
	ar(value.name, value.data);
}
template<class Archive> void serialize(Archive& ar, ShaderGraphLinkValue& value)
{
	ar(value.sourceNode, value.output, value.targetNode, value.input);
}
template<class Archive> void save(Archive& ar, const ShaderGraphNodeValue& value)
{
	if (!value.node) throw std::invalid_argument("Shader graph node value is missing");
	std::vector<ShaderGraphSocketValue> inputs, outputs;
	for (const auto& input : value.node->inputs) inputs.push_back({input->name, input->data});
	for (const auto& output : value.node->outputs) outputs.push_back({output->name, output->data});
	ar(value.node->name, value.node->data, inputs, outputs, value.links, value.index);
}
template<class Archive> void load(Archive& ar, ShaderGraphNodeValue& value)
{
	auto node = std::make_shared<Node<ShaderValueSocket, ShaderComputationNode>>();
	std::vector<ShaderGraphSocketValue> inputs, outputs;
	ar(node->name, node->data, inputs, outputs, value.links, value.index);
	for (auto& input : inputs) node->AddInput(std::move(input.name))->data = std::move(input.data);
	for (auto& output : outputs) node->AddOutput(std::move(output.name))->data = std::move(output.data);
	value.node = std::move(node);
}
template<class Archive> void serialize(Archive& ar, ShaderGraphConnectionValue& value)
{
	ar(value.sourceNode, value.output, value.inputType, value.nodeType, value.outputType);
}
template<class Archive> void serialize(Archive& ar, ShaderGraphRegion& value)
{
	ar(value.id, value.parent, value.function, value.conditionNode, value.whenTrue,
	   value.kind, value.statements);
}
template<class Archive> void serialize(Archive& ar, ShaderGraphLoopSlot& value)
{
	ar(value.id, value.name, value.type, value.beginInput, value.beginOutput,
	   value.endInput, value.endOutput);
}
template<class Archive> void serialize(Archive& ar, ShaderGraphLoop& value)
{
	ar(value.id, value.function, value.parent, value.beginNode, value.endNode,
	   value.headerRegion, value.bodyRegion, value.stepRegion, value.carried);
}

/// Replaces only source text; one typing gesture records one operation.
class SetShaderCodeOp : public Operation
{
public:
	SetShaderCodeOp() = default;
	SetShaderCodeOp(int uid, ShaderType stage, std::string before, std::string after)
		: m_uid(uid), m_stage(stage), m_before(std::move(before)), m_after(std::move(after)) {}
	FailurePolicy OnFailure() const override { return FailurePolicy::Reapply; }
	std::optional<int> MutatedResourceUid() const override { return m_uid; }
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderCodeSetRequested{m_uid, m_stage, m_after});
	}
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

class SetNeuralCodeOp : public Operation
{
public:
	SetNeuralCodeOp() = default;
	SetNeuralCodeOp(int uid, std::string before, std::string after)
		: m_uid(uid), m_before(std::move(before)), m_after(std::move(after)) {}
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::NeuralCodeSetRequested{m_uid, m_after});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetNeuralCodeOp>(m_uid, m_after, m_before);
	}
	std::string Label() const override { return "Edit Neural Shader"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_before), CEREAL_NVP(m_after));
	}
private:
	int m_uid = 0;
	std::string m_before, m_after;
};

/// Publishes one neural program snapshot (source plus manifest) and its ports.
class SetNeuralCompiledProgramOp : public RollbackOperation
{
public:
	SetNeuralCompiledProgramOp() = default;
	SetNeuralCompiledProgramOp(int uid, NeuralProgram before, NeuralProgram after)
		: m_uid(uid), m_before(std::move(before)), m_after(std::move(after)) {}
	std::optional<int> MutatedResourceUid() const override { return m_uid; }
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::NeuralCompiledProgramSetRequested{
			m_uid, m_after.source, m_after.manifest});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetNeuralCompiledProgramOp>(m_uid, m_after, m_before);
	}
	std::string Label() const override { return "Compile Neural Shader"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_before), CEREAL_NVP(m_after));
	}
private:
	int m_uid = 0;
	NeuralProgram m_before, m_after;
};

/// Graph creation is replayed from source. Subsequent edits have their own operations.
class SetShaderGraphPresenceOp : public Operation
{
public:
	SetShaderGraphPresenceOp() = default;
	SetShaderGraphPresenceOp(int uid, std::vector<ShaderType> stages, bool present)
		: m_uid(uid), m_stages(std::move(stages)), m_present(present)
	{}

	std::optional<int> MutatedResourceUid() const override { return m_uid; }
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderGraphPresenceSetRequested{m_uid, m_stages, m_present});
	}

	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetShaderGraphPresenceOp>(m_uid, m_stages, !m_present);
	}

	std::string Label() const override { return "Create Shader Graph"; }

	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_stages), CEREAL_NVP(m_present));
	}

private:
	int m_uid = 0;
	std::vector<ShaderType> m_stages;
	bool m_present = false;
};

/// Adds, removes, or changes one computation node and its incident links.
class ShaderGraphNodeOp : public Operation
{
public:
	ShaderGraphNodeOp() = default;
	ShaderGraphNodeOp(int uid, ShaderType stage, std::string node,
	                  std::optional<ShaderGraphNodeValue> before,
	                  std::optional<ShaderGraphNodeValue> after,
	                  std::uint64_t beforeId, std::uint64_t afterId,
	                  bool beforeAuthored, bool afterAuthored)
		: m_uid(uid), m_stage(stage), m_node(std::move(node)), m_before(std::move(before)),
		  m_after(std::move(after)), m_beforeId(beforeId), m_afterId(afterId),
		  m_beforeAuthored(beforeAuthored), m_afterAuthored(afterAuthored) {}
	std::optional<int> MutatedResourceUid() const override { return m_uid; }
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderGraphNodeSetRequested{
			m_uid, m_stage, m_node, m_after, m_afterId, m_afterAuthored});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<ShaderGraphNodeOp>(m_uid, m_stage, m_node, m_after, m_before,
			m_afterId, m_beforeId, m_afterAuthored, m_beforeAuthored);
	}
	std::string Label() const override { return "Edit Shader Graph Node"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(m_uid, m_stage, m_node, m_before, m_after, m_beforeId, m_afterId,
		   m_beforeAuthored, m_afterAuthored);
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	std::string m_node;
	std::optional<ShaderGraphNodeValue> m_before, m_after;
	std::uint64_t m_beforeId = 1, m_afterId = 1;
	bool m_beforeAuthored = false, m_afterAuthored = false;
};

class SetShaderGraphNodePositionOp : public Operation
{
public:
	SetShaderGraphNodePositionOp() = default;
	SetShaderGraphNodePositionOp(int uid, ShaderType stage, std::string node,
	                             float oldX, float oldY, bool oldPositioned,
	                             float x, float y, bool positioned)
		: m_uid(uid), m_stage(stage), m_node(std::move(node)), m_oldX(oldX), m_oldY(oldY),
		  m_oldPositioned(oldPositioned), m_x(x), m_y(y), m_positioned(positioned) {}
	std::optional<int> MutatedResourceUid() const override { return m_uid; }
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderGraphNodePositionSetRequested{
			m_uid, m_stage, m_node, m_x, m_y, m_positioned});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetShaderGraphNodePositionOp>(m_uid, m_stage, m_node,
			m_x, m_y, m_positioned, m_oldX, m_oldY, m_oldPositioned);
	}
	std::string Label() const override { return "Move Shader Graph Node"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(m_uid, m_stage, m_node, m_oldX, m_oldY, m_oldPositioned, m_x, m_y, m_positioned);
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	std::string m_node;
	float m_oldX = 0, m_oldY = 0, m_x = 0, m_y = 0;
	bool m_oldPositioned = false, m_positioned = false;
};

class SetShaderGraphNodeWidthOp : public Operation
{
public:
	SetShaderGraphNodeWidthOp() = default;
	SetShaderGraphNodeWidthOp(int uid, ShaderType stage, std::string node,
		float before, float oldX, float oldY, bool oldPositioned,
		float after, float x, float y, bool positioned)
		: m_uid(uid), m_stage(stage), m_node(std::move(node)), m_before(before), m_after(after),
		  m_oldX(oldX), m_oldY(oldY), m_x(x), m_y(y),
		  m_oldPositioned(oldPositioned), m_positioned(positioned) {}
	std::optional<int> MutatedResourceUid() const override { return m_uid; }
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderGraphNodeWidthSetRequested{
			m_uid, m_stage, m_node, m_after, m_x, m_y, m_positioned});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetShaderGraphNodeWidthOp>(m_uid, m_stage, m_node,
			m_after, m_x, m_y, m_positioned, m_before, m_oldX, m_oldY, m_oldPositioned);
	}
	std::string Label() const override { return "Resize Shader Graph Node"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(m_uid, m_stage, m_node, m_before, m_oldX, m_oldY, m_oldPositioned,
		   m_after, m_x, m_y, m_positioned);
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	std::string m_node;
	float m_before = 0.0f, m_after = 0.0f;
	float m_oldX = 0, m_oldY = 0, m_x = 0, m_y = 0;
	bool m_oldPositioned = false, m_positioned = false;
};

/// Restores one input edge and its inferred socket types.
class ShaderGraphConnectionOp : public Operation
{
public:
	ShaderGraphConnectionOp() = default;
	ShaderGraphConnectionOp(int uid, ShaderType stage, std::string node, std::string input,
	                        ShaderGraphConnectionValue before,
	                        ShaderGraphConnectionValue after,
	                        bool beforeAuthored, bool afterAuthored)
		: m_uid(uid), m_stage(stage), m_node(std::move(node)), m_input(std::move(input)),
		  m_before(std::move(before)), m_after(std::move(after)),
		  m_beforeAuthored(beforeAuthored), m_afterAuthored(afterAuthored) {}
	std::optional<int> MutatedResourceUid() const override { return m_uid; }
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderGraphConnectionSetRequested{
			m_uid, m_stage, m_node, m_input, m_after, m_afterAuthored});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<ShaderGraphConnectionOp>(m_uid, m_stage, m_node, m_input,
			m_after, m_before, m_afterAuthored, m_beforeAuthored);
	}
	std::string Label() const override { return "Connect Shader Graph"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(m_uid, m_stage, m_node, m_input, m_before, m_after, m_beforeAuthored, m_afterAuthored);
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	std::string m_node, m_input;
	ShaderGraphConnectionValue m_before, m_after;
	bool m_beforeAuthored = false, m_afterAuthored = false;
};

/// Changes one structured region without storing a shader draft.
class ShaderGraphRegionOp : public Operation
{
public:
	ShaderGraphRegionOp() = default;
	ShaderGraphRegionOp(int uid, ShaderType stage, std::string function, std::string region,
	                    std::optional<ShaderGraphRegion> before,
	                    std::optional<ShaderGraphRegion> after,
	                    std::size_t beforeIndex, std::size_t afterIndex,
	                    bool beforeAuthored, bool afterAuthored)
		: m_uid(uid), m_stage(stage), m_function(std::move(function)), m_region(std::move(region)),
		  m_before(std::move(before)), m_after(std::move(after)),
		  m_beforeIndex(beforeIndex), m_afterIndex(afterIndex),
		  m_beforeAuthored(beforeAuthored), m_afterAuthored(afterAuthored) {}
	std::optional<int> MutatedResourceUid() const override { return m_uid; }
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderGraphRegionSetRequested{
			m_uid, m_stage, m_function, m_region, m_after, m_afterIndex, m_afterAuthored});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<ShaderGraphRegionOp>(m_uid, m_stage, m_function, m_region,
			m_after, m_before, m_afterIndex, m_beforeIndex, m_afterAuthored, m_beforeAuthored);
	}
	std::string Label() const override { return "Edit Shader Graph Region"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(m_uid, m_stage, m_function, m_region, m_before, m_after, m_beforeIndex, m_afterIndex,
		   m_beforeAuthored, m_afterAuthored);
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	std::string m_function, m_region;
	std::optional<ShaderGraphRegion> m_before, m_after;
	std::size_t m_beforeIndex = 0, m_afterIndex = 0;
	bool m_beforeAuthored = false, m_afterAuthored = false;
};

/// Adds or removes one paired loop record; carried slots have their own operation.
class ShaderGraphLoopOp : public Operation
{
public:
	ShaderGraphLoopOp() = default;
	ShaderGraphLoopOp(int uid, ShaderType stage, std::string loopId,
	                  std::optional<ShaderGraphLoop> before,
	                  std::optional<ShaderGraphLoop> after,
	                  std::size_t beforeIndex, std::size_t afterIndex,
	                  bool beforeAuthored, bool afterAuthored)
		: m_uid(uid), m_stage(stage), m_loopId(std::move(loopId)),
		  m_before(std::move(before)), m_after(std::move(after)),
		  m_beforeIndex(beforeIndex), m_afterIndex(afterIndex),
		  m_beforeAuthored(beforeAuthored), m_afterAuthored(afterAuthored) {}
	std::optional<int> MutatedResourceUid() const override { return m_uid; }
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderGraphLoopSetRequested{
			m_uid, m_stage, m_loopId, m_after, m_afterIndex, m_afterAuthored});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<ShaderGraphLoopOp>(m_uid, m_stage, m_loopId,
			m_after, m_before, m_afterIndex, m_beforeIndex, m_afterAuthored, m_beforeAuthored);
	}
	std::string Label() const override { return "Edit Shader Loop Zone"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(m_uid, m_stage, m_loopId, m_before, m_after, m_beforeIndex, m_afterIndex,
		   m_beforeAuthored, m_afterAuthored);
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	std::string m_loopId;
	std::optional<ShaderGraphLoop> m_before, m_after;
	std::size_t m_beforeIndex = 0, m_afterIndex = 0;
	bool m_beforeAuthored = false, m_afterAuthored = false;
};

/// Changes one carried value and its stable boundary socket identities.
class ShaderGraphLoopSlotOp : public Operation
{
public:
	ShaderGraphLoopSlotOp() = default;
	ShaderGraphLoopSlotOp(int uid, ShaderType stage, std::string loopId, std::string slotId,
	                      std::optional<ShaderGraphLoopSlot> before,
	                      std::optional<ShaderGraphLoopSlot> after,
	                      std::size_t beforeIndex, std::size_t afterIndex,
	                      bool beforeAuthored, bool afterAuthored)
		: m_uid(uid), m_stage(stage), m_loopId(std::move(loopId)), m_slotId(std::move(slotId)),
		  m_before(std::move(before)), m_after(std::move(after)),
		  m_beforeIndex(beforeIndex), m_afterIndex(afterIndex),
		  m_beforeAuthored(beforeAuthored), m_afterAuthored(afterAuthored) {}
	std::optional<int> MutatedResourceUid() const override { return m_uid; }
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderGraphLoopSlotSetRequested{
			m_uid, m_stage, m_loopId, m_slotId, m_after, m_afterIndex, m_afterAuthored});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<ShaderGraphLoopSlotOp>(m_uid, m_stage, m_loopId, m_slotId,
			m_after, m_before, m_afterIndex, m_beforeIndex, m_afterAuthored, m_beforeAuthored);
	}
	std::string Label() const override { return "Edit Shader Loop Slot"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(m_uid, m_stage, m_loopId, m_slotId, m_before, m_after, m_beforeIndex,
		   m_afterIndex, m_beforeAuthored, m_afterAuthored);
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	std::string m_loopId, m_slotId;
	std::optional<ShaderGraphLoopSlot> m_before, m_after;
	std::size_t m_beforeIndex = 0, m_afterIndex = 0;
	bool m_beforeAuthored = false, m_afterAuthored = false;
};

/// Restores one addressed property, including coupled type metadata when needed.
class SetShaderFieldOp : public Operation
{
public:
	SetShaderFieldOp() = default;
	SetShaderFieldOp(int uid, ShaderType stage, ShaderSection section, int index, int subIndex,
	                      std::string field, ShaderFieldValue before, ShaderFieldValue after,
	                      std::optional<std::string> beforeSource = std::nullopt,
	                      std::optional<std::string> afterSource = std::nullopt)
		: m_uid(uid), m_stage(stage), m_section(section), m_index(index), m_subIndex(subIndex),
		  m_field(std::move(field)), m_before(std::move(before)), m_after(std::move(after)),
		  m_beforeSource(std::move(beforeSource)), m_afterSource(std::move(afterSource)) {}
	std::optional<int> MutatedResourceUid() const override { return m_uid; }
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderFieldSetRequested{m_uid, m_stage, m_section, m_index, m_subIndex, m_field, m_after, m_afterSource});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetShaderFieldOp>(
			m_uid, m_stage, m_section, m_index, m_subIndex, m_field, m_after, m_before, m_afterSource, m_beforeSource);
	}
	std::string Label() const override { return "Edit Shader"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_stage), CEREAL_NVP(m_section), CEREAL_NVP(m_index),
		   CEREAL_NVP(m_subIndex), CEREAL_NVP(m_field), CEREAL_NVP(m_before), CEREAL_NVP(m_after));
		ar(CEREAL_NVP(m_beforeSource), CEREAL_NVP(m_afterSource));
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	ShaderSection m_section{};
	int m_index = 0, m_subIndex = -1;
	std::string m_field;
	ShaderFieldValue m_before, m_after;
	std::optional<std::string> m_beforeSource, m_afterSource;
};

/// Inserts/removes exactly one element without replacing its enclosing container.
class InsertShaderElementOp : public Operation
{
public:
	InsertShaderElementOp() = default;
	InsertShaderElementOp(int uid, ShaderType stage, ShaderSection section, int parentIndex,
	                          int index, ShaderElement element, bool insert = true,
	                          std::optional<std::string> beforeSource = std::nullopt,
	                          std::optional<std::string> afterSource = std::nullopt)
		: m_uid(uid), m_stage(stage), m_section(section), m_parentIndex(parentIndex), m_index(index),
		  m_element(std::move(element)), m_insert(insert),
		  m_beforeSource(std::move(beforeSource)), m_afterSource(std::move(afterSource)) {}
	std::optional<int> MutatedResourceUid() const override { return m_uid; }
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::ShaderElementSetRequested{
			m_uid, m_stage, m_section, m_parentIndex, m_index, m_element, m_insert, m_afterSource});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<InsertShaderElementOp>(
			m_uid, m_stage, m_section, m_parentIndex, m_index, m_element, !m_insert, m_afterSource, m_beforeSource);
	}
	std::string Label() const override { return "Edit Shader"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_stage), CEREAL_NVP(m_section), CEREAL_NVP(m_parentIndex),
		   CEREAL_NVP(m_index), CEREAL_NVP(m_element), CEREAL_NVP(m_insert));
		ar(CEREAL_NVP(m_beforeSource), CEREAL_NVP(m_afterSource));
	}
private:
	int m_uid = 0;
	ShaderType m_stage{};
	ShaderSection m_section{};
	int m_parentIndex = -1, m_index = 0;
	ShaderElement m_element;
	bool m_insert = true;
	std::optional<std::string> m_beforeSource, m_afterSource;
};

} // namespace neurus
