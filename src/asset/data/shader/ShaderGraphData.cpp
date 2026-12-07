#include "asset/data/shader/ShaderGraphData.hpp"

#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>

namespace neurus {
using Json = nlohmann::json;

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderValueSocket, id, type, semantic, defaultValue, effect)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderComputationNode, id, function, region, label, kind,
	operation, type, value, member, sourcePath, syntax, properties, x, y, positioned, editable)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderGraphFunction, id, name, returnType, sourcePath, editable, diagnostic)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderGraphRegion, id, parent, function, conditionNode, whenTrue)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShaderGraphDeclaration, id, name, type, storage, instance,
	set, binding, location, fields)

std::string ShaderGraphData::Serialize() const
{
	Json result{{"schema", 1}, {"stage", stage}, {"nextId", nextId}, {"sourceTree", sourceTree},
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
	if (document.at("schema") != 1) throw std::invalid_argument("Unsupported shader graph schema");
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
		if (payload.kind < ShaderNodeKind::Input || payload.kind > ShaderNodeKind::Code)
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
	return graph;
}

std::shared_ptr<ShaderGraphData> ShaderGraphData::Clone() const { return Deserialize(Serialize()); }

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
	}
	return "Unknown";
}
} // namespace neurus
