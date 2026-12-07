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
	socket.sourceStorage = json.value("sourceStorage", std::string{});
	socket.sourceDeclaration = json.value("sourceDeclaration", std::string{});
}
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderComputationNode, id, function, region, label, kind,
	operation, type, value, member, sourcePath, syntax, properties, x, y, positioned, editable)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderGraphFunction, id, name, returnType, sourcePath, editable, diagnostic)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderGraphRegion, id, parent, function, conditionNode, whenTrue)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderGraphDeclaration, id, name, type, storage, instance,
	set, binding, location, fields)

std::string ShaderGraphData::Serialize() const
{
	Json result{{"schema", 3}, {"stage", stage}, {"nextId", nextId}, {"sourceTree", sourceTree},
		{"functions", functions}, {"regions", regions}, {"declarations", declarations},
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
	if (schema != 1 && schema != 2 && schema != 3) throw std::invalid_argument("Unsupported shader graph schema");
	document.at("stage").get_to(graph->stage);
	if (graph->stage < ShaderType::VERTEX || graph->stage > ShaderType::GEOMETRY)
		throw std::invalid_argument("Invalid shader graph stage");
	document.at("nextId").get_to(graph->nextId);
	document.at("sourceTree").get_to(graph->sourceTree);
	document.at("functions").get_to(graph->functions);
	document.at("regions").get_to(graph->regions);
	document.at("declarations").get_to(graph->declarations);
	document.at("diagnostics").get_to(graph->diagnostics);
	for (const auto& item : document.at("nodes"))
	{
		auto payload = item.at("data").get<ShaderComputationNode>();
		if (payload.id.empty() || graph->Find(payload.id))
			throw std::invalid_argument("Duplicate shader graph node identity");
		if (payload.kind < ShaderNodeKind::Input || payload.kind > ShaderNodeKind::Effect)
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
			SocketOutT* output = nullptr;
			if (source)
				for (const auto& candidate : source->outputs)
					if (candidate->data.id == endpoint.at(1).get<std::string>()) output = candidate.get();
			if (!output || !graph->Connect(output, target->inputs[i].get()))
				throw std::invalid_argument("Invalid shader graph connection");
		}
	}
	if (schema == 1) graph->GroupTerminals();
	if (schema < 3)
		for (const auto& node : graph->nodes)
			if (node->data.kind == ShaderNodeKind::Input)
				for (const auto& output : node->outputs)
					for (const auto& declaration : graph->declarations)
						if (output->data.semantic == declaration.name
							|| output->data.semantic.starts_with(declaration.name + "."))
						{
							output->data.sourceStorage = declaration.storage == "Uniform" && !declaration.fields.empty()
								? "Uniform Buffer" : declaration.storage;
							output->data.sourceDeclaration = declaration.id;
							break;
						}
	return graph;
}

void ShaderGraphData::GroupTerminals()
{
	for (const auto& function : functions)
	{
		if (!function.editable) continue;
		NodeType *source = nullptr, *sink = nullptr;
		std::vector<NodeType*> redundant;
		for (const auto& entry : nodes)
		{
			auto* current = entry.get();
			if (current->data.function != function.id) continue;
			if (current->data.kind == ShaderNodeKind::Output && current->data.operation == "imageStore")
			{
				current->data.kind = ShaderNodeKind::Effect;
				continue;
			}
			if (current->data.kind == ShaderNodeKind::Input)
			{
				const auto symbol = current->data.properties.find("symbol");
				if (symbol == current->data.properties.end())
				{
					if (!source) source = current;
					continue; // Already grouped.
				}
				for (auto& output : current->outputs)
				{
					const auto member = output->data.semantic;
					const auto path = symbol->second + (member.empty() || member == "value" ? "" : "." + member);
					output->name = path;
					output->data.semantic = path;
					output->data.id = "source:" + current->data.sourcePath + ":" + output->data.id;
					output->owner = source ? source : current;
				}
				if (!source)
				{
					source = current;
					source->name = source->data.label = "Input";
					source->data.operation = "Input";
					source->data.type = "void";
					source->data.properties.clear();
				}
				else
				{
					for (auto& output : current->outputs) source->outputs.push_back(std::move(output));
					current->outputs.clear(); redundant.push_back(current);
				}
			}
			else if (current->data.kind == ShaderNodeKind::Output)
			{
				const auto symbol = current->data.properties.find("symbol");
				const auto destination = current->data.operation == "Return" ? "return"
					: symbol == current->data.properties.end() ? std::string{} : symbol->second;
				if (destination.empty())
				{
					if (!sink) sink = current;
					continue; // Already grouped.
				}
				for (auto& input : current->inputs)
				{
					input->name = destination == "return" ? "Return" : destination;
					input->data.semantic = destination;
					input->data.id = destination == "return" ? "return" : "target:" + destination;
					input->owner = sink ? sink : current;
				}
				if (!sink)
				{
					sink = current;
					sink->name = sink->data.label = "Output";
					sink->data.operation = "Output";
					sink->data.type = "void";
					sink->data.properties.clear();
				}
				else
				{
					for (auto& input : current->inputs) sink->inputs.push_back(std::move(input));
					current->inputs.clear(); redundant.push_back(current);
				}
			}
		}
		for (auto* current : redundant) RemoveNode(current);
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
}

std::shared_ptr<ShaderGraphData> ShaderGraphData::Clone() const
{
	auto copy = std::make_shared<ShaderGraphData>(CloneGraph(*this));
	copy->stage = stage;
	copy->nextId = nextId;
	copy->sourceTree = sourceTree;
	copy->functions = functions;
	copy->regions = regions;
	copy->declarations = declarations;
	copy->diagnostics = diagnostics;
	return copy;
}

ShaderGraphData::NodeType* ShaderGraphData::Find(const std::string& id)
{
	for (const auto& node : nodes) if (node->data.id == id) return node.get();
	return nullptr;
}

const ShaderGraphData::NodeType* ShaderGraphData::Find(const std::string& id) const
{
	for (const auto& node : nodes) if (node->data.id == id) return node.get();
	return nullptr;
}

std::optional<ShaderGraphNodeValue> ShaderGraphData::NodeValue(const std::string& id) const
{
	const auto* node = Find(id);
	if (!node) return std::nullopt;
	ShaderGraphNodeValue value;
	value.name = node->name;
	value.data = node->data;
	value.index = static_cast<std::size_t>(std::ranges::find_if(nodes,
		[node](const auto& entry) { return entry.get() == node; }) - nodes.begin());
	for (const auto& input : node->inputs)
	{
		value.inputs.push_back({input->name, input->data});
		if (const auto* source = input->incoming.from)
			value.links.push_back({source->owner->data.id, source->data.id, id, input->data.id});
	}
	for (const auto& output : node->outputs)
	{
		value.outputs.push_back({output->name, output->data});
		for (const auto* target : output->targets)
			value.links.push_back({id, output->data.id, target->owner->data.id, target->data.id});
	}
	return value;
}

void ShaderGraphData::SetNodeValue(const std::string& id,
	                              const std::optional<ShaderGraphNodeValue>& value)
{
	if (auto* old = Find(id)) RemoveNode(old);
	if (!value) return;
	auto node = std::make_unique<NodeType>();
	node->name = value->name;
	node->data = value->data;
	for (const auto& input : value->inputs) node->AddInput(input.name)->data = input.data;
	for (const auto& output : value->outputs) node->AddOutput(output.name)->data = output.data;
	AddNode(std::move(node));
	auto inserted = std::move(nodes.back());
	nodes.pop_back();
	nodes.insert(nodes.begin() + std::min(value->index, nodes.size()), std::move(inserted));
	for (const auto& link : value->links)
	{
		auto* source = Find(link.sourceNode);
		auto* target = Find(link.targetNode);
		if (!source || !target) throw std::invalid_argument("Shader graph node is missing");
		auto output = std::ranges::find_if(source->outputs,
			[&](const auto& socket) { return socket->data.id == link.output; });
		auto input = std::ranges::find_if(target->inputs,
			[&](const auto& socket) { return socket->data.id == link.input; });
		if (output == source->outputs.end() || input == target->inputs.end()
		    || !Connect(output->get(), input->get()))
			throw std::invalid_argument("Shader graph link is invalid");
	}
}

ShaderGraphConnectionValue ShaderGraphData::ConnectionValue(const std::string& nodeId,
	                                                         const std::string& inputId) const
{
	const auto* node = Find(nodeId);
	if (!node) throw std::invalid_argument("Shader graph node is missing");
	const auto input = std::ranges::find_if(node->inputs,
		[&](const auto& socket) { return socket->data.id == inputId; });
	if (input == node->inputs.end()) throw std::invalid_argument("Shader graph input is missing");
	const auto* source = (*input)->incoming.from;
	return {source ? source->owner->data.id : std::string{},
		source ? source->data.id : std::string{}, (*input)->data.type, node->data.type,
		node->outputs.empty() ? std::string{} : node->outputs.front()->data.type};
}

void ShaderGraphData::SetConnectionValue(const std::string& nodeId, const std::string& inputId,
	                                     const ShaderGraphConnectionValue& value)
{
	auto* target = Find(nodeId);
	if (!target) throw std::invalid_argument("Shader graph node is missing");
	auto input = std::ranges::find_if(target->inputs,
		[&](const auto& socket) { return socket->data.id == inputId; });
	if (input == target->inputs.end()) throw std::invalid_argument("Shader graph input is missing");
	if (auto* previous = (*input)->incoming.from) Disconnect(previous, input->get());
	if (!value.sourceNode.empty())
	{
		auto* source = Find(value.sourceNode);
		if (!source) throw std::invalid_argument("Shader graph source is missing");
		auto output = std::ranges::find_if(source->outputs,
			[&](const auto& socket) { return socket->data.id == value.output; });
		if (output == source->outputs.end() || !Connect(output->get(), input->get()))
			throw std::invalid_argument("Shader graph link is invalid");
	}
	(*input)->data.type = value.inputType;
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
	}
	return "Unknown";
}
} // namespace neurus
