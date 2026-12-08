#include "shader/ShaderGraphTranslationInternal.hpp"
#include "core/GraphMorphism.hpp"
#include "core/GraphMultiMorphism.hpp"

#include <algorithm>
#include <stdexcept>
#include <unordered_map>

namespace neurus::shader_graph {
namespace {
using ImportMorphism = GraphMorphism<ShaderFlowGraph, ShaderGraphData>;
using ExpansionMorphism = GraphMultiMorphism<ShaderGraphData, ShaderFlowGraph>;

bool groupedInput(const ShaderComputationNode& node) { return node.kind == ShaderNodeKind::Input; }
bool groupedOutput(const ShaderComputationNode& node)
{
	return node.kind == ShaderNodeKind::Output && node.operation != "imageStore";
}

void normalizeTerminal(Node& node)
{
	if (node.data.kind == ShaderNodeKind::Output && node.data.operation == "imageStore")
	{
		node.data.kind = ShaderNodeKind::Effect;
		return;
	}
	if (node.data.kind == ShaderNodeKind::Input)
	{
		if (const auto symbol = node.data.properties.find("symbol"); symbol != node.data.properties.end())
			for (const auto& output : node.outputs)
			{
				const auto& member = output->data.semantic;
				output->name = output->data.semantic = symbol->second
					+ (member.empty() || member == "value" ? "" : "." + member);
				output->data.id = "source:" + node.data.sourcePath + ":" + output->data.id;
			}
		node.name = node.data.label = node.data.operation = "Input";
	}
	else if (node.data.kind == ShaderNodeKind::Output)
	{
		const auto symbol = node.data.properties.find("symbol");
		const auto destination = node.data.operation == "Return" ? "return"
			: symbol == node.data.properties.end() ? std::string{} : symbol->second;
		if (!destination.empty())
			for (const auto& input : node.inputs)
			{
				input->name = destination == "return" ? "Return" : destination;
				input->data.semantic = destination;
				input->data.id = destination == "return" ? "return" : "target:" + destination;
			}
		node.name = node.data.label = node.data.operation = "Output";
	}
	else return;
	node.data.type = "void";
	node.data.properties.clear();
}

void prepareImport(ShaderFlowGraph& flow)
{
	std::unordered_map<std::string, ShaderNodeKind> nodeKinds;
	std::unordered_map<std::string, std::string> inputTypes, outputTypes;
	for (const auto& entry : flow.nodes)
	{
		auto& node = *entry;
		const bool input = groupedInput(node.data);
		const bool output = groupedOutput(node.data);
		node.id = input ? "input:" + node.data.function
		        : output ? "output:" + node.data.function : node.data.id;
		if (node.id.empty()) throw std::invalid_argument("Shader computation node has no identity");
		normalizeTerminal(node);
		for (const auto& socket : node.inputs) socket->id = socket->data.id;
		for (const auto& socket : node.outputs) socket->id = socket->data.id;
		node.data.id = node.id;
		const auto [found, inserted] = nodeKinds.emplace(node.id, node.data.kind);
		if (!inserted && ((!input && !output) || found->second != node.data.kind))
			throw std::invalid_argument("Incompatible shader terminal fusion");
		for (const auto& socket : node.inputs)
		{
			const auto key = node.id + '\0' + socket->id;
			const auto [existing, fresh] = inputTypes.emplace(key, socket->data.type);
			if (!fresh && existing->second != socket->data.type)
				throw std::invalid_argument("Conflicting shader output types");
		}
		for (const auto& socket : node.outputs)
		{
			const auto key = node.id + '\0' + socket->id;
			const auto [existing, fresh] = outputTypes.emplace(key, socket->data.type);
			if (!fresh && existing->second != socket->data.type)
				throw std::invalid_argument("Conflicting shader input types");
		}
	}
}

ImportMorphism::Policy importPolicy()
{
	ImportMorphism::Policy policy;
	policy.createNode = [](const auto& node) { return std::optional(node.data); };
	policy.createInput = [](const auto& socket) { return std::optional(socket.data); };
	policy.createOutput = [](const auto& socket) { return std::optional(socket.data); };
	return policy;
}

template<class Socket>
std::size_t socketIndex(const std::vector<std::unique_ptr<Socket>>& sockets, const Socket& source)
{
	const auto found = std::ranges::find_if(sockets,
		[&](const auto& socket) { return socket.get() == &source; });
	if (found == sockets.end()) throw std::invalid_argument("Shader graph socket is missing from its node");
	return static_cast<std::size_t>(found - sockets.begin());
}

ExpansionMorphism::Policy expansionPolicy()
{
	ExpansionMorphism::Policy policy;
	policy.expandNode = [](const auto& source, ShaderFlowGraph& target) {
		std::vector<ShaderFlowGraph::NodeType*> images;
		if (source.data.kind == ShaderNodeKind::Input && !source.outputs.empty())
		{
			for (const auto& output : source.outputs)
			{
				auto data = source.data;
				data.id += ":" + output->data.id;
				auto* node = target.AddNode(output->name, std::move(data));
				node->id = node->data.id;
				auto* socket = node->AddOutput(output->name);
				socket->id = output->id;
				socket->data = output->data;
				images.push_back(node);
			}
		}
		else if (source.data.kind == ShaderNodeKind::Output && !source.inputs.empty())
		{
			for (const auto& input : source.inputs)
			{
				auto data = source.data;
				data.id += ":" + input->data.id;
				auto* node = target.AddNode(input->name, std::move(data));
				node->id = node->data.id;
				auto* socket = node->AddInput(input->name);
				socket->id = input->id;
				socket->data = input->data;
				images.push_back(node);
			}
		}
		else images.push_back(target.AddNode(source.Clone()));
		return images;
	};
	policy.mapInput = [](const auto& socket, const auto& images) {
		const auto index = socketIndex(socket.owner->inputs, socket);
		return images[socket.owner->data.kind == ShaderNodeKind::Output ? index : 0]
			->inputs[socket.owner->data.kind == ShaderNodeKind::Output ? 0 : index].get();
	};
	policy.mapOutput = [](const auto& socket, const auto& images) {
		const auto index = socketIndex(socket.owner->outputs, socket);
		return images[socket.owner->data.kind == ShaderNodeKind::Input ? index : 0]
			->outputs[socket.owner->data.kind == ShaderNodeKind::Input ? 0 : index].get();
	};
	return policy;
}

} // namespace

void fuseTerminals(ShaderFlowGraph& flow, ShaderGraphData& graph)
{
	prepareImport(flow);
	const ImportMorphism morphism(importPolicy());
	auto mapped = morphism.Map(flow);
	const auto report = mapped.images.Validate(flow);
	if (!report.Ok()) throw std::invalid_argument(report.problems.front());
	graph.nodes = std::move(mapped.target.nodes);
}

ShaderFlowGraph expandTerminals(const ShaderGraphData& graph)
{
	const ExpansionMorphism morphism(expansionPolicy());
	auto mapped = morphism.Map(graph);
	const auto report = mapped.images.Validate(graph);
	if (!report.Ok()) throw std::invalid_argument(report.problems.front());
	return std::move(mapped.target);
}

} // namespace neurus::shader_graph
