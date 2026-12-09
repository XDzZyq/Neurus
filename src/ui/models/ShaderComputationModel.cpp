#include "ui/models/ShaderComputationModel.hpp"
#include "ui/utils/I18n.hpp"

#include <QtNodes/NodeData>
#include <QtNodes/NodeStyle>
#include <QtNodes/internal/AbstractNodeGeometry.hpp>
#include <QFontMetricsF>

#include <algorithm>
#include <array>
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
	case ShaderNodeKind::LoopBegin: return i18n.translate("Iteration Input");
	case ShaderNodeKind::LoopEnd: return i18n.translate("Iteration Output");
	case ShaderNodeKind::LoopContinue: return i18n.translate("Continue");
	case ShaderNodeKind::LoopBreak: return i18n.translate("Break");
	case ShaderNodeKind::ArrayConstruct: return i18n.translate("Array Construct");
	case ShaderNodeKind::ArrayRead: return i18n.translate("Array Read");
	case ShaderNodeKind::ArrayUpdate: return i18n.translate("Array Update");
	case ShaderNodeKind::BufferRead: return i18n.translate("Buffer Read");
	}
	return {};
}

QString ShaderNodeTitle(const ShaderComputationNode& node)
{
	if (node.kind == ShaderNodeKind::Constant)
		return QString::fromStdString(node.value);
	if (node.kind == ShaderNodeKind::PickDimension || node.kind == ShaderNodeKind::ReplaceDimensions)
		return ShaderNodeCaption(node.kind) + ": " + QString::fromStdString(node.member);
	if (node.kind == ShaderNodeKind::Math || node.kind == ShaderNodeKind::VectorMath
		|| node.kind == ShaderNodeKind::MatrixMath || node.kind == ShaderNodeKind::FunctionCall)
		return QString::fromStdString(node.operation);
	if (node.kind == ShaderNodeKind::LoopBegin || node.kind == ShaderNodeKind::LoopEnd)
		return ShaderNodeCaption(node.kind);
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

	for (NodeId id = 0; id < m_nodes.size(); ++id)
	{
		geometry.recomputeSize(id);
		if (m_nodes[id].value.kind == ShaderNodeKind::Input)
		{
			if (!m_nodes[id].outputs.empty())
				m_nodes[id].size.setHeight(m_nodes[id].size.height()
					- (geometry.getPortSpacing() - kSourceGroupGap));
		}
	}
	// A loop is one measured item in its parent layout. Its own nodes and nested
	// loops are laid out first, so sibling columns reserve the full zone width.
	std::vector<const ShaderGraphLoop*> loops;
	std::unordered_map<std::string, std::string> regionParents;
	std::unordered_map<std::string, int> regionLoops;
	if (graph)
	{
		for (const auto& region : graph->regions)
			if (region.function == function) regionParents.emplace(region.id, region.parent);
		for (const auto& loop : graph->loops)
			if (loop.function == function && FindNode(loop.beginNode) != InvalidNodeId
				&& FindNode(loop.endNode) != InvalidNodeId)
			{
				const int index = static_cast<int>(loops.size());
				loops.push_back(&loop);
				regionLoops.emplace(loop.headerRegion, index);
				regionLoops.emplace(loop.bodyRegion, index);
				regionLoops.emplace(loop.stepRegion, index);
			}
	}
	const auto enclosingLoop = [&](std::string region) {
		std::set<std::string> visited;
		while (!region.empty() && visited.insert(region).second)
		{
			if (const auto found = regionLoops.find(region); found != regionLoops.end()) return found->second;
			const auto parent = regionParents.find(region);
			if (parent == regionParents.end()) break;
			region = parent->second;
		}
		return -1;
	};
	std::vector<int> parents(loops.size()), owners(m_nodes.size()), begins(m_nodes.size(), -1);
	for (int index = 0; index < static_cast<int>(loops.size()); ++index)
	{
		parents[index] = enclosingLoop(loops[index]->parent);
		begins[FindNode(loops[index]->beginNode)] = index;
	}
	for (NodeId id = 0; id < m_nodes.size(); ++id)
		owners[id] = enclosingLoop(m_nodes[id].value.region);
	for (int index = 0; index < static_cast<int>(loops.size()); ++index)
	{
		owners[FindNode(loops[index]->beginNode)] = index;
		owners[FindNode(loops[index]->endNode)] = index;
	}
	struct LayoutItem
	{
		NodeId node = InvalidNodeId;
		int loop = -1, rank = 0, lane = 0;
		QSizeF size;
		QPointF position;
		std::vector<NodeId> contents;
	};
	struct LayoutResult { QSizeF size; std::vector<NodeId> contents; };
	std::function<LayoutResult(int)> layout = [&](int container) {
		std::vector<LayoutItem> items;
		for (NodeId id = 0; id < m_nodes.size(); ++id)
		{
			if (begins[id] >= 0 && parents[begins[id]] == container)
			{
				auto child = layout(begins[id]);
				LayoutItem item;
				item.loop = begins[id]; item.size = child.size; item.contents = std::move(child.contents);
				items.push_back(std::move(item));
			}
			else if (owners[id] == container)
			{
				LayoutItem item;
				item.node = id; item.size = m_nodes[id].size; item.contents = {id};
				items.push_back(std::move(item));
			}
		}
		std::vector<int> nodeItems(m_nodes.size(), -1), loopItems(loops.size(), -1);
		for (int index = 0; index < static_cast<int>(items.size()); ++index)
		{
			if (items[index].loop >= 0) loopItems[items[index].loop] = index;
			else nodeItems[items[index].node] = index;
		}
		const auto directItem = [&](NodeId id) {
			int owner = owners[id];
			if (owner == container) return nodeItems[id];
			while (owner >= 0 && parents[owner] != container) owner = parents[owner];
			return owner < 0 ? -1 : loopItems[owner];
		};
		std::vector<std::vector<int>> predecessors(items.size());
		for (NodeId target = 0; target < m_nodes.size(); ++target)
		{
			const int to = directItem(target);
			if (to < 0) continue;
			for (const auto& input : m_nodes[target].inputs)
			{
				const auto source = FindNode(input.sourceNode);
				if (source == InvalidNodeId) continue;
				const int from = directItem(source);
				if (from >= 0 && from != to) predecessors[to].push_back(from);
			}
		}
		std::vector<int> ranks(items.size(), -1);
		std::vector<bool> visiting(items.size());
		std::function<int(int)> rank = [&](int index) {
			if (ranks[index] >= 0) return ranks[index];
			if (visiting[index]) return 0;
			visiting[index] = true;
			int value = 0;
			for (const int source : predecessors[index]) value = std::max(value, rank(source) + 1);
			visiting[index] = false;
			return ranks[index] = value;
		};
		int lastRank = 0;
		for (int index = 0; index < static_cast<int>(items.size()); ++index)
			lastRank = std::max(lastRank, rank(index));
		for (int index = 0; index < static_cast<int>(items.size()); ++index)
		{
			auto& item = items[index];
			item.rank = ranks[index];
			if (item.node != InvalidNodeId && (m_nodes[item.node].value.kind == ShaderNodeKind::LoopEnd
				|| (container < 0 && m_nodes[item.node].value.kind == ShaderNodeKind::Output)))
				item.rank = lastRank + 1;
			if (container < 0) continue;
			std::string region = item.loop >= 0 ? loops[item.loop]->parent : m_nodes[item.node].value.region;
			std::set<std::string> visited;
			while (!region.empty() && visited.insert(region).second)
			{
				if (region == loops[container]->headerRegion) { item.lane = 0; break; }
				if (region == loops[container]->bodyRegion) { item.lane = 1; break; }
				if (region == loops[container]->stepRegion) { item.lane = 2; break; }
				const auto parent = regionParents.find(region);
				if (parent == regionParents.end()) break;
				region = parent->second;
			}
			if (item.node == FindNode(loops[container]->beginNode)) item.lane = 1;
		}
		std::map<int, qreal> widths, columns;
		for (const auto& item : items) widths[item.rank] = std::max(widths[item.rank], item.size.width());
		qreal x = 0;
		for (const auto& [column, width] : widths) { columns[column] = x; x += width + 90; }
		std::map<std::pair<int, int>, qreal> rows;
		std::array<qreal, 3> laneHeights{};
		for (auto& item : items)
		{
			const auto key = std::pair{item.lane, item.rank};
			item.position = QPointF(columns[item.rank], rows[key]);
			rows[key] += item.size.height() + 42;
			laneHeights[item.lane] = std::max(laneHeights[item.lane], rows[key] - 42);
		}
		LayoutResult result;
		QRectF occupied;
		bool first = true;
		for (auto& item : items)
		{
			if (container >= 0)
				for (int lane = 0; lane < item.lane; ++lane)
					if (laneHeights[lane] > 0) item.position.ry() += laneHeights[lane] + 42;
			const QRectF rect(item.position, item.size);
			occupied = first ? rect : occupied.united(rect);
			first = false;
			for (const auto id : item.contents)
			{
				if (item.node == id) m_nodes[id].position = item.position;
				else m_nodes[id].position += item.position;
				result.contents.push_back(id);
			}
		}
		if (container >= 0 && !first)
		{
			const QPointF padding(24 - occupied.left(), 52 - occupied.top());
			for (const auto id : result.contents) m_nodes[id].position += padding;
			result.size = QSizeF(std::max(qreal(360), occupied.width() + 48),
				std::max(qreal(180), occupied.height() + 76));
		}
		else if (!first) result.size = occupied.size();
		return result;
	};
	layout(-1);
	for (auto& node : m_nodes)
		if (node.value.positioned) node.position = QPointF(node.value.x, node.value.y);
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

int ShaderComputationModel::NodeWidth(NodeId id) const
{
	return nodeExists(id) ? m_nodes[id].size.width() : 0;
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
	auto& node = m_nodes[id];
	if (value.metaType() == QMetaType::fromType<QSizeF>())
	{
		node.size = value.toSizeF().toSize();
		node.size.setWidth(std::clamp(node.size.width(), node.minimumWidth,
			std::max(1200, node.minimumWidth)));
	}
	else
	{
		node.size = value.toSize();
		node.minimumWidth = std::max(node.size.width(), node.value.kind == ShaderNodeKind::Input ? 180 : 80);
		node.size.setWidth(std::max(node.minimumWidth, static_cast<int>(node.value.width)));
	}
	return true;
}

} // namespace neurus
