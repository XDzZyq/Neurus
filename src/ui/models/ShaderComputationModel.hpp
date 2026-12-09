#pragma once

#include "asset/data/shader/ShaderGraphData.hpp"

#include <QtNodes/AbstractGraphModel>
#include <QPointF>
#include <QRectF>
#include <QSize>

#include <map>
#include <string>
#include <unordered_map>
#include <vector>

class QFontMetricsF;
namespace QtNodes { class AbstractNodeGeometry; }

namespace neurus {

QString ShaderNodeCaption(ShaderNodeKind kind);
QString ShaderNodeTitle(const ShaderComputationNode& node);

/** @brief Read-only Qt presentation of a typed computation graph. */
class ShaderComputationModel final : public QtNodes::AbstractGraphModel
{
	using NodeId = QtNodes::NodeId;
	using ConnectionId = QtNodes::ConnectionId;
	using PortIndex = QtNodes::PortIndex;
	using PortType = QtNodes::PortType;
	using PortRole = QtNodes::PortRole;
	using NodeRole = QtNodes::NodeRole;
public:
	static constexpr int kSourceGroupGap = 4;
	void Rebuild(const ShaderGraphData* graph, const std::string& function, bool editable,
	             QtNodes::AbstractNodeGeometry& geometry, bool resetLayout);
	const ShaderComputationNode* GraphNode(NodeId id) const;
	const ShaderValueSocket* Socket(NodeId id, PortType side, PortIndex port) const;
	std::string SourceGroupKey(NodeId id, PortIndex port) const;
	QString SourceGroupCaption(NodeId id, PortIndex port) const;
	bool IsBlockRootSocket(NodeId id, PortIndex port) const;
	bool IsGroupHeaderSocket(NodeId id, PortIndex port) const;
	bool HasInlineSlider(NodeId id, PortIndex port) const;
	QRectF InlineSliderRect(NodeId id, PortIndex port, const QtNodes::AbstractNodeGeometry& geometry,
		const QFontMetricsF& font) const;
	std::pair<double, double> InlineSliderBounds(NodeId id, PortIndex port) const;
	void PreviewInlineSlider(NodeId id, PortIndex port, const std::string& value);
	int NodeWidth(NodeId id) const;
	NodeId FindNode(const std::string& id) const;
	void MoveNode(NodeId id, QPointF position);
	void SetEditable(bool editable) { m_editable = editable; }
	bool Editable() const { return m_editable; }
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
	bool detachPossible(ConnectionId link) const override;
	NodeId newNodeId() override { return QtNodes::InvalidNodeId; }
	NodeId addNode(QString) override { return QtNodes::InvalidNodeId; }
	void addConnection(ConnectionId) override {}
	bool deleteConnection(ConnectionId) override { return false; }
	bool deleteNode(NodeId) override { return false; }
	bool setPortData(NodeId, PortType, PortIndex, const QVariant&, PortRole) override { return false; }
private:
	struct Port
	{
		std::string name;
		ShaderValueSocket value;
		std::string sourceNode, sourceSocket;
		bool groupHeader = false;
	};
	struct Node
	{
		ShaderComputationNode value;
		std::vector<Port> inputs, outputs;
		QPointF position;
		QSize size;
		int minimumWidth = 0;
		std::unordered_set<ConnectionId> links;
	};
	std::vector<Node> m_nodes;
	std::unordered_map<std::string, NodeId> m_nodeIds;
	std::map<std::pair<NodeId, PortIndex>, std::pair<double, double>> m_sliderRanges;
	QVariant m_style;
	bool m_editable = false;
};

} // namespace neurus
