#include "shader/ShaderAstBackend.hpp"
#include "asset/data/shader/ShaderAST.hpp"

#include <nlohmann/json.hpp>
#include <neurus_glsl_lang.h>
#include <memory>
#include <stdexcept>
#include <unordered_map>




namespace neurus {
namespace {
using Json = nlohmann::json;

Json Request(const Json& request)
{
	std::unique_ptr<char, decltype(&neurus_glsl_free)> response(neurus_glsl_request(request.dump().c_str()), &neurus_glsl_free);
	if (!response) throw std::runtime_error("GLSL backend returned no response");
	auto result = Json::parse(response.get());
	if (!result.value("ok", false)) throw std::invalid_argument(result.value("error", "GLSL backend failed"));
	return result.at("data");
}

Json EditRequest(const ShaderAST& document, const char* operation)
{
	if (document.tree.empty()) throw std::invalid_argument(document.error.empty() ? "Shader has no parsed AST" : document.error);
	return {{"op", operation}, {"tree", document.tree}};
}

std::shared_ptr<const ShaderAST::Tree> MakeGraph(const std::vector<ShaderAstNode>& nodes)
{
	auto graph = std::make_shared<ShaderAST::Tree>();
	std::unordered_map<std::string, ShaderAST::Tree::NodeType*> index;
	for (const auto& item : nodes)
	{
		auto* node = graph->AddNode(item.id, {item.id, item.parent, item.kind, item.label, item.source, item.function, item.expression});
		node->AddOutput("result")->data.expression = item.expression;
		index.emplace(item.id, node);
	}
	for (const auto& item : nodes)
	{
		auto* node = index.at(item.id);
		for (std::size_t i = 0; i < item.inputs.size(); ++i)
		{
			const auto& operand = item.inputs[i];
			auto* source = index.at(operand.node);
			auto* input = node->AddInput(operand.name);
			input->data = {i, operand.name, source->data.expression};
			if (!graph->Connect(source->outputs.front().get(), input))
				throw std::invalid_argument("GLSL AST produced an invalid graph connection");
		}
	}
	graph->TopologicalSort();
	return graph;
}
} // namespace

ShaderAST ShaderAstBackend::Parse(const std::string& source)
{
	ShaderAST document;
	try
	{
		auto result = Request({{"op", "parse"}, {"source", source}});
		document.tree = result.at("tree").dump();
		document.source = result.at("source").get<std::string>();
		for (const auto& value : result.at("nodes"))
		{
			ShaderAstNode node;
			node.id = value.at("id"); node.parent = value.at("parent");
			node.kind = value.at("kind"); node.label = value.at("label");
			node.source = value.at("source"); node.function = value.at("function");
			node.expression = value.at("expression");
			for (const auto& input : value.at("inputs")) node.inputs.push_back({input.at("name"), input.at("node")});
			document.nodes.push_back(std::move(node));
		}
		document.graph = MakeGraph(document.nodes);
	}
	catch (const std::exception& error)
	{
		document = {};
		document.error = error.what();
	}
	return document;
}

bool ShaderAstBackend::IsDefiniteSyntaxError(const std::string& diagnostic)
{
	// glsl-lang exposes only a formatted error through the C ABI. Restrict
	// rejection to grammar boundaries, never an unknown keyword or extension.
	if (diagnostic.find("unexpected end of input, expected ") != std::string::npos) return true;
	const auto unexpected = diagnostic.find("unexpected ");
	if (unexpected == std::string::npos) return false;
	const auto expected = diagnostic.find(", expected ", unexpected);
	if (expected == std::string::npos) return false;
	const auto token = diagnostic.substr(unexpected, expected - unexpected);
	return token.ends_with("`{`") || token.ends_with("`}`") || token.ends_with("`)`")
	    || token.ends_with("`]`") || token.ends_with("`;`");
}

std::string ShaderAstBackend::Generate(const ShaderAST& document)
{
	return Request(EditRequest(document, "generate")).at("source");
}

std::string ShaderAstBackend::Reflect(const ShaderAST& document)
{
	return Request(EditRequest(document, "reflect")).dump();
}

std::string ShaderAstBackend::ReflectSource(const std::string& source)
{
	// The bridge parses GLSL internally without constructing the editable C++ AST view.
	const auto parsed = Request({{"op", "parse"}, {"source", source}});
	return Request({{"op", "reflect"}, {"tree", parsed.at("tree").dump()}}).dump();
}

std::string ShaderAstBackend::MergeSource(const std::string& source, const std::string& before, const std::string& after)
{
	if (before == after)
		return source;
	const auto parsed = Request({{"op", "parse"}, {"source", source}});
	return Request({{"op", "merge"}, {"tree", parsed.at("tree").dump()},
		{"before", before}, {"after", after}}).at("source");
}

std::string ShaderAstBackend::Replace(const ShaderAST& document, const std::string& nodeId, const std::string& source)
{
	auto request = EditRequest(document, "replace");
	request["node"] = nodeId; request["source"] = source;
	return Request(request).at("source");
}

std::string ShaderAstBackend::Connect(const ShaderAST& document, const std::string& sourceNode, const std::string& targetNode, std::size_t input)
{
	if (!document.graph) throw std::invalid_argument("Shader has no graph");
	auto graph = CloneGraph(*document.graph);
	ShaderAST::Tree::NodeType* source = nullptr;
	ShaderAST::Tree::NodeType* target = nullptr;
	for (const auto& node : graph.nodes)
	{
		if (node->name == sourceNode) source = node.get();
		if (node->name == targetNode) target = node.get();
	}
	if (!source || !target || input >= target->inputs.size()) throw std::invalid_argument("Unknown shader graph operand");
	if (!source->data.expression || !target->inputs[input]->data.expression) throw std::invalid_argument("Only expression operands can be connected");
	if (target->inputs[input]->incoming.from == source->outputs.front().get()) return Generate(document);
	if (!graph.Connect(source->outputs.front().get(), target->inputs[input].get())) throw std::invalid_argument("Shader graph connection would create a cycle");
	auto request = EditRequest(document, "connect");
	request["sourceNode"] = sourceNode; request["targetNode"] = targetNode; request["input"] = input;
	return Request(request).at("source");
}

std::string ShaderAstBackend::Remove(const ShaderAST& document, const std::string& nodeId)
{
	auto request = EditRequest(document, "remove"); request["node"] = nodeId;
	return Request(request).at("source");
}

std::string ShaderAstBackend::Append(const ShaderAST& document, const std::string& parent, const std::string& source)
{
	auto request = EditRequest(document, "append"); request["parent"] = parent; request["source"] = source;
	return Request(request).at("source");
}

std::string ShaderAstBackend::MergeLegacy(const ShaderAST& document, const std::string& before, const std::string& after)
{
	auto request = EditRequest(document, "merge"); request["before"] = before; request["after"] = after;
	return Request(request).at("source");
}
} // namespace neurus
