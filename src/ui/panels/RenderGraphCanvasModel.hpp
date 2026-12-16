#pragma once

#include "asset/data/render_graph/GraphEndpoint.hpp"

#include <QtNodes/AbstractGraphModel>
#include <QIcon>
#include <QPointF>
#include <QSize>
#include <QStringList>

#include <vector>

namespace QtNodes { class AbstractNodeGeometry; }

namespace neurus {

struct RenderGraphView;
class RenderGraphData;

/** Caches the card geometry, display text and wire IDs used by QtNodes. */
class RenderGraphCanvasModel final : public QtNodes::AbstractGraphModel
{
	using NodeId = QtNodes::NodeId;
	using ConnectionId = QtNodes::ConnectionId;
	using PortIndex = QtNodes::PortIndex;
	using PortType = QtNodes::PortType;
	using PortRole = QtNodes::PortRole;
	using NodeRole = QtNodes::NodeRole;

public:
	QStringList Rebuild(const RenderGraphView& view, QtNodes::AbstractNodeGeometry& geometry);
	void RefreshLayout(const RenderGraphData& graph);
	const QString& Name(NodeId id) const { return m_nodes.at(id).name; }
	bool IsActive(NodeId id) const { return m_nodes.at(id).active; }
	bool IsData(NodeId id) const { return m_nodes.at(id).data; }
	GraphEndpoint Endpoint(NodeId id, PortType side, PortIndex index) const;
	const QString& Alias(NodeId id, PortType side, PortIndex index) const;

	std::unordered_set<NodeId> allNodeIds() const override;
	std::unordered_set<ConnectionId> allConnectionIds(NodeId id) const override;
	std::unordered_set<ConnectionId> connections(NodeId id, PortType side, PortIndex index) const override;
	bool connectionExists(ConnectionId link) const override;
	bool nodeExists(NodeId id) const override { return id < m_nodes.size(); }
	QtNodes::NodeFlags nodeFlags(NodeId id) const override;
	QVariant nodeData(NodeId id, NodeRole role) const override;
	QVariant portData(NodeId id, PortType side, PortIndex index, PortRole role) const override;
	bool setNodeData(NodeId id, NodeRole role, QVariant value) override;

	NodeId newNodeId() override { return QtNodes::InvalidNodeId; }
	NodeId addNode(QString) override { return QtNodes::InvalidNodeId; }
	bool connectionPossible(ConnectionId link) const override;
	bool detachPossible(ConnectionId link) const override;
	void addConnection(ConnectionId) override {}
	bool deleteConnection(ConnectionId) override { return false; }
	bool deleteNode(NodeId) override { return false; }
	bool setPortData(NodeId, PortType, PortIndex, const QVariant&, PortRole) override { return false; }

private:
	struct Port
	{
		QString name;
		QString caption;
		QString type;
		bool external = false;
		QString alias;
		bool obsolete = false;
	};
	struct Node
	{
		QString name;
		QString pass;
		QString alias;
		QString error;
		QIcon icon;
		std::vector<Port> inputs, outputs;
		QPointF position;
		QSize size;
		int minimumWidth = 0;
		float savedWidth = 0.0f;
		std::unordered_set<ConnectionId> links;
		bool active = true;
		bool data = false;
	};

	void ReadLayout(const RenderGraphData& graph);
	std::vector<Node> m_nodes;
	QVariant m_style;
};

} // namespace neurus
