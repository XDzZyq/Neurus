#include "asset/data/render_graph/RenderGraphRecord.hpp"

#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/PassKinds.hpp"
#include "core/IResourceLookup.hpp"
#include "core/Log.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>

namespace neurus::project {
namespace {

using NodeType = RenderGraphData::NodeType;

std::unique_ptr<NodeType> MakeNode(const RenderGraphNodeRecord& saved,
                                   const RenderGraphNodeData& definition)
{
	auto node = std::make_unique<NodeType>();
	node->name = node->id = saved.name;
	node->data.payload = definition.payload;
	node->data.x = saved.x;
	node->data.y = saved.y;
	node->data.width = saved.width;
	node->data.alias = saved.alias;
	node->data.inputAliases = saved.inputAliases;
	node->data.outputAliases = saved.outputAliases;
	for (auto port : definition.inputs)
	{
		auto* socket = node->AddInput(port.name);
		socket->id = port.name;
		socket->data = std::move(port);
	}
	for (auto port : definition.outputs)
	{
		auto* socket = node->AddOutput(port.name);
		socket->id = port.name;
		socket->data = std::move(port);
	}
	return node;
}

void DiagnoseShader(const RenderGraphNodeData& definition, const NodeType& node, int graphUid)
{
	const auto* pass = node.data.Pass();
	if (!pass || !pass->shader) return;
	const bool neural = pass->kind == "NeuralPass";
	CPUPorts declared;
	if (neural)
	{
		const auto* manifest = CompiledNeuralManifest(pass->shader.get());
		if (!manifest || manifest->outputs.empty())
		{
			NEURUS_ERR("[RenderGraphData] Graph UID " << graphUid << ", node '" << node.name
			           << "': NeuralPass requires a compiled neural shader manifest");
			return;
		}
		declared = NeuralPassPorts(*manifest);
	}
	else
	{
		const ShaderData* shaders[] = {pass->shader.get()};
		declared = ExtractPassPorts(pass->kind, shaders);
		if (const auto* kind = FindPassKind(pass->kind)) AddDeclaredPassPorts(declared, *kind);
	}
	const auto report = [&](const std::string& message) {
		NEURUS_ERR("[RenderGraphData] Graph UID " << graphUid << ", node '" << node.name
		           << "': " << message);
	};
	for (const auto& problem : declared.problems) report(problem);
	const auto compare = [&](const auto& sockets) {
		for (const auto& socket : sockets)
		{
			const auto* declaredPort = declared.Find(socket.name, socket.direction);
			const bool differs = !declaredPort || declaredPort->type != socket.type
			    || declaredPort->binding != socket.binding || declaredPort->location != socket.location
			    || (neural && (declaredPort->tag != socket.tag
			                   || declaredPort->optional != socket.optional));
			if (differs)
				report("saved socket '" + socket.name + "' differs from the shader declaration");
		}
	};
	compare(definition.inputs);
	compare(definition.outputs);
}

void Rebuild(RenderGraphData& graph, const RenderGraphRecord& record,
             const std::vector<std::shared_ptr<RenderGraphNodeData>>& definitions,
             std::vector<std::string>& problems,
             bool claim)
{
	if (record.version != 4)
		throw std::invalid_argument("Unsupported render graph record version " + std::to_string(record.version));
	if (definitions.size() != record.nodes.size())
		throw std::invalid_argument("Graph node definitions do not match membership");
	std::set<int> seen;
	std::set<std::string> names;
	for (size_t i = 0; i < record.nodes.size(); ++i)
	{
		const auto& saved = record.nodes[i];
		if (saved.uid <= 0 || !seen.insert(saved.uid).second || saved.name.empty()
		    || !names.insert(saved.name).second)
			throw std::invalid_argument("Duplicate or invalid graph node UID/name");
		const auto& definition = definitions[i];
		if (!definition || definition->GetObjectID() != saved.uid)
			throw std::invalid_argument("Graph node UID differs from resolved definition");
		if (claim && RenderGraphData::IsMounted(*definition) && !graph.OwnsMember(*definition))
			throw std::invalid_argument("Node UID already belongs to a graph: " + std::to_string(saved.uid));
		ValidateNodeInterface(*definition);
	}
	RenderGraphData prepared;
	for (size_t i = 0; i < record.nodes.size(); ++i)
	{
		prepared.AddNode(MakeNode(record.nodes[i], *definitions[i]));
		prepared.AddSnapshotMember(record.nodes[i].uid, *definitions[i]);
	}
	for (const auto& edge : record.edges)
	{
		auto* from = prepared.FindNodeUid(edge.from);
		auto* to = prepared.FindNodeUid(edge.to);
		if (!from || !to || !from->FindOutput(edge.fromPort) || !to->FindInput(edge.toPort))
		{
			problems.push_back("Unknown graph edge UID/port " + std::to_string(edge.from)
			                   + "." + edge.fromPort + " -> " + std::to_string(edge.to) + "." + edge.toPort);
			continue;
		}
		if (to->FindInput(edge.toPort)->IsConnected())
			problems.push_back("Input has more than one producer");
		else if (!prepared.Connect(from->FindOutput(edge.fromPort), to->FindInput(edge.toPort)))
			problems.push_back("Duplicate or cyclic graph edge");
	}
	for (const auto& output : record.outputs)
	{
		const auto* node = prepared.FindNodeUid(output.node);
		if (!node || !node->FindOutput(output.port))
		{
			problems.push_back("Unknown scene output node UID/port " + std::to_string(output.node));
			continue;
		}
		if (!prepared.sceneOutputs.emplace(output.name,
		                                  GraphEndpoint{node->name, output.port}).second)
			problems.push_back("Duplicate scene output " + output.name);
	}
	std::vector<std::string> selected;
	for (int uid : record.selectedNodes)
	{
		auto* node = prepared.FindNodeUid(uid);
		if (node && std::ranges::find(selected, node->name) == selected.end()) selected.push_back(node->name);
	}
	const auto* active = prepared.FindNodeUid(record.activeNode);
	prepared.selections.RestoreState(selected,
		record.activeNode == 0 ? std::string{}
		: active && std::ranges::find(selected, active->name) != selected.end() ? active->name
		: selected.empty() ? std::string{} : selected.back());
	if (!problems.empty()) return;
	if (claim)
	{
		for (const auto& definition : definitions)
			if (RenderGraphData::IsMounted(*definition) && !graph.OwnsMember(*definition))
				throw std::invalid_argument("Node UID already belongs to a graph");
	}
	if (claim) graph.ReplaceContents(prepared);
	else graph.SwapContents(prepared);
	if (claim)
	{
		// The entire record has been validated before any ownership is claimed.
		for (const auto& definition : definitions) graph.BindMember(definition);
	}
}

} // namespace

RenderGraphNodeRecord ToRecord(const NodeType& node)
{
	RenderGraphNodeRecord saved;
	saved.name = node.name;
	saved.x = node.data.x;
	saved.y = node.data.y;
	saved.width = node.data.width;
	saved.alias = node.data.alias;
	saved.inputAliases = node.data.inputAliases;
	saved.outputAliases = node.data.outputAliases;
	return saved;
}

RenderGraphNodeRecord ToRecord(const NodeType& node, int uid)
{
	if (uid <= 0) throw std::invalid_argument("Standalone graph node requires a positive UID");
	auto saved = ToRecord(node);
	saved.uid = uid;
	return saved;
}

RenderGraphRecord ToRecord(const RenderGraphData& graph)
{
	RenderGraphRecord record;
	for (const auto& node : graph.nodes)
	{
		auto saved = ToRecord(*node);
		saved.uid = graph.NodeUid(*node);
		if (saved.uid <= 0) throw std::logic_error("Graph node has no UID; register it first");
		record.nodes.push_back(std::move(saved));
	}
	for (const auto& name : graph.selections.GetSelectedList())
	{
		const auto* node = graph.FindNode(name);
		if (node) record.selectedNodes.push_back(graph.NodeUid(*node));
	}
	if (const auto* active = graph.FindNode(graph.selections.GetActiveObject()))
		record.activeNode = graph.NodeUid(*active);
	for (const auto* connection : graph.Connections())
		record.edges.push_back({graph.NodeUid(*connection->from->owner), connection->from->name,
		                        graph.NodeUid(*connection->to->owner), connection->to->name});
	for (const auto& [name, endpoint] : graph.sceneOutputs)
	{
		const auto* node = graph.FindNode(endpoint.node);
		if (!node) throw std::logic_error("Scene output refers to a missing graph node");
		record.outputs.push_back({name, graph.NodeUid(*node), endpoint.port});
	}
	return record;
}

std::unique_ptr<NodeType> FromRecord(const RenderGraphNodeRecord& saved, const IResourceResolver& pool)
{
	auto definition = pool.Get<RenderGraphNodeData>(saved.uid);
	if (!definition) throw std::invalid_argument("Missing graph node UID " + std::to_string(saved.uid));
	ValidateNodeInterface(*definition);
	return MakeNode(saved, *definition);
}

std::unique_ptr<RenderGraphData> FromRecord(const RenderGraphRecord& record,
	std::vector<std::string>& problems, const IResourceResolver* pool)
{
	if (!pool && !record.nodes.empty())
		throw std::invalid_argument("A graph record requires its node resource pool");
	if (record.version != 4) throw std::invalid_argument("Unsupported graph record version");
	auto graph = std::make_unique<RenderGraphData>();
	if (pool)
	{
		std::vector<std::shared_ptr<RenderGraphNodeData>> definitions;
		definitions.reserve(record.nodes.size());
		for (const auto& saved : record.nodes)
		{
			auto definition = pool->Get<RenderGraphNodeData>(saved.uid);
			if (!definition) throw std::invalid_argument("Missing graph node UID " + std::to_string(saved.uid));
			definitions.push_back(std::move(definition));
		}
		Rebuild(*graph, record, definitions, problems, false);
	}
	return graph;
}

std::unique_ptr<RenderGraphData> FromRecord(const RenderGraphRecord& record,
	std::vector<std::string>& problems, const RenderGraphData& source)
{
	// In-memory snapshots retain definitions directly. Build through the same
	// validated graph topology without registering resources in a second pool.
	auto graph = std::make_unique<RenderGraphData>();
	if (record.version != 4) throw std::invalid_argument("Unsupported graph record version");
	for (const auto& saved : record.nodes)
	{
		const auto* definition = source.Definition(saved.uid);
		if (!definition) throw std::invalid_argument("Missing snapshot node UID");
		if (graph->FindNodeUid(saved.uid) || graph->FindNode(saved.name))
			throw std::invalid_argument("Duplicate snapshot node UID/name");
		graph->AddNode(MakeNode(saved, *definition));
		graph->AddSnapshotMember(saved.uid, *definition);
	}
	for (const auto& edge : record.edges)
	{
		auto* from = graph->FindNodeUid(edge.from);
		auto* to = graph->FindNodeUid(edge.to);
		if (!from || !to || !from->FindOutput(edge.fromPort) || !to->FindInput(edge.toPort)
		    || to->FindInput(edge.toPort)->IsConnected()
		    || !graph->Connect(from->FindOutput(edge.fromPort), to->FindInput(edge.toPort)))
			problems.push_back("Invalid snapshot edge");
	}
	for (const auto& output : record.outputs)
	{
		const auto* node = graph->FindNodeUid(output.node);
		if (!node || !node->FindOutput(output.port)) problems.push_back("Invalid snapshot scene output");
		else if (!graph->sceneOutputs.emplace(output.name, GraphEndpoint{node->name, output.port}).second)
			problems.push_back("Duplicate snapshot scene output");
	}
	std::vector<std::string> selected;
	for (int uid : record.selectedNodes)
		if (const auto* node = graph->FindNodeUid(uid);
		    node && std::ranges::find(selected, node->name) == selected.end()) selected.push_back(node->name);
	const auto* active = graph->FindNodeUid(record.activeNode);
	graph->selections.RestoreState(selected,
		record.activeNode == 0 ? std::string{}
		: active && std::ranges::find(selected, active->name) != selected.end() ? active->name
		: selected.empty() ? std::string{} : selected.back());
	return graph;
}

bool RestoreGraph(RenderGraphData& graph, const RenderGraphRecord& record,
	const IResourceResolver& pool, bool metadataOnly)
{
	RenderGraphRecord mapped = record;
	std::map<int, int> remap;
	std::vector<std::shared_ptr<RenderGraphNodeData>> definitions;
	definitions.reserve(record.nodes.size());
	for (size_t i = 0; i < record.nodes.size(); ++i)
	{
		const auto& source = record.nodes[i];
		auto& saved = mapped.nodes[i];
		if (saved.uid <= 0) throw std::invalid_argument("Invalid graph node UID");
		if (remap.contains(saved.uid)) throw std::invalid_argument("Duplicate graph node UID");
		auto definition = pool.Get<RenderGraphNodeData>(source.uid);
		if (!definition) throw std::invalid_argument("Missing graph node UID " + std::to_string(saved.uid));
		remap.emplace(source.uid, definition->GetObjectID());
		saved.uid = definition->GetObjectID();
		definitions.push_back(std::move(definition));
	}
	std::vector<std::string> problems;
	const auto translate = [&remap, &problems](int uid, const char* field) {
		const auto found = remap.find(uid);
		if (found != remap.end()) return found->second;
		problems.push_back(std::string("Unknown graph ") + field + " node UID " + std::to_string(uid));
		return 0;
	};
	for (auto& edge : mapped.edges)
	{
		edge.from = translate(edge.from, "edge producer");
		edge.to = translate(edge.to, "edge consumer");
	}
	for (auto& output : mapped.outputs) output.node = translate(output.node, "scene output");
	for (auto& selected : mapped.selectedNodes) selected = translate(selected, "selection");
	if (mapped.activeNode != 0) mapped.activeNode = translate(mapped.activeNode, "active");
	if (!problems.empty()) return false;
	Rebuild(graph, mapped, definitions, problems, !metadataOnly);
	if (problems.empty() && !metadataOnly)
		for (size_t i = 0; i < mapped.nodes.size(); ++i)
			DiagnoseShader(*definitions[i], *graph.FindNodeUid(mapped.nodes[i].uid), graph.GetObjectID());
	return problems.empty();
}

} // namespace neurus::project
