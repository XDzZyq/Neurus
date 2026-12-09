#include "shader/ShaderGraphTranslationInternal.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace neurus::shader_graph {
namespace {
Json dot(Json value, const std::string& member)
{
	std::size_t start = 0;
	while (start < member.size())
	{
		const auto end = member.find('.', start);
		value = wrap(Json{{"Dot", Json::array({value, wrap(member.substr(start, end - start))})}});
		if (end == std::string::npos) break;
		start = end + 1;
	}
	return value;
}

Json assignment(Json left, Json right)
{
	return expressionStatement(wrap(Json{{"Assignment", Json::array({left, wrap("Equal"), right})}}));
}

Json arrayDeclaration(const std::string& type, const std::string& name, Json initial)
{
	const auto open = type.find('['), close = type.find(']', open);
	if (open == std::string::npos || close == std::string::npos)
		throw std::invalid_argument("Fixed array type is missing its extent");
	auto result = declaration(type.substr(0, open), name, initial);
	auto& head = result["content"]["Declaration"]["content"]["InitDeclaratorList"]["content"]["head"]["content"];
	head["array_specifier"] = wrap(Json{{"dimensions", Json::array({
		wrap(Json{{"ExplicitlySized", wrap(Json{{"IntConst", std::stoi(type.substr(open + 1, close - open - 1))}})}})
	})}});
	return result;
}

class Lowerer
{
public:
	explicit Lowerer(const ShaderGraphData& graph) : m_graph(graph), m_tree(Json::parse(graph.sourceTree))
	{
		collectNames(m_tree);
		for (const auto& node : m_graph.nodes)
		{
			if (!node->data.variableTag.empty()) m_names.insert(node->data.variableTag);
			for (const auto& input : node->inputs)
				if (const auto* source = input->incoming.from; source && !source->data.effect)
					++m_uses[source];
		}
		for (const auto& region : m_graph.regions)
			m_scheduled.insert(region.statements.begin(), region.statements.end());
	}
	Json Run()
	{
		for (const auto& function : m_graph.functions)
		{
			if (!function.editable) continue;
			m_function = function.id;
			m_values.clear(); m_blocks.clear(); m_branches.clear(); m_loops.clear(); m_building.clear();
			m_declaredSymbols.clear();
			m_blocks["root"] = Json::array();
			for (const auto& region : m_graph.regions)
				if (region.function == m_function) m_blocks[region.id] = Json::array();
			m_ordered = std::ranges::any_of(m_graph.regions, [&](const auto& region) {
				return region.function == m_function && region.id == "root" && !region.statements.empty();
			});
			if (m_ordered) emitRegion("root");
			const auto order = m_graph.TopologicalSort();
			const Node* returnNode = nullptr;
			std::size_t returnIndex = 0;
			for (const auto* node : order)
			{
				if (node->data.function != m_function) continue;
				if (m_ordered && (node->data.kind != ShaderNodeKind::Output || node->data.operation == "imageStore")) continue;
				if (node->data.kind == ShaderNodeKind::IfElse) branch(node->data.id);
				else if (node->data.kind == ShaderNodeKind::LoopBegin) loop(node->data.id);
				else if (node->data.kind == ShaderNodeKind::LoopContinue || node->data.kind == ShaderNodeKind::LoopBreak)
					loopExit(*node);
				else if (node->data.operation == "imageLoad" && !node->outputs.empty())
					value(*node->outputs.front());
				else if ((node->data.kind == ShaderNodeKind::Effect || node->data.kind == ShaderNodeKind::Output)
					&& node->data.operation == "imageStore")
				{
					Json arguments = Json::array();
					for (std::size_t i = 0; i < node->inputs.size(); ++i)
						if (!node->inputs[i]->data.effect) arguments.push_back(input(*node, i));
					m_blocks[node->data.region].push_back(expressionStatement(call("imageStore", arguments)));
				}
				else if (node->data.kind == ShaderNodeKind::Effect && node->data.operation == "return")
				{
				Json result = nullptr;
				for (std::size_t i = 0; i < node->inputs.size(); ++i)
					if (!node->inputs[i]->data.effect) { result = input(*node, i); break; }
				m_blocks[node->data.region].push_back(wrap(Json{{"Jump", wrap(Json{{"Return", result}})}}));
				}
				else if (node->data.kind == ShaderNodeKind::Output)
				{
					for (std::size_t i = 0; i < node->inputs.size(); ++i)
					{
						const auto& destination = node->inputs[i]->data.semantic;
						if (destination.empty()) throw std::invalid_argument("Output has no declared destination");
						if (destination == "return")
						{
							returnNode = node; returnIndex = i;
						}
						else m_blocks[node->data.region].push_back(assignment(variable(destination), input(*node, i)));
					}
				}
			}
			if (returnNode)
				m_blocks["root"].push_back(wrap(Json{{"Jump", wrap(Json{{"Return", input(*returnNode, returnIndex)}})}}));
			auto& definition = m_tree.at(Json::json_pointer(function.sourcePath));
			definition["content"]["statement"] = compound(assemble("root"));
		}
		return m_tree;
	}

private:
	void collectNames(const Json& value)
	{
		if (value.is_string()) m_names.insert(value.get<std::string>());
		else if (value.is_structured()) for (const auto& child : value) collectNames(child);
	}
	std::string temporary()
	{
		std::string name;
		do { name = "temp" + std::to_string(m_counter++); } while (m_names.contains(name));
		m_names.insert(name); return name;
	}
	std::string valueName(const Node& node)
	{
		return node.data.variableTag.empty() ? temporary() : node.data.variableTag;
	}
	bool canInline(const Value& output, const Node* consumer) const
	{
		const auto& node = *output.owner;
		const auto uses = m_uses.find(&output);
		if (!consumer || uses == m_uses.end() || uses->second != 1
			|| node.data.function != consumer->data.function || node.data.region != consumer->data.region
			|| !node.data.variableTag.empty() || m_scheduled.contains(node.data.id)
			|| node.outputs.size() != 1 || output.data.effect
			|| std::ranges::any_of(node.inputs, [](const auto& input) { return input->data.effect; }))
			return false;
		switch (node.data.kind)
		{
		case ShaderNodeKind::Math:
		case ShaderNodeKind::VectorMath:
		case ShaderNodeKind::MatrixMath:
			// Calls that observe resources or derivatives retain their original evaluation point.
			return !node.data.operation.starts_with("image")
				&& !node.data.operation.starts_with("texture")
				&& !node.data.operation.starts_with("atomic")
				&& !node.data.operation.starts_with("dFdx")
				&& !node.data.operation.starts_with("dFdy")
				&& !node.data.operation.starts_with("fwidth");
		case ShaderNodeKind::Combine:
		case ShaderNodeKind::MakeStruct:
		case ShaderNodeKind::PickDimension:
		case ShaderNodeKind::BreakStruct:
		case ShaderNodeKind::ArrayConstruct:
			return true;
		default:
			return false;
		}
	}
	Json call(const std::string& name, const Json& arguments)
	{
		Json callee;
		if (name == "float" || name == "double" || name == "int" || name == "uint" || name == "bool"
			|| vectorSize(name) > 1 || isMatrix(name)) callee = wrap(Json{{"TypeSpecifier", typeSpecifier(name)}});
		else callee = wrap(Json{{"Expr", variable(name)}});
		return wrap(Json{{"FunCall", Json::array({callee, arguments})}});
	}
	Json input(const Node& owner, std::size_t index)
	{
		if (index >= owner.inputs.size()) throw std::invalid_argument("Missing input on " + owner.data.label);
		const auto& socket = owner.inputs[index];
		if (socket->incoming.from) return value(*socket->incoming.from, &owner);
		if (!socket->data.defaultValue.empty()) return literal(socket->data.type, socket->data.defaultValue);
		throw std::invalid_argument("Unconnected input " + owner.data.label + "." + socket->name);
	}
	Json inputById(const Node& owner, const std::string& id)
	{
		for (std::size_t i = 0; i < owner.inputs.size(); ++i)
			if (owner.inputs[i]->data.id == id) return input(owner, i);
		throw std::invalid_argument("Missing shader socket " + owner.data.id + "." + id);
	}
	void emitRegion(const std::string& id)
	{
		const auto region = std::find_if(m_graph.regions.begin(), m_graph.regions.end(), [&](const auto& item) {
			return item.function == m_function && item.id == id;
		});
		if (region == m_graph.regions.end()) throw std::invalid_argument("Missing ordered shader region " + id);
		for (const auto& statement : region->statements)
		{
			const auto* node = m_graph.Find(statement);
			if (!node) throw std::invalid_argument("Missing ordered shader statement " + statement);
			if (node->data.kind == ShaderNodeKind::IfElse) branch(statement);
			else if (node->data.kind == ShaderNodeKind::LoopBegin)
			{
				loop(statement);
				const auto zone = std::find_if(m_graph.loops.begin(), m_graph.loops.end(), [&](const auto& item) {
					return item.beginNode == statement;
				});
				if (zone == m_graph.loops.end()) throw std::invalid_argument("Unpaired ordered loop");
				emitRegion(zone->bodyRegion);
			}
			else if (node->data.kind == ShaderNodeKind::LoopContinue || node->data.kind == ShaderNodeKind::LoopBreak)
				loopExit(*node);
			else if (node->data.operation == "imageStore")
			{
				Json arguments = Json::array();
				for (std::size_t i = 0; i < node->inputs.size(); ++i)
					if (!node->inputs[i]->data.effect) arguments.push_back(input(*node, i));
				m_blocks[id].push_back(expressionStatement(call("imageStore", arguments)));
			}
			else if (node->data.kind == ShaderNodeKind::Effect && node->data.operation == "return")
			{
				Json result = nullptr;
				for (std::size_t i = 0; i < node->inputs.size(); ++i)
					if (!node->inputs[i]->data.effect) { result = input(*node, i); break; }
				m_blocks[id].push_back(wrap(Json{{"Jump", wrap(Json{{"Return", result}})}}));
			}
			else if (!node->outputs.empty()) value(*node->outputs.front());
		}
	}
	Json value(const Value& output, const Node* consumer = nullptr)
	{
		const auto& node = *output.owner;
		const auto key = node.data.id + ":" + output.data.id;
		if (m_values.contains(key)) return m_values.at(key);
		if (!m_building.insert(key).second) throw std::invalid_argument("Cyclic shader computation");
		Json expression;
		if (node.data.kind == ShaderNodeKind::LoopBegin || node.data.kind == ShaderNodeKind::LoopEnd)
		{
			const auto loop = std::find_if(m_graph.loops.begin(), m_graph.loops.end(), [&](const auto& item) {
				return item.beginNode == node.data.id || item.endNode == node.data.id;
			});
			if (loop == m_graph.loops.end()) throw std::invalid_argument("Unpaired loop boundary");
			const auto slot = std::find_if(loop->carried.begin(), loop->carried.end(), [&](const auto& item) {
				return item.beginOutput == output.data.id || item.endOutput == output.data.id;
			});
			if (slot == loop->carried.end()) throw std::invalid_argument("Unknown loop output slot");
			expression = variable(slot->name);
		}
		else if (node.data.kind == ShaderNodeKind::Input)
		{
			const auto& path = output.data.semantic;
			if (path.empty()) throw std::invalid_argument("Input socket has no source path");
			const auto split = path.find('.');
			expression = variable(path.substr(0, split));
			if (split != std::string::npos) expression = dot(expression, path.substr(split + 1));
		}
		else if (node.data.kind == ShaderNodeKind::Constant)
		{
			expression = literal(node.data.type, node.data.value);
			if (!node.data.variableTag.empty() && !m_inlineValues)
			{
				const auto name = valueName(node);
				m_blocks[node.data.region].push_back(declaration(node.data.type, name, expression));
				expression = variable(name);
			}
		}
		else if (node.data.kind == ShaderNodeKind::IfElse) expression = input(node, 0);
		else if (node.data.kind == ShaderNodeKind::Select && node.data.properties.contains("branch"))
		{
			branch(node.data.properties.at("branch"));
			expression = m_values.at(key);
		}
		else
		{
			if (node.data.kind == ShaderNodeKind::PickDimension || node.data.kind == ShaderNodeKind::BreakStruct)
				expression = dot(input(node, 0), node.data.kind == ShaderNodeKind::BreakStruct && !output.data.semantic.empty()
					? output.data.semantic : node.data.member);
			else if (node.data.kind == ShaderNodeKind::ArrayElement || node.data.kind == ShaderNodeKind::ArrayRead
				|| node.data.kind == ShaderNodeKind::BufferRead)
				expression = wrap(Json{{"Bracket", Json::array({input(node, 0), input(node, 1)})}});
			else if (node.data.kind == ShaderNodeKind::ArrayConstruct)
			{
				if (node.data.syntax.empty()) throw std::invalid_argument("Array constructor is missing its AST form");
				const auto syntax = Json::parse(node.data.syntax);
				const auto& constructor = content(syntax);
				if (!constructor.contains("FunCall")) throw std::invalid_argument("Invalid array constructor AST");
				Json arguments = Json::array();
				for (std::size_t i = 0; i < node.inputs.size(); ++i) arguments.push_back(input(node, i));
				expression = wrap(Json{{"FunCall", Json::array({constructor.at("FunCall").at(0), arguments})}});
			}
			else if (node.data.kind == ShaderNodeKind::ArrayUpdate)
			{
				const auto name = valueName(node);
				m_blocks[node.data.region].push_back(arrayDeclaration(output.data.type, name, input(node, 0)));
				m_blocks[node.data.region].push_back(assignment(
					wrap(Json{{"Bracket", Json::array({variable(name), input(node, 1)})}}), input(node, 2)));
				expression = variable(name);
			}
			else if (node.data.kind == ShaderNodeKind::ReplaceDimensions)
			{
				const auto base = input(node, 0), replacement = input(node, 1);
				const auto name = valueName(node);
				m_blocks[node.data.region].push_back(declaration(node.data.type, name, base));
				m_blocks[node.data.region].push_back(assignment(dot(variable(name), node.data.member), replacement));
				expression = variable(name);
			}
			else if (node.data.kind == ShaderNodeKind::Select)
			{
				// Newly authored Select is expression-scoped, retaining GLSL conditional evaluation.
				throw std::invalid_argument("Select requires an If / Else region");
			}
			else if (node.data.properties.contains("unary"))
				expression = wrap(Json{{"Unary", Json::array({wrap(node.data.operation), input(node, 0)})}});
			else if (node.data.properties.contains("call") || node.data.kind == ShaderNodeKind::Combine
				|| node.data.kind == ShaderNodeKind::MakeStruct || node.data.kind == ShaderNodeKind::FunctionCall
				|| node.data.kind == ShaderNodeKind::TextureSample)
			{
				Json arguments = Json::array();
				for (std::size_t i = 0; i < node.inputs.size(); ++i)
					if (!node.inputs[i]->data.effect) arguments.push_back(input(node, i));
				expression = call(node.data.operation, arguments);
			}
			else expression = wrap(Json{{"Binary", Json::array({wrap(binaryEnum(node.data.operation)), input(node, 0), input(node, 1)})}});
			if (node.data.kind != ShaderNodeKind::ReplaceDimensions && node.data.kind != ShaderNodeKind::ArrayUpdate
				&& !m_inlineValues && !canInline(output, consumer))
			{
				const auto name = valueName(node);
				m_blocks[node.data.region].push_back(output.data.type.find('[') == std::string::npos
					? declaration(output.data.type, name, expression) : arrayDeclaration(output.data.type, name, expression));
				expression = variable(name);
			}
		}
		m_building.erase(key);
		m_values[key] = expression;
		return expression;
	}
	void branch(const std::string& id)
	{
		if (m_branches.contains(id)) return;
		const auto* owner = m_graph.Find(id);
		if (!owner || owner->data.kind != ShaderNodeKind::IfElse) throw std::invalid_argument("Missing If / Else region");
		m_branches.insert(id);
		const auto condition = input(*owner, 0);
		const auto yesRegion = id + "/true", noRegion = id + "/false";
		if (!m_blocks.contains(yesRegion)) m_blocks[yesRegion] = Json::array();
		if (!m_blocks.contains(noRegion)) m_blocks[noRegion] = Json::array();
		std::vector<std::pair<std::string, const Node*>> results;
		for (const auto& result : m_graph.nodes)
		{
			if (result->data.function != m_function || !result->data.properties.contains("branch")
				|| result->data.properties.at("branch") != id) continue;
			const auto name = temporary();
			m_values[result->data.id + ":" + result->outputs.front()->data.id] = variable(name);
			m_blocks[owner->data.region].push_back(declaration(result->data.type, name));
			results.emplace_back(name, result.get());
		}
		if (m_ordered) { emitRegion(yesRegion); emitRegion(noRegion); }
		for (const auto& [name, result] : results)
		{
			m_blocks[yesRegion].push_back(assignment(variable(name), input(*result, 1)));
			m_blocks[noRegion].push_back(assignment(variable(name), input(*result, 2)));
		}
		m_blocks[owner->data.region].push_back(Json{{"__neurus_branch", id}, {"condition", condition}});
	}
	void loop(const std::string& id)
	{
		if (!m_loops.insert(id).second) return;
		const auto loop = std::find_if(m_graph.loops.begin(), m_graph.loops.end(), [&](const auto& item) {
			return item.beginNode == id;
		});
		if (loop == m_graph.loops.end()) throw std::invalid_argument("Unpaired loop boundary");
		const auto* begin = m_graph.Find(loop->beginNode);
		const auto* end = m_graph.Find(loop->endNode);
		if (!begin || !end || begin->data.syntax.empty()) throw std::invalid_argument("Incomplete loop zone");
		const auto stepSymbol = end->data.properties.at("stepSymbol");
		const auto inside = [&](std::string region) {
			while (!region.empty())
			{
				if (region == loop->headerRegion || region == loop->bodyRegion || region == loop->stepRegion)
					return true;
				const auto found = std::ranges::find_if(m_graph.regions, [&](const auto& item) {
					return item.function == m_function && item.id == region;
				});
				if (found == m_graph.regions.end()) break;
				region = found->parent;
			}
			return false;
		};
		// Values defined outside the zone must be declared before the loop, even
		// when their first consumer is nested inside a later iteration or branch.
		for (const auto& target : m_graph.nodes)
		{
			if (target->data.function != m_function || !inside(target->data.region)) continue;
			for (const auto& socket : target->inputs)
				if (const auto* source = socket->incoming.from;
					source && !source->data.effect && !inside(source->owner->data.region))
					value(*source);
		}
		for (const auto& slot : loop->carried)
			if (slot.name != stepSymbol && m_declaredSymbols.insert(slot.name).second)
				m_blocks[begin->data.region].push_back(slot.type.find('[') == std::string::npos
					? declaration(slot.type, slot.name, inputById(*begin, slot.beginInput))
					: arrayDeclaration(slot.type, slot.name, inputById(*begin, slot.beginInput)));
		Json statement = Json::parse(begin->data.syntax);
		auto& iteration = statement["content"]["Iteration"]["content"];
		if (!iteration.contains("For")) throw std::invalid_argument("Only for-loop zones can be lowered");
		auto& parts = iteration["For"];
		for (const auto& slot : loop->carried)
			if (slot.name == stepSymbol)
			{
				auto& init = parts[0]["content"]["Declaration"]["content"]["InitDeclaratorList"]["content"]["head"]["content"];
				init["initializer"] = wrap(Json{{"Simple", inputById(*begin, slot.beginInput)}});
			}
		m_inlineValues = true;
		const auto condition = inputById(*end, "condition");
		const auto step = inputById(*end, "step");
		m_inlineValues = false;
		parts[1]["content"]["condition"] = wrap(Json{{"Expr", condition}});
		parts[1]["content"]["post_expr"] = wrap(Json{{"Assignment", Json::array({variable(stepSymbol), wrap("Equal"), step})}});
		m_blocks[begin->data.region].push_back(Json{{"__neurus_loop", loop->id}, {"statement", statement}});
	}
	void loopExit(const Node& node)
	{
		auto region = node.data.region;
		for (;;)
		{
			if (std::ranges::any_of(m_graph.loops, [&](const auto& item) { return item.bodyRegion == region; })) break;
			const auto parent = std::find_if(m_graph.regions.begin(), m_graph.regions.end(), [&](const auto& item) {
				return item.id == region;
			});
			if (parent == m_graph.regions.end() || parent->parent == region) break;
			region = parent->parent;
		}
		const auto loop = std::find_if(m_graph.loops.begin(), m_graph.loops.end(), [&](const auto& item) {
			return item.bodyRegion == region;
		});
		if (loop == m_graph.loops.end()) throw std::invalid_argument("Loop exit is outside a loop zone");
		const auto* end = m_graph.Find(loop->endNode);
		const auto stepSymbol = end->data.properties.at("stepSymbol");
		for (const auto& slot : loop->carried)
			if (slot.name != stepSymbol)
				m_blocks[node.data.region].push_back(assignment(variable(slot.name), inputById(node, slot.id)));
		m_blocks[node.data.region].push_back(wrap(Json{{"Jump", wrap(node.data.kind == ShaderNodeKind::LoopContinue
			? Json("Continue") : Json("Break"))}}));
	}
	Json assemble(const std::string& region)
	{
		Json statements = Json::array();
		// Child assembly can materialize expressions in this region. Keep the
		// traversal stable while those declarations are appended.
		const Json ordered = m_blocks.at(region);
		for (const auto& item : ordered)
		{
			if (!item.is_object() || (!item.contains("__neurus_branch") && !item.contains("__neurus_loop")))
			{ statements.push_back(item); continue; }
			if (item.contains("__neurus_loop"))
			{
				const auto id = item.at("__neurus_loop").get<std::string>();
				const auto loop = std::find_if(m_graph.loops.begin(), m_graph.loops.end(), [&](const auto& entry) {
					return entry.id == id;
				});
				if (loop == m_graph.loops.end()) throw std::invalid_argument("Unknown loop zone");
				auto statement = item.at("statement");
				auto& body = statement["content"]["Iteration"]["content"]["For"][2];
				const auto* end = m_graph.Find(loop->endNode);
				Json updates = Json::array();
				for (const auto& slot : loop->carried)
					if (slot.name != end->data.properties.at("stepSymbol"))
						updates.push_back(assignment(variable(slot.name), inputById(*end, slot.endInput)));
				Json bodyStatements = assemble(loop->bodyRegion);
				for (auto& update : updates) bodyStatements.push_back(std::move(update));
				body = compoundStatement(bodyStatements);
				statements.push_back(std::move(statement));
				continue;
			}
			const auto id = item.at("__neurus_branch").get<std::string>();
			const auto yes = id + "/true", no = id + "/false";
			const auto rest = wrap(Json{{"Else", Json::array({compoundStatement(assemble(yes)), compoundStatement(assemble(no))})}});
			statements.push_back(wrap(Json{{"Selection", wrap(Json{{"cond", item.at("condition")}, {"rest", rest}})}}));
		}
		return statements;
	}

	const ShaderGraphData& m_graph;
	Json m_tree;
	std::map<std::string, Json> m_blocks, m_values;
	std::map<const Value*, std::size_t> m_uses;
	std::set<std::string> m_branches, m_loops, m_building, m_names;
	std::set<std::string> m_scheduled;
	std::set<std::string> m_declaredSymbols;
	std::string m_function;
	std::size_t m_counter = 0;
	bool m_inlineValues = false;
	bool m_ordered = false;
};
} // namespace

Json lowerGraph(const ShaderGraphData& graph) { return Lowerer(graph).Run(); }
} // namespace neurus::shader_graph
