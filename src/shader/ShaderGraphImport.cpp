#include "shader/ShaderGraphTranslationInternal.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace neurus::shader_graph {
namespace {
struct Symbol
{
	std::string name, type, storage, identity;
	Json initializer;
	Value* value = nullptr;
	bool global = false, output = false;
};

bool containsWord(const Json& value, const std::string& word)
{
	if (value.is_string()) return value == word;
	if (value.is_object())
		for (auto it = value.begin(); it != value.end(); ++it)
			if (it.key() == word || containsWord(it.value(), word)) return true;
	if (value.is_array()) for (const auto& child : value) if (containsWord(child, word)) return true;
	return false;
}

int layoutValue(const Json& value, const std::string& name)
{
	const auto& item = content(value);
	if (item.is_object() && item.contains("Identifier"))
	{
		const auto& pair = item.at("Identifier");
		if (pair.is_array() && identifier(pair.at(0)) == name && pair.size() > 1)
		{
			const auto& expression = content(pair.at(1));
			if (expression.contains("IntConst")) return expression.at("IntConst").get<int>();
			if (expression.contains("UIntConst")) return expression.at("UIntConst").get<int>();
		}
	}
	if (value.is_structured())
		for (const auto& child : value)
		{
			const int result = layoutValue(child, name);
			if (result >= 0) return result;
		}
	return -1;
}

std::string storage(const Json& qualifier)
{
	if (containsWord(qualifier, "push_constant")) return "Push Constants";
	if (containsWord(qualifier, "Buffer")) return "Storage Buffer";
	if (containsWord(qualifier, "Uniform")) return "Uniform";
	if (containsWord(qualifier, "Out")) return "Output";
	if (containsWord(qualifier, "In")) return "Input";
	if (containsWord(qualifier, "Const")) return "Constant";
	return "Global";
}

class Importer
{
public:
	explicit Importer(const ShaderAST& ast, ShaderType stage)
		: m_tree(Json::parse(ast.tree)), m_graph(std::make_shared<ShaderGraphData>())
	{
		m_graph->sourceTree = ast.tree;
		m_graph->stage = stage;
	}

	std::shared_ptr<ShaderGraphData> Run()
	{
		std::map<std::string, std::size_t> definitions;
		for (std::size_t i = 0; i < m_tree.size(); ++i)
		{
			const auto& item = content(m_tree[i]);
			if (item.contains("Declaration")) globalDeclaration(item.at("Declaration"), "/" + std::to_string(i));
			if (item.contains("FunctionDefinition"))
			{
				const auto name = identifier(content(content(item.at("FunctionDefinition")).at("prototype")).at("name"));
				++m_functionCounts[name];
				definitions[name] = i;
			}
		}
		std::vector<int> visited(m_tree.size());
		const auto process = [&](auto&& self, std::size_t index) -> void {
			if (visited[index]) return;
			visited[index] = 1;
			const auto& definition = content(content(m_tree[index]).at("FunctionDefinition"));
			std::set<std::string> calls;
			const auto collect = [&](auto&& scan, const Json& value) -> void {
				if (value.is_object() && value.contains("FunCall"))
				{
					try { calls.insert(callee(value.at("FunCall").at(0))); }
					catch (const std::exception&) { /* The regular importer reports unsupported calls. */ }
				}
				if (value.is_structured()) for (const auto& child : value) scan(scan, child);
			};
			collect(collect, definition.at("statement"));
			for (const auto& name : calls)
				if (const auto found = definitions.find(name); found != definitions.end() && m_functionCounts[name] == 1)
					self(self, found->second);
			function(content(m_tree[index]).at("FunctionDefinition"), index);
		};
		for (std::size_t i = 0; i < m_tree.size(); ++i)
		{
			const auto& item = content(m_tree[i]);
			if (item.contains("FunctionDefinition")) process(process, i);
		}
		std::stable_sort(m_graph->functions.begin(), m_graph->functions.end(), [](const auto& a, const auto& b) {
			return std::stoull(a.sourcePath.substr(1)) < std::stoull(b.sourcePath.substr(1));
		});
		m_graph->GroupTerminals();
		std::vector<Node*> inlineLiterals;
		for (const auto& entry : m_graph->nodes)
		{
			auto* constant = entry.get();
			if (constant->data.kind != ShaderNodeKind::Constant || constant->data.properties.contains("named")) continue;
			for (const auto& output : constant->outputs)
			{
				const auto targets = output->targets;
				for (auto* target : targets)
				{
					target->data.defaultValue = constant->data.value;
					m_graph->Disconnect(output.get(), target);
				}
			}
			inlineLiterals.push_back(constant);
		}
		for (auto* constant : inlineLiterals) m_graph->RemoveNode(constant);
		return m_graph;
	}

private:
	Node* node(ShaderNodeKind kind, const std::string& operation, const std::string& type,
	           const std::string& path)
	{
		ShaderComputationNode data;
		data.id = "n" + std::to_string(m_graph->nextId++);
		data.function = m_function;
		data.region = m_region;
		data.kind = kind;
		data.operation = operation;
		data.label = ShaderNodeKindName(kind) + (operation.empty() ? "" : ": " + operation);
		data.type = type;
		data.sourcePath = path;
		return m_graph->AddNode(data.id, std::move(data));
	}
	Value* result(Node* owner, const std::string& type, const std::string& name = "Value")
	{
		auto* output = owner->AddOutput(name);
		output->data = {"value", type, {}, {}, false};
		return output;
	}
	void input(Node* owner, Value* value, const std::string& name)
	{
		if (!value) throw std::invalid_argument("Read of a value before assignment");
		auto* socket = owner->AddInput(name);
		socket->data = {"input" + std::to_string(owner->inputs.size() - 1), value->data.type, name, {}, false};
		if (!m_graph->Connect(value, socket)) throw std::invalid_argument("Invalid computation dependency");
	}
	Value* convert(Value* value, const std::string& type, const std::string& path)
	{
		if (value->data.type == type) return value;
		if (!assignable(value->data.type, type)) throw std::invalid_argument("Incompatible value conversion");
		auto* owner = node(ShaderNodeKind::Combine, type, type, path);
		owner->data.properties["call"] = "true";
		input(owner, value, "Value");
		return result(owner, type);
	}
	void markNamed(Value* value, const std::string& name)
	{
		if (value->owner->data.kind == ShaderNodeKind::Constant)
			value->owner->data.properties["named"] = name;
	}
	void fields(const Json& list, const std::string& name)
	{
		std::vector<std::pair<std::string, std::string>> members;
		for (const auto& item : list)
		{
			const auto& field = content(item);
			registerStruct(field.at("ty"));
			const auto type = typeName(field.at("ty"));
			for (const auto& declarator : field.at("identifiers"))
			{
				const auto& value = content(declarator);
				std::string memberType = type;
				if (!value.value("array_spec", Json{}).is_null()) memberType += "[]";
				members.emplace_back(identifier(value.at("ident")), memberType);
			}
		}
		m_structs[name] = std::move(members);
	}
	void registerStruct(const Json& specifier)
	{
		const auto& spec = content(specifier);
		if (!spec.is_object()) return;
		if (spec.contains("ty")) { registerStruct(spec.at("ty")); return; }
		if (!spec.contains("Struct")) return;
		const auto& structure = content(spec.at("Struct"));
		const auto name = identifier(structure.value("name", Json{}));
		if (!name.empty()) fields(structure.at("fields"), name);
	}
	void addDeclaration(const std::string& name, std::string type, const Json& qualifier,
	                    const Json& initializer, const std::string& path, bool block = false)
	{
		if (name.empty()) return;
		const auto rawMode = storage(qualifier);
		const auto mode = block && rawMode == "Uniform" ? "Uniform Buffer" : rawMode;
		m_globals[name] = {name, type, mode, path + ":" + name, initializer, nullptr, true, mode == "Output"};
		ShaderGraphDeclaration declaration;
		declaration.id = path + ":" + name;
		declaration.name = name;
		declaration.type = type;
		declaration.storage = mode;
		declaration.instance = name;
		declaration.set = layoutValue(qualifier, "set");
		declaration.binding = layoutValue(qualifier, "binding");
		declaration.location = layoutValue(qualifier, "location");
		if (m_structs.contains(type)) declaration.fields = m_structs.at(type);
		m_graph->declarations.push_back(std::move(declaration));
	}
	void globalDeclaration(const Json& declaration, const std::string& path)
	{
		const auto& value = content(declaration);
		if (value.contains("Block"))
		{
			const auto& block = content(value.at("Block"));
			const auto name = identifier(block.at("name"));
			fields(block.at("fields"), name);
			const auto instance = content(block.value("identifier", Json{}));
			const auto instanceName = instance.is_object() ? identifier(instance.value("ident", Json{})) : std::string{};
			if (!instanceName.empty()) addDeclaration(instanceName, name, block.at("qualifier"), {}, path, true);
			else for (const auto& [field, type] : m_structs.at(name))
				addDeclaration(field, type, block.at("qualifier"), {}, path, true);
			return;
		}
		if (!value.contains("InitDeclaratorList")) return;
		const auto& list = content(value.at("InitDeclaratorList"));
		const auto& head = content(list.at("head"));
		registerStruct(head.at("ty"));
		const auto type = typeName(head.at("ty"));
		const auto qualifier = content(head.at("ty")).value("qualifier", Json{});
		const auto name = identifier(head.value("name", Json{}));
		auto declaredType = type;
		if (!head.value("array_specifier", Json{}).is_null()) declaredType += "[]";
		addDeclaration(name, declaredType, qualifier, head.value("initializer", Json{}), path);
		if (name.empty() && m_structs.contains(type))
			m_graph->declarations.push_back({path, type, type, "Struct", {}, -1, -1, -1, m_structs.at(type)});
		for (const auto& tail : list.at("tail"))
		{
			const auto& item = content(tail);
			const auto& ident = content(item.at("ident"));
			addDeclaration(identifier(ident.at("ident")), type, qualifier, item.value("initializer", Json{}), path);
		}
	}
	std::string memberType(const std::string& type, const std::string& field) const
	{
		const auto structure = m_structs.find(type);
		if (structure != m_structs.end())
			for (const auto& [name, memberType] : structure->second) if (name == field) return memberType;
		throw std::invalid_argument("Unknown struct member " + type + "." + field);
	}
	Node* source(Symbol& symbol)
	{
		const auto key = symbol.identity;
		if (m_sources.contains(key)) return m_sources.at(key);
		if (symbol.output) throw std::invalid_argument("Read of output before assignment: " + symbol.name);
		if (symbol.storage == "Global" || symbol.storage == "Storage Buffer")
			throw std::invalid_argument("Mutable global requires ordered memory analysis: " + symbol.name);
		auto* owner = node(ShaderNodeKind::Input, symbol.storage, symbol.type, symbol.identity);
		owner->data.region = "root";
		owner->data.label = symbol.storage + ": " + symbol.name;
		owner->data.properties["symbol"] = symbol.name;
		owner->data.properties["storage"] = symbol.storage;
		owner->data.syntax = variable(symbol.name).dump();
		auto* value = result(owner, symbol.type);
		value->data.semantic = "value";
		value->data.sourceStorage = owner->data.properties.at("storage");
		value->data.sourceDeclaration = symbol.identity;
		if (m_structs.contains(symbol.type)) addFields(owner, symbol.type, {});
		m_sources[key] = owner;
		return owner;
	}
	void addFields(Node* owner, const std::string& type, const std::string& prefix)
	{
		for (const auto& [field, fieldType] : m_structs.at(type))
		{
			const auto path = prefix.empty() ? field : prefix + "." + field;
			auto* output = owner->AddOutput(path);
			output->data = {"field:" + path, fieldType, path, {}, false};
			output->data.sourceStorage = owner->data.properties.at("storage");
			output->data.sourceDeclaration = owner->data.sourcePath;
			if (m_structs.contains(fieldType)) addFields(owner, fieldType, path);
		}
	}
	Value* read(const std::string& name, const std::string& path)
	{
		if (!m_symbols.contains(name))
		{
			static const std::map<std::string, std::string> builtins{{"gl_VertexIndex", "int"}, {"gl_InstanceIndex", "int"},
				{"gl_FragCoord", "vec4"}, {"gl_FrontFacing", "bool"}, {"gl_PointCoord", "vec2"},
				{"gl_GlobalInvocationID", "uvec3"}, {"gl_LocalInvocationID", "uvec3"},
				{"gl_WorkGroupID", "uvec3"}, {"gl_NumWorkGroups", "uvec3"}, {"gl_WorkGroupSize", "uvec3"},
				{"gl_LocalInvocationIndex", "uint"}};
			if (!builtins.contains(name)) throw std::invalid_argument("Unresolved value: " + name);
			m_symbols[name] = {name, builtins.at(name), "Built-in", name, {}, nullptr, true, false};
		}
		auto& symbol = m_symbols.at(name);
		if (symbol.value) return symbol.value;
		if (!symbol.initializer.is_null())
		{
			const auto initializer = symbol.initializer;
			symbol.initializer = nullptr;
			auto* value = expression(content(initializer).at("Simple"), path + "/initializer");
			markNamed(value, name);
			symbol.value = convert(value, symbol.type, path);
			return symbol.value;
		}
		if (!symbol.global) throw std::invalid_argument("Read before assignment: " + name);
		return source(symbol)->outputs.front().get();
	}
	Value* expression(const Json& expression, const std::string& path)
	{
		const auto& value = content(expression);
		if (!value.is_object() || value.size() != 1) throw std::invalid_argument("Invalid expression AST");
		const auto kind = value.begin().key();
		const auto& item = value.begin().value();
		if (kind == "Variable") return read(identifier(item), path);
		static const std::map<std::string, std::string> literals{{"IntConst", "int"}, {"UIntConst", "uint"},
			{"BoolConst", "bool"}, {"FloatConst", "float"}, {"DoubleConst", "double"}};
		if (literals.contains(kind))
		{
			auto* owner = node(ShaderNodeKind::Constant, {}, literals.at(kind), path);
			owner->data.value = item.dump();
			owner->data.label = owner->data.value;
			return result(owner, owner->data.type);
		}
		if (kind == "Dot")
		{
			auto* base = this->expression(item.at(0), path + "/base");
			const auto field = identifier(item.at(1));
			if (vectorSize(base->data.type) > 1)
			{
				const auto type = swizzleType(base->data.type, field);
				auto* owner = node(ShaderNodeKind::PickDimension, "Pick Dimension", type, path);
				owner->data.member = field;
				input(owner, base, "Vector");
				return result(owner, type);
			}
			const auto type = memberType(base->data.type, field);
			if (base->owner->data.kind == ShaderNodeKind::Input)
			{
				const auto prefix = base->data.semantic == "value" ? "" : base->data.semantic + ".";
				for (const auto& output : base->owner->outputs)
					if (output->data.semantic == prefix + field) return output.get();
			}
			auto* owner = node(ShaderNodeKind::BreakStruct, "Break Struct", type, path);
			owner->data.member = field;
			input(owner, base, "Struct");
			auto* output = result(owner, type, field); output->data.semantic = field;
			return output;
		}
		if (kind == "Binary")
		{
			const auto operation = binaryName(identifier(item.at(0)));
			auto* a = this->expression(item.at(1), path + "/left");
			if (operation == "And" || operation == "Or")
			{
				if (a->data.type != "bool") throw std::invalid_argument("Short-circuit operand must be bool");
				// Keep the RHS in a conditional region; GLSL boolean operators short circuit.
				const auto parent = m_region;
				auto* branch = node(ShaderNodeKind::IfElse, "If / Else", "bool", path);
				input(branch, a, "Condition");
				auto* condition = result(branch, "bool");
				m_region = branch->data.id + "/" + (operation == "And" ? "true" : "false");
				m_graph->regions.push_back({m_region, parent, m_function, branch->data.id, operation == "And"});
				auto* b = this->expression(item.at(2), path + "/right");
				if (b->data.type != "bool") throw std::invalid_argument("Short-circuit operand must be bool");
				m_region = parent;
				auto* fixed = node(ShaderNodeKind::Constant, {}, "bool", path);
				fixed->data.value = operation == "And" ? "false" : "true";
				auto* other = result(fixed, "bool");
				return merge(branch, condition, operation == "And" ? b : other,
					operation == "And" ? other : b, path);
			}
			auto* b = this->expression(item.at(2), path + "/right");
			const auto type = binaryType(operation, a->data.type, b->data.type);
			auto* owner = node(isMatrix(a->data.type) || isMatrix(b->data.type) ? ShaderNodeKind::MatrixMath
				: vectorSize(type) > 1 ? ShaderNodeKind::VectorMath : ShaderNodeKind::Math, operation, type, path);
			input(owner, a, "A"); input(owner, b, "B");
			return result(owner, type);
		}
		if (kind == "Unary")
		{
			const auto operation = identifier(item.at(0));
			if (operation == "Inc" || operation == "Dec") throw std::invalid_argument("Increment requires explicit mutation flow");
			auto* operand = this->expression(item.at(1), path + "/operand");
			if (operation == "Not" && operand->data.type != "bool") throw std::invalid_argument("Logical not requires bool");
			auto* owner = node(ShaderNodeKind::Math, operation, operand->data.type, path);
			owner->data.properties["unary"] = "true";
			input(owner, operand, "Value"); return result(owner, operand->data.type);
		}
		if (kind == "Ternary")
		{
			auto* a = this->expression(item.at(0), path + "/condition");
			if (a->data.type != "bool") throw std::invalid_argument("Conditional expression requires bool");
			auto* branch = node(ShaderNodeKind::IfElse, "If / Else", "bool", path);
			input(branch, a, "Condition");
			auto* condition = result(branch, "bool");
			const auto parent = m_region;
			m_region = branch->data.id + "/true";
			m_graph->regions.push_back({m_region, parent, m_function, branch->data.id, true});
			auto* yes = this->expression(item.at(1), path + "/true");
			m_region = branch->data.id + "/false";
			m_graph->regions.push_back({m_region, parent, m_function, branch->data.id, false});
			auto* no = this->expression(item.at(2), path + "/false");
			m_region = parent;
			return merge(branch, condition, yes, no, path);
		}
		if (kind == "Bracket")
		{
			auto* base = this->expression(item.at(0), path + "/base");
			auto* index = this->expression(item.at(1), path + "/index");
			auto type = base->data.type;
			if (type.ends_with("[]")) type.resize(type.size() - 2);
			else if (vectorSize(type) > 1) type = scalarType(type);
			else if (isMatrix(type)) type = vectorType(type.starts_with('d') ? "double" : "float", type.back() - '0');
			else throw std::invalid_argument("Indexing requires an array, vector or matrix");
			auto* owner = node(ShaderNodeKind::ArrayElement, "Array Element", type, path);
			input(owner, base, "Array"); input(owner, index, "Index");
			return result(owner, type);
		}
		if (kind == "FunCall") return call(item, path);
		if (kind == "Assignment") throw std::invalid_argument("Assignment inside an expression requires Code mode");
		throw std::invalid_argument("Expression requires Code mode: " + kind);
	}
	std::string callee(const Json& fun)
	{
		const auto& name = content(fun);
		if (name.contains("TypeSpecifier")) return typeName(name.at("TypeSpecifier"));
		if (name.contains("Expr"))
		{
			const auto& expression = content(name.at("Expr"));
			if (expression.contains("Variable")) return identifier(expression.at("Variable"));
		}
		throw std::invalid_argument("Unsupported function identifier");
	}
	Value* call(const Json& item, const std::string& path)
	{
		const auto name = callee(item.at(0));
		if (name == "imageStore") throw std::invalid_argument("imageStore must be an effect statement");
		std::vector<Value*> arguments;
		std::vector<std::string> types;
		for (std::size_t i = 0; i < item.at(1).size(); ++i)
		{
			auto* argument = expression(item.at(1)[i], path + "/argument" + std::to_string(i));
			arguments.push_back(argument); types.push_back(argument->data.type);
		}
		std::string type;
		if (m_structs.contains(name)) type = name;
		else if (m_pureFunctions.contains(name)) type = m_pureFunctions.at(name);
		else type = callType(name, types);
		ShaderNodeKind kind = ShaderNodeKind::Math;
		if (m_structs.contains(name)) kind = ShaderNodeKind::MakeStruct;
		else if (name == type) kind = ShaderNodeKind::Combine;
		else if (name.starts_with("texture") || name == "texelFetch")
		{
			if (m_wroteResource) throw std::invalid_argument("Resource read after a write requires ordered memory analysis");
			kind = ShaderNodeKind::TextureSample;
		}
		else if (m_pureFunctions.contains(name)) kind = ShaderNodeKind::FunctionCall;
		else if (name == "normalize" || name == "dot" || name == "cross" || name == "length"
			|| name == "reflect" || name == "refract" || name == "distance") kind = ShaderNodeKind::VectorMath;
		else if (isMatrix(type)) kind = ShaderNodeKind::MatrixMath;
		auto* owner = node(kind, name, type, path);
		owner->data.properties["call"] = "true";
		for (std::size_t i = 0; i < arguments.size(); ++i) input(owner, arguments[i], "Argument " + std::to_string(i + 1));
		if (name != "imageLoad") return result(owner, type);
		if (m_region != "root") throw std::invalid_argument("Conditional resource reads require Code mode");
		if (m_effect)
		{
			input(owner, m_effect, "After"); owner->inputs.back()->data.effect = true;
		}
		auto* value = result(owner, type);
		m_effect = result(owner, "effect", "Then");
		m_effect->data.id = "effect"; m_effect->data.effect = true;
		return value;
	}
	Value* assignment(const Json& item, const std::string& path)
	{
		const auto& destination = content(item.at(0));
		const auto operation = identifier(item.at(1));
		auto* value = expression(item.at(2), path + "/value");
		std::string name, mask;
		if (destination.contains("Variable")) name = identifier(destination.at("Variable"));
		else if (destination.contains("Dot"))
		{
			const auto& dot = destination.at("Dot");
			const auto& root = content(dot.at(0));
			if (!root.contains("Variable")) throw std::invalid_argument("Nested writable access requires Code mode");
			name = identifier(root.at("Variable")); mask = identifier(dot.at(1));
		}
		else throw std::invalid_argument("Indexed write requires ordered memory analysis");
		if (!m_symbols.contains(name))
		{
			if (name == "gl_Position") m_symbols[name] = {name, "vec4", "Output", name, {}, nullptr, true, true};
			else if (name == "gl_FragDepth" || name == "gl_PointSize")
				m_symbols[name] = {name, "float", "Output", name, {}, nullptr, true, true};
			else throw std::invalid_argument("Assignment to unresolved variable " + name);
		}
		auto& symbol = m_symbols.at(name);
		if (symbol.global && !symbol.output) throw std::invalid_argument("Assignment to shared state requires ordered memory analysis");
		if (operation != "Equal")
		{
			const auto name = binaryName(operation == "And" ? "BitAnd" : operation == "Or" ? "BitOr"
				: operation == "Xor" ? "BitXor" : operation);
			auto* old = expression(item.at(0), path + "/previous");
			const auto type = binaryType(name, old->data.type, value->data.type);
			auto* owner = node(vectorSize(type) > 1 ? ShaderNodeKind::VectorMath : ShaderNodeKind::Math, name, type, path);
			input(owner, old, "A"); input(owner, value, "B"); value = result(owner, type);
		}
		if (!mask.empty())
		{
			auto* old = read(name, path);
			const auto selected = swizzleType(old->data.type, mask, true);
			if (!assignable(value->data.type, selected)) throw std::invalid_argument("Writable dimensions have incompatible types");
			auto* owner = node(ShaderNodeKind::ReplaceDimensions, "Replace Dimensions", old->data.type, path);
			owner->data.member = mask;
			input(owner, old, "Vector"); input(owner, value, "Replacement"); value = result(owner, old->data.type);
		}
		if (!assignable(value->data.type, symbol.type)) throw std::invalid_argument("Assignment changes declared type of " + name);
		if (!symbol.global && mask.empty()) markNamed(value, name);
		symbol.value = convert(value, symbol.type, path);
		return symbol.value;
	}
	Value* merge(Node* branch, Value* condition, Value* yes, Value* no, const std::string& path)
	{
		if (!yes || !no) throw std::invalid_argument("Branch leaves a value undefined");
		if (!assignable(yes->data.type, no->data.type) && !assignable(no->data.type, yes->data.type))
			throw std::invalid_argument("Branch result types differ");
		const auto type = assignable(yes->data.type, no->data.type) ? no->data.type : yes->data.type;
		const auto parent = m_region;
		m_region = branch->data.id + "/true"; yes = convert(yes, type, path);
		m_region = branch->data.id + "/false"; no = convert(no, type, path);
		m_region = parent;
		auto* owner = node(ShaderNodeKind::Select, "If Result", type, path);
		owner->data.properties["branch"] = branch->data.id;
		input(owner, condition, "Condition"); input(owner, yes, "True"); input(owner, no, "False");
		return result(owner, type);
	}
	void localDeclaration(const Json& declaration, const std::string& path)
	{
		const auto& decl = content(declaration);
		if (!decl.contains("InitDeclaratorList")) throw std::invalid_argument("Unsupported local declaration");
		const auto& list = content(decl.at("InitDeclaratorList"));
		const auto& head = content(list.at("head"));
		const auto type = typeName(head.at("ty"));
		const auto qualifier = content(head.at("ty")).value("qualifier", Json{});
		if (containsWord(qualifier, "Precise") || containsWord(qualifier, "Precision"))
			throw std::invalid_argument("Precision-qualified local values require Code mode");
		const auto add = [&](const std::string& name, const Json& initializer, const Json& array) {
			if (!array.is_null()) throw std::invalid_argument("Local arrays require Code mode");
			Value* value = nullptr;
			if (!initializer.is_null())
			{
				const auto& init = content(initializer);
				if (!init.contains("Simple")) throw std::invalid_argument("Aggregate initializer requires Code mode");
				value = expression(init.at("Simple"), path + "/initializer");
				if (!assignable(value->data.type, type)) throw std::invalid_argument("Initializer type differs from declaration");
				markNamed(value, name);
				value = convert(value, type, path);
			}
			m_symbols[name] = {name, type, "Local", path + ":" + name, {}, value, false, false};
		};
		add(identifier(head.at("name")), head.value("initializer", Json{}), head.value("array_specifier", Json{}));
		for (const auto& element : list.at("tail"))
		{
			const auto& tail = content(element);
			const auto& ident = content(tail.at("ident"));
			add(identifier(ident.at("ident")), tail.value("initializer", Json{}), ident.value("array_spec", Json{}));
		}
	}
	void block(const Json& block, const std::string& path, bool scoped)
	{
		const auto before = m_symbols;
		const auto& statements = content(block).at("statement_list");
		for (std::size_t i = 0; i < statements.size(); ++i)
		{
			if (m_returned) throw std::invalid_argument("Statements after a return require Code mode");
			statement(statements[i], path + "/statement" + std::to_string(i));
		}
		if (scoped)
		{
			for (auto it = m_symbols.begin(); it != m_symbols.end();)
			{
				if (!before.contains(it->first)) it = m_symbols.erase(it);
				else { if (before.at(it->first).identity != it->second.identity) it->second = before.at(it->first); ++it; }
			}
		}
	}
	void statement(const Json& statement, const std::string& path)
	{
		const auto& value = content(statement);
		if (value.contains("Compound")) { block(value.at("Compound"), path, true); return; }
		if (value.contains("Declaration")) { localDeclaration(value.at("Declaration"), path); return; }
		if (value.contains("Expression"))
		{
			const auto& expressionNode = content(value.at("Expression"));
			if (expressionNode.is_null()) return;
			const auto& expression = content(expressionNode);
			if (expression.contains("Assignment")) { assignment(expression.at("Assignment"), path); return; }
			if (expression.contains("FunCall") && callee(expression.at("FunCall").at(0)) == "imageStore")
			{
				if (m_region != "root") throw std::invalid_argument("Conditional resource writes require Code mode");
				auto* owner = node(ShaderNodeKind::Output, "imageStore", "void", path);
				const auto& arguments = expression.at("FunCall").at(1);
				for (std::size_t i = 0; i < arguments.size(); ++i)
					input(owner, this->expression(arguments[i], path + "/argument" + std::to_string(i)),
						i == 0 ? "Image" : i == 1 ? "Coordinate" : "Value");
				owner->data.properties["order"] = std::to_string(m_effectOrder++);
				if (m_effect)
				{
					input(owner, m_effect, "After"); owner->inputs.back()->data.effect = true;
				}
				m_effect = result(owner, "effect", "Then"); m_effect->data.effect = true;
				m_wroteResource = true;
				return;
			}
			this->expression(expressionNode, path); return;
		}
		if (value.contains("Selection"))
		{
			const auto& selection = content(value.at("Selection"));
			auto* conditionValue = expression(selection.at("cond"), path + "/condition");
			if (conditionValue->data.type != "bool") throw std::invalid_argument("If condition must be bool");
			auto* branch = node(ShaderNodeKind::IfElse, "If / Else", "bool", path);
			input(branch, conditionValue, "Condition"); auto* condition = result(branch, "bool");
			const auto parent = m_region;
			const auto before = m_symbols;
			const auto& rest = content(selection.at("rest"));
			m_region = branch->data.id + "/true";
			m_graph->regions.push_back({m_region, parent, m_function, branch->data.id, true});
			this->statement(rest.contains("Else") ? rest.at("Else").at(0) : rest.at("Statement"), path + "/true");
			if (m_returned) throw std::invalid_argument("Conditional early return requires Code mode");
			const auto yes = m_symbols;
			m_symbols = before;
			m_region = branch->data.id + "/false";
			m_graph->regions.push_back({m_region, parent, m_function, branch->data.id, false});
			if (rest.contains("Else")) this->statement(rest.at("Else").at(1), path + "/false");
			if (m_returned) throw std::invalid_argument("Conditional early return requires Code mode");
			const auto no = m_symbols;
			m_symbols = before; m_region = parent;
			for (auto& [name, symbol] : m_symbols)
			{
				const auto* a = yes.contains(name) ? &yes.at(name) : nullptr;
				const auto* b = no.contains(name) ? &no.at(name) : nullptr;
				if (a && b && a->value != b->value) symbol.value = merge(branch, condition, a->value, b->value, path);
				else if (a) symbol.value = a->value;
			}
			return;
		}
		if (value.contains("Jump"))
		{
			const auto& jump = content(value.at("Jump"));
			if (jump.is_object() && jump.contains("Return"))
			{
				if (!jump.at("Return").is_null())
				{
					auto* resultValue = expression(jump.at("Return"), path + "/return");
					auto* owner = node(ShaderNodeKind::Output, "Return", resultValue->data.type, path);
					input(owner, resultValue, "Value");
				}
				m_returned = true; return;
			}
		}
		throw std::invalid_argument("Control flow requires Code mode");
	}
	void function(const Json& function, std::size_t index)
	{
		const auto& body = content(function);
		const auto& prototype = content(body.at("prototype"));
		const auto name = identifier(prototype.at("name"));
		const auto path = "/" + std::to_string(index) + "/content/FunctionDefinition";
		m_function = name + "(";
		for (const auto& parameter : prototype.at("parameters"))
		{
			const auto& item = content(parameter);
			if (item.contains("Named")) m_function += typeName(content(item.at("Named").at(1)).at("ty")) + ",";
			else m_function += "?";
		}
		m_function += ")";
		ShaderGraphFunction info{m_function, name, typeName(prototype.at("ty")), path};
		const auto start = m_graph->nodes.size(), regionStart = m_graph->regions.size();
		m_symbols = m_globals; m_sources.clear(); m_region = "root"; m_returned = false;
		m_effect = nullptr; m_effectOrder = 0; m_wroteResource = false;
		if (m_graph->stage == ShaderType::VERTEX)
		{
			m_symbols["gl_Position"] = {"gl_Position", "vec4", "Output", "gl_Position", {}, nullptr, true, true};
			m_symbols["gl_PointSize"] = {"gl_PointSize", "float", "Output", "gl_PointSize", {}, nullptr, true, true};
		}
		if (m_graph->stage == ShaderType::FRAGMENT)
			m_symbols["gl_FragDepth"] = {"gl_FragDepth", "float", "Output", "gl_FragDepth", {}, nullptr, true, true};
		try
		{
			for (const auto& parameter : prototype.at("parameters"))
			{
				const auto& item = content(parameter);
				if (!item.contains("Named"))
				{
					if (containsWord(item, "Void")) continue;
					throw std::invalid_argument("Unnamed function parameter");
				}
				const auto& named = item.at("Named");
				if (containsWord(named.at(0), "Out") || containsWord(named.at(0), "InOut"))
					throw std::invalid_argument("out/inout function parameters require explicit call effects");
				const auto& declaration = content(named.at(1));
				const auto& ident = content(declaration.at("ident"));
				const auto name = identifier(ident.at("ident"));
				m_symbols[name] = {name, typeName(declaration.at("ty")), "Function Input", m_function + ":" + name,
					{}, nullptr, true, false};
			}
			// Declared parameters remain available to author new computations even when unused by imported code.
			for (auto& [symbolName, symbol] : m_symbols)
				if (!symbol.output && symbol.initializer.is_null() && symbol.storage != "Global"
					&& symbol.storage != "Storage Buffer") source(symbol);
			block(body.at("statement"), path + "/statement", false);
			for (const auto& [name, symbol] : m_symbols)
				if (symbol.output && symbol.value)
				{
					auto* owner = node(ShaderNodeKind::Output, "Stage Output", symbol.type, path);
					owner->data.label = "Output: " + name;
					owner->data.properties["symbol"] = name;
					input(owner, symbol.value, name); owner->inputs.front()->data.id = "value";
				}
			if (info.returnType != "void" && !m_returned) throw std::invalid_argument("Function has no graph return value");
			bool writesOutput = false;
			for (const auto& [symbolName, symbol] : m_symbols) writesOutput |= symbol.output && symbol.value;
			if (!m_effect && !writesOutput && name != "main" && m_functionCounts[name] == 1) m_pureFunctions[name] = info.returnType;
		}
		catch (const std::exception& error)
		{
			while (m_graph->nodes.size() > start) m_graph->RemoveNode(m_graph->nodes.back().get());
			m_graph->regions.resize(regionStart);
			info.editable = false; info.diagnostic = error.what();
			auto* owner = node(ShaderNodeKind::Code, "Code-only", info.returnType, path);
			owner->data.label = name; owner->data.editable = false;
			owner->data.properties["diagnostic"] = info.diagnostic;
			m_graph->diagnostics.push_back(name + ": " + info.diagnostic);
		}
		m_graph->functions.push_back(std::move(info));
	}

	Json m_tree;
	std::shared_ptr<ShaderGraphData> m_graph;
	std::map<std::string, Symbol> m_globals, m_symbols;
	std::map<std::string, Node*> m_sources;
	std::map<std::string, std::vector<std::pair<std::string, std::string>>> m_structs;
	std::map<std::string, std::string> m_pureFunctions;
	std::map<std::string, int> m_functionCounts;
	std::string m_function, m_region;
	bool m_returned = false;
	Value* m_effect = nullptr;
	int m_effectOrder = 0;
	bool m_wroteResource = false;
};
} // namespace

std::shared_ptr<ShaderGraphData> importAST(const ShaderAST& ast, ShaderType stage)
{
	return Importer(ast, stage).Run();
}
} // namespace neurus::shader_graph
