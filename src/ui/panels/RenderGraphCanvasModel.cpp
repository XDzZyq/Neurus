#include "ui/panels/RenderGraphCanvasModel.hpp"

#include "asset/data/RenderGraphData.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/PassKinds.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "asset/data/render_graph/PassShaderCatalog.hpp"
#include "asset/data/render_graph/PortSource.hpp"
#include "editor/contexts/RenderGraphView.hpp"
#include "ui/Icons.hpp"
#include "ui/items/NodeEditorStyle.hpp"
#include "ui/utils/I18n.hpp"

#include <QtNodes/NodeData>
#include <QtNodes/NodeDelegateModel>
#include <QtNodes/internal/AbstractNodeGeometry.hpp>
#include <QtNodes/NodeStyle>

#include <algorithm>
#include <map>
#include <optional>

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
	NodeStyle style;
	style.ShadowEnabled = false; // The canvas painter supplies the QSS shadow.
	style.Opacity = 1.0;
	m_style = style.toJson().toVariantMap();
	m_nodes.reserve(graph.nodes.size() + 1);
	using Endpoint = std::pair<std::string, std::string>;
	using Socket = std::pair<NodeId, PortIndex>;
	std::map<Endpoint, Socket> outputs;
	for (const auto& pass : graph.nodes)
	{
		const auto id = static_cast<NodeId>(m_nodes.size());
		auto& node = m_nodes.emplace_back();
		node.name = QString::fromStdString(pass->name);
		node.alias = QString::fromStdString(pass->data.alias);
		node.pass = QString::fromStdString(pass->data.Kind());
		node.active = active.contains(pass->name);
		node.data = pass->data.Data() != nullptr;
		node.savedWidth = pass->data.width;
		std::optional<ShaderType> shaderType;
		if (pass->data.Pass() && pass->data.Pass()->shader)
			shaderType = pass->data.Pass()->shader->GetType();
		else if (const auto* kind = FindPassKind(pass->data.Kind()); kind && !kind->shaders.empty())
			shaderType = kind->shaders.front().computePath.empty() ? ShaderType::VERTEX : ShaderType::COMPUTE;
		if (shaderType)
			node.icon = Icons::GetIcon(*shaderType == ShaderType::COMPUTE
				? "render_graph:compute_node" : "render_graph:render_node");
		else if (pass->data.Kind() == "Camera")
			node.icon = Icons::GetIcon("scene:camera");
		const auto* ports = view.catalog ? &view.catalog->Ports() : nullptr;
		const auto* builtin = ports ? ports->FindPassPorts(pass->data.Kind()) : nullptr;
		const auto external = ports ? ports->ExternalInputs(pass->data.Kind()) : std::vector<std::string>{};
		const auto custom = builtin && pass->data.Kind() == "CustomComputePass"
		                  ? std::optional{EffectivePassPorts(pass->data, *ports)} : std::nullopt;
		for (const auto& input : pass->inputs)
		{
			const auto name = QString::fromStdString(input->name);
			const auto* role = builtin ? builtin->FindRole(input->data) : nullptr;
			const bool isExternal = role && std::ranges::find(external, role->name) != external.end();
			const auto found = pass->data.inputAliases.find(input->name);
			const auto alias = found == pass->data.inputAliases.end() ? QString{} : QString::fromStdString(found->second);
			const auto display = alias.isEmpty() ? name : alias;
			const auto caption = isExternal ? I18n::instance().translate("%1 (external)").arg(display) : display;
			const auto* declared = custom ? custom->Find(input->name, PortDirection::Input) : nullptr;
			const bool obsolete = custom && (!declared || declared->type != input->data.type);
			node.inputs.push_back({name, caption, QString::fromStdString(input->data.type), isExternal, alias, obsolete});
		}
		for (const auto& output : pass->outputs)
		{
			outputs.emplace(Endpoint{pass->name, output->name}, Socket{id, static_cast<PortIndex>(node.outputs.size())});
			const auto name = QString::fromStdString(output->name);
			const auto found = pass->data.outputAliases.find(output->name);
			const auto alias = found == pass->data.outputAliases.end() ? QString{} : QString::fromStdString(found->second);
			node.outputs.push_back({name, alias.isEmpty() ? name : alias, QString::fromStdString(output->data.type), false, alias});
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
		QString type;
		if (binding != graph.sceneOutputs.end())
			if (const auto source = outputs.find({binding->second.node, binding->second.port}); source != outputs.end())
				type = m_nodes[source->second.first].outputs[source->second.second].type;
		sink.inputs.push_back({caption, caption, type});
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
		m_nodes[id].position = {pass.x, pass.y};
		m_nodes[id].savedWidth = pass.width;
		m_nodes[id].size.setWidth(std::max(m_nodes[id].minimumWidth, static_cast<int>(pass.width)));
	}
	// Scene Outputs is a display-only card placed after the authored passes.
	auto& sink = m_nodes.back();
	qreal right = 0;
	for (size_t id = 0; id < graph.nodes.size(); ++id)
		right = std::max(right, m_nodes[id].position.x() + m_nodes[id].size.width());
	sink.position = {right + 80, m_nodes.front().position.y()};
}

void RenderGraphCanvasModel::RefreshLayout(const RenderGraphData& graph)
{
	ReadLayout(graph);
	// A stale drop can leave a graphics preview even when its cached position
	// already matches the document. Reconcile every card with the accepted state.
	for (NodeId id = 0; id < m_nodes.size(); ++id)
		emit nodePositionUpdated(id);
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

const QString& RenderGraphCanvasModel::Alias(NodeId id, PortType side, PortIndex index) const
{
	const auto& node = m_nodes.at(id);
	if (side == PortType::None)
		return node.alias;
	return (side == PortType::In ? node.inputs : node.outputs).at(index).alias;
}

NodeFlags RenderGraphCanvasModel::nodeFlags(NodeId id) const
{
	return nodeExists(id) && !Name(id).isEmpty() ? NodeFlag::NoFlags : NodeFlag::Locked;
}

bool RenderGraphCanvasModel::connectionPossible(ConnectionId link) const
{
	return nodeExists(link.outNodeId) && nodeExists(link.inNodeId) && link.outNodeId != link.inNodeId
	    && link.outPortIndex < m_nodes[link.outNodeId].outputs.size()
	    && link.inPortIndex < m_nodes[link.inNodeId].inputs.size()
	    && ((m_nodes[link.outNodeId].outputs[link.outPortIndex].type == "CameraUBO")
	        == (m_nodes[link.inNodeId].inputs[link.inPortIndex].type == "CameraUBO"))
	    && (m_nodes[link.outNodeId].outputs[link.outPortIndex].type != "CameraUBO"
	        || !m_nodes[link.inNodeId].name.isEmpty())
	    && !m_nodes[link.inNodeId].inputs[link.inPortIndex].external && !connectionExists(link);
}

bool RenderGraphCanvasModel::detachPossible(ConnectionId link) const
{
	if (!connectionExists(link))
		return false;
	const auto& destination = m_nodes[link.inNodeId];
	return destination.name.isEmpty() ? destination.inputs[link.inPortIndex].name != "color"
	                                 : !destination.active || destination.inputs[link.inPortIndex].obsolete;
}

QVariant RenderGraphCanvasModel::nodeData(NodeId id, NodeRole role) const
{
	if (!nodeExists(id))
		return {};
	const auto& node = m_nodes[id];
	if (role == node_editor_style::HEADER_ICON_ROLE)
		return node.icon;
	switch (role)
	{
	case NodeRole::Caption:
		if (&node == &m_nodes.back()) return I18n::instance().translate("Scene Outputs");
		if (node.pass == "Camera" && (node.alias.isEmpty() || node.alias == "Camera"))
			return I18n::instance().translate("Camera");
		if (!node.alias.isEmpty()) return node.alias;
		return node.pass == "CustomComputePass" ? I18n::instance().translate("Empty Pass") : node.name;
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
	// QtNodes measures with QSize; NodeEditor previews a width with QSizeF.
	if (role != NodeRole::Size || !nodeExists(id))
		return false;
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
		node.minimumWidth = std::max(node.size.width(), 80);
		node.size.setWidth(std::max(node.minimumWidth, static_cast<int>(node.savedWidth)));
	}
	return true;
}

} // namespace neurus
