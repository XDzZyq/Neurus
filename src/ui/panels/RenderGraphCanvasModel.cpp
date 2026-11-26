#include "ui/panels/RenderGraphCanvasModel.hpp"

#include "asset/data/RenderGraphData.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "asset/data/render_graph/PassShaderCatalog.hpp"
#include "asset/data/render_graph/PortSource.hpp"
#include "editor/RenderGraphView.hpp"
#include "ui/utils/I18n.hpp"

#include <QtNodes/NodeData>
#include <QtNodes/NodeDelegateModel>
#include <QtNodes/internal/AbstractNodeGeometry.hpp>
#include <QtNodes/NodeStyle>

#include <algorithm>
#include <map>
#include <queue>
#include <span>

namespace neurus {
using namespace QtNodes;

QStringList RenderGraphCanvasModel::Rebuild(const RenderGraphView& view, AbstractNodeGeometry& geometry)
{
	m_nodes.clear();
	if (!view.graph)
	{
		emit modelReset();
		return {};
	}
	const auto& graph = *view.graph;
	const auto active = graph.ActiveNodes();
	m_style = NodeStyle().toJson().toVariantMap();
	m_nodes.reserve(graph.nodes.size() + 1);
	using Endpoint = std::pair<std::string, std::string>;
	using Socket = std::pair<NodeId, PortIndex>;
	std::map<Endpoint, Socket> outputs;
	for (const auto& pass : graph.nodes)
	{
		const auto id = static_cast<NodeId>(m_nodes.size());
		auto& node = m_nodes.emplace_back();
		node.name = QString::fromStdString(pass->name);
		node.pass = QString::fromStdString(pass->data.pass);
		node.active = active.contains(pass->name);
		const auto* ports = view.catalog ? &view.catalog->Ports() : nullptr;
		const auto* builtin = ports ? ports->FindPassPorts(pass->data.pass) : nullptr;
		const auto external = ports ? ports->ExternalInputs(pass->data.pass) : std::vector<std::string>{};
		for (const auto& input : pass->inputs)
		{
			const auto name = QString::fromStdString(input->name);
			const auto* role = builtin ? builtin->FindRole(input->data) : nullptr;
			const bool isExternal = role && std::ranges::find(external, role->name) != external.end();
			const auto caption = isExternal ? I18n::instance().translate("%1 (external)").arg(name) : name;
			node.inputs.push_back({name, caption, QString::fromStdString(input->data.type), isExternal});
		}
		for (const auto& output : pass->outputs)
		{
			outputs.emplace(Endpoint{pass->name, output->name}, Socket{id, static_cast<PortIndex>(node.outputs.size())});
			const auto name = QString::fromStdString(output->name);
			node.outputs.push_back({name, name, QString::fromStdString(output->data.type)});
		}
	}
	auto connect = [&](const Endpoint& source, Socket destination) {
		const auto from = outputs.find(source);
		if (from == outputs.end())
			return; // The Editor supplies diagnostics for unresolved endpoints.
		const ConnectionId link{from->second.first, from->second.second, destination.first, destination.second};
		m_nodes[link.outNodeId].links.insert(link);
		m_nodes[link.inNodeId].links.insert(link);
	};
	for (NodeId id = 0; id < graph.nodes.size(); ++id)
	{
		const auto& inputs = graph.nodes[id]->inputs;
		for (PortIndex i = 0; i < inputs.size(); ++i)
			if (const auto* producer = inputs[i]->incoming.from)
				connect({producer->owner->name, producer->name}, {id, i});
	}
	const auto sinkId = static_cast<NodeId>(m_nodes.size());
	auto& sink = m_nodes.emplace_back();
	for (auto publicName : kSceneOutputNames)
	{
		const std::string name(publicName);
		const auto binding = graph.sceneOutputs.find(name);
		if (binding != graph.sceneOutputs.end())
			connect({binding->second.node, binding->second.port}, {sinkId, static_cast<PortIndex>(sink.inputs.size())});
		const auto caption = QString::fromStdString(name);
		sink.inputs.push_back({caption, caption, {}});
	}

	QStringList messages;
	if (view.catalog)
	{
		for (const auto& issue : ValidateCPUGraph(graph, *view.catalog))
		{
			const auto name = QString::fromStdString(issue.node);
			const auto description = QString::fromStdString(issue.message);
			auto location = name;
			if (!issue.port.empty())
				location += (name.isEmpty() ? "" : ".") + QString::fromStdString(issue.port);
			messages << (location.isEmpty() ? description : location + ": " + description);
			const auto node = std::ranges::find(m_nodes, name, &Node::name);
			if (node != m_nodes.end() && node->error.isEmpty())
				node->error = description;
		}
	}

	for (NodeId id = 0; id < m_nodes.size(); ++id)
		geometry.recomputeSize(id);
	ReadLayout(graph);
	emit modelReset();
	return messages;
}

void RenderGraphCanvasModel::ReadLayout(const RenderGraphData& graph)
{
	for (NodeId id = 0; id < graph.nodes.size(); ++id)
	{
		const auto& pass = graph.nodes[id]->data;
		m_nodes[id].savedPosition = m_nodes[id].position = {pass.x, pass.y};
	}
	LayoutNodes();
}

void RenderGraphCanvasModel::RefreshLayout(const RenderGraphData& graph)
{
	std::vector<QPointF> previous;
	previous.reserve(m_nodes.size());
	for (const auto& node : m_nodes)
		previous.push_back(node.position);
	ReadLayout(graph);
	for (NodeId id = 0; id < m_nodes.size(); ++id)
		if (m_nodes[id].position != previous[id])
			emit nodePositionUpdated(id);
}

void RenderGraphCanvasModel::LayoutNodes()
{
	const auto passes = std::span(m_nodes).first(m_nodes.size() - 1);
	auto& sink = m_nodes.back();
	if (passes.size() == 1 || std::ranges::any_of(passes, [](const auto& n) {
		return !n.position.isNull();
	}))
	{
		// Saved positions are authoritative. Only the synthetic sink needs placement.
		qreal right = m_nodes.front().position.x();
		for (const auto& pass : passes)
			right = std::max(right, pass.position.x() + pass.size.width());
		sink.position = {right + 80, m_nodes.front().position.y()};
		return;
	}
	// Legacy and built-in documents may put every pass at the origin. Layer the
	// DAG by dependency, reserving enough space for the actual port captions.
	std::vector<unsigned> incoming(m_nodes.size()), column(m_nodes.size());
	std::queue<NodeId> ready;
	for (NodeId id = 0; id < m_nodes.size(); ++id)
	{
		for (auto edge : m_nodes[id].links)
			incoming[id] += edge.inNodeId == id;
		if (!incoming[id])
			ready.push(id);
	}
	while (!ready.empty())
	{
		const auto id = ready.front();
		ready.pop();
		for (auto edge : m_nodes[id].links)
		{
			if (edge.outNodeId != id)
				continue;
			auto next = edge.inNodeId;
			column[next] = std::max(column[next], column[id] + 1);
			if (!--incoming[next])
				ready.push(next);
		}
	}
	if (!passes.empty())
		column.back() = 1 + *std::max_element(column.begin(), column.end() - 1);
	std::vector<int> x(m_nodes.size() + 1), y(m_nodes.size());
	for (size_t i = 0; i < m_nodes.size(); ++i)
		x[column[i] + 1] = std::max(x[column[i] + 1], m_nodes[i].size.width() + 80);
	for (size_t i = 1; i < x.size(); ++i)
		x[i] += x[i - 1];
	for (size_t i = 0; i < m_nodes.size(); ++i)
	{
		const auto col = column[i];
		m_nodes[i].position = QPoint(x[col], y[col]);
		y[col] += m_nodes[i].size.height() + 50;
	}
}

std::unordered_set<NodeId> RenderGraphCanvasModel::allNodeIds() const
{
	std::unordered_set<NodeId> ids;
	for (NodeId id = 0; id < m_nodes.size(); ++id)
		ids.insert(id);
	return ids;
}

std::unordered_set<ConnectionId> RenderGraphCanvasModel::allConnectionIds(NodeId id) const
{
	return nodeExists(id) ? m_nodes[id].links : std::unordered_set<ConnectionId>{};
}

std::unordered_set<ConnectionId> RenderGraphCanvasModel::connections(NodeId id, PortType side, PortIndex index) const
{
	std::unordered_set<ConnectionId> result;
	if (nodeExists(id))
		for (auto link : m_nodes[id].links)
			if (side == PortType::In ? link.inNodeId == id && link.inPortIndex == index
			                         : link.outNodeId == id && link.outPortIndex == index)
				result.insert(link);
	return result;
}

bool RenderGraphCanvasModel::connectionExists(ConnectionId link) const
{
	return nodeExists(link.outNodeId) && m_nodes[link.outNodeId].links.contains(link);
}

GraphEndpoint RenderGraphCanvasModel::Endpoint(NodeId id, PortType side, PortIndex index) const
{
	const auto& node = m_nodes.at(id);
	const auto& port = (side == PortType::In ? node.inputs : node.outputs).at(index);
	return {node.name.toStdString(), port.name.toStdString()};
}

NodeFlags RenderGraphCanvasModel::nodeFlags(NodeId id) const
{
	return nodeExists(id) && !Name(id).isEmpty() ? NodeFlag::NoFlags : NodeFlag::Locked;
}

std::vector<GraphNodePosition> RenderGraphCanvasModel::MovedLayout(NodeId id, QPointF position) const
{
	std::vector<GraphNodePosition> changes;
	// The first drag also saves the other passes' automatic layout, so they
	// keep their displayed positions when the document acquires coordinates.
	for (NodeId i = 0; i < m_nodes.size(); ++i)
	{
		const auto& node = m_nodes[i];
		const auto point = i == id ? position : node.position;
		if (!node.name.isEmpty() && point != node.savedPosition)
			changes.push_back({node.name.toStdString(), static_cast<float>(point.x()), static_cast<float>(point.y())});
	}
	return changes;
}

bool RenderGraphCanvasModel::connectionPossible(ConnectionId link) const
{
	return nodeExists(link.outNodeId) && nodeExists(link.inNodeId) && link.outNodeId != link.inNodeId
	    && link.outPortIndex < m_nodes[link.outNodeId].outputs.size()
	    && link.inPortIndex < m_nodes[link.inNodeId].inputs.size()
	    && !m_nodes[link.inNodeId].inputs[link.inPortIndex].external && !connectionExists(link);
}

bool RenderGraphCanvasModel::detachPossible(ConnectionId link) const
{
	if (!connectionExists(link))
		return false;
	const auto& destination = m_nodes[link.inNodeId];
	return destination.name.isEmpty() ? destination.inputs[link.inPortIndex].name != "color" : !destination.active;
}

QVariant RenderGraphCanvasModel::nodeData(NodeId id, NodeRole role) const
{
	if (!nodeExists(id))
		return {};
	const auto& node = m_nodes[id];
	switch (role)
	{
	case NodeRole::Caption: return &node == &m_nodes.back() ? I18n::instance().translate("Scene Outputs") : node.name;
	case NodeRole::CaptionVisible: return true;
	case NodeRole::Label:
	case NodeRole::Type: return node.pass;
	case NodeRole::LabelVisible: return !node.pass.isEmpty();
	case NodeRole::Position: return m_nodes[id].position;
	case NodeRole::Size: return m_nodes[id].size;
	case NodeRole::Style: return m_style;
	case NodeRole::ValidationState:
		if (!node.error.isEmpty())
			return QVariant::fromValue(NodeValidationState{NodeValidationState::State::Error, node.error});
		return {};
	case NodeRole::InPortCount: return static_cast<unsigned>(node.inputs.size());
	case NodeRole::OutPortCount: return static_cast<unsigned>(node.outputs.size());
	default: return {};
	}
}

QVariant RenderGraphCanvasModel::portData(NodeId id, PortType side, PortIndex index, PortRole role) const
{
	if (!nodeExists(id) || side == PortType::None)
		return {};
	const auto& node = m_nodes[id];
	const auto& ports = side == PortType::In ? node.inputs : node.outputs;
	if (index >= ports.size())
		return {};
	const auto& port = ports[index];
	switch (role)
	{
	case PortRole::CaptionVisible: return true;
	case PortRole::Caption: return port.caption;
	case PortRole::DataType: return QVariant::fromValue(NodeDataType{port.type, port.type});
	default: return {};
	}
}

bool RenderGraphCanvasModel::setNodeData(NodeId id, NodeRole role, QVariant value)
{
	// Node geometry writes the measured dimensions into the display cache.
	if (role != NodeRole::Size || !nodeExists(id))
		return false;
	m_nodes[id].size = value.toSize();
	return true;
}

} // namespace neurus
