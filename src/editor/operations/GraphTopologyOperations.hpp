#pragma once

#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/operations/Operation.hpp"

namespace neurus {

struct GraphSelectionState
{
	std::vector<int> selectedUids;
	int activeUid = 0;
	int graphUid = 0;
	std::vector<int> selectedNodeUids;
	int activeNodeUid = 0;
	bool operator==(const GraphSelectionState&) const = default;
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(selectedUids), CEREAL_NVP(activeUid), CEREAL_NVP(graphUid),
		   CEREAL_NVP(selectedNodeUids), CEREAL_NVP(activeNodeUid));
	}
};

/// Absolute selection endpoint which compensates along with topology mutations.
class GraphSelectionOp : public RollbackOperation
{
public:
	GraphSelectionOp() = default;
	GraphSelectionOp(GraphSelectionState before, GraphSelectionState after)
		: m_before(std::move(before)), m_after(std::move(after)) {}
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::GraphSelectionRestoreRequested{
			m_after.selectedUids, m_after.activeUid, m_after.graphUid,
			m_after.selectedNodeUids, m_after.activeNodeUid});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<GraphSelectionOp>(m_after, m_before);
	}
	std::string Label() const override { return "Restore Graph Selection"; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_before), CEREAL_NVP(m_after));
	}
private:
	GraphSelectionState m_before, m_after;
};

/// A display-only edit does not participate in graph compilation batches.
class SetGraphAliasOp : public Operation
{
public:
	SetGraphAliasOp() = default;
	SetGraphAliasOp(int uid, GraphAliasTarget item, std::string before, std::string after, int nodeUid = 0)
		: m_uid(uid), m_item(std::move(item)), m_before(std::move(before)), m_after(std::move(after)), m_nodeUid(nodeUid) {}

	void Apply(OperationContext& ctx) override { ctx.events.Emit(editor::event::GraphAliasSetRequested{m_uid, m_item, m_after, m_nodeUid}); }
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetGraphAliasOp>(m_uid, m_item, m_after, m_before, m_nodeUid);
	}
	std::string Label() const override { return "Rename Graph Display Label"; }
	std::vector<int> MutatedResourceUids() const override { return {m_uid, m_nodeUid}; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_item), CEREAL_NVP(m_before), CEREAL_NVP(m_after), CEREAL_NVP(m_nodeUid));
	}

private:
	int m_uid = 0;
	GraphAliasTarget m_item;
	std::string m_before, m_after;
	int m_nodeUid = 0;
};

/// A completed drag records only the addressed graph and node.
class SetGraphNodePositionOp : public Operation
{
public:
	SetGraphNodePositionOp() = default;
	SetGraphNodePositionOp(int uid, std::string node, float oldX, float oldY, float x, float y, int nodeUid = 0)
		: m_uid(uid), m_node(std::move(node)), m_oldX(oldX), m_oldY(oldY), m_x(x), m_y(y), m_nodeUid(nodeUid) {}

	void Apply(OperationContext& ctx) override { ctx.events.Emit(editor::event::GraphNodePositionSetRequested{m_uid, m_node, m_x, m_y, m_nodeUid}); }
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetGraphNodePositionOp>(m_uid, m_node, m_x, m_y, m_oldX, m_oldY, m_nodeUid);
	}
	std::string Label() const override { return "Move Graph Node"; }
	std::vector<int> MutatedResourceUids() const override { return {m_uid, m_nodeUid}; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_node), CEREAL_NVP(m_oldX), CEREAL_NVP(m_oldY),
		   CEREAL_NVP(m_x), CEREAL_NVP(m_y), CEREAL_NVP(m_nodeUid));
	}

private:
	int m_uid = 0;
	std::string m_node;
	int m_nodeUid = 0;
	float m_oldX = 0, m_oldY = 0, m_x = 0, m_y = 0;
};

class SetGraphNodeWidthOp : public Operation
{
public:
	SetGraphNodeWidthOp() = default;
	SetGraphNodeWidthOp(int uid, std::string node, float oldWidth, float oldX, float width, float x, int nodeUid = 0)
		: m_uid(uid), m_node(std::move(node)), m_oldWidth(oldWidth), m_oldX(oldX), m_width(width), m_x(x), m_nodeUid(nodeUid) {}
	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::GraphNodeWidthSetRequested{m_uid, m_node, m_width, m_x, m_nodeUid});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetGraphNodeWidthOp>(m_uid, m_node, m_width, m_x, m_oldWidth, m_oldX, m_nodeUid);
	}
	std::string Label() const override { return "Resize Graph Node"; }
	std::vector<int> MutatedResourceUids() const override { return {m_uid, m_nodeUid}; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_node), CEREAL_NVP(m_oldWidth),
		   CEREAL_NVP(m_oldX), CEREAL_NVP(m_width), CEREAL_NVP(m_x), CEREAL_NVP(m_nodeUid));
	}
private:
	int m_uid = 0;
	std::string m_node;
	int m_nodeUid = 0;
	float m_oldWidth = 0, m_oldX = 0, m_width = 0, m_x = 0;
};

/// Adds or removes a disconnected node at its original position in the document.
class GraphNodeOp : public RollbackOperation
{
public:
	GraphNodeOp() = default;
	GraphNodeOp(int uid, project::RenderGraphNodeRecord node, size_t index, bool present,
	            bool selected = false, bool active = false, std::vector<int> createdUids = {})
		: m_uid(uid), m_node(std::move(node)), m_index(index), m_present(present),
		  m_selected(selected), m_active(active), m_createdUids(std::move(createdUids)) {}

	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::GraphNodeMembershipSetRequested{m_uid, m_node, m_index, m_present, m_selected, m_active});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<GraphNodeOp>(m_uid, m_node, m_index, !m_present,
			m_selected, m_active, m_createdUids);
	}
	std::string Label() const override { return m_present ? "Add Graph Node" : "Remove Graph Node"; }
	std::vector<int> MutatedResourceUids() const override { return {m_uid, m_node.uid}; }
	std::vector<int> RollbackDependentUids() const override
	{
		if (!m_present) return {};
		return m_createdUids.empty() ? std::vector<int>{m_node.uid} : m_createdUids;
	}
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_node), CEREAL_NVP(m_index), CEREAL_NVP(m_present),
		   CEREAL_NVP(m_selected), CEREAL_NVP(m_active), CEREAL_NVP(m_createdUids));
	}

private:
	int m_uid = 0;
	project::RenderGraphNodeRecord m_node;
	size_t m_index = 0;
	bool m_present = true;
	bool m_selected = false, m_active = false;
	std::vector<int> m_createdUids;
};

/// Prunes an obsolete shader socket only after its last wire has been removed.
class GraphSocketOp : public RollbackOperation
{
public:
	GraphSocketOp() = default;
	GraphSocketOp(int uid, std::string node, CPUPort port, size_t index, bool present, int nodeUid = 0)
		: m_uid(uid), m_node(std::move(node)), m_port(std::move(port)), m_index(index), m_present(present), m_nodeUid(nodeUid) {}

	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::GraphSocketMembershipSetRequested{m_uid, m_node, m_port, m_index, m_present, m_nodeUid});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<GraphSocketOp>(m_uid, m_node, m_port, m_index, !m_present, m_nodeUid);
	}
	std::string Label() const override { return m_present ? "Restore Graph Socket" : "Remove Graph Socket"; }
	std::vector<int> MutatedResourceUids() const override { return {m_uid, m_nodeUid}; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_node), CEREAL_NVP(m_port), CEREAL_NVP(m_index), CEREAL_NVP(m_present),
		   cereal::make_nvp("direction", m_port.direction), CEREAL_NVP(m_nodeUid));
	}

private:
	int m_uid = 0;
	std::string m_node;
	int m_nodeUid = 0;
	CPUPort m_port;
	size_t m_index = 0;
	bool m_present = true;
};

class RenameGraphNodeOp : public RollbackOperation
{
public:
	RenameGraphNodeOp() = default;
	RenameGraphNodeOp(int uid, std::string before, std::string after, int nodeUid = 0)
		: m_uid(uid), m_before(std::move(before)), m_after(std::move(after)), m_nodeUid(nodeUid) {}

	void Apply(OperationContext& ctx) override { ctx.events.Emit(editor::event::GraphNodeRenameRequested{m_uid, m_before, m_after, m_nodeUid}); }
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<RenameGraphNodeOp>(m_uid, m_after, m_before, m_nodeUid);
	}
	std::string Label() const override { return "Rename Graph Node"; }
	std::vector<int> MutatedResourceUids() const override { return {m_uid, m_nodeUid}; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_before), CEREAL_NVP(m_after), CEREAL_NVP(m_nodeUid));
	}

private:
	int m_uid = 0;
	std::string m_before, m_after;
	int m_nodeUid = 0;
};

/// A single edge. An empty destination node addresses a public scene output.
class GraphConnectionOp : public RollbackOperation
{
public:
	GraphConnectionOp() = default;
	GraphConnectionOp(int uid, GraphEndpoint source, GraphEndpoint destination, bool linked,
	                  int sourceUid = 0, int destinationUid = 0)
		: m_uid(uid), m_source(std::move(source)), m_destination(std::move(destination)), m_linked(linked),
		  m_sourceUid(sourceUid), m_destinationUid(destinationUid) {}

	void Apply(OperationContext& ctx) override
	{
		if (m_linked)
			ctx.events.Emit(editor::event::GraphProducerSetRequested{m_uid, m_destination, {}, m_source,
				m_destinationUid, 0, m_sourceUid});
		else
			ctx.events.Emit(editor::event::GraphProducerSetRequested{m_uid, m_destination, m_source, {},
				m_destinationUid, m_sourceUid, 0});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<GraphConnectionOp>(m_uid, m_source, m_destination, !m_linked,
			m_sourceUid, m_destinationUid);
	}
	std::string Label() const override { return m_linked ? "Link Graph Socket" : "Unlink Graph Socket"; }
	std::vector<int> MutatedResourceUids() const override { return {m_uid, m_sourceUid, m_destinationUid}; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), cereal::make_nvp("from", m_source.node), cereal::make_nvp("fromPort", m_source.port),
		   cereal::make_nvp("to", m_destination.node), cereal::make_nvp("toPort", m_destination.port),
		   CEREAL_NVP(m_linked), CEREAL_NVP(m_sourceUid), CEREAL_NVP(m_destinationUid));
	}

private:
	int m_uid = 0;
	GraphEndpoint m_source, m_destination;
	int m_sourceUid = 0, m_destinationUid = 0;
	bool m_linked = false;
};

class SetGraphOutputTagOp : public RollbackOperation
{
public:
	SetGraphOutputTagOp() = default;
	SetGraphOutputTagOp(int uid, GraphEndpoint output, std::optional<GraphOutputTag> before,
	                    std::optional<GraphOutputTag> after, int nodeUid = 0)
		: m_uid(uid), m_output(std::move(output)), m_before(before), m_after(after), m_nodeUid(nodeUid) {}

	void Apply(OperationContext& ctx) override { ctx.events.Emit(editor::event::GraphOutputTagSetRequested{m_uid, m_output, m_after, m_nodeUid}); }
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetGraphOutputTagOp>(m_uid, m_output, m_after, m_before, m_nodeUid);
	}
	std::string Label() const override { return "Set Graph Output Tag"; }
	std::vector<int> MutatedResourceUids() const override { return {m_uid, m_nodeUid}; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), cereal::make_nvp("node", m_output.node), cereal::make_nvp("port", m_output.port),
		   CEREAL_NVP(m_before), CEREAL_NVP(m_after), CEREAL_NVP(m_nodeUid));
	}

private:
	int m_uid = 0;
	GraphEndpoint m_output;
	int m_nodeUid = 0;
	std::optional<GraphOutputTag> m_before, m_after;
};

namespace editor::event {

template<class Archive>
void serialize(Archive& ar, GraphShaderSockets& sockets)
{
	ar(cereal::make_nvp("inputs", sockets.inputs), cereal::make_nvp("outputs", sockets.outputs));
	if constexpr (Archive::is_loading::value)
		for (auto& port : sockets.outputs) port.direction = PortDirection::Output;
}

} // namespace editor::event

class SetGraphShaderOp : public RollbackOperation
{
public:
	SetGraphShaderOp() = default;
	SetGraphShaderOp(int uid, std::string node, int before, int after,
	                 std::optional<editor::event::GraphShaderSockets> beforeSockets = {},
	                 std::optional<editor::event::GraphShaderSockets> afterSockets = {}, int nodeUid = 0)
		: m_uid(uid), m_nodeUid(nodeUid), m_node(std::move(node)), m_before(before), m_after(after),
		  m_beforeSockets(std::move(beforeSockets)), m_afterSockets(std::move(afterSockets)) {}

	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::GraphNodeShaderSetRequested{
			m_uid, m_node, m_after, m_afterSockets ? &*m_afterSockets : nullptr, m_nodeUid});
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetGraphShaderOp>(m_uid, m_node, m_after, m_before, m_afterSockets, m_beforeSockets, m_nodeUid);
	}
	std::string Label() const override { return "Set Graph Node Shader"; }
	std::vector<int> MutatedResourceUids() const override { return {m_uid, m_nodeUid, m_before, m_after}; }
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_uid), CEREAL_NVP(m_node), CEREAL_NVP(m_before), CEREAL_NVP(m_after));
		// Histories saved before custom passes restore their shader-derived built-in ports.
		archive::Optional(ar, CEREAL_NVP(m_beforeSockets), CEREAL_NVP(m_afterSockets));
		ar(CEREAL_NVP(m_nodeUid));
	}

private:
	int m_uid = 0;
	int m_nodeUid = 0;
	std::string m_node;
	int m_before = 0, m_after = 0;
	std::optional<editor::event::GraphShaderSockets> m_beforeSockets, m_afterSockets;
};

} // namespace neurus
