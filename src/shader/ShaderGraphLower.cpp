#include "shader/ShaderGraphTranslationInternal.hpp"

#include <set>
#include <stdexcept>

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

class Lowerer
{
public:
	explicit Lowerer(const ShaderGraphData& graph) : m_graph(graph), m_tree(Json::parse(graph.sourceTree))
	{
		collectNames(m_tree);
	}
	Json Run()
	{
		for (const auto& function : m_graph.functions)
		{
			if (!function.editable) continue;
			m_function = function.id;
			m_values.clear(); m_blocks.clear(); m_branches.clear(); m_building.clear();
			m_blocks["root"] = Json::array();
			for (const auto& region : m_graph.regions)
				if (region.function == m_function) m_blocks[region.id] = Json::array();
			const auto order = m_graph.TopologicalSort();
			const Node* returnNode = nullptr;
			std::size_t returnIndex = 0;
			for (const auto* node : order)
			{
				if (node->data.function != m_function) continue;
				if (node->data.operation == "imageLoad" && !node->outputs.empty())
					value(*node->outputs.front());
				else if (node->data.kind == ShaderNodeKind::Effect && node->data.operation == "imageStore")
				{
					Json arguments = Json::array();
					for (std::size_t i = 0; i < node->inputs.size(); ++i)
						if (!node->inputs[i]->data.effect) arguments.push_back(input(*node, i));
					m_blocks[node->data.region].push_back(expressionStatement(call("imageStore", arguments)));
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
			definition["content"]["statement"] = compound(m_blocks.at("root"));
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
		do { name = "neurusValue" + std::to_string(m_counter++); } while (m_names.contains(name));
		m_names.insert(name); return name;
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
		if (socket->incoming.from) return value(*socket->incoming.from);
		if (!socket->data.defaultValue.empty()) return literal(socket->data.type, socket->data.defaultValue);
		throw std::invalid_argument("Unconnected input " + owner.data.label + "." + socket->name);
	}
	Json value(const Value& output)
	{
		const auto& node = *output.owner;
		const auto key = node.data.id + ":" + output.data.id;
		if (m_values.contains(key)) return m_values.at(key);
		if (!m_building.insert(key).second) throw std::invalid_argument("Cyclic shader computation");
		Json expression;
		if (node.data.kind == ShaderNodeKind::Input)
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
			if (node.data.properties.contains("named"))
			{
				const auto name = temporary();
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
			else if (node.data.kind == ShaderNodeKind::ArrayElement)
				expression = wrap(Json{{"Bracket", Json::array({input(node, 0), input(node, 1)})}});
			else if (node.data.kind == ShaderNodeKind::ReplaceDimensions)
			{
				const auto base = input(node, 0), replacement = input(node, 1);
				const auto name = temporary();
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
			if (node.data.kind != ShaderNodeKind::ReplaceDimensions)
			{
				const auto name = temporary();
				m_blocks[node.data.region].push_back(declaration(output.data.type, name, expression));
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
		for (const auto& result : m_graph.nodes)
		{
			if (result->data.function != m_function || !result->data.properties.contains("branch")
				|| result->data.properties.at("branch") != id) continue;
			const auto name = temporary();
			m_values[result->data.id + ":" + result->outputs.front()->data.id] = variable(name);
			m_blocks[owner->data.region].push_back(declaration(result->data.type, name));
			const auto yes = input(*result, 1), no = input(*result, 2);
			m_blocks[yesRegion].push_back(assignment(variable(name), yes));
			m_blocks[noRegion].push_back(assignment(variable(name), no));
		}
		const auto rest = wrap(Json{{"Else", Json::array({compoundStatement(m_blocks[yesRegion]), compoundStatement(m_blocks[noRegion])})}});
		m_blocks[owner->data.region].push_back(wrap(Json{{"Selection", wrap(Json{{"cond", condition}, {"rest", rest}})}}));
	}

	const ShaderGraphData& m_graph;
	Json m_tree;
	std::map<std::string, Json> m_blocks, m_values;
	std::set<std::string> m_branches, m_building, m_names;
	std::string m_function;
	std::size_t m_counter = 0;
};
} // namespace

Json lowerGraph(const ShaderGraphData& graph) { return Lowerer(graph).Run(); }
} // namespace neurus::shader_graph
