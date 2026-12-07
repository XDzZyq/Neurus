#pragma once

#include "asset/data/shader/ShaderGraph.hpp"

#include <QtNodes/AbstractGraphModel>
#include <QPointF>
#include <QSize>

#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace QtNodes { class AbstractNodeGeometry; }

namespace neurus {

/// Presentation of one function's AST operands. Document changes belong to Editor.
class ShaderExpressionModel final : public QtNodes::AbstractGraphModel
{
	using NodeId = QtNodes::NodeId;
	using ConnectionId = QtNodes::ConnectionId;
	using PortIndex = QtNodes::PortIndex;
	using PortType = QtNodes::PortType;
	using PortRole = QtNodes::PortRole;
	using NodeRole = QtNodes::NodeRole;

public:
	void Rebuild(const ShaderGraph* graph, const std::string& function,
	             bool editable, QtNodes::AbstractNodeGeometry& geometry, bool resetLayout);
	const ShaderGraphNode* AstNode(NodeId id) const;
	NodeId FindNode(const std::string& path) const;
	void MoveNode(NodeId id, QPointF position);
	void SetEditable(bool editable) { m_editable = editable; }
	std::size_t OperandIndex(NodeId id, PortIndex input) const;

	std::unordered_set<NodeId> allNodeIds() const override;
	std::unordered_set<ConnectionId> allConnectionIds(NodeId id) const override;
	std::unordered_set<ConnectionId> connections(NodeId id, PortType side, PortIndex index) const override;
	bool connectionExists(ConnectionId link) const override;
	bool nodeExists(NodeId id) const override { return id < m_nodes.size(); }
	QtNodes::NodeFlags nodeFlags(NodeId) const override { return QtNodes::NodeFlag::NoFlags; }
	QVariant nodeData(NodeId id, NodeRole role) const override;
	QVariant portData(NodeId id, PortType side, PortIndex index, PortRole role) const override;
	bool setNodeData(NodeId id, NodeRole role, QVariant value) override;
	bool connectionPossible(ConnectionId link) const override;
	bool detachPossible(ConnectionId) const override { return false; }

	NodeId newNodeId() override { return QtNodes::InvalidNodeId; }
	NodeId addNode(QString) override { return QtNodes::InvalidNodeId; }
	void addConnection(ConnectionId) override {}
	bool deleteConnection(ConnectionId) override { return false; }
	bool deleteNode(NodeId) override { return false; }
	bool setPortData(NodeId, PortType, PortIndex, const QVariant&, PortRole) override { return false; }

private:
	struct Input
	{
		ShaderGraphSocket data;
		std::string source;
	};
	struct Node
	{
		ShaderGraphNode ast;
		std::vector<Input> inputs;
		QPointF position;
		QSize size;
		std::unordered_set<ConnectionId> links;
	};
	std::vector<Node> m_nodes;
	std::unordered_map<std::string, NodeId> m_nodeIds;
	std::map<std::string, QPointF> m_positions;
	QVariant m_style;
	bool m_editable = false;
};

} // namespace neurus
