#include "asset/data/render_graph/RenderGraphRecord.hpp"

#include "asset/data/RenderGraphData.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/PassKinds.hpp"
#include "core/Log.hpp"
#include "core/IResourceLookup.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <utility>

namespace neurus::project
{

namespace {

using NodeType  = RenderGraphData::NodeType;
using InSocket  = RenderGraphData::SocketInT;
using OutSocket = RenderGraphData::SocketOutT;

NodeType* FindNode(RenderGraphData& graph, const std::string_view name)
{
	for (const auto& node : graph.nodes)
	{
		if (node->name == name)
			return node.get();
	}
	return nullptr;
}

OutSocket* FindOutput(NodeType& node, const std::string_view name)
{
	for (const auto& output : node.outputs)
	{
		if (output->name == name)
			return output.get();
	}
	return nullptr;
}

InSocket* FindInput(NodeType& node, const std::string_view name)
{
	for (const auto& input : node.inputs)
	{
		if (input->name == name)
			return input.get();
	}
	return nullptr;
}

} // anonymous namespace

RenderGraphNodeRecord ToRecord(const NodeType& node)
{
	RenderGraphNodeRecord saved;
	saved.name      = node.name;
	saved.pass      = node.data.pass;
	saved.shaderUid = node.data.shader.identity();
	saved.x         = node.data.x;
	saved.y         = node.data.y;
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
std::unique_ptr<NodeType> RestoreNode(const RenderGraphNodeRecord& saved, const IResourceLookup* pool)
{
	auto node = std::make_unique<NodeType>();
	node->name = saved.name;
	node->data.pass = saved.pass;
	node->data.x = saved.x;
	node->data.y = saved.y;
	node->data.alias = saved.alias;
	node->data.inputAliases = saved.inputAliases;
	node->data.outputAliases = saved.outputAliases;
	if (pool && saved.shaderUid)
	{
		auto shader = pool->Get<const ShaderData>(*saved.shaderUid);
		if (shader && (shader->IsValid() || saved.pass == "CustomComputePass"))
			node->data.shader = std::move(shader);
	}
	if (saved.pass == "CustomComputePass" && saved.shaderUid && !node->data.shader)
		throw std::invalid_argument("Custom compute node '" + saved.name + "' references missing shader UID "
		                            + std::to_string(*saved.shaderUid));

	for (const auto& port : saved.inputs)
		node->AddInput(port.name)->data = port;
	for (const auto& port : saved.outputs)
		node->AddOutput(port.name)->data = port;
	return node;
}

// Upgrade the unambiguous built-in layout saved before emission existed. A
// custom shader or partially authored interface keeps its explicit diagnostics.
void RestoreLegacyEmission(RenderGraphData& graph, const RenderGraphRecord& record)
{
	// Unresolved shader references have already been cleared by RestoreNode.
	// Their saved sockets still belong to the authored shader, not a built-in.
	std::set<std::string> customNodes;
	for (const auto& saved : record.nodes)
		if (saved.shaderUid) customNodes.insert(saved.name);
	for (const auto& node : graph.nodes)
	{
		if (node->data.pass != "GeometryPass" || customNodes.contains(node->name) || node->outputs.size() != 6
		    || FindOutput(*node, "gEmissionColor") || FindOutput(*node, "gEmissionStrength"))
			continue;
		if (!FindOutput(*node, "gObjectID") || !FindOutput(*node, "depth"))
			continue;
		for (const auto& port : {CPUPort{"gEmissionColor", PortDirection::Output, "vec3", 0, 5},
		                         CPUPort{"gEmissionStrength", PortDirection::Output, "float", 0, 6}})
		{
			auto& data = node->AddOutput(port.name)->data;
			data = port;
			data.tag = BuiltInOutputTag("GeometryPass", port.name);
		}
		node->data.outputAliases["gEmissionColor"] = "Emission Color";
		node->data.outputAliases["gEmissionStrength"] = "Emission Strength";
	}
	for (const auto& node : graph.nodes)
	{
		if (node->data.pass != "ComposePass" || customNodes.contains(node->name) || node->inputs.size() != 1
		    || !FindInput(*node, "gHDRColor"))
			continue;
		std::vector<NodeType*> pending{node.get()};
		std::set<NodeType*> visited;
		std::set<NodeType*> geometry;
		while (!pending.empty())
		{
			auto* current = pending.back();
			pending.pop_back();
			if (!visited.insert(current).second) continue;
			if (current->data.pass == "GeometryPass") geometry.insert(current);
			for (const auto& input : current->inputs)
				if (input->IsConnected()) pending.push_back(input->incoming.from->owner);
		}
		if (geometry.size() != 1) continue;
		auto* source = *geometry.begin();
		if (!FindOutput(*source, "gEmissionColor") || !FindOutput(*source, "gEmissionStrength")) continue;
		for (const auto& port : {CPUPort{"gEmissionColor", PortDirection::Input, "sampler2D", 2, 0},
		                         CPUPort{"gEmissionStrength", PortDirection::Input, "sampler2D", 3, 0}})
		{
			auto* input = node->AddInput(port.name);
			input->data = port;
			if (!graph.Connect(FindOutput(*source, port.name), input))
				throw std::invalid_argument("Cannot restore legacy emission connection");
		}
		node->data.inputAliases["gEmissionColor"] = "Emission Color";
		node->data.inputAliases["gEmissionStrength"] = "Emission Strength";
	}
}

void RestoreTopology(RenderGraphData& graph, const RenderGraphRecord& record,
                     std::vector<std::string>& problems, const IResourceLookup* pool)
{
	graph.nodes.reserve(record.nodes.size());
	for (const auto& saved : record.nodes)
	{
		if (FindNode(graph, saved.name))
			problems.push_back("duplicate node name '" + saved.name + "'");
		graph.AddNode(RestoreNode(saved, pool));
	}

	std::vector<std::string> selected;
	for (const auto& name : record.selectedNodes)
		if (FindNode(graph, name) && std::ranges::find(selected, name) == selected.end())
			selected.push_back(name);
	const auto active = std::ranges::find(selected, record.activeNode) != selected.end() ? record.activeNode
	                    : selected.empty() ? std::string{} : selected.back();
	graph.selections.RestoreState(std::move(selected), active);
	for (const RenderGraphEdgeRecord& edge : record.edges)
	{
		NodeType* from = FindNode(graph, edge.from);
		NodeType* to   = FindNode(graph, edge.to);
		if (!from || !to)
		{
			problems.push_back("edge '" + edge.from + "." + edge.fromPort + " -> "
			                   + edge.to + "." + edge.toPort
			                   + "' names an unknown node");
			continue;
		}

		OutSocket* output = FindOutput(*from, edge.fromPort);
		if (!output)
		{
			problems.push_back("edge names an unknown output '" + edge.from + "."
			                   + edge.fromPort + "'");
			continue;
		}

		InSocket* input = FindInput(*to, edge.toPort);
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

	RestoreLegacyEmission(graph, record);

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
	if (!node.data.shader)
	{
		report("missing or invalid shader");
		return;
	}

	const ShaderData* shaders[] = {node.data.shader.get()};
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

std::unique_ptr<NodeType> FromRecord(const RenderGraphNodeRecord& saved, const IResourceLookup& pool)
{
	return RestoreNode(saved, &pool);
}

std::unique_ptr<RenderGraphData> FromRecord(
	const RenderGraphRecord& record, std::vector<std::string>& problems, const IResourceLookup* pool)
{
	auto graph = std::make_unique<RenderGraphData>();
	RestoreTopology(*graph, record, problems, pool);
	return graph;
}

bool RestoreGraph(RenderGraphData& graph, const RenderGraphRecord& record, const IResourceLookup& pool)
{
	std::vector<std::string> problems;
	RestoreTopology(graph, record, problems, &pool);
	const int graphUid = graph.GetObjectID();
	for (const auto& problem : problems)
		NEURUS_ERR("[RenderGraphData] Graph UID " << graphUid << ": " << problem);
	if (!problems.empty())
		return false;

	for (size_t i = 0; i < graph.nodes.size(); ++i)
		DiagnoseShader(record.nodes[i], *graph.nodes[i], graphUid);
	return true;
}

} // namespace neurus::project
