#include "shader/ShaderGraphTranslator.hpp"
#include "shader/ShaderGraphTranslationInternal.hpp"
#include "shader/ShaderAstBackend.hpp"
#include "core/GraphMorphism.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace neurus {
namespace {
using namespace shader_graph;

template<class From, class To>
auto mappingPolicy()
{
	typename GraphMorphism<From, To>::Policy policy;
	policy.createNode = [](const auto& node) { return std::optional(node.data); };
	policy.createInput = [](const auto& socket) { return std::optional(socket.data); };
	policy.createOutput = [](const auto& socket) { return std::optional(socket.data); };
	return policy;
}

bool ancestorRegion(const ShaderGraphData& graph, const std::string& source, std::string target)
{
	std::set<std::string> visited;
	while (visited.insert(target).second)
	{
		if (source == target || source == "root") return true;
		const auto found = std::find_if(graph.regions.begin(), graph.regions.end(),
			[&](const auto& region) { return region.id == target; });
		if (found == graph.regions.end()) return false;
		target = found->parent;
	}
	return false;
}

bool regionConnection(const ShaderGraphData& graph, const shader_graph::Node& source, const shader_graph::Node& target, std::size_t input)
{
	if (source.data.function != target.data.function) return false;
	if (source.data.kind == ShaderNodeKind::Input) return true;
	if (ancestorRegion(graph, source.data.region, target.data.region)) return true;
	if (target.data.kind == ShaderNodeKind::Select && target.data.properties.contains("branch") && (input == 1 || input == 2))
	{
		const auto region = target.data.properties.at("branch") + (input == 1 ? "/true" : "/false");
		return source.data.region == region;
	}
	return false;
}

struct Signature
{
	std::vector<std::pair<std::string, std::string>> inputs;
	std::string result;
	bool call = false;
};

Signature signature(const ShaderGraphData& graph, ShaderNodeKind kind, const std::string& operation,
	const std::string& type)
{
	Signature value;
	value.result = type;
	if (kind == ShaderNodeKind::Constant) return value;
	if (kind == ShaderNodeKind::PickDimension)
	{
		value.inputs = {{"Vector", vectorSize(type) > 1 ? type : "vec4"}};
		value.result = vectorType(scalarType(value.inputs.front().second), std::min(3, vectorSize(value.inputs.front().second))); return value;
	}
	if (kind == ShaderNodeKind::ReplaceDimensions)
	{
		const auto vector = vectorSize(type) > 1 ? type : "vec4";
		value.inputs = {{"Vector", vector}, {"Replacement", vectorType(scalarType(vector), 2)}};
		value.result = vector; return value;
	}
	if (kind == ShaderNodeKind::Combine)
	{
		value.call = true;
		if (isMatrix(type)) value.inputs.emplace_back("Diagonal", scalarType(type));
		else for (int i = 0; i < vectorSize(type); ++i) value.inputs.emplace_back(std::string(1, "xyzw"[i]), scalarType(type));
		return value;
	}
	if (kind == ShaderNodeKind::MakeStruct || kind == ShaderNodeKind::BreakStruct)
	{
		const auto found = std::find_if(graph.declarations.begin(), graph.declarations.end(),
			[&](const auto& decl) { return decl.type == type && !decl.fields.empty(); });
		if (found == graph.declarations.end()) throw std::invalid_argument("Select a declared struct type");
		if (kind == ShaderNodeKind::MakeStruct) { value.inputs = found->fields; value.call = true; }
		else value.inputs = {{"Struct", type}};
		return value;
	}
	if (kind == ShaderNodeKind::ArrayElement)
	{
		value.inputs = {{"Array", type}, {"Index", "int"}};
		if (type.ends_with("[]")) value.result = type.substr(0, type.size() - 2);
		else if (vectorSize(type) > 1) value.result = scalarType(type);
		else throw std::invalid_argument("Array Element requires an array or vector type");
		return value;
	}
	if (kind == ShaderNodeKind::TextureSample)
	{
		const auto resource = type.find("sampler") != std::string::npos ? type : "sampler2D";
		value.inputs = {{"Texture", resource}, {"Coordinate", resource.find("Cube") != std::string::npos ? "vec3" : "vec2"}};
		if (operation == "textureLod") value.inputs.emplace_back("LOD", "float");
		if (operation == "texelFetch") { value.inputs[1].second = "ivec2"; value.inputs.emplace_back("LOD", "int"); }
		std::vector<std::string> arguments; for (const auto& [name, type] : value.inputs) arguments.push_back(type);
		value.result = callType(operation, arguments); value.call = true; return value;
	}
	if (kind == ShaderNodeKind::FunctionCall)
	{
		const auto found = std::find_if(graph.functions.begin(), graph.functions.end(),
			[&](const auto& function) { return (function.name == operation || function.id == operation) && function.editable; });
		if (found == graph.functions.end() || found->name == "main") throw std::invalid_argument("Select an editable helper function");
		if (std::count_if(graph.functions.begin(), graph.functions.end(), [&](const auto& item) { return item.name == found->name; }) != 1)
			throw std::invalid_argument("Overloaded helper calls require Code mode");
		for (const auto& node : graph.nodes)
			if (node->data.function == found->id &&
				(node->data.kind == ShaderNodeKind::Effect ||
				std::ranges::any_of(node->outputs, [](const auto& output) { return output->data.effect; }) ||
				(node->data.kind == ShaderNodeKind::Output && std::ranges::any_of(node->inputs,
						[](const auto& input) { return input->data.semantic != "return"; }))))
				throw std::invalid_argument("Function has effects and cannot be used as a value node");
		const auto tree = Json::parse(graph.sourceTree);
		const auto& prototype = content(content(tree.at(Json::json_pointer(found->sourcePath))).at("prototype"));
		for (const auto& item : prototype.at("parameters"))
		{
			const auto& parameter = content(item);
			if (!parameter.contains("Named")) continue;
			const auto& declaration = content(parameter.at("Named").at(1));
			value.inputs.emplace_back(identifier(content(declaration.at("ident")).at("ident")), typeName(declaration.at("ty")));
		}
		value.result = found->returnType; value.call = true; return value;
	}
	if (kind != ShaderNodeKind::Math && kind != ShaderNodeKind::VectorMath && kind != ShaderNodeKind::MatrixMath)
		throw std::invalid_argument("This node is created from a shader interface or control region");
	static const std::set<std::string> binaryOperations{"+", "-", "*", "/", "%", "Add", "Subtract", "Multiply", "Divide",
		"Modulo", "Equal", "Not Equal", "Less", "Greater", "Less Equal", "Greater Equal", "And", "Or", "Xor",
		"Bit And", "Bit Or", "Bit Xor", "Shift Left", "Shift Right", "Sub", "Mult", "Div", "Mod",
		"NonEqual", "Lt", "Gt", "Lte", "Gte", "BitAnd", "BitOr", "BitXor", "LShift", "RShift"};
	const bool binary = binaryOperations.contains(operation);
	if (binary)
	{
		value.inputs = {{"A", type}, {"B", type}}; value.result = binaryType(operation, type, type); return value;
	}
	value.call = true;
	static const std::set<std::string> two{"min", "max", "pow", "mod", "step", "dot", "cross", "distance", "reflect", "matrixCompMult"};
	static const std::set<std::string> three{"clamp", "mix", "smoothstep", "refract", "faceforward"};
	const int count = three.contains(operation) ? 3 : two.contains(operation) ? 2 : 1;
	std::vector<std::string> arguments;
	for (int i = 0; i < count; ++i)
	{
		const auto argumentType = operation == "refract" && i == 2 ? scalarType(type) : type;
		value.inputs.emplace_back(std::string(1, "ABC"[i]), argumentType); arguments.push_back(argumentType);
	}
	value.result = callType(operation, arguments);
	return value;
}

void applySignature(ShaderGraphData& graph, shader_graph::Node& node, const Signature& signature)
{
	while (node.inputs.size() > signature.inputs.size())
	{
		auto* input = node.inputs.back().get();
		if (input->incoming.from) graph.Disconnect(input->incoming.from, input);
		node.inputs.pop_back();
	}
	for (std::size_t i = 0; i < signature.inputs.size(); ++i)
	{
		if (i >= node.inputs.size()) node.AddInput(signature.inputs[i].first);
		auto& input = node.inputs[i]; input->name = signature.inputs[i].first;
		input->data.id = "input" + std::to_string(i);
		input->data.type = signature.inputs[i].second;
		input->data.semantic = input->name;
	}
	node.data.type = signature.result;
	if (signature.call) node.data.properties["call"] = "true";
	else node.data.properties.erase("call");
	if (!node.outputs.empty()) node.outputs.front()->data.type = signature.result;
}

void reconcileStructOutputs(const ShaderGraphData& graph, shader_graph::Node& node, const std::string& type)
{
	const auto declaration = std::find_if(graph.declarations.begin(), graph.declarations.end(),
		[&](const auto& item) { return item.type == type && !item.fields.empty(); });
	if (declaration == graph.declarations.end()) throw std::invalid_argument("Unknown struct type");
	for (auto it = node.outputs.begin(); it != node.outputs.end();)
	{
		const auto field = std::find_if(declaration->fields.begin(), declaration->fields.end(),
			[&](const auto& item) { return item.first == (*it)->data.semantic; });
		if (field == declaration->fields.end() && (*it)->targets.empty()) it = node.outputs.erase(it);
		else { if (field != declaration->fields.end()) (*it)->data.type = field->second; ++it; }
	}
	for (const auto& [name, memberType] : declaration->fields)
	{
		const auto found = std::find_if(node.outputs.begin(), node.outputs.end(),
			[&](const auto& output) { return output->data.semantic == name; });
		if (found == node.outputs.end()) node.AddOutput(name)->data = {"field:" + name, memberType, name, {}, false};
	}
}

std::optional<std::string> inferConnection(const shader_graph::Node& node, std::size_t index, const std::string& type)
{
	std::vector<std::string> arguments;
	for (std::size_t i = 0; i < node.inputs.size(); ++i)
		if (!node.inputs[i]->data.effect) arguments.push_back(i == index ? type : node.inputs[i]->data.type);
	if (node.data.kind == ShaderNodeKind::PickDimension)
		return swizzleType(arguments.at(0), node.data.member);
	if (node.data.kind == ShaderNodeKind::Combine || node.data.kind == ShaderNodeKind::TextureSample)
		return callType(node.data.operation, arguments);
	if (node.data.kind == ShaderNodeKind::Math || node.data.kind == ShaderNodeKind::VectorMath || node.data.kind == ShaderNodeKind::MatrixMath)
	{
		if (node.data.properties.contains("call")) return callType(node.data.operation, arguments);
		if (node.data.properties.contains("unary"))
		{
			if (node.data.operation == "Not" && type != "bool") throw std::invalid_argument("Logical not requires bool");
			return arguments.at(0);
		}
		if (arguments.size() != 2) throw std::invalid_argument("Binary operation requires two inputs");
		return binaryType(node.data.operation, arguments[0], arguments[1]);
	}
	return std::nullopt;
}

void checkNode(const ShaderGraphData& graph, const shader_graph::Node& node)
{
	if (node.data.kind == ShaderNodeKind::Code) return;
	if (node.data.properties.contains("interfaceError")) throw std::invalid_argument(node.data.properties.at("interfaceError"));
	std::vector<std::string> types;
	for (std::size_t i = 0; i < node.inputs.size(); ++i)
	{
		const auto& input = node.inputs[i];
		if (const auto* output = input->incoming.from)
		{
			if (!regionConnection(graph, *output->owner, node, i)) throw std::invalid_argument("Connection crosses a function or conditional scope");
			if (input->data.effect != output->data.effect || !assignable(output->data.type, input->data.type))
				throw std::invalid_argument("Socket type mismatch on " + input->name);
			if (!input->data.effect) types.push_back(output->data.type);
		}
		else if (!input->data.defaultValue.empty())
		{
			literal(input->data.type, input->data.defaultValue);
			if (!input->data.effect) types.push_back(input->data.type);
		}
		else throw std::invalid_argument("Unconnected input " + input->name);
	}
	std::string resultType = node.data.type;
	if (node.data.kind == ShaderNodeKind::Constant) literal(node.data.type, node.data.value);
	else if (node.data.kind == ShaderNodeKind::PickDimension)
	{
		if (types.size() != 1) throw std::invalid_argument("Pick Dimension requires one vector");
		resultType = swizzleType(types[0], node.data.member);
	}
	else if (node.data.kind == ShaderNodeKind::ReplaceDimensions)
	{
		if (types.size() != 2 || !assignable(types[1], swizzleType(types[0], node.data.member, true)))
			throw std::invalid_argument("Invalid dimension replacement");
		resultType = types[0];
	}
	else if (node.data.kind == ShaderNodeKind::BreakStruct)
	{
		if (types.size() != 1) throw std::invalid_argument("Break Struct requires one struct value");
		const auto declaration = std::find_if(graph.declarations.begin(), graph.declarations.end(),
			[&](const auto& item) { return item.type == types[0] && !item.fields.empty(); });
		if (declaration == graph.declarations.end()) throw std::invalid_argument("Unknown struct type");
		for (const auto& output : node.outputs)
		{
			if (output->targets.empty()) continue;
			const auto member = output->data.semantic.empty() ? node.data.member : output->data.semantic;
			const auto found = std::find_if(declaration->fields.begin(), declaration->fields.end(),
				[&](const auto& field) { return field.first == member; });
			if (found == declaration->fields.end() || output->data.type != found->second)
				throw std::invalid_argument("Struct field socket differs from declaration");
		}
		return;
	}
	else if (node.data.kind == ShaderNodeKind::MakeStruct)
	{
		const auto declaration = std::find_if(graph.declarations.begin(), graph.declarations.end(),
			[&](const auto& item) { return item.type == node.data.type && !item.fields.empty(); });
		if (declaration == graph.declarations.end() || types.size() != declaration->fields.size())
			throw std::invalid_argument("Struct constructor differs from declaration");
		for (std::size_t i = 0; i < types.size(); ++i)
			if (!assignable(types[i], declaration->fields[i].second)) throw std::invalid_argument("Struct member type mismatch");
	}
	else if (node.data.kind == ShaderNodeKind::FunctionCall)
	{
		const auto schema = signature(graph, node.data.kind, node.data.operation, node.data.type);
		if (schema.inputs.size() != types.size()) throw std::invalid_argument("Function argument count differs from signature");
		for (std::size_t i = 0; i < types.size(); ++i)
			if (!assignable(types[i], schema.inputs[i].second)) throw std::invalid_argument("Function argument type mismatch");
		resultType = schema.result;
	}
	else if (node.data.kind == ShaderNodeKind::IfElse)
	{
		if (types.size() != 1 || types[0] != "bool") throw std::invalid_argument("If / Else requires a bool condition");
	}
	else if (node.data.kind == ShaderNodeKind::Select)
	{
		if (types.size() != 3 || types[0] != "bool" || !assignable(types[1], types[2]))
			throw std::invalid_argument("If result requires matching branch types");
		resultType = types[1];
	}
	else if (node.data.kind == ShaderNodeKind::Math || node.data.kind == ShaderNodeKind::VectorMath
		|| node.data.kind == ShaderNodeKind::MatrixMath || node.data.kind == ShaderNodeKind::Combine
		|| node.data.kind == ShaderNodeKind::TextureSample)
	{
		if (node.data.properties.contains("unary"))
		{
			if (types.size() != 1) throw std::invalid_argument("Unary operation requires one value");
			resultType = types[0];
		}
		else if (node.data.properties.contains("call") || node.data.kind == ShaderNodeKind::Combine
			|| node.data.kind == ShaderNodeKind::TextureSample) resultType = callType(node.data.operation, types);
		else
		{
			if (types.size() != 2) throw std::invalid_argument("Binary operation requires two values");
			resultType = binaryType(node.data.operation, types[0], types[1]);
		}
	}
	for (const auto& output : node.outputs)
		if (!output->data.effect && node.data.kind != ShaderNodeKind::Input && output->data.type != resultType)
			throw std::invalid_argument("Result type must be " + resultType);
}
} // namespace

ShaderGraphTranslationResult ShaderGraphTranslator::ToGraph(const ShaderAST& ast, ShaderType stage)
{
	ShaderGraphTranslationResult result;
	if (!ast.error.empty() || ast.tree.empty())
	{
		result.diagnostics.push_back(ast.error.empty() ? "No parsed shader AST" : ast.error); return result;
	}
	try
	{
		auto analyzed = shader_graph::importAST(ast, stage);
		ShaderFlowGraph flow;
		flow.nodes = std::move(analyzed->nodes);
		const GraphMorphism<ShaderFlowGraph, ShaderGraphData> morphism(mappingPolicy<ShaderFlowGraph, ShaderGraphData>());
		auto mapped = morphism.Map(flow);
		const auto report = mapped.images.Validate(flow);
		if (!report.Ok()) throw std::invalid_argument(report.problems.front());
		analyzed->nodes = std::move(mapped.target.nodes);
		result.diagnostics = analyzed->diagnostics;
		result.graph = std::move(analyzed);
	}
	catch (const std::exception& error) { result.diagnostics.push_back(error.what()); }
	return result;
}

ShaderASTTranslationResult ShaderGraphTranslator::ToAST(const ShaderGraphData& graph)
{
	ShaderASTTranslationResult result;
	result.diagnostics = Validate(graph);
	if (!result.diagnostics.empty()) return result;
	try
	{
		const GraphMorphism<ShaderGraphData, ShaderFlowGraph> morphism(mappingPolicy<ShaderGraphData, ShaderFlowGraph>());
		auto mapped = morphism.Map(graph);
		const auto report = mapped.images.Validate(graph);
		if (!report.Ok()) throw std::invalid_argument(report.problems.front());
		// Lowering receives the validated image while metadata remains owned by its document.
		auto lower = graph.Clone();
		lower->nodes = std::move(mapped.target.nodes);
		ShaderAST tree;
		tree.tree = shader_graph::lowerGraph(*lower).dump();
		const auto source = ShaderAstBackend::Generate(tree);
		result.ast = ShaderAstBackend::Parse(source);
		if (!result.ast.error.empty()) result.diagnostics.push_back(result.ast.error);
	}
	catch (const std::exception& error) { result.diagnostics.push_back(error.what()); }
	return result;
}

std::vector<std::string> ShaderGraphTranslator::Validate(const ShaderGraphData& graph)
{
	std::vector<std::string> errors;
	try { graph.TopologicalSort(); }
	catch (const std::exception& error) { errors.push_back(error.what()); }
	for (const auto& node : graph.nodes)
	{
		try { checkNode(graph, *node); }
		catch (const std::exception& error) { errors.push_back(node->data.label + ": " + error.what()); }
	}
	return errors;
}

bool ShaderGraphTranslator::CanConnect(const ShaderGraphData& graph, const std::string& source,
	std::size_t output, const std::string& target, std::size_t input, std::string* error)
{
	const auto fail = [&](const std::string& message) { if (error) *error = message; return false; };
	const auto* from = graph.Find(source);
	const auto* to = graph.Find(target);
	if (!from || !to || output >= from->outputs.size() || input >= to->inputs.size()) return fail("Unknown graph socket");
	if (!to->data.editable || !from->data.editable) return fail("Code-only function is not graph editable");
	if (!regionConnection(graph, *from, *to, input)) return fail("Connection crosses a function or conditional scope");
	const auto& a = from->outputs[output]->data;
	const auto& b = to->inputs[input]->data;
	if (a.effect != b.effect) return fail("Value and effect connections cannot be mixed");
	try
	{
		const auto inferred = inferConnection(*to, input, a.type);
		if (!inferred && !assignable(a.type, b.type)) return fail("Incompatible socket types: " + a.type + " and " + b.type);
	}
	catch (const std::exception& problem) { return fail(problem.what()); }
	std::vector<const shader_graph::Node*> pending{to};
	std::set<const shader_graph::Node*> visited;
	while (!pending.empty())
	{
		const auto* node = pending.back(); pending.pop_back();
		if (node == from) return fail("Connection would create a computation cycle");
		if (!visited.insert(node).second) continue;
		for (const auto& outputSocket : node->outputs)
			for (const auto* destination : outputSocket->targets) pending.push_back(destination->owner);
	}
	return true;
}

bool ShaderGraphTranslator::Connect(ShaderGraphData& graph, const std::string& source,
	std::size_t output, const std::string& target, std::size_t input, std::string* error)
{
	if (!CanConnect(graph, source, output, target, input, error)) return false;
	auto* from = graph.Find(source)->outputs[output].get();
	auto* to = graph.Find(target)->inputs[input].get();
	if (to->incoming.from == from) return true;
	const auto inferred = inferConnection(*to->owner, input, from->data.type);
	if (!graph.Connect(from, to)) return false;
	if (inferred)
	{
		to->data.type = from->data.type;
		to->owner->data.type = *inferred;
		if (!to->owner->outputs.empty()) to->owner->outputs.front()->data.type = *inferred;
	}
	return true;
}

std::string ShaderGraphTranslator::AddNode(ShaderGraphData& graph, ShaderNodeKind kind,
	const std::string& function, const std::string& operation, const std::string& type, const std::string& region)
{
	const auto found = std::find_if(graph.functions.begin(), graph.functions.end(),
		[&](const auto& item) { return item.id == function && item.editable; });
	if (found == graph.functions.end()) throw std::invalid_argument("Select an editable shader function");
	ShaderComputationNode data;
	do { data.id = "n" + std::to_string(graph.nextId++); } while (graph.Find(data.id));
	data.function = function; data.region = region.empty() ? "root" : region; data.kind = kind;
	data.operation = operation; data.type = type; data.label = ShaderNodeKindName(kind);
	if (kind == ShaderNodeKind::Constant) data.value = scalarType(type) == "bool" ? "false" : "0";
	else if (kind == ShaderNodeKind::Math || kind == ShaderNodeKind::VectorMath || kind == ShaderNodeKind::MatrixMath)
	{
		if (data.operation.empty()) data.operation = kind == ShaderNodeKind::VectorMath ? "normalize" : "Add";
	}
	else if (kind == ShaderNodeKind::PickDimension) data.member = vectorSize(type) == 2 ? "xy" : "xyz";
	else if (kind == ShaderNodeKind::ReplaceDimensions) data.member = "xy";
	else if (kind == ShaderNodeKind::Combine || kind == ShaderNodeKind::MakeStruct) data.operation = type;
	else if (kind == ShaderNodeKind::TextureSample && data.operation.empty()) data.operation = "texture";
	if (kind == ShaderNodeKind::FunctionCall)
	{
		for (const auto& helper : graph.functions) if (helper.id == data.operation) data.operation = helper.name;
		if (found->name == data.operation) throw std::invalid_argument("Recursive shader calls are not supported");
	}
	const auto schema = signature(graph, kind, data.operation, type);
	if (!data.operation.empty()) data.label += ": " + data.operation;
	auto* owner = graph.AddNode(data.id, data);
	applySignature(graph, *owner, schema);
	if (kind == ShaderNodeKind::BreakStruct)
	{
		const auto declaration = std::find_if(graph.declarations.begin(), graph.declarations.end(),
			[&](const auto& item) { return item.type == type && !item.fields.empty(); });
		for (const auto& [name, memberType] : declaration->fields)
			owner->AddOutput(name)->data = {"field:" + name, memberType, name, {}, false};
	}
	else owner->AddOutput("Value")->data = {"value", owner->data.type, {}, {}, false};
	return owner->data.id;
}

bool ShaderGraphTranslator::SetParameter(ShaderGraphData& graph, const std::string& node,
	const std::string& parameter, const std::string& value, std::string* error)
{
	auto* owner = graph.Find(node);
	if (!owner || !owner->data.editable) { if (error) *error = "Unknown or read-only graph node"; return false; }
	const auto previous = owner->data;
	try
	{
		if (parameter == "value" && owner->data.kind == ShaderNodeKind::Constant)
		{
			literal(owner->data.type, value); owner->data.value = value;
		}
		else if ((parameter == "mask" || parameter == "member") &&
			(owner->data.kind == ShaderNodeKind::PickDimension || owner->data.kind == ShaderNodeKind::ReplaceDimensions))
		{
			const auto type = swizzleType(owner->inputs.at(0)->data.type, value,
				owner->data.kind == ShaderNodeKind::ReplaceDimensions);
			owner->data.member = value;
			if (owner->data.kind == ShaderNodeKind::PickDimension) owner->data.type = type;
			else owner->inputs.at(1)->data.type = type;
		}
		else if (parameter == "operation")
		{
			const auto type = owner->inputs.empty() ? owner->data.type : owner->inputs.front()->data.type;
			const auto schema = signature(graph, owner->data.kind, value, type);
			applySignature(graph, *owner, schema);
			owner->data.operation = value;
		}
		else if (parameter == "type")
		{
			if (owner->data.kind == ShaderNodeKind::Constant) literal(value, owner->data.value);
			const auto op = owner->data.kind == ShaderNodeKind::Combine || owner->data.kind == ShaderNodeKind::MakeStruct
				? value : owner->data.operation;
			const auto schema = signature(graph, owner->data.kind, op, value);
			applySignature(graph, *owner, schema); owner->data.operation = op;
			if (owner->data.kind == ShaderNodeKind::BreakStruct) reconcileStructOutputs(graph, *owner, value);
		}
		else if (parameter.starts_with("default:"))
		{
			const auto id = parameter.substr(8);
			auto found = std::find_if(owner->inputs.begin(), owner->inputs.end(), [&](const auto& socket) { return socket->data.id == id; });
			if (found == owner->inputs.end())
			{
				const auto index = static_cast<std::size_t>(std::stoull(id));
				if (index >= owner->inputs.size()) throw std::invalid_argument("Unknown input socket");
				found = owner->inputs.begin() + index;
			}
			auto& socket = *found;
			if (!value.empty()) literal(socket->data.type, value);
			socket->data.defaultValue = value; return true;
		}
		else throw std::invalid_argument("Unknown editable node parameter");
		if (!owner->outputs.empty() && owner->data.kind != ShaderNodeKind::BreakStruct)
			owner->outputs.front()->data.type = owner->data.type;
		return true;
	}
	catch (const std::exception& failure)
	{
		owner->data = previous;
		if (error) *error = failure.what();
		return false;
	}
}
} // namespace neurus
