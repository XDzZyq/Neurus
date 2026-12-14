#include "asset/data/render_graph/RenderGraphRecord.hpp"

#include "asset/data/RenderGraphData.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/PassKinds.hpp"
#include "asset/data/render_graph/DataKinds.hpp"
#include "core/Log.hpp"
#include "core/IResourceLookup.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace neurus::project
{

namespace {

using NodeType  = RenderGraphData::NodeType;
using InSocket  = RenderGraphData::SocketInT;
using OutSocket = RenderGraphData::SocketOutT;

} // anonymous namespace

RenderGraphNodeRecord ToRecord(const NodeType& node)
{
	RenderGraphNodeRecord saved;
	saved.name      = node.name;
	if (const auto* pass = node.data.Pass())
	{
		saved.pass = pass->kind;
		saved.shaderUid = pass->shader.identity();
	}
	else saved.data = node.data.Data()->kind;
	saved.x         = node.data.x;
	saved.y         = node.data.y;
	saved.width     = node.data.width;
	saved.alias = node.data.alias;
	saved.inputAliases = node.data.inputAliases;
	saved.outputAliases = node.data.outputAliases;

	saved.inputs.reserve(node.inputs.size());
	for (const auto& input : node.inputs)
	{
		auto& port = saved.inputs.emplace_back(input->data);
		port.name = input->name;
		port.direction = PortDirection::Input;
	}
	saved.outputs.reserve(node.outputs.size());
	for (const auto& output : node.outputs)
	{
		auto& port = saved.outputs.emplace_back(output->data);
		port.name = output->name;
		port.direction = PortDirection::Output;
	}
	return saved;
}

RenderGraphRecord ToRecord(const RenderGraphData& graph)
{
	RenderGraphRecord record;
	record.selectedNodes = graph.selections.GetSelectedList();
	record.activeNode = graph.selections.GetActiveObject();
	record.nodes.reserve(graph.nodes.size());

	for (const auto& node : graph.nodes)
		record.nodes.push_back(ToRecord(*node));

	for (const auto* connection : graph.Connections())
		record.edges.push_back({connection->from->owner->name, connection->from->name,
		                        connection->to->owner->name, connection->to->name});

	for (const auto& [name, endpoint] : graph.sceneOutputs)
		record.outputs.push_back({name, endpoint.node, endpoint.port});
	return record;
}

namespace
{
std::unique_ptr<NodeType> RestoreNode(const RenderGraphNodeRecord& saved,
	const IResourceResolver* pool, bool metadataOnly = false)
{
	if (saved.pass.empty() == saved.data.empty())
		throw std::invalid_argument("A graph node requires exactly one pass or data payload");
	if (FindDataKind(saved.pass))
		throw std::invalid_argument("Graph data kind '" + saved.pass + "' requires a data payload");
	if (!saved.data.empty() && !FindDataKind(saved.data))
		throw std::invalid_argument("Unknown graph data kind: " + saved.data);
	if (!saved.data.empty() && saved.shaderUid)
		throw std::invalid_argument("Data node '" + saved.name + "' cannot have a shader");
	auto node = std::make_unique<NodeType>();
	node->name = saved.name;
	node->id = saved.name;
	node->data.payload = saved.data.empty() ? std::variant<PassNode, DataNode>{PassNode{saved.pass, {}}}
	                                       : std::variant<PassNode, DataNode>{DataNode{saved.data}};
	node->data.x = saved.x;
	node->data.y = saved.y;
	node->data.width = saved.width;
	node->data.alias = saved.alias;
	node->data.inputAliases = saved.inputAliases;
	node->data.outputAliases = saved.outputAliases;
	if (pool && saved.shaderUid)
	{
		auto shader = pool->Get<const ShaderData>(*saved.shaderUid);
		if (shader && (metadataOnly || shader->IsValid() || saved.pass == "CustomComputePass"))
			node->data.Pass()->shader = std::move(shader);
	}
	if (saved.pass == "CustomComputePass" && saved.shaderUid && !node->data.Pass()->shader)
		throw std::invalid_argument("Custom compute node '" + saved.name + "' references missing shader UID "
		                            + std::to_string(*saved.shaderUid));

	for (const auto& port : saved.inputs)
	{
		auto* socket = node->AddInput(port.name);
		socket->id = port.name;
		socket->data = port;
	}
	for (const auto& port : saved.outputs)
	{
		auto* socket = node->AddOutput(port.name);
		socket->id = port.name;
		socket->data = port;
	}
	return node;
}

void RestoreTopology(RenderGraphData& graph, const RenderGraphRecord& record,
                     std::vector<std::string>& problems, const IResourceResolver* pool,
	                 bool metadataOnly = false)
{
	if (record.version != 3)
		throw std::invalid_argument("Unsupported render graph record version " + std::to_string(record.version));
	graph.nodes.reserve(record.nodes.size());
	for (const auto& saved : record.nodes)
	{
		if (graph.FindNode(saved.name))
			problems.push_back("duplicate node name '" + saved.name + "'");
		graph.AddNode(RestoreNode(saved, pool, metadataOnly));
	}

	std::vector<std::string> selected;
	for (const auto& name : record.selectedNodes)
		if (graph.FindNode(name) && std::ranges::find(selected, name) == selected.end())
			selected.push_back(name);
	const auto active = std::ranges::find(selected, record.activeNode) != selected.end() ? record.activeNode
	                    : selected.empty() ? std::string{} : selected.back();
	graph.selections.RestoreState(std::move(selected), active);
	for (const RenderGraphEdgeRecord& edge : record.edges)
	{
		NodeType* from = graph.FindNode(edge.from);
		NodeType* to   = graph.FindNode(edge.to);
		if (!from || !to)
		{
			problems.push_back("edge '" + edge.from + "." + edge.fromPort + " -> "
			                   + edge.to + "." + edge.toPort
			                   + "' names an unknown node");
			continue;
		}

		OutSocket* output = from->FindOutput(edge.fromPort);
		if (!output)
		{
			problems.push_back("edge names an unknown output '" + edge.from + "."
			                   + edge.fromPort + "'");
			continue;
		}

		InSocket* input = to->FindInput(edge.toPort);
		if (!input)
		{
			problems.push_back("edge names an unknown input '" + edge.to + "."
			                   + edge.toPort + "'");
			continue;
		}

		if (input->IsConnected())
		{
			problems.push_back("input '" + edge.to + "." + edge.toPort
			                   + "' has more than one producer");
			continue;
		}

		if (!graph.Connect(output, input))
		{
			problems.push_back("connection '" + edge.from + "." + edge.fromPort
			                   + " -> " + edge.to + "." + edge.toPort
			                   + "' was refused (duplicate or cycle)");
		}
	}

	for (const auto& output : record.outputs)
		if (!graph.sceneOutputs.emplace(output.name, GraphEndpoint{output.node, output.port}).second)
			problems.push_back("duplicate scene output '" + output.name + "'");
}

void DiagnoseShader(const RenderGraphNodeRecord& saved, const NodeType& node, int graphUid)
{
	if (!saved.shaderUid)
		return;

	const auto report = [&](const std::string& message) {
		NEURUS_ERR("[RenderGraphData] Graph UID " << graphUid << ", node '" << node.name
		           << "', shader UID " << *saved.shaderUid << ": " << message);
	};
	if (!node.data.Pass()->shader)
	{
		report("missing or invalid shader");
		return;
	}

	const ShaderData* shaders[] = {node.data.Pass()->shader.get()};
	auto declared = ExtractPassPorts(saved.pass, shaders);
	if (const auto* kind = FindPassKind(saved.pass))
		AddDeclaredPassPorts(declared, *kind);
	for (const auto& problem : declared.problems)
		report(problem);
	const auto check = [&](const std::vector<CPUPort>& sockets, const std::vector<CPUPort>& shaderPorts) {
		for (const auto& socket : sockets)
		{
			const auto* port = declared.Find(socket.name, socket.direction);
			if (!port || port->type != socket.type || port->binding != socket.binding
				|| port->location != socket.location)
				report("saved socket '" + socket.name + "' differs from the shader declaration");
		}
		for (const auto& port : shaderPorts)
			if (std::ranges::none_of(sockets, [&](const CPUPort& socket) { return socket.name == port.name; }))
				report("shader port '" + port.name + "' has no saved socket");
	};
	check(saved.inputs, declared.Inputs());
	check(saved.outputs, declared.Outputs());
}

} // namespace

std::unique_ptr<NodeType> FromRecord(const RenderGraphNodeRecord& saved, const IResourceResolver& pool)
{
	return RestoreNode(saved, &pool);
}

std::unique_ptr<RenderGraphData> FromRecord(
	const RenderGraphRecord& record, std::vector<std::string>& problems, const IResourceResolver* pool)
{
	auto graph = std::make_unique<RenderGraphData>();
	RestoreTopology(*graph, record, problems, pool);
	return graph;
}

bool RestoreGraph(RenderGraphData& graph, const RenderGraphRecord& record,
	const IResourceResolver& pool, bool metadataOnly)
{
	std::vector<std::string> problems;
	RestoreTopology(graph, record, problems, &pool, metadataOnly);
	const int graphUid = graph.GetObjectID();
	for (const auto& problem : problems)
		NEURUS_ERR("[RenderGraphData] Graph UID " << graphUid << ": " << problem);
	if (!problems.empty())
		return false;

	if (!metadataOnly)
		for (size_t i = 0; i < graph.nodes.size(); ++i)
			DiagnoseShader(record.nodes[i], *graph.nodes[i], graphUid);
	return true;
}

} // namespace neurus::project
