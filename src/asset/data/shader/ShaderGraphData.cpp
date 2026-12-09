#include "asset/data/shader/ShaderGraphData.hpp"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <set>
#include <stdexcept>

namespace neurus {
using Json = nlohmann::json;

void to_json(Json& json, const ShaderValueSocket& socket)
{
	json = {{"id", socket.id}, {"type", socket.type}, {"semantic", socket.semantic},
		{"defaultValue", socket.defaultValue}, {"effect", socket.effect},
		{"sourceStorage", socket.sourceStorage}, {"sourceDeclaration", socket.sourceDeclaration}};
}

void from_json(const Json& json, ShaderValueSocket& socket)
{
	json.at("id").get_to(socket.id);
	json.at("type").get_to(socket.type);
	json.at("semantic").get_to(socket.semantic);
	json.at("defaultValue").get_to(socket.defaultValue);
	json.at("effect").get_to(socket.effect);
	json.at("sourceStorage").get_to(socket.sourceStorage);
	json.at("sourceDeclaration").get_to(socket.sourceDeclaration);
}
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderComputationNode, id, function, region, label, kind,
	operation, type, value, member, variableTag, sourcePath, syntax, properties, x, y, width, positioned, editable)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderGraphFunction, id, name, returnType, sourcePath, editable, diagnostic)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderGraphRegion, id, parent, function, conditionNode, whenTrue,
	kind, statements)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderGraphLoopSlot, id, name, type, beginInput, beginOutput,
	endInput, endOutput)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderGraphLoop, id, function, parent, beginNode, endNode,
	headerRegion, bodyRegion, stepRegion, carried)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderGraphDeclaration, id, name, type, storage, instance,
	set, binding, location, fields)

std::string ShaderGraphData::Serialize() const
{
	Json result{{"schema", 6}, {"stage", stage}, {"nextId", nextId}, {"sourceTree", sourceTree},
		{"functions", functions}, {"regions", regions}, {"loops", loops}, {"declarations", declarations},
		{"diagnostics", diagnostics}, {"nodes", Json::array()}};
	for (const auto& node : nodes)
	{
		Json item{{"name", node->name}, {"data", node->data},
			{"inputs", Json::array()}, {"outputs", Json::array()}};
		for (const auto& input : node->inputs)
		{
			Json socket{{"name", input->name}, {"data", input->data}};
			if (const auto* source = input->incoming.from)
				socket["source"] = {source->owner->data.id, source->data.id};
			item["inputs"].push_back(std::move(socket));
		}
		for (const auto& output : node->outputs)
			item["outputs"].push_back({{"name", output->name}, {"data", output->data}});
		result["nodes"].push_back(std::move(item));
	}
	return result.dump();
}

std::shared_ptr<ShaderGraphData> ShaderGraphData::Deserialize(const std::string& data)
{
	auto graph = std::make_shared<ShaderGraphData>();
	const auto document = Json::parse(data);
	const int schema = document.at("schema").get<int>();
	if (schema != 6) throw std::invalid_argument("Unsupported shader graph schema");
	document.at("stage").get_to(graph->stage);
	if (graph->stage < ShaderType::VERTEX || graph->stage > ShaderType::GEOMETRY)
		throw std::invalid_argument("Invalid shader graph stage");
	document.at("nextId").get_to(graph->nextId);
	document.at("sourceTree").get_to(graph->sourceTree);
	document.at("functions").get_to(graph->functions);
	document.at("regions").get_to(graph->regions);
	document.at("loops").get_to(graph->loops);
	document.at("declarations").get_to(graph->declarations);
	document.at("diagnostics").get_to(graph->diagnostics);
	for (const auto& item : document.at("nodes"))
	{
		auto payload = item.at("data").get<ShaderComputationNode>();
		if (payload.id.empty() || graph->Find(payload.id))
			throw std::invalid_argument("Duplicate shader graph node identity");
		if (payload.kind < ShaderNodeKind::Input || payload.kind > ShaderNodeKind::BufferRead)
			throw std::invalid_argument("Invalid shader graph node kind");
		auto* node = graph->AddNode(item.at("name"), std::move(payload));
		std::set<std::string> inputs, outputs;
		for (const auto& input : item.at("inputs"))
		{
			auto socket = input.at("data").get<ShaderValueSocket>();
			if (socket.id.empty() || !inputs.insert(socket.id).second)
				throw std::invalid_argument("Duplicate shader graph input identity");
			node->AddInput(input.at("name"))->data = std::move(socket);
		}
		for (const auto& output : item.at("outputs"))
		{
			auto socket = output.at("data").get<ShaderValueSocket>();
			if (socket.id.empty() || !outputs.insert(socket.id).second)
				throw std::invalid_argument("Duplicate shader graph output identity");
			node->AddOutput(output.at("name"))->data = std::move(socket);
		}
	}
	for (const auto& item : document.at("nodes"))
	{
		auto* target = graph->Find(item.at("data").at("id"));
		for (std::size_t i = 0; i < item.at("inputs").size(); ++i)
		{
			const auto& input = item.at("inputs")[i];
			if (!input.contains("source")) continue;
			const auto& endpoint = input.at("source");
			auto* source = graph->Find(endpoint.at(0));
			SocketOutT* output = source ? source->FindOutputIf([&](const auto& candidate) {
				return candidate.data.id == endpoint.at(1).get<std::string>();
			}) : nullptr;
			if (!output || !graph->Connect(output, target->inputs[i].get()))
				throw std::invalid_argument("Invalid shader graph connection");
		}
	}
	graph->SyncGraphIds();
	return graph;
}

void ShaderGraphData::SyncGraphIds()
{
	for (const auto& node : nodes)
	{
		node->id = node->data.id;
		for (const auto& input : node->inputs) input->id = input->data.id;
		for (const auto& output : node->outputs) output->id = output->data.id;
	}
}

void ShaderGraphData::CompleteTerminals()
{
	for (const auto& function : functions)
	{
		if (!function.editable) continue;
		NodeType *source = nullptr, *sink = nullptr;
		for (const auto& entry : nodes)
		{
			auto* current = entry.get();
			if (current->data.function != function.id) continue;
			if (current->data.kind == ShaderNodeKind::Input && !source) source = current;
			else if (current->data.kind == ShaderNodeKind::Output
				&& current->data.operation != "imageStore" && !sink) sink = current;
		}
		if (!source)
		{
			ShaderComputationNode data;
			do { data.id = "n" + std::to_string(nextId++); } while (Find(data.id));
			data.function = function.id;
			data.region = "root"; data.kind = ShaderNodeKind::Input;
			data.label = data.operation = "Input"; data.type = "void";
			const auto id = data.id;
			source = AddNode(id, std::move(data));
		}
		if (!sink)
		{
			ShaderComputationNode data;
			do { data.id = "n" + std::to_string(nextId++); } while (Find(data.id));
			data.function = function.id;
			data.region = "root"; data.kind = ShaderNodeKind::Output;
			data.label = data.operation = "Output"; data.type = "void";
			const auto id = data.id;
			AddNode(id, std::move(data));
		}
		if (source)
			std::stable_sort(source->outputs.begin(), source->outputs.end(), [](const auto& a, const auto& b) {
				const auto group = [](const auto& socket) {
					const auto& storage = socket->data.sourceStorage;
					const int order = storage == "Input" || storage == "Function Input" ? 0
						: storage == "Built-in" ? 2 : storage == "Push Constants" ? 3
						: storage == "Uniform Buffer" ? 4 : storage == "Uniform" ? 5
						: storage == "Storage Buffer" ? 6 : 7;
					return std::pair{order, socket->data.sourceDeclaration};
				};
				return group(a) < group(b);
			});
	}
	SyncGraphIds();
}

std::shared_ptr<ShaderGraphData> ShaderGraphData::Clone() const
{
	auto copy = std::make_shared<ShaderGraphData>(CloneGraph(*this));
	copy->stage = stage;
	copy->nextId = nextId;
	copy->sourceTree = sourceTree;
	copy->functions = functions;
	copy->regions = regions;
	copy->loops = loops;
	copy->declarations = declarations;
	copy->diagnostics = diagnostics;
	return copy;
}

ShaderGraphData::NodeType* ShaderGraphData::Find(const std::string& id)
{
	return FindNodeIf([&](const NodeType& node) { return node.data.id == id; });
}

const ShaderGraphData::NodeType* ShaderGraphData::Find(const std::string& id) const
{
	return FindNodeIf([&](const NodeType& node) { return node.data.id == id; });
}

std::optional<ShaderGraphNodeValue> ShaderGraphData::NodeValue(const std::string& id) const
{
	const auto* node = Find(id);
	if (!node) return std::nullopt;
	ShaderGraphNodeValue value;
	value.node = node->Clone();
	value.index = NodeIndex(node);
	for (const auto& input : node->inputs)
	{
		if (const auto* source = input->incoming.from)
			value.links.push_back({source->owner->data.id, source->data.id, id, input->data.id});
	}
	for (const auto& output : node->outputs)
	{
		for (const auto* target : output->targets)
			value.links.push_back({id, output->data.id, target->owner->data.id, target->data.id});
	}
	return value;
}

void ShaderGraphData::SetNodeValue(const std::string& id,
	                              const std::optional<ShaderGraphNodeValue>& value)
{
	if (value && (!value->node || value->node->data.id != id))
		throw std::invalid_argument("Shader graph node value is invalid");
	if (auto* old = Find(id)) RemoveNode(old);
	if (!value) return;
	AddNode(value->node->Clone());
	auto inserted = std::move(nodes.back());
	nodes.pop_back();
	nodes.insert(nodes.begin() + std::min(value->index, nodes.size()), std::move(inserted));
	for (const auto& link : value->links)
	{
		auto* source = Find(link.sourceNode);
		auto* target = Find(link.targetNode);
		if (!source || !target) throw std::invalid_argument("Shader graph node is missing");
		auto* output = source->FindOutputIf(
			[&](const auto& socket) { return socket.data.id == link.output; });
		auto* input = target->FindInputIf(
			[&](const auto& socket) { return socket.data.id == link.input; });
		if (!output || !input || !Connect(output, input))
			throw std::invalid_argument("Shader graph link is invalid");
	}
	SyncGraphIds();
}

ShaderGraphConnectionValue ShaderGraphData::ConnectionValue(const std::string& nodeId,
	                                                         const std::string& inputId) const
{
	const auto* node = Find(nodeId);
	if (!node) throw std::invalid_argument("Shader graph node is missing");
	const auto* input = node->FindInputIf(
		[&](const auto& socket) { return socket.data.id == inputId; });
	if (!input) throw std::invalid_argument("Shader graph input is missing");
	const auto* source = input->incoming.from;
	return {source ? source->owner->data.id : std::string{},
		source ? source->data.id : std::string{}, input->data.type, node->data.type,
		node->outputs.empty() ? std::string{} : node->outputs.front()->data.type};
}

void ShaderGraphData::SetConnectionValue(const std::string& nodeId, const std::string& inputId,
	                                     const ShaderGraphConnectionValue& value)
{
	auto* target = Find(nodeId);
	if (!target) throw std::invalid_argument("Shader graph node is missing");
	auto* input = target->FindInputIf(
		[&](const auto& socket) { return socket.data.id == inputId; });
	if (!input) throw std::invalid_argument("Shader graph input is missing");
	if (auto* previous = input->incoming.from) Disconnect(previous, input);
	if (!value.sourceNode.empty())
	{
		auto* source = Find(value.sourceNode);
		if (!source) throw std::invalid_argument("Shader graph source is missing");
		auto* output = source->FindOutputIf(
			[&](const auto& socket) { return socket.data.id == value.output; });
		if (!output || !Connect(output, input))
			throw std::invalid_argument("Shader graph link is invalid");
	}
	input->data.type = value.inputType;
	target->data.type = value.nodeType;
	if (!target->outputs.empty()) target->outputs.front()->data.type = value.outputType;
}

bool ShaderGraphData::operator==(const ShaderGraphData& other) const { return Serialize() == other.Serialize(); }

std::string ShaderNodeKindName(ShaderNodeKind kind)
{
	switch (kind)
	{
	case ShaderNodeKind::Input: return "Input";
	case ShaderNodeKind::Output: return "Output";
	case ShaderNodeKind::Constant: return "Constant";
	case ShaderNodeKind::Math: return "Math";
	case ShaderNodeKind::VectorMath: return "Vector Math";
	case ShaderNodeKind::MatrixMath: return "Matrix Math";
	case ShaderNodeKind::PickDimension: return "Pick Dimension";
	case ShaderNodeKind::Combine: return "Combine";
	case ShaderNodeKind::ReplaceDimensions: return "Replace Dimensions";
	case ShaderNodeKind::MakeStruct: return "Make Struct";
	case ShaderNodeKind::BreakStruct: return "Break Struct";
	case ShaderNodeKind::ArrayElement: return "Array Element";
	case ShaderNodeKind::TextureSample: return "Texture Sample";
	case ShaderNodeKind::FunctionCall: return "Function Call";
	case ShaderNodeKind::IfElse: return "If / Else";
	case ShaderNodeKind::Select: return "Select";
	case ShaderNodeKind::Code: return "Code-only";
	case ShaderNodeKind::Effect: return "Effect";
	case ShaderNodeKind::LoopBegin: return "Iteration Input";
	case ShaderNodeKind::LoopEnd: return "Iteration Output";
	case ShaderNodeKind::LoopContinue: return "Continue";
	case ShaderNodeKind::LoopBreak: return "Break";
	case ShaderNodeKind::ArrayConstruct: return "Array Construct";
	case ShaderNodeKind::ArrayRead: return "Array Read";
	case ShaderNodeKind::ArrayUpdate: return "Array Update";
	case ShaderNodeKind::BufferRead: return "Buffer Read";
	}
	return "Unknown";
}
} // namespace neurus
