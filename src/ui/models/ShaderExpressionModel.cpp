#include "ui/models/ShaderExpressionModel.hpp"

#include <QtNodes/NodeData>
#include <QtNodes/NodeStyle>
#include <QtNodes/internal/AbstractNodeGeometry.hpp>

#include <algorithm>
#include <functional>
#include <set>

namespace neurus {
using namespace QtNodes;

void ShaderExpressionModel::Rebuild(const ShaderGraph* graph, const std::string& function,
                                   bool editable, AbstractNodeGeometry& geometry, bool resetLayout)
{
	if (resetLayout) m_positions.clear();
	m_nodes.clear();
	m_nodeIds.clear();
	m_editable = editable;
	NodeStyle style;
	style.ShadowEnabled = false;
	style.Opacity = 1.0;
	m_style = style.toJson().toVariantMap();
	if (graph && !function.empty())
		for (const auto& node : graph->nodes)
			if (node->data.function == function)
			{
				m_nodeIds.emplace(node->data.id, static_cast<NodeId>(m_nodes.size()));
				auto& display = m_nodes.emplace_back();
				display.ast = node->data;
				for (const auto& input : node->inputs)
				{
					const auto* source = input->incoming.from;
					display.inputs.push_back({input->data, source ? source->owner->data.id : std::string{}});
				}
			}

	for (NodeId target = 0; target < m_nodes.size(); ++target)
	{
		const auto& inputs = m_nodes[target].inputs;
		for (PortIndex input = 0; input < inputs.size(); ++input)
		{
			const auto source = FindNode(inputs[input].source);
			if (source == InvalidNodeId) continue;
			const ConnectionId link{source, 0, target, input};
			m_nodes[source].links.insert(link);
			m_nodes[target].links.insert(link);
		}
	}

	// Place operands before their consumers without assuming semantic data-flow types.
	std::vector<int> ranks(m_nodes.size(), -1);
	std::set<NodeId> visiting;
	std::function<int(NodeId)> rank = [&](NodeId id) {
		if (ranks[id] >= 0) return ranks[id];
		if (!visiting.insert(id).second) return 0;
		int value = 0;
		for (const auto& input : m_nodes[id].inputs)
		{
			const auto source = FindNode(input.source);
			if (source != InvalidNodeId) value = std::max(value, rank(source) + 1);
		}
		visiting.erase(id);
		return ranks[id] = value;
	};
	std::map<int, qreal> widths, columns, rows;
	for (NodeId id = 0; id < m_nodes.size(); ++id)
	{
		geometry.recomputeSize(id);
		widths[rank(id)] = std::max(widths[rank(id)], qreal(m_nodes[id].size.width()));
	}
	qreal x = 0;
	for (const auto& [column, width] : widths)
	{
		columns[column] = x;
		x += width + 90;
	}
	for (NodeId id = 0; id < m_nodes.size(); ++id)
	{
		auto& node = m_nodes[id];
		const auto saved = m_positions.find(node.ast.id);
		node.position = saved == m_positions.end() ? QPointF(columns[ranks[id]], rows[ranks[id]]) : saved->second;
		rows[ranks[id]] += node.size.height() + 42;
	}
	emit modelReset();
}

const ShaderGraphNode* ShaderExpressionModel::AstNode(NodeId id) const
{
	return nodeExists(id) ? &m_nodes[id].ast : nullptr;
}

std::size_t ShaderExpressionModel::OperandIndex(NodeId id, PortIndex input) const
{
	return m_nodes.at(id).inputs.at(input).data.operand;
}

NodeId ShaderExpressionModel::FindNode(const std::string& path) const
{
	const auto found = m_nodeIds.find(path);
	return found == m_nodeIds.end() ? InvalidNodeId : found->second;
}

void ShaderExpressionModel::MoveNode(NodeId id, QPointF position)
{
	if (!nodeExists(id)) return;
	m_nodes[id].position = position;
	m_positions[m_nodes[id].ast.id] = position;
	emit nodePositionUpdated(id);
}

std::unordered_set<NodeId> ShaderExpressionModel::allNodeIds() const
{
	std::unordered_set<NodeId> result;
	for (NodeId id = 0; id < m_nodes.size(); ++id) result.insert(id);
	return result;
}

std::unordered_set<ConnectionId> ShaderExpressionModel::allConnectionIds(NodeId id) const
{
	return nodeExists(id) ? m_nodes[id].links : std::unordered_set<ConnectionId>{};
}

std::unordered_set<ConnectionId> ShaderExpressionModel::connections(NodeId id, PortType side, PortIndex index) const
{
	std::unordered_set<ConnectionId> result;
	if (nodeExists(id))
		for (auto link : m_nodes[id].links)
			if (side == PortType::In ? link.inNodeId == id && link.inPortIndex == index
			                         : link.outNodeId == id && link.outPortIndex == index)
				result.insert(link);
	return result;
}

bool ShaderExpressionModel::connectionExists(ConnectionId link) const
{
	return nodeExists(link.outNodeId) && m_nodes[link.outNodeId].links.contains(link);
}

bool ShaderExpressionModel::connectionPossible(ConnectionId link) const
{
	if (!m_editable || !nodeExists(link.outNodeId) || !nodeExists(link.inNodeId)
	    || link.outNodeId == link.inNodeId || link.outPortIndex != 0 || connectionExists(link))
		return false;
	const auto& source = m_nodes[link.outNodeId].ast;
	const auto& target = m_nodes[link.inNodeId];
	if (!source.expression || link.inPortIndex >= target.inputs.size()) return false;
	return target.inputs[link.inPortIndex].data.expression;
}

QVariant ShaderExpressionModel::nodeData(NodeId id, NodeRole role) const
{
	if (!nodeExists(id)) return {};
	const auto& node = m_nodes[id];
	switch (role)
	{
	case NodeRole::Caption: return QString::fromStdString(node.ast.label).simplified().left(48);
	case NodeRole::CaptionVisible: return true;
	case NodeRole::Type:
	case NodeRole::Label: return QString::fromStdString(node.ast.kind);
	case NodeRole::LabelVisible: return true;
	case NodeRole::Position: return node.position;
	case NodeRole::Size: return node.size;
	case NodeRole::Style: return m_style;
	case NodeRole::InPortCount: return static_cast<unsigned>(node.inputs.size());
	case NodeRole::OutPortCount: return 1u;
	default: return {};
	}
}

QVariant ShaderExpressionModel::portData(NodeId id, PortType side, PortIndex index, PortRole role) const
{
	if (!nodeExists(id) || side == PortType::None) return {};
	const auto& node = m_nodes[id];
	if (side == PortType::Out ? index != 0 : index >= node.inputs.size()) return {};
	const bool expression = side == PortType::In ? node.inputs[index].data.expression : node.ast.expression;
	const QString type = expression ? QStringLiteral("expression") : QStringLiteral("statement");
	switch (role)
	{
	case PortRole::CaptionVisible: return true;
	case PortRole::Caption:
		return side == PortType::In ? QString::fromStdString(node.inputs[index].data.role) : QStringLiteral("→");
	case PortRole::DataType: return QVariant::fromValue(NodeDataType{type, type});
	default: return {};
	}
}

bool ShaderExpressionModel::setNodeData(NodeId id, NodeRole role, QVariant value)
{
	if (!nodeExists(id) || role != NodeRole::Size) return false;
	m_nodes[id].size = value.toSize();
	return true;
}

} // namespace neurus
