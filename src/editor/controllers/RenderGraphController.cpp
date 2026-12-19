#include "editor/controllers/RenderGraphController.hpp"

#include "asset/data/ShaderData.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "editor/RenderManager.hpp"
#include "editor/events/EditorEvents.hpp"
#include "editor/events/OperationEvents.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/operations/GraphOperations.hpp"
#include "editor/operations/GraphTopologyOperations.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "asset/data/render_graph/PortSource.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/NeuralShader.hpp"
#include "shader/RenderShader.hpp"
#include "scene/Scene.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <stdexcept>
#include <type_traits>

namespace neurus {
namespace {

template<class Event, class Edit>
void SubscribeGraphEdit(ControllerContext& ctx, Edit edit)
{
	ctx.events.Subscribe<Event>([&ctx, edit](const Event& request) {
		try
		{
			if constexpr (!std::is_same_v<Event, editor::intent::CreateRenderGraph>)
			{
				const auto& active = ctx.render->GraphData();
				if (active && ctx.isReadOnly && ctx.isReadOnly(active.id()))
					throw std::invalid_argument("External render graph is read-only; Make Local before editing topology");
			}
			edit(request);
		}
		catch (const std::exception& failure)
		{
			ctx.events.Emit(editor::event::OperationRejected{failure.what()});
			if (!request.error)
				throw;
			*request.error = failure.what();
		}
	});
}

using NodeType = RenderGraphData::NodeType;

RenderGraphData& Document(const ControllerContext& ctx)
{
	const auto& graph = ctx.render->GraphData();
	if (!graph)
		throw std::logic_error("Create a project render graph before editing the built-in graph");
	return *graph;
}

RenderGraphData& Document(const ControllerContext& ctx, int uid)
{
	auto& graph = Document(ctx);
	if (graph.GetObjectID() != uid)
		throw std::invalid_argument("Graph history refers to a different active document");
	return graph;
}

void RequireEditableGraph(const ControllerContext& ctx, const RenderGraphData& graph)
{
	if (ctx.isReadOnly && ctx.isReadOnly(graph.GetObjectID()))
		throw std::invalid_argument("External render graph is read-only; Make Local before editing it");
}

NodeType& FindNode(const RenderGraphData& graph, const std::string& name)
{
	const auto* found = graph.FindNode(name);
	if (!found)
		throw std::invalid_argument("Unknown graph node '" + name + "'");
	return *const_cast<NodeType*>(found);
}

NodeType& IdentifiedNode(RenderGraphData& graph, const std::string& name, int uid)
{
	if (uid)
	{
		auto* node = graph.FindNodeUid(uid);
		if (!node) throw std::invalid_argument("Graph history node UID is no longer mounted");
		return *node;
	}
	return FindNode(graph, name);
}

GraphEndpoint CurrentEndpoint(RenderGraphData& graph, GraphEndpoint endpoint, int uid)
{
	if (uid) endpoint.node = IdentifiedNode(graph, endpoint.node, uid).name;
	return endpoint;
}

void CheckPosition(float x, float y)
{
	if (!std::isfinite(x) || !std::isfinite(y))
		throw std::invalid_argument("Graph layout coordinates must be finite");
}

void MoveNode(const ControllerContext& ctx, const editor::event::GraphNodePositionSetRequested& change)
{
	auto& graph = Document(ctx, change.graphUid);
	RequireEditableGraph(ctx, graph);
	auto& node = IdentifiedNode(graph, change.node, change.nodeUid);
	CheckPosition(change.x, change.y);
	if (node.data.x == change.x && node.data.y == change.y)
		return;
	auto op = std::make_unique<SetGraphNodePositionOp>(change.graphUid, node.name, node.data.x, node.data.y,
	                                                  change.x, change.y, graph.NodeUid(node));
	node.data.x = change.x;
	node.data.y = change.y;
	ctx.ops.Submit(std::move(op));
	ctx.render->InvalidateGraphLayout();
	ctx.events.Emit(editor::event::SceneModified{});
}

void ResizeNode(const ControllerContext& ctx, const editor::event::GraphNodeWidthSetRequested& change)
{
	auto& graph = Document(ctx, change.graphUid);
	RequireEditableGraph(ctx, graph);
	auto& node = IdentifiedNode(graph, change.node, change.nodeUid);
	CheckPosition(change.x, node.data.y);
	if (!std::isfinite(change.width) || change.width < 80.0f || change.width > 1200.0f)
		throw std::invalid_argument("Graph node width is outside the editable range");
	if (node.data.width == change.width && node.data.x == change.x) return;
	auto op = std::make_unique<SetGraphNodeWidthOp>(change.graphUid, node.name,
		node.data.width, node.data.x, change.width, change.x, graph.NodeUid(node));
	node.data.width = change.width;
	node.data.x = change.x;
	ctx.ops.Submit(std::move(op));
	ctx.render->InvalidateGraphLayout();
	ctx.events.Emit(editor::event::SceneModified{});
}

void CheckNewName(const RenderGraphData& graph, const std::string& name)
{
	if (name.empty() || name.find('/') != std::string::npos)
		throw std::invalid_argument("A graph node name must be nonempty and cannot contain '/'");
	if (graph.FindNode(name))
		throw std::invalid_argument("Duplicate graph node '" + name + "'");
}

auto& Output(const RenderGraphData& graph, const GraphEndpoint& endpoint)
{
	auto* socket = FindNode(graph, endpoint.node).FindOutput(endpoint.port);
	if (!socket)
		throw std::invalid_argument("Unknown graph socket '" + endpoint.node + "." + endpoint.port + "'");
	return *socket;
}

auto& Input(const RenderGraphData& graph, const GraphEndpoint& endpoint)
{
	auto* socket = FindNode(graph, endpoint.node).FindInput(endpoint.port);
	if (!socket)
		throw std::invalid_argument("Unknown graph socket '" + endpoint.node + "." + endpoint.port + "'");
	return *socket;
}

void SetAlias(const ControllerContext& ctx, const editor::event::GraphAliasSetRequested& change)
{
	auto& graph = Document(ctx, change.graphUid);
	RequireEditableGraph(ctx, graph);
	auto& node = IdentifiedNode(graph, change.item.node, change.nodeUid);
	std::string before = node.data.alias;
	std::map<std::string, std::string>* aliases = nullptr;
	if (change.item.direction)
	{
		const GraphEndpoint endpoint{node.name, change.item.port};
		if (*change.item.direction == PortDirection::Input)
			Input(Document(ctx, change.graphUid), endpoint);
		else if (*change.item.direction == PortDirection::Output)
			Output(Document(ctx, change.graphUid), endpoint);
		else
			throw std::invalid_argument("Invalid graph socket direction");
		aliases = *change.item.direction == PortDirection::Input ? &node.data.inputAliases : &node.data.outputAliases;
		const auto found = aliases->find(change.item.port);
		before = found == aliases->end() ? std::string{} : found->second;
	}
	else if (!change.item.port.empty())
		throw std::invalid_argument("A node alias cannot address a socket");
	if (before == change.alias)
		return;
	auto target = change.item;
	target.node = node.name;
	auto op = std::make_unique<SetGraphAliasOp>(change.graphUid, std::move(target), before, change.alias, graph.NodeUid(node));
	if (!aliases)
		node.data.alias = change.alias;
	else if (change.alias.empty())
		aliases->erase(change.item.port);
	else
		(*aliases)[change.item.port] = change.alias;
	ctx.ops.Submit(std::move(op));
	ctx.render->InvalidateGraphView();
	ctx.events.Emit(editor::event::SceneModified{});
}

template<class Socket>
GraphEndpoint Endpoint(const Socket& socket)
{
	return {socket.owner->name, socket.name};
}

// A destination with an empty node names a public scene output.
std::optional<GraphEndpoint> Producer(const RenderGraphData& graph, const GraphEndpoint& destination)
{
	if (destination.node.empty())
	{
		if (std::ranges::find(kSceneOutputNames, destination.port) == kSceneOutputNames.end())
			throw std::invalid_argument("Unknown scene output '" + destination.port + "'");
		const auto it = graph.sceneOutputs.find(destination.port);
		if (it != graph.sceneOutputs.end())
			return it->second;
	}
	else if (const auto* source = Input(graph, destination).incoming.from)
		return Endpoint(*source);
	return {};
}

std::unique_ptr<Operation> ComposeEdits(std::vector<std::unique_ptr<Operation>> edits, const char* label)
{
	if (edits.size() == 1)
		return std::move(edits.front());
	return std::make_unique<NamedCompositeOp>(std::move(edits), label);
}

void ChangeProducer(const ControllerContext& ctx, const editor::event::GraphProducerSetRequested& e)
{
	auto& graph = Document(ctx, e.graphUid);
	const auto destination = CurrentEndpoint(graph, e.destination, e.destinationUid);
	const auto before = e.before ? std::optional{CurrentEndpoint(graph, *e.before, e.beforeUid)} : std::nullopt;
	const auto after = e.after ? std::optional{CurrentEndpoint(graph, *e.after, e.afterUid)} : std::nullopt;
	if (Producer(graph, destination) != before)
		throw std::invalid_argument("Unexpected producer for graph socket '" + e.destination.port + "'");
	auto* output = after ? &Output(graph, *after) : nullptr;
	if (destination.node.empty())
	{
		if (after)
			graph.sceneOutputs.insert_or_assign(destination.port, *after);
		else
			graph.sceneOutputs.erase(destination.port);
		return;
	}

	auto& input = Input(graph, destination);
	if (!output)
		graph.Disconnect(input.incoming.from, &input);
	else if (!graph.Connect(output, &input))
		throw std::invalid_argument("Connection to '" + e.destination.node + "." + e.destination.port
		                            + "' creates a cycle");
}

bool IsSceneOutput(const RenderGraphData& graph, const GraphEndpoint& endpoint)
{
	return std::ranges::any_of(graph.sceneOutputs, [&](const auto& output) { return output.second == endpoint; });
}

void ChangeSocketMembership(const ControllerContext& ctx, const editor::event::GraphSocketMembershipSetRequested& e)
{
	auto& graph = Document(ctx, e.graphUid);
	auto& node = IdentifiedNode(graph, e.node, e.nodeUid);
	if (ctx.isReadOnly && ctx.isReadOnly(graph.NodeUid(node)))
		throw std::invalid_argument("External node definition is read-only; Make Local before changing its sockets");
	const auto change = [&](auto& sockets) {
		using Pointer = typename std::remove_reference_t<decltype(sockets)>::value_type;
		using Socket = typename Pointer::element_type;
		const auto found = std::ranges::find_if(sockets, [&](const auto& socket) { return socket->name == e.port.name; });
		if (e.present)
		{
			if (found != sockets.end() || e.index > sockets.size())
				throw std::invalid_argument("Unexpected graph socket membership for '" + e.node + "." + e.port.name + "'");
			auto socket = std::make_unique<Socket>();
			socket->name = e.port.name;
			socket->data = e.port;
			socket->owner = &node;
			sockets.insert(sockets.begin() + e.index, std::move(socket));
			return;
		}
		if (found == sockets.end())
			throw std::invalid_argument("Missing graph socket '" + e.node + "." + e.port.name + "'");
		if constexpr (std::is_same_v<Socket, RenderGraphData::SocketInT>)
		{
			if ((*found)->IsConnected())
				throw std::invalid_argument("Cannot remove a connected graph input");
		}
		else if (!(*found)->targets.empty() || IsSceneOutput(graph, {node.name, e.port.name}))
			throw std::invalid_argument("Cannot remove a connected graph output");
		sockets.erase(found);
	};
	if (e.port.direction == PortDirection::Input) change(node.inputs);
	else change(node.outputs);
	graph.SyncMember(node);
}

void PruneObsoleteSocket(const ControllerContext& ctx, const GraphEndpoint& endpoint, PortDirection direction,
                         std::vector<std::unique_ptr<Operation>>& edits)
{
	if (endpoint.node.empty()) return;
	const auto& graph = Document(ctx);
	const auto& node = FindNode(graph, endpoint.node);
	if (node.data.Kind() != "CustomComputePass" && node.data.Kind() != "NeuralPass") return;
	if (ctx.isReadOnly && ctx.isReadOnly(graph.NodeUid(node))) return;
	const auto ports = EffectivePassPorts(node.data, ctx.render->Defaults().Ports());
	if (!ports.problems.empty()) return;
	const auto prune = [&](const auto& sockets) {
		for (size_t index = 0; index < sockets.size(); ++index)
		{
			const auto& socket = *sockets[index];
			if (socket.name != endpoint.port) continue;
			if (const auto* port = ports.Find(socket.name, direction); port && port->type == socket.data.type)
				return;
			if constexpr (requires { socket.IsConnected(); })
			{
				if (socket.IsConnected()) return;
			}
			else if (!socket.targets.empty() || IsSceneOutput(graph, endpoint)) return;
			auto op = std::make_unique<GraphSocketOp>(graph.GetObjectID(), node.name, socket.data, index, false,
				graph.NodeUid(node));
			ctx.events.Emit(editor::event::GraphSocketMembershipSetRequested{
				graph.GetObjectID(), node.name, socket.data, index, false});
			edits.push_back(std::move(op));
			return;
		}
	};
	if (direction == PortDirection::Input) prune(node.inputs);
	else prune(node.outputs);
}

void SetProducer(const ControllerContext& ctx, const GraphEndpoint& destination, std::optional<GraphEndpoint> source)
{
	const auto& graph = Document(ctx);
	const auto old = Producer(graph, destination);
	if (old == source)
		return;
	if (source)
	{
		const auto& output = Output(graph, *source);
		const auto problems = destination.node.empty()
		    ? CPUSceneOutputProblems(output.data, destination.port)
		    : CPUEdgeProblems(output, Input(graph, destination), ctx.render->Defaults().Ports());
		if (!problems.empty())
			throw std::invalid_argument(problems.front());
	}

	// A replacement emits one producer change. History records unlink then link so undo restores the old producer.
	const int uid = graph.GetObjectID();
	std::vector<std::unique_ptr<Operation>> edits;
	const int destinationUid = destination.node.empty() ? 0 : graph.NodeUid(FindNode(graph, destination.node));
	if (old)
		edits.push_back(std::make_unique<GraphConnectionOp>(uid, *old, destination, false,
			graph.NodeUid(FindNode(graph, old->node)), destinationUid));
	if (source)
		edits.push_back(std::make_unique<GraphConnectionOp>(uid, *source, destination, true,
			graph.NodeUid(FindNode(graph, source->node)), destinationUid));
	ctx.events.Emit(editor::event::GraphProducerSetRequested{uid, destination, old, source});
	PruneObsoleteSocket(ctx, destination, PortDirection::Input, edits);
	if (old) PruneObsoleteSocket(ctx, *old, PortDirection::Output, edits);
	ctx.ops.Submit(ComposeEdits(std::move(edits), "Replace Graph Connection"));
}

void ChangeNodeMembership(const ControllerContext& ctx, const editor::event::GraphNodeMembershipSetRequested& e)
{
	auto& graph = Document(ctx, e.graphUid);
	if (!e.present)
	{
		auto& node = IdentifiedNode(graph, e.node.name, e.node.uid);
		const auto currentName = node.name;
		graph.selections.Deselect(currentName, false);
		graph.RemoveNode(&node);
		std::erase_if(graph.sceneOutputs, [&](const auto& item) { return item.second.node == currentName; });
		return;
	}
	CheckNewName(graph, e.node.name);
	if (e.index > graph.nodes.size())
		throw std::invalid_argument("Invalid graph node position in history");
	auto definition = ctx.resources.Get<RenderGraphNodeData>(e.node.uid);
	if (!definition)
		throw std::invalid_argument("Missing pooled graph node UID " + std::to_string(e.node.uid));
	// The saved custom node is an authored draft; publication validates its shader.
	if (definition->Pass() && definition->Pass()->shader && definition->Kind() != "CustomComputePass"
	    && definition->Kind() != "NeuralPass")
		ValidatePassShader(definition->Kind(), *definition->Pass()->shader, ctx.render->Defaults());
	auto* node = graph.MountAt(definition, e.index, e.node.name);
	node->data.x = e.node.x;
	node->data.y = e.node.y;
	node->data.width = e.node.width;
	node->data.alias = e.node.alias;
	node->data.inputAliases = e.node.inputAliases;
	node->data.outputAliases = e.node.outputAliases;
	if (e.selected)
	{
		const auto active = graph.selections.GetActiveObject();
		graph.selections.Select(e.node.name, true);
		if (!e.active && !active.empty())
			graph.selections.RestoreState(graph.selections.GetSelectedList(), active);
		if (auto* scene = ctx.scene()) scene->selections.ClearSelection();
	}
}

void RemoveNode(const ControllerContext& ctx, const std::string& name)
{
	auto& graph = Document(ctx);
	const auto& node = FindNode(graph, name);
	const int uid = graph.GetObjectID();
	// Record the disconnects first so undo recreates the node before restoring its links.
	std::vector<std::unique_ptr<Operation>> ops;
	for (const auto& input : node.inputs)
		if (input->IsConnected())
			ops.push_back(std::make_unique<GraphConnectionOp>(uid, Endpoint(*input->incoming.from), Endpoint(*input), false,
				graph.NodeUid(*input->incoming.from->owner), graph.NodeUid(node)));
	for (const auto& output : node.outputs)
		for (const auto* target : output->targets)
			ops.push_back(std::make_unique<GraphConnectionOp>(uid, Endpoint(*output), Endpoint(*target), false,
				graph.NodeUid(node), graph.NodeUid(*target->owner)));
	for (const auto& [output, source] : graph.sceneOutputs)
		if (source.node == name)
			ops.push_back(std::make_unique<GraphConnectionOp>(uid, source, GraphEndpoint{{}, output}, false,
				graph.NodeUid(node)));

	const auto index = graph.NodeIndex(&node);
	auto record = project::ToRecord(node);
	record.uid = graph.NodeUid(node);
	GraphSelectionState beforeSelection, afterSelection;
	if (auto* scene = ctx.scene())
		SnapshotSelectionUids(scene->selections, beforeSelection.selectedUids, beforeSelection.activeUid);
	beforeSelection.graphUid = uid;
	for (const auto& selected : graph.selections.GetSelectedList())
		beforeSelection.selectedNodeUids.push_back(graph.NodeUid(FindNode(graph, selected)));
	if (const auto& active = graph.selections.GetActiveObject(); !active.empty())
		beforeSelection.activeNodeUid = graph.NodeUid(FindNode(graph, active));
	afterSelection = beforeSelection;
	std::erase(afterSelection.selectedNodeUids, record.uid);
	if (beforeSelection.activeNodeUid == record.uid)
		afterSelection.activeNodeUid = afterSelection.selectedNodeUids.empty()
			? 0 : afterSelection.selectedNodeUids.back();
	const bool selectionChanged = beforeSelection != afterSelection;
	if (selectionChanged)
		ops.push_back(std::make_unique<GraphSelectionOp>(std::move(beforeSelection), std::move(afterSelection)));
	ops.push_back(std::make_unique<GraphNodeOp>(uid, record, index, false,
	                                            false, false));
	auto history = ComposeEdits(std::move(ops), "Remove Graph Node");
	ctx.events.Emit(editor::event::GraphNodeMembershipSetRequested{uid, record, index, false});
	ctx.ops.Submit(std::move(history));
}

std::optional<editor::event::GraphShaderSockets> ShaderSockets(const NodeType& node)
{
	if (node.data.Kind() != "CustomComputePass" && node.data.Kind() != "NeuralPass") return {};
	editor::event::GraphShaderSockets sockets;
	for (const auto& input : node.inputs) sockets.inputs.push_back(input->data);
	for (const auto& output : node.outputs) sockets.outputs.push_back(output->data);
	return sockets;
}

void ChangeNodeShader(const ControllerContext& ctx, const editor::event::GraphNodeShaderSetRequested& e)
{
	auto& graph = Document(ctx, e.graphUid);
	auto& node = IdentifiedNode(graph, e.node, e.nodeUid);
	if (ctx.isReadOnly && ctx.isReadOnly(graph.NodeUid(node)))
		throw std::invalid_argument("External node definition is read-only; Make Local before changing its shader");
	if (e.shaderUid && ctx.isTransientDependency && ctx.isTransientDependency(e.shaderUid))
		throw std::invalid_argument("Resolution-only shader cannot be assigned to a local pass");
	if (!node.data.Pass())
		throw std::invalid_argument("Data source nodes do not accept shaders");
	auto data = node.data;
	data.Pass()->shader = nullptr;
	if (e.shaderUid)
	{
		data.Pass()->shader = ctx.resources.Get<const ShaderData>(e.shaderUid);
		if (!data.Pass()->shader)
			throw std::invalid_argument("Unknown pooled shader UID " + std::to_string(e.shaderUid));
	}
	if (e.sockets && (data.Kind() == "CustomComputePass" || data.Kind() == "NeuralPass"))
	{
		// History restores authored declarations even when the pooled shader is an invalid draft.
		CPUPorts ports;
		ports.kind = data.Kind();
		ports.ports = e.sockets->inputs;
		ports.ports.insert(ports.ports.end(), e.sockets->outputs.begin(), e.sockets->outputs.end());
		ReconcilePassPorts(graph, node, ports);
		const auto restoreOrder = [](auto& sockets, const auto& declarations) {
			for (size_t i = 0; i < declarations.size(); ++i)
			{
				const auto found = std::ranges::find_if(sockets, [&](const auto& socket) {
					return socket->name == declarations[i].name;
				});
				if (found == sockets.end() || i >= sockets.size())
					throw std::invalid_argument("Missing saved shader socket");
				std::iter_swap(sockets.begin() + i, found);
				sockets[i]->data = declarations[i];
			}
		};
		restoreOrder(node.inputs, e.sockets->inputs);
		restoreOrder(node.outputs, e.sockets->outputs);
	}
	else
	{
		if (data.Kind() == "NeuralPass")
		{
			if (!data.Pass()->shader)
				throw std::invalid_argument("NeuralPass requires a compiled NeuralShader");
			if (data.Pass()->shader->GetType() != ShaderType::NEURAL)
				throw std::invalid_argument("NeuralPass requires a NeuralShader");
			ValidatePassShader(data.Kind(), *data.Pass()->shader, ctx.render->Defaults());
		}
		else if (data.Pass()->shader)
			ValidatePassShader(data.Kind(), *data.Pass()->shader, ctx.render->Defaults());
		ReconcilePassPorts(graph, node, EffectivePassPorts(data, ctx.render->Defaults().Ports()));
	}
	node.data.Pass()->shader = std::move(data.Pass()->shader);
	graph.SyncMember(node);
}

GraphSelectionState CaptureTemplateSelection(const ControllerContext& ctx)
{
	GraphSelectionState state;
	if (const auto* scene = ctx.scene())
		SnapshotSelectionUids(scene->selections, state.selectedUids, state.activeUid);
	if (const auto& graph = ctx.render->GraphData())
	{
		state.graphUid = graph->GetObjectID();
		for (const auto& name : graph->selections.GetSelectedList())
			if (const auto* node = graph->FindNode(name))
				state.selectedNodeUids.push_back(graph->NodeUid(*node));
		if (const auto* active = graph->FindNode(graph->selections.GetActiveObject()))
			state.activeNodeUid = graph->NodeUid(*active);
	}
	return state;
}

void ReplaceTemplate(const ControllerContext& ctx, const editor::event::GraphTemplateReplaceRequested& e)
{
	std::string& error = *e.error;
	const auto& originalSelection = e.originalSelection;
	std::map<int, std::string> names;
	for (const auto& node : e.record.nodes) names.emplace(node.uid, node.name);
	for (const int uid : e.importedUids)
		if (ctx.resources.Contains(uid)) ctx.events.Emit(editor::event::GraphResourceCreated{uid});
	if (!ctx.render->GraphData()) ctx.events.Emit(editor::intent::CreateRenderGraph{&error});
	if (!error.empty()) return;
	GraphSelectionState cleared;
	cleared.graphUid = Document(ctx).GetObjectID();
	ctx.events.Emit(editor::event::GraphSelectionRestoreRequested{
		cleared.selectedUids, cleared.activeUid, cleared.graphUid,
		cleared.selectedNodeUids, cleared.activeNodeUid});
	ctx.ops.Submit(std::make_unique<GraphSelectionOp>(originalSelection, cleared));
	std::vector<std::string> oldNames;
	for (const auto& node : Document(ctx).nodes) oldNames.push_back(node->name);
	for (const auto& name : oldNames)
	{
		ctx.events.Emit(editor::intent::RemoveRenderGraphNode{name, &error});
		if (!error.empty()) return;
	}
	bool first = true;
	for (const auto& node : e.record.nodes)
	{
		ctx.events.Emit(editor::intent::AddRenderGraphNodeRecord{
			node, false, false, &error, first ? e.importedUids : std::vector<int>{}});
		if (!error.empty()) return;
		first = false;
	}
	for (const auto& edge : e.record.edges)
	{
		ctx.events.Emit(editor::intent::ConnectRenderGraph{
			{names.at(edge.from), edge.fromPort}, {names.at(edge.to), edge.toPort}, &error});
		if (!error.empty()) return;
	}
	for (const auto& output : e.record.outputs)
	{
		ctx.events.Emit(editor::intent::ConnectRenderGraph{
			{names.at(output.node), output.port}, {{}, output.name}, &error});
		if (!error.empty()) return;
	}
	GraphSelectionState selected;
	selected.graphUid = cleared.graphUid;
	selected.selectedNodeUids = e.record.selectedNodes;
	selected.activeNodeUid = e.record.activeNode;
	ctx.events.Emit(editor::event::GraphSelectionRestoreRequested{
		selected.selectedUids, selected.activeUid, selected.graphUid,
		selected.selectedNodeUids, selected.activeNodeUid});
	ctx.ops.Submit(std::make_unique<GraphSelectionOp>(std::move(cleared), std::move(selected)));
	const auto problems = ValidateCPUGraph(Document(ctx), ctx.render->Defaults());
	if (!problems.empty()) error = problems.front().message;
}

} // namespace

void RenderGraphController::Init(ControllerContext& ctx)
{
	ctx.events.Subscribe<editor::event::GraphTemplateSelectionCaptureRequested>([&ctx](const auto& e) {
		e.selection = CaptureTemplateSelection(ctx);
	});
	ctx.events.Subscribe<editor::event::GraphTemplateNodeSelectionRequested>([&ctx](const auto& e) {
		GraphSelectionState selected;
		selected.graphUid = Document(ctx).GetObjectID();
		selected.selectedNodeUids = {e.nodeUid};
		selected.activeNodeUid = e.nodeUid;
		ctx.events.Emit(editor::event::GraphSelectionRestoreRequested{
			selected.selectedUids, selected.activeUid, selected.graphUid,
			selected.selectedNodeUids, selected.activeNodeUid});
		ctx.ops.Submit(std::make_unique<GraphSelectionOp>(e.originalSelection, std::move(selected)));
		const auto problems = ValidateCPUGraph(Document(ctx), ctx.render->Defaults());
		if (!problems.empty()) *e.error = problems.front().message;
	});
	ctx.events.Subscribe<editor::event::GraphTemplateReplaceRequested>([&ctx](const auto& e) {
		ReplaceTemplate(ctx, e);
	});
	// Live requests and history replay share these document mutation handlers.
	ctx.events.Subscribe<editor::event::GraphNodePositionSetRequested>([&ctx](const auto& e) { MoveNode(ctx, e); });
	ctx.events.Subscribe<editor::event::GraphNodeWidthSetRequested>([&ctx](const auto& e) { ResizeNode(ctx, e); });
	ctx.events.Subscribe<editor::event::GraphAliasSetRequested>([&ctx](const auto& e) { SetAlias(ctx, e); });
	ctx.events.Subscribe<editor::event::GraphProducerSetRequested>([&ctx](const auto& e) {
		ChangeProducer(ctx, e);
		ctx.events.Emit(editor::event::GraphDocumentChanged{});
	});
	ctx.events.Subscribe<editor::event::GraphNodeMembershipSetRequested>([&ctx](const auto& e) {
		ChangeNodeMembership(ctx, e);
		ctx.events.Emit(editor::event::GraphDocumentChanged{});
	});
	ctx.events.Subscribe<editor::event::GraphSocketMembershipSetRequested>([&ctx](const auto& e) {
		ChangeSocketMembership(ctx, e);
		ctx.events.Emit(editor::event::GraphDocumentChanged{});
	});
	ctx.events.Subscribe<editor::event::GraphNodeShaderSetRequested>([&ctx](const auto& e) {
		ChangeNodeShader(ctx, e);
		ctx.events.Emit(editor::event::GraphDocumentChanged{});
		ctx.events.Emit(editor::event::GraphShaderAssigned{e.shaderUid});
	});
	ctx.events.Subscribe<editor::event::GraphNodeRenameRequested>([&ctx](const auto& e) {
		auto& graph = Document(ctx, e.graphUid);
		auto& node = IdentifiedNode(graph, e.from, e.nodeUid);
		const auto previousName = node.name;
		CheckNewName(graph, e.to);
		node.name = e.to;
		auto selected = graph.selections.GetSelectedList();
		for (auto& name : selected) if (name == previousName) name = e.to;
		const auto active = graph.selections.GetActiveObject();
		graph.selections.RestoreState(std::move(selected), active == previousName ? e.to : active);
		for (auto& [name, source] : graph.sceneOutputs)
			if (source.node == previousName)
				source.node = e.to;
		ctx.events.Emit(editor::event::GraphDocumentChanged{});
	});
	ctx.events.Subscribe<editor::event::GraphOutputTagSetRequested>([&ctx](const auto& e) {
		auto& graph = Document(ctx, e.graphUid);
		auto endpoint = CurrentEndpoint(graph, e.output, e.nodeUid);
		auto& output = Output(graph, endpoint);
		if (ctx.isReadOnly && ctx.isReadOnly(graph.NodeUid(*output.owner)))
			throw std::invalid_argument("External node definition is read-only; Make Local before changing its tag");
		output.data.tag = e.tag;
		graph.SyncMember(*output.owner);
		ctx.events.Emit(editor::event::GraphDocumentChanged{});
	});

	SubscribeGraphEdit<editor::intent::AddRenderGraphNode>(ctx, [&ctx](const auto& e) {
		auto& graph = Document(ctx);
		if (e.position)
			CheckPosition(e.position->first, e.position->second);
		project::RenderGraphNodeRecord node;
		std::vector<CPUPort> definitionInputs, definitionOutputs;
		if (e.kind == "CustomComputePass" || e.kind == "NeuralPass")
		{
			CPUPorts ports;
			if (e.kind == "NeuralPass")
			{
				node.name = "neural_pass";
				ports = NeuralPassPorts(IdentityNeuralManifest());
			}
			else
			{
				const auto* templatePorts = ctx.render->Defaults().Ports().FindPassPorts(e.kind);
				if (!templatePorts)
					throw std::invalid_argument("Missing authored pass template");
				node.name = "empty_pass";
				ports = *templatePorts;
			}
			definitionInputs = ports.Inputs();
			definitionOutputs = ports.Outputs();
			for (auto& port : definitionOutputs)
				if (!port.tag)
					port.tag = BuiltInOutputTag(e.kind, port.name);
		}
		else
		{
			const auto& defaults = ctx.render->Defaults().Graph()->nodes;
			const auto found = std::ranges::find_if(defaults, [&](const auto& n) { return n->data.Kind() == e.kind; });
			if (found == defaults.end())
				throw std::invalid_argument("Unknown pass kind '" + e.kind + "'");
			node = project::ToRecord(**found);
		for (const auto& port : (*found)->inputs) definitionInputs.push_back(port->data);
			for (const auto& port : (*found)->outputs) definitionOutputs.push_back(port->data);
		}
		// A graph-local default UID is not an identity in this project's pool.
		node.uid = 0;
		if (e.position)
		{
			node.x = e.position->first;
			node.y = e.position->second;
		}
		std::string id = e.id;
		if (id.empty())
		{
			id = node.name;
			for (int i = 2; graph.FindNode(id); ++i)
				id = node.name + "_" + std::to_string(i);
		}
		node.name = id;
		auto definition = ctx.render->CreateNode(node.name);
		node.uid = definition->GetObjectID();
		definition->payload = CPUNode::ForKind(e.kind).payload;
		definition->inputs = std::move(definitionInputs);
		definition->outputs = std::move(definitionOutputs);
		int shaderUid = 0;
		if (e.kind == "NeuralPass")
		{
			constexpr const char* source =
				"from neurus.render.neural import Pass\n"
				"import torch\n\n"
				"class NeuralPass(Pass):\n"
				"    def __init__(self):\n"
				"        super().__init__()\n"
				"        self.def_input(\"image\", shape=(\"H\", \"W\", 4), dtype=torch.float16)\n"
				"        self.def_output(\"outputImage\", like=\"image\")\n\n"
				"    def forward(self, image):\n"
				"        return image\n";
			auto shader = std::make_shared<NeuralShader>(id + " Shader", source);
			shader->SetCompiledProgram(source, IdentityNeuralManifest());
			ctx.render->RegisterShader(shader);
			shaderUid = shader->GetObjectID();
			definition->Pass()->shader = shader;
		}
		const auto index = graph.nodes.size();
		try
		{
			ctx.events.Emit(editor::event::GraphNodeMembershipSetRequested{graph.GetObjectID(), node, index, true});
		}
		catch (...)
		{
			ctx.render->DiscardCreation(node.uid);
			if (shaderUid) ctx.render->DiscardCreation(shaderUid);
			throw;
		}
		ctx.events.Emit(editor::event::GraphResourceCreated{node.uid});
		if (shaderUid) ctx.events.Emit(editor::event::GraphResourceCreated{shaderUid});
		std::vector<int> createdUids;
		if (shaderUid) createdUids = {node.uid, shaderUid};
		ctx.ops.Submit(std::make_unique<GraphNodeOp>(graph.GetObjectID(), std::move(node), index, true,
		                                                false, false, std::move(createdUids)));
		if (e.createdId)
			*e.createdId = std::move(id);
	});
	SubscribeGraphEdit<editor::intent::AddRenderGraphNodeRecord>(ctx, [&ctx](const auto& e) {
		auto& graph = Document(ctx);
		CheckPosition(e.node.x, e.node.y);
		const auto index = graph.nodes.size();
		if (!ctx.resources.Get<RenderGraphNodeData>(e.node.uid))
			throw std::invalid_argument("Missing pooled graph node UID " + std::to_string(e.node.uid));
		ctx.events.Emit(editor::event::GraphNodeMembershipSetRequested{
			graph.GetObjectID(), e.node, index, true, e.selected, e.active});
		ctx.ops.Submit(std::make_unique<GraphNodeOp>(graph.GetObjectID(), e.node, index, true,
		                                            e.selected, e.active, e.createdUids));
	});
	SubscribeGraphEdit<editor::intent::DuplicateRenderGraphNode>(ctx, [&ctx](const auto& e) {
		auto& graph = Document(ctx);
		const auto& source = FindNode(graph, e.node);
		const auto sourceDefinition = ctx.resources.Get<RenderGraphNodeData>(graph.NodeUid(source));
		if (!sourceDefinition) throw std::invalid_argument("Missing source node definition");
		if (!e.deepCopyShader && sourceDefinition->Pass() && sourceDefinition->Pass()->shader &&
			ctx.isTransientDependency && ctx.isTransientDependency(sourceDefinition->Pass()->shader.id()))
			throw std::invalid_argument("Resolution-only shader cannot be shared with a local node copy");
		std::string name = e.name;
		if (name.empty())
		{
			name = source.name + "_copy";
			for (int n = 2; graph.FindNode(name); ++n)
				name = source.name + "_copy_" + std::to_string(n);
		}
		CheckNewName(graph, name);
		std::shared_ptr<ShaderData> clonedShader;
		int clonedShaderUid = 0;
		// Preserve uncompiled drafts without attempting publication here.
		if (e.deepCopyShader && sourceDefinition->Pass() && sourceDefinition->Pass()->shader)
		{
			const auto original = sourceDefinition->Pass()->shader.get();
			if (const auto* compute = dynamic_cast<const ComputeShader*>(original))
			{
				auto clone = std::make_shared<ComputeShader>(compute->GetName() + " Copy");
				clone->GetStage(ShaderType::COMPUTE) = compute->GetStage(ShaderType::COMPUTE);
				if (const auto graphDraft = compute->GetStage(ShaderType::COMPUTE).graph)
					clone->GetStage(ShaderType::COMPUTE).graph = ShaderGraphData::Deserialize(graphDraft->Serialize());
				for (const auto& setting : compute->GetDefaults())
				{
					if (setting.type == "int") clone->SetDefault(setting.name, std::stoi(setting.value));
					else if (setting.type == "float") clone->SetDefault(setting.name, std::stof(setting.value));
					else if (setting.type == "bool") clone->SetDefault(setting.name, setting.value == "true");
				}
				clonedShader = std::move(clone);
			}
			else if (const auto* render = dynamic_cast<const RenderShader*>(original))
			{
				auto clone = std::make_shared<RenderShader>(render->GetName() + " Copy",
					render->GetStage(ShaderType::VERTEX), render->GetStage(ShaderType::FRAGMENT));
				for (const auto stage : {ShaderType::VERTEX, ShaderType::FRAGMENT})
					if (const auto graphDraft = render->GetStage(stage).graph)
						clone->GetStage(stage).graph = ShaderGraphData::Deserialize(graphDraft->Serialize());
				clonedShader = std::move(clone);
			}
			else throw std::invalid_argument("Unsupported shader type for deep graph node copy");
			ctx.render->RegisterShader(clonedShader);
			clonedShaderUid = clonedShader->GetObjectID();
		}
		int copyUid = 0;
		try
		{
			auto definition = ctx.render->CreateNode(name);
			copyUid = definition->GetObjectID();
			definition->payload = sourceDefinition->payload;
			definition->inputs.clear();
			definition->outputs.clear();
			for (const auto& socket : source.inputs) definition->inputs.push_back(socket->data);
			for (const auto& socket : source.outputs) definition->outputs.push_back(socket->data);
			if (clonedShader) definition->Pass()->shader = clonedShader;
			auto record = project::ToRecord(source);
			record.uid = copyUid;
			record.name = name;
			const auto index = graph.nodes.size();
			ctx.events.Emit(editor::event::GraphNodeMembershipSetRequested{
				graph.GetObjectID(), record, index, true});
			ctx.events.Emit(editor::event::GraphResourceCreated{copyUid});
			if (clonedShaderUid) ctx.events.Emit(editor::event::GraphResourceCreated{clonedShaderUid});
			ctx.ops.Submit(std::make_unique<GraphNodeOp>(graph.GetObjectID(), record, index, true));
			if (e.createdId) *e.createdId = name;
		}
		catch (...)
		{
			// A submitted operation owns rollback of mounted definitions. Before
			// submission only standalone allocations may be discarded here.
			if (!copyUid || !graph.FindNodeUid(copyUid))
			{
				if (copyUid) ctx.render->DiscardCreation(copyUid);
				if (clonedShaderUid) ctx.render->DiscardCreation(clonedShaderUid);
			}
			throw;
		}
	});
	SubscribeGraphEdit<editor::intent::RemoveRenderGraphNode>(ctx, [&ctx](const auto& e) { RemoveNode(ctx, e.node); });
	SubscribeGraphEdit<editor::intent::RenameRenderGraphNode>(ctx, [&ctx](const auto& e) {
		const auto& graph = Document(ctx);
		const auto& node = FindNode(graph, e.node);
		if (e.node == e.name)
			return;
		ctx.events.Emit(editor::event::GraphNodeRenameRequested{graph.GetObjectID(), e.node, e.name});
		ctx.ops.Submit(std::make_unique<RenameGraphNodeOp>(graph.GetObjectID(), e.node, e.name, graph.NodeUid(node)));
	});
	SubscribeGraphEdit<editor::intent::ConnectRenderGraph>(ctx, [&ctx](const auto& e) { SetProducer(ctx, e.destination, e.source); });
	SubscribeGraphEdit<editor::intent::DisconnectRenderGraph>(ctx, [&ctx](const auto& e) { SetProducer(ctx, e.destination, {}); });
	SubscribeGraphEdit<editor::intent::SetRenderGraphTag>(ctx, [&ctx](const auto& e) {
		const auto& graph = Document(ctx);
		const auto previous = Output(graph, e.output).data.tag;
		if (previous == e.tag)
			return;
		ctx.events.Emit(editor::event::GraphOutputTagSetRequested{graph.GetObjectID(), e.output, e.tag});
		ctx.ops.Submit(std::make_unique<SetGraphOutputTagOp>(graph.GetObjectID(), e.output, previous, e.tag,
			graph.NodeUid(FindNode(graph, e.output.node))));
	});
	SubscribeGraphEdit<editor::intent::SetRenderGraphShader>(ctx, [&ctx](const auto& e) {
		const auto& graph = Document(ctx);
		const auto& node = FindNode(graph, e.node);
		if (!node.data.Pass())
			throw std::invalid_argument("Data source nodes do not accept shaders");
		const auto shader = e.uid ? ctx.resources.Get<ShaderData>(*e.uid) : nullptr;
		if (e.uid && !shader)
			throw std::invalid_argument("Unknown pooled shader UID " + std::to_string(*e.uid));
		if (node.data.Pass()->shader.get() == shader.get())
			return;
		if (e.uid && ctx.isTransientDependency && ctx.isTransientDependency(*e.uid) &&
			(!ctx.isReadOnly || !ctx.isReadOnly(graph.NodeUid(node))))
			throw std::invalid_argument("Resolution-only shader cannot be assigned to a local pass");
		const int before = node.data.Pass()->shader.id();
		const int after = e.uid.value_or(0);
		const auto beforeSockets = ShaderSockets(node);
		ctx.events.Emit(editor::event::GraphNodeShaderSetRequested{graph.GetObjectID(), e.node, after});
		ctx.ops.Submit(std::make_unique<SetGraphShaderOp>(graph.GetObjectID(), e.node, before, after,
		                                              beforeSockets, ShaderSockets(node), graph.NodeUid(node)));
	});
	SubscribeGraphEdit<editor::intent::CreateRenderGraph>(ctx, [&ctx](const auto&) {
		if (!ctx.render->GraphData())
		{
			auto graph = ctx.render->CreateGraph(false);
			ctx.events.Emit(editor::event::GraphResourceCreated{graph->GetObjectID()});
			ctx.events.Emit(editor::event::GraphDocumentChanged{});
			ctx.ops.Submit(std::make_unique<CreateRenderGraphOp>(graph->GetObjectID()));
		}
	});
	SubscribeGraphEdit<editor::intent::CreateRenderGraphShader>(ctx, [&ctx](const auto& request) {
		const auto& graph = Document(ctx);
		const auto& node = FindNode(graph, request.node);
		if (!node.data.Pass())
			throw std::invalid_argument("Data source nodes do not have shaders");
		if (!node.data.Pass()->shader)
		{
			if (node.data.Kind() == "NeuralPass")
				throw std::invalid_argument("NeuralPass requires a compiled neural shader before assignment");
			const auto beforeSockets = ShaderSockets(node);
			auto shader = ctx.render->Defaults().CreatePassShader(node.data.Kind(), node.name + " Shader");
			ctx.render->RegisterShader(shader);
			const int uid = shader->GetObjectID();
			try
			{
				ctx.events.Emit(editor::event::GraphNodeShaderSetRequested{graph.GetObjectID(), node.name, uid});
			}
			catch (...)
			{
				ctx.render->DiscardCreation(uid);
				throw;
			}
			ctx.events.Emit(editor::event::GraphResourceCreated{uid});
			ctx.ops.Submit(std::make_unique<SetGraphShaderOp>(graph.GetObjectID(), node.name, 0, uid,
			                                              beforeSockets, ShaderSockets(node), graph.NodeUid(node)));
		}
		if (request.uid)
			*request.uid = node.data.Pass()->shader.id();
	});

	ctx.events.Subscribe<editor::event::GraphCreationDiscardRequested>([&ctx](const auto& e) { ctx.render->DiscardCreation(e.uid); });
	ctx.events.Subscribe<editor::event::GraphMembershipSetRequested>([&ctx](const editor::event::GraphMembershipSetRequested& e) {
		const auto active = ctx.render->GraphData();
		if (active && active->GetObjectID() != e.uid)
			throw std::runtime_error("Graph creation history refers to a different active graph");
		if (e.present)
		{
			if (active)
				return;
			auto graph = ctx.resources.Get<RenderGraphData>(e.uid);
			if (!graph)
				throw std::runtime_error("Graph creation history refers to a missing resource");
			ctx.render->GraphData() = std::move(graph);
		}
		else
		{
			if (!active)
				throw std::runtime_error("Cannot undo graph creation without its active resource");
			ctx.render->ResetGraph(false);
		}
		ctx.events.Emit(editor::event::GraphDocumentChanged{});
	});
}

} // namespace neurus
