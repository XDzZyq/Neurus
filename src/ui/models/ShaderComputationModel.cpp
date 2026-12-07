#include "ui/models/ShaderComputationModel.hpp"
#include "ui/utils/I18n.hpp"

#include <QtNodes/NodeData>
#include <QtNodes/NodeStyle>
#include <QtNodes/internal/AbstractNodeGeometry.hpp>
#include <QFontMetricsF>

#include <algorithm>
#include <cmath>
#include <functional>
#include <set>
#include <string_view>

namespace neurus {
using namespace QtNodes;

namespace {
// Gesture feedback allows numeric conversions of matching shape. Editor decides
// whether a particular widening, overload and scope is valid.
std::string numericShape(const std::string& type)
{
	if (type == "int" || type == "uint" || type == "float" || type == "double") return "scalar";
	for (const std::string_view prefix : {"vec", "ivec", "uvec", "dvec"})
		if (type.starts_with(prefix) && type.size() == prefix.size() + 1
			&& type.back() >= '2' && type.back() <= '4') return "vector" + type.substr(prefix.size());
	for (const std::string_view prefix : {"mat", "dmat"})
		if (type.starts_with(prefix))
		{
			const auto dimensions = type.substr(prefix.size());
			if (dimensions.size() == 1 && dimensions[0] >= '2' && dimensions[0] <= '4')
				return "matrix" + dimensions + "x" + dimensions;
			if (dimensions.size() == 3 && dimensions[1] == 'x'
				&& dimensions[0] >= '2' && dimensions[0] <= '4' && dimensions[2] >= '2' && dimensions[2] <= '4')
				return "matrix" + dimensions;
		}
	return {};
}

bool isInputStorage(const std::string& storage)
{
	return storage == "Input" || storage == "Function Input";
}

bool isBlockStorage(const std::string& storage)
{
	return storage == "Push Constants" || storage == "Uniform Buffer";
}
}

QString ShaderNodeCaption(ShaderNodeKind kind)
{
	auto& i18n = I18n::instance();
	switch (kind)
	{
	case ShaderNodeKind::Input: return i18n.translate("Input");
	case ShaderNodeKind::Output: return i18n.translate("Output");
	case ShaderNodeKind::Constant: return i18n.translate("Constant");
	case ShaderNodeKind::Math: return i18n.translate("Math");
	case ShaderNodeKind::VectorMath: return i18n.translate("Vector Math");
	case ShaderNodeKind::MatrixMath: return i18n.translate("Matrix Math");
	case ShaderNodeKind::PickDimension: return i18n.translate("Pick Dimension");
	case ShaderNodeKind::Combine: return i18n.translate("Combine");
	case ShaderNodeKind::ReplaceDimensions: return i18n.translate("Replace Dimensions");
	case ShaderNodeKind::MakeStruct: return i18n.translate("Make Struct");
	case ShaderNodeKind::BreakStruct: return i18n.translate("Break Struct");
	case ShaderNodeKind::ArrayElement: return i18n.translate("Array Element");
	case ShaderNodeKind::TextureSample: return i18n.translate("Texture Sample");
	case ShaderNodeKind::FunctionCall: return i18n.translate("Function Call");
	case ShaderNodeKind::IfElse: return i18n.translate("If / Else");
	case ShaderNodeKind::Select: return i18n.translate("Select");
	case ShaderNodeKind::Code: return i18n.translate("Code");
	case ShaderNodeKind::Effect: return i18n.translate("Effect");
	}
	return {};
}

QString ShaderNodeTitle(const ShaderComputationNode& node)
{
	if (node.kind == ShaderNodeKind::Constant)
	{
		const auto named = node.properties.find("named");
		return QString::fromStdString((named == node.properties.end() ? std::string{} : named->second + " = ")
			+ node.value);
	}
	if (node.kind == ShaderNodeKind::PickDimension || node.kind == ShaderNodeKind::ReplaceDimensions)
		return ShaderNodeCaption(node.kind) + ": " + QString::fromStdString(node.member);
	if (node.kind == ShaderNodeKind::Math || node.kind == ShaderNodeKind::VectorMath
		|| node.kind == ShaderNodeKind::MatrixMath || node.kind == ShaderNodeKind::FunctionCall)
		return QString::fromStdString(node.operation);
	return QString::fromStdString(node.label);
}

void ShaderComputationModel::Rebuild(const ShaderGraphData* graph, const std::string& function,
	bool editable, AbstractNodeGeometry& geometry, bool resetLayout)
{
	(void)resetLayout;
	m_nodes.clear();
	m_nodeIds.clear();
	m_sliderRanges.clear();
	m_editable = editable;
	NodeStyle style;
	style.ShadowEnabled = false;
	style.Opacity = 1.0;
	m_style = style.toJson().toVariantMap();
	if (graph)
		for (const auto& node : graph->nodes)
			if (node->data.function == function)
			{
				m_nodeIds.emplace(node->data.id, static_cast<NodeId>(m_nodes.size()));
				auto& display = m_nodes.emplace_back();
				display.value = node->data;
				for (const auto& input : node->inputs)
				{
					const auto* source = input->incoming.from;
					display.inputs.push_back({input->name, input->data,
						source ? source->owner->data.id : std::string{}, source ? source->data.id : std::string{}});
				}
				for (const auto& output : node->outputs) display.outputs.push_back({output->name, output->data, {}, {}});
				if (node->data.kind == ShaderNodeKind::Input)
				{
					// Newly declared inputs can be appended after resource sources in an authored graph.
					const auto inputEnd = std::stable_partition(display.outputs.begin(), display.outputs.end(), [](const Port& port) {
						return isInputStorage(port.value.sourceStorage);
					});
					if (inputEnd != display.outputs.begin())
					{
						Port header;
						header.value.sourceStorage = "Input";
						header.groupHeader = true;
						display.outputs.insert(display.outputs.begin(), std::move(header));
					}
				}
			}
	for (NodeId target = 0; target < m_nodes.size(); ++target)
		for (PortIndex input = 0; input < m_nodes[target].inputs.size(); ++input)
		{
			const auto& socket = m_nodes[target].inputs[input];
			const auto source = FindNode(socket.sourceNode);
			if (source == InvalidNodeId) continue;
			const auto& outputs = m_nodes[source].outputs;
			const auto found = std::ranges::find_if(outputs, [&](const auto& port) { return port.value.id == socket.sourceSocket; });
			if (found == outputs.end()) continue;
			const ConnectionId link{source, static_cast<PortIndex>(found - outputs.begin()), target, input};
			m_nodes[source].links.insert(link);
			m_nodes[target].links.insert(link);
		}
	for (NodeId id = 0; id < m_nodes.size(); ++id)
		for (PortIndex port = 0; port < m_nodes[id].inputs.size(); ++port)
			if (HasInlineSlider(id, port)) m_sliderRanges[{id, port}] = InlineSliderBounds(id, port);

	std::vector<int> ranks(m_nodes.size(), -1);
	std::set<NodeId> visiting;
	std::function<int(NodeId)> rank = [&](NodeId id) {
		if (ranks[id] >= 0) return ranks[id];
		if (!visiting.insert(id).second) return 0;
		int value = 0;
		for (const auto& input : m_nodes[id].inputs)
		{
			const auto source = FindNode(input.sourceNode);
			if (source != InvalidNodeId) value = std::max(value, rank(source) + 1);
		}
		visiting.erase(id);
		return ranks[id] = value;
	};
	int lastRank = 0;
	for (NodeId id = 0; id < m_nodes.size(); ++id) lastRank = std::max(lastRank, rank(id));
	for (NodeId id = 0; id < m_nodes.size(); ++id)
		if (m_nodes[id].value.kind == ShaderNodeKind::Output)
		{
			const bool consumed = std::ranges::any_of(m_nodes[id].links,
				[id](const auto& edge) { return edge.outNodeId == id; });
			if (!consumed) ranks[id] = lastRank + 1;
		}
	std::map<int, qreal> widths, columns, rows;
	for (NodeId id = 0; id < m_nodes.size(); ++id)
	{
		geometry.recomputeSize(id);
		if (m_nodes[id].value.kind == ShaderNodeKind::Input)
		{
			m_nodes[id].size.setWidth(std::max(m_nodes[id].size.width(), 180));
			if (!m_nodes[id].outputs.empty())
				m_nodes[id].size.setHeight(m_nodes[id].size.height()
					- (geometry.getPortSpacing() - kSourceGroupGap));
		}
		widths[ranks[id]] = std::max(widths[ranks[id]], qreal(m_nodes[id].size.width()));
	}
	qreal x = 0;
	for (const auto& [column, width] : widths) { columns[column] = x; x += width + 90; }
	for (NodeId id = 0; id < m_nodes.size(); ++id)
	{
		auto& node = m_nodes[id];
		node.position = node.value.positioned ? QPointF(node.value.x, node.value.y)
			: QPointF(columns[ranks[id]], rows[ranks[id]]);
		rows[ranks[id]] += node.size.height() + 42;
	}
	emit modelReset();
}

const ShaderComputationNode* ShaderComputationModel::GraphNode(NodeId id) const
{
	return nodeExists(id) ? &m_nodes[id].value : nullptr;
}

const ShaderValueSocket* ShaderComputationModel::Socket(NodeId id, PortType side, PortIndex port) const
{
	if (!nodeExists(id) || side == PortType::None) return nullptr;
	const auto& ports = side == PortType::In ? m_nodes[id].inputs : m_nodes[id].outputs;
	return port < ports.size() ? &ports[port].value : nullptr;
}

std::string ShaderComputationModel::SourceGroupKey(NodeId id, PortIndex port) const
{
	const auto* socket = Socket(id, PortType::Out, port);
	if (!socket || socket->sourceStorage.empty()) return {};
	if (isInputStorage(socket->sourceStorage)) return "Input";
	return socket->sourceStorage + ':' + socket->sourceDeclaration;
}

QString ShaderComputationModel::SourceGroupCaption(NodeId id, PortIndex port) const
{
	const auto* socket = Socket(id, PortType::Out, port);
	if (!socket) return {};
	if (isInputStorage(socket->sourceStorage)) return I18n::instance().translate("Input");
	if (isBlockStorage(socket->sourceStorage))
	{
		const auto& name = m_nodes[id].outputs[port].name;
		return QString::fromStdString(name.substr(0, name.find('.')));
	}
	if (socket->sourceStorage == "Uniform") return I18n::instance().translate("Uniforms");
	if (socket->sourceStorage == "Storage Buffer") return I18n::instance().translate("Storage Buffers");
	if (socket->sourceStorage == "Built-in") return I18n::instance().translate("Built-in");
	return QString::fromStdString(socket->sourceStorage);
}

bool ShaderComputationModel::IsBlockRootSocket(NodeId id, PortIndex port) const
{
	const auto* socket = Socket(id, PortType::Out, port);
	if (!socket || !isBlockStorage(socket->sourceStorage)) return false;
	return m_nodes[id].outputs[port].name.find('.') == std::string::npos;
}

bool ShaderComputationModel::IsGroupHeaderSocket(NodeId id, PortIndex port) const
{
	return nodeExists(id) && port < m_nodes[id].outputs.size() && m_nodes[id].outputs[port].groupHeader;
}

bool ShaderComputationModel::HasInlineSlider(NodeId id, PortIndex port) const
{
	if (!nodeExists(id) || port >= m_nodes[id].inputs.size()) return false;
	const auto& input = m_nodes[id].inputs[port];
	return input.sourceNode.empty() && !input.value.defaultValue.empty()
		&& (input.value.type == "float" || input.value.type == "double"
			|| input.value.type == "int" || input.value.type == "uint");
}

QRectF ShaderComputationModel::InlineSliderRect(NodeId id, PortIndex port,
	const AbstractNodeGeometry& geometry, const QFontMetricsF& font) const
{
	if (!HasInlineSlider(id, port)) return {};
	const auto& input = m_nodes[id].inputs[port];
	const auto prefix = QString::fromStdString(input.name);
	const auto text = geometry.portTextPosition(id, PortType::In, port);
	return {text.x() + font.horizontalAdvance(prefix) + 5, geometry.portPosition(id, PortType::In, port).y() - 4,
		font.horizontalAdvance(QString(16, ' ')) - 10, 8};
}

std::pair<double, double> ShaderComputationModel::InlineSliderBounds(NodeId id, PortIndex port) const
{
	const auto saved = m_sliderRanges.find({id, port});
	if (saved != m_sliderRanges.end()) return saved->second;
	const auto& input = m_nodes[id].inputs[port].value;
	const double value = QString::fromStdString(input.defaultValue).toDouble();
	const bool integer = input.type == "int" || input.type == "uint";
	const double extent = std::max(integer ? 10.0 : 1.0, std::abs(value) * 2.0);
	return {input.type == "uint" ? 0.0 : -extent, extent};
}

void ShaderComputationModel::PreviewInlineSlider(NodeId id, PortIndex port, const std::string& value)
{
	if (nodeExists(id) && port < m_nodes[id].inputs.size()) m_nodes[id].inputs[port].value.defaultValue = value;
}

NodeId ShaderComputationModel::FindNode(const std::string& id) const
{
	const auto found = m_nodeIds.find(id);
	return found == m_nodeIds.end() ? InvalidNodeId : found->second;
}

void ShaderComputationModel::MoveNode(NodeId id, QPointF position)
{
	if (!nodeExists(id)) return;
	m_nodes[id].position = position;
	emit nodePositionUpdated(id);
}

std::unordered_set<NodeId> ShaderComputationModel::allNodeIds() const
{
	std::unordered_set<NodeId> result;
	for (NodeId id = 0; id < m_nodes.size(); ++id) result.insert(id);
	return result;
}

std::unordered_set<ConnectionId> ShaderComputationModel::allConnectionIds(NodeId id) const
{
	return nodeExists(id) ? m_nodes[id].links : std::unordered_set<ConnectionId>{};
}

std::unordered_set<ConnectionId> ShaderComputationModel::connections(NodeId id, PortType side, PortIndex index) const
{
	std::unordered_set<ConnectionId> result;
	if (nodeExists(id))
		for (auto link : m_nodes[id].links)
			if (side == PortType::In ? link.inNodeId == id && link.inPortIndex == index
				: link.outNodeId == id && link.outPortIndex == index) result.insert(link);
	return result;
}

bool ShaderComputationModel::connectionExists(ConnectionId link) const
{
	return nodeExists(link.outNodeId) && m_nodes[link.outNodeId].links.contains(link);
}

bool ShaderComputationModel::connectionPossible(ConnectionId link) const
{
	const auto* output = Socket(link.outNodeId, PortType::Out, link.outPortIndex);
	const auto* input = Socket(link.inNodeId, PortType::In, link.inPortIndex);
	if (!m_editable || !output || !input || IsGroupHeaderSocket(link.outNodeId, link.outPortIndex)
		|| link.outNodeId == link.inNodeId || connectionExists(link)) return false;
	const auto& source = m_nodes[link.outNodeId].value;
	const auto& target = m_nodes[link.inNodeId].value;
	if (!target.editable || source.function != target.function || output->effect != input->effect) return false;
	// This is only gesture feedback. Editor validates scope, types and cycles authoritatively.
	const auto sourceShape = numericShape(output->type);
	const auto targetShape = numericShape(input->type);
	const bool polymorphic = target.kind == ShaderNodeKind::Math || target.kind == ShaderNodeKind::VectorMath
		|| target.kind == ShaderNodeKind::MatrixMath || target.kind == ShaderNodeKind::Combine
		|| target.kind == ShaderNodeKind::PickDimension || target.kind == ShaderNodeKind::TextureSample;
	if (polymorphic && !output->effect && !sourceShape.empty() && !targetShape.empty()) return true;
	if (target.kind == ShaderNodeKind::TextureSample && output->type.find("sampler") != std::string::npos
		&& input->type.find("sampler") != std::string::npos) return true;
	return output->type == input->type || input->type.empty() || output->type.empty()
		|| (!sourceShape.empty() && sourceShape == targetShape);
}

bool ShaderComputationModel::detachPossible(ConnectionId link) const
{
	return m_editable && connectionExists(link) && m_nodes[link.inNodeId].value.editable;
}

QVariant ShaderComputationModel::nodeData(NodeId id, NodeRole role) const
{
	if (!nodeExists(id)) return {};
	const auto& node = m_nodes[id];
	switch (role)
	{
	case NodeRole::Caption: return ShaderNodeTitle(node.value).simplified().left(64);
	case NodeRole::CaptionVisible: return true;
	case NodeRole::Type:
	case NodeRole::Label: return ShaderNodeCaption(node.value.kind);
	case NodeRole::LabelVisible: return true;
	case NodeRole::Position: return node.position;
	case NodeRole::Size: return node.size;
	case NodeRole::Style: return m_style;
	case NodeRole::InPortCount: return static_cast<unsigned>(node.inputs.size());
	case NodeRole::OutPortCount: return static_cast<unsigned>(node.outputs.size());
	default: return {};
	}
}

QVariant ShaderComputationModel::portData(NodeId id, PortType side, PortIndex index, PortRole role) const
{
	const auto* value = Socket(id, side, index);
	if (!value) return {};
	const auto& port = side == PortType::In ? m_nodes[id].inputs[index] : m_nodes[id].outputs[index];
	const auto type = QString::fromStdString(value->effect ? "effect" : value->type);
	switch (role)
	{
	case PortRole::CaptionVisible: return true;
	case PortRole::Caption:
	{
		QString caption = QString::fromStdString(port.name);
		if (side == PortType::Out && m_nodes[id].value.kind == ShaderNodeKind::Input)
		{
			if (isBlockStorage(value->sourceStorage))
			{
				if (IsBlockRootSocket(id, index)) caption.clear();
				else caption = caption.sliced(caption.indexOf('.') + 1);
			}
		}
		if (side == PortType::In && HasInlineSlider(id, index))
		{
			const auto display = value->type == "int" || value->type == "uint"
				? QString::fromStdString(value->defaultValue)
				: QString::number(QString::fromStdString(value->defaultValue).toDouble(), 'f', 3);
			caption += QString(16, ' ') + display;
		}
		return caption;
	}
	case PortRole::DataType: return QVariant::fromValue(NodeDataType{type, type});
	default: return {};
	}
}

bool ShaderComputationModel::setNodeData(NodeId id, NodeRole role, QVariant value)
{
	if (!nodeExists(id) || role != NodeRole::Size) return false;
	m_nodes[id].size = value.toSize();
	return true;
}

} // namespace neurus
