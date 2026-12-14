#include "editor/controllers/RenderGraphController.hpp"

#include "asset/data/ShaderData.hpp"
#include "editor/RenderManager.hpp"
#include "editor/events/EditorEvents.hpp"
#include "editor/events/OperationEvents.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/operations/GraphOperations.hpp"
#include "editor/operations/GraphTopologyOperations.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "asset/data/render_graph/PortSource.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "scene/Scene.hpp"

#include <algorithm>
#include <cmath>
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

NodeType& FindNode(const RenderGraphData& graph, const std::string& name)
{
	const auto* found = graph.FindNode(name);
	if (!found)
		throw std::invalid_argument("Unknown graph node '" + name + "'");
	return *const_cast<NodeType*>(found);
}

void CheckPosition(float x, float y)
{
	if (!std::isfinite(x) || !std::isfinite(y))
		throw std::invalid_argument("Graph layout coordinates must be finite");
}

void MoveNode(const ControllerContext& ctx, const editor::event::GraphNodePositionSetRequested& change)
{
	auto& node = FindNode(Document(ctx, change.graphUid), change.node);
	CheckPosition(change.x, change.y);
	if (node.data.x == change.x && node.data.y == change.y)
		return;
	auto op = std::make_unique<SetGraphNodePositionOp>(change.graphUid, change.node, node.data.x, node.data.y,
	                                                  change.x, change.y);
	node.data.x = change.x;
	node.data.y = change.y;
	ctx.ops.Submit(std::move(op));
	ctx.render->InvalidateGraphLayout();
	ctx.events.Emit(editor::event::SceneModified{});
}

void ResizeNode(const ControllerContext& ctx, const editor::event::GraphNodeWidthSetRequested& change)
{
	auto& node = FindNode(Document(ctx, change.graphUid), change.node);
	CheckPosition(change.x, node.data.y);
	if (!std::isfinite(change.width) || change.width < 80.0f || change.width > 1200.0f)
		throw std::invalid_argument("Graph node width is outside the editable range");
	if (node.data.width == change.width && node.data.x == change.x) return;
	auto op = std::make_unique<SetGraphNodeWidthOp>(change.graphUid, change.node,
		node.data.width, node.data.x, change.width, change.x);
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
	auto& node = FindNode(Document(ctx, change.graphUid), change.item.node);
	std::string before = node.data.alias;
	std::map<std::string, std::string>* aliases = nullptr;
	if (change.item.direction)
	{
		const GraphEndpoint endpoint{change.item.node, change.item.port};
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
	auto op = std::make_unique<SetGraphAliasOp>(change.graphUid, change.item, before, change.alias);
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
	if (Producer(graph, e.destination) != e.before)
		throw std::invalid_argument("Unexpected producer for graph socket '" + e.destination.port + "'");
	auto* output = e.after ? &Output(graph, *e.after) : nullptr;
	if (e.destination.node.empty())
	{
		if (e.after)
			graph.sceneOutputs.insert_or_assign(e.destination.port, *e.after);
		else
			graph.sceneOutputs.erase(e.destination.port);
		return;
	}

	auto& input = Input(graph, e.destination);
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
	auto& node = FindNode(graph, e.node);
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
		else if (!(*found)->targets.empty() || IsSceneOutput(graph, {e.node, e.port.name}))
			throw std::invalid_argument("Cannot remove a connected graph output");
		sockets.erase(found);
	};
	if (e.port.direction == PortDirection::Input) change(node.inputs);
	else change(node.outputs);
}

void PruneObsoleteSocket(const ControllerContext& ctx, const GraphEndpoint& endpoint, PortDirection direction,
                         std::vector<std::unique_ptr<Operation>>& edits)
{
	if (endpoint.node.empty()) return;
	const auto& graph = Document(ctx);
	const auto& node = FindNode(graph, endpoint.node);
	if (node.data.Kind() != "CustomComputePass") return;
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
			auto op = std::make_unique<GraphSocketOp>(graph.GetObjectID(), node.name, socket.data, index, false);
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
	if (old)
		edits.push_back(std::make_unique<GraphConnectionOp>(uid, *old, destination, false));
	if (source)
		edits.push_back(std::make_unique<GraphConnectionOp>(uid, *source, destination, true));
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
		graph.selections.Deselect(e.node.name, false);
		graph.RemoveNode(&FindNode(graph, e.node.name));
		std::erase_if(graph.sceneOutputs, [&](const auto& item) { return item.second.node == e.node.name; });
		return;
	}
	CheckNewName(graph, e.node.name);
	if (e.index > graph.nodes.size())
		throw std::invalid_argument("Invalid graph node position in history");
	auto node = project::FromRecord(e.node, ctx.resources);
	if (e.node.shaderUid && (!node->data.Pass() || !node->data.Pass()->shader))
		throw std::invalid_argument("Missing or invalid pooled shader UID " + std::to_string(*e.node.shaderUid));
	// The saved custom node is an authored draft; publication validates its shader.
	if (node->data.Pass() && node->data.Pass()->shader && node->data.Kind() != "CustomComputePass")
		ValidatePassShader(node->data.Kind(), *node->data.Pass()->shader, ctx.render->Defaults());
	graph.nodes.insert(graph.nodes.begin() + e.index, std::move(node));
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
			ops.push_back(std::make_unique<GraphConnectionOp>(uid, Endpoint(*input->incoming.from), Endpoint(*input), false));
	for (const auto& output : node.outputs)
		for (const auto* target : output->targets)
			ops.push_back(std::make_unique<GraphConnectionOp>(uid, Endpoint(*output), Endpoint(*target), false));
	for (const auto& [output, source] : graph.sceneOutputs)
		if (source.node == name)
			ops.push_back(std::make_unique<GraphConnectionOp>(uid, source, GraphEndpoint{{}, output}, false));

	const auto index = graph.NodeIndex(&node);
	const auto record = project::ToRecord(node);
	ops.push_back(std::make_unique<GraphNodeOp>(uid, record, index, false,
	                                            graph.selections.IsSelected(name), graph.selections.IsActive(name)));
	auto history = ComposeEdits(std::move(ops), "Remove Graph Node");
	ctx.events.Emit(editor::event::GraphNodeMembershipSetRequested{uid, record, index, false});
	ctx.ops.Submit(std::move(history));
}

std::optional<editor::event::GraphShaderSockets> ShaderSockets(const NodeType& node)
{
	if (node.data.Kind() != "CustomComputePass") return {};
	editor::event::GraphShaderSockets sockets;
	for (const auto& input : node.inputs) sockets.inputs.push_back(input->data);
	for (const auto& output : node.outputs) sockets.outputs.push_back(output->data);
	return sockets;
}

void ChangeNodeShader(const ControllerContext& ctx, const editor::event::GraphNodeShaderSetRequested& e)
{
	auto& graph = Document(ctx, e.graphUid);
	auto& node = FindNode(graph, e.node);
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
	if (e.sockets && data.Kind() == "CustomComputePass")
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
					throw std::invalid_argument("Missing saved custom shader socket");
				std::iter_swap(sockets.begin() + i, found);
				sockets[i]->data = declarations[i];
			}
		};
		restoreOrder(node.inputs, e.sockets->inputs);
		restoreOrder(node.outputs, e.sockets->outputs);
	}
	else
	{
		if (data.Pass()->shader)
			ValidatePassShader(data.Kind(), *data.Pass()->shader, ctx.render->Defaults());
		ReconcilePassPorts(graph, node, EffectivePassPorts(data, ctx.render->Defaults().Ports()));
	}
	node.data.Pass()->shader = std::move(data.Pass()->shader);
}

} // namespace

void RenderGraphController::Init(ControllerContext& ctx)
{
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
	});
	ctx.events.Subscribe<editor::event::GraphNodeRenameRequested>([&ctx](const auto& e) {
		auto& graph = Document(ctx, e.graphUid);
		auto& node = FindNode(graph, e.from);
		CheckNewName(graph, e.to);
		node.name = e.to;
		auto selected = graph.selections.GetSelectedList();
		for (auto& name : selected) if (name == e.from) name = e.to;
		const auto active = graph.selections.GetActiveObject();
		graph.selections.RestoreState(std::move(selected), active == e.from ? e.to : active);
		for (auto& [name, source] : graph.sceneOutputs)
			if (source.node == e.from)
				source.node = e.to;
		ctx.events.Emit(editor::event::GraphDocumentChanged{});
	});
	ctx.events.Subscribe<editor::event::GraphOutputTagSetRequested>([&ctx](const auto& e) {
		Output(Document(ctx, e.graphUid), e.output).data.tag = e.tag;
		ctx.events.Emit(editor::event::GraphDocumentChanged{});
	});

	SubscribeGraphEdit<editor::intent::AddRenderGraphNode>(ctx, [&ctx](const auto& e) {
		auto& graph = Document(ctx);
		if (e.position)
			CheckPosition(e.position->first, e.position->second);
		project::RenderGraphNodeRecord node;
		if (e.kind == "CustomComputePass")
		{
			const auto* ports = ctx.render->Defaults().Ports().FindPassPorts(e.kind);
			if (!ports)
				throw std::invalid_argument("Missing custom compute pass template");
			node.name = "empty_pass";
			node.pass = e.kind;
			node.inputs = ports->Inputs();
			node.outputs = ports->Outputs();
			for (auto& port : node.outputs)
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
		}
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
		const auto index = graph.nodes.size();
		ctx.events.Emit(editor::event::GraphNodeMembershipSetRequested{graph.GetObjectID(), node, index, true});
		ctx.ops.Submit(std::make_unique<GraphNodeOp>(graph.GetObjectID(), std::move(node), index, true));
		if (e.createdId)
			*e.createdId = std::move(id);
	});
	SubscribeGraphEdit<editor::intent::AddRenderGraphNodeRecord>(ctx, [&ctx](const auto& e) {
		auto& graph = Document(ctx);
		CheckPosition(e.node.x, e.node.y);
		const auto index = graph.nodes.size();
		ctx.events.Emit(editor::event::GraphNodeMembershipSetRequested{
			graph.GetObjectID(), e.node, index, true, e.selected, e.active});
		ctx.ops.Submit(std::make_unique<GraphNodeOp>(graph.GetObjectID(), e.node, index, true,
		                                            e.selected, e.active));
	});
	SubscribeGraphEdit<editor::intent::RemoveRenderGraphNode>(ctx, [&ctx](const auto& e) { RemoveNode(ctx, e.node); });
	SubscribeGraphEdit<editor::intent::RenameRenderGraphNode>(ctx, [&ctx](const auto& e) {
		const auto& graph = Document(ctx);
		FindNode(graph, e.node);
		if (e.node == e.name)
			return;
		ctx.events.Emit(editor::event::GraphNodeRenameRequested{graph.GetObjectID(), e.node, e.name});
		ctx.ops.Submit(std::make_unique<RenameGraphNodeOp>(graph.GetObjectID(), e.node, e.name));
	});
	SubscribeGraphEdit<editor::intent::ConnectRenderGraph>(ctx, [&ctx](const auto& e) { SetProducer(ctx, e.destination, e.source); });
	SubscribeGraphEdit<editor::intent::DisconnectRenderGraph>(ctx, [&ctx](const auto& e) { SetProducer(ctx, e.destination, {}); });
	SubscribeGraphEdit<editor::intent::SetRenderGraphTag>(ctx, [&ctx](const auto& e) {
		const auto& graph = Document(ctx);
		const auto previous = Output(graph, e.output).data.tag;
		if (previous == e.tag)
			return;
		ctx.events.Emit(editor::event::GraphOutputTagSetRequested{graph.GetObjectID(), e.output, e.tag});
		ctx.ops.Submit(std::make_unique<SetGraphOutputTagOp>(graph.GetObjectID(), e.output, previous, e.tag));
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
		const int before = node.data.Pass()->shader.id();
		const int after = e.uid.value_or(0);
		const auto beforeSockets = ShaderSockets(node);
		ctx.events.Emit(editor::event::GraphNodeShaderSetRequested{graph.GetObjectID(), e.node, after});
		ctx.ops.Submit(std::make_unique<SetGraphShaderOp>(graph.GetObjectID(), e.node, before, after,
		                                              beforeSockets, ShaderSockets(node)));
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
			                                              beforeSockets, ShaderSockets(node)));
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
