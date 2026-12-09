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

struct PureFunction
{
	std::string returnType;
	std::vector<std::string> parameterNames;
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

std::string arrayType(const std::string& element, const Json& specifier)
{
	if (specifier.is_null()) return element;
	const auto& dimensions = content(specifier).at("dimensions");
	if (dimensions.size() != 1) throw std::invalid_argument("Only one-dimensional local arrays are graph editable");
	const auto& dimension = content(dimensions.front());
	if (!dimension.is_object() || !dimension.contains("ExplicitlySized"))
		throw std::invalid_argument("Local array needs a fixed extent");
	const auto& size = content(dimension.at("ExplicitlySized"));
	const auto count = size.contains("IntConst") ? size.at("IntConst").get<int>()
		: size.contains("UIntConst") ? static_cast<int>(size.at("UIntConst").get<unsigned>()) : 0;
	if (count < 1 || count > 1024) throw std::invalid_argument("Unsupported local array extent");
	return element + "[" + std::to_string(count) + "]";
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
		std::vector<Node*> inlineLiterals;
		for (const auto& entry : m_graph->nodes)
		{
			auto* constant = entry.get();
			if (constant->data.kind != ShaderNodeKind::Constant || !constant->data.variableTag.empty()
				|| m_sourceConstants.contains(constant)) continue;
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
	void schedule(const std::string& id)
	{
		auto found = std::find_if(m_graph->regions.begin(), m_graph->regions.end(), [&](const auto& region) {
			return region.id == m_region && region.function == m_function;
		});
		if (found == m_graph->regions.end()) throw std::invalid_argument("Missing shader control region");
		found->statements.push_back(id);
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
		if (!value || name.empty()) return;
		m_namedValues[name].push_back(value);
		if (value->owner->data.kind == ShaderNodeKind::Constant)
			m_sourceConstants.insert(value->owner);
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
		if (symbol.storage == "Global")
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
			const auto previousRegion = m_region;
			if (symbol.global) m_region = "root";
			auto* value = expression(content(initializer).at("Simple"), path + "/initializer");
			m_region = previousRegion;
			if (!symbol.global) markNamed(value, name);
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
					m_graph->regions.push_back({m_region, parent, m_function, branch->data.id,
						operation == "And", operation == "And" ? ShaderGraphRegionKind::IfTrue
							: ShaderGraphRegionKind::IfFalse, {}});
				auto* b = this->expression(item.at(2), path + "/right");
				if (b->data.type != "bool") throw std::invalid_argument("Short-circuit operand must be bool");
				m_region = parent;
				m_graph->regions.push_back({branch->data.id + (operation == "And" ? "/false" : "/true"),
					parent, m_function, branch->data.id, operation != "And",
					operation == "And" ? ShaderGraphRegionKind::IfFalse
						: ShaderGraphRegionKind::IfTrue, {}});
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
			m_graph->regions.push_back({m_region, parent, m_function, branch->data.id, true,
				ShaderGraphRegionKind::IfTrue, {}});
			auto* yes = this->expression(item.at(1), path + "/true");
			m_region = branch->data.id + "/false";
			m_graph->regions.push_back({m_region, parent, m_function, branch->data.id, false,
				ShaderGraphRegionKind::IfFalse, {}});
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
			else if (const auto bracket = type.find('['); bracket != std::string::npos) type.resize(bracket);
			else if (vectorSize(type) > 1) type = scalarType(type);
			else if (isMatrix(type)) type = vectorType(type.starts_with('d') ? "double" : "float", type.back() - '0');
			else throw std::invalid_argument("Indexing requires an array, vector or matrix");
			const bool storageRead = base->data.sourceStorage == "Storage Buffer";
			auto* owner = node(storageRead ? ShaderNodeKind::BufferRead : ShaderNodeKind::ArrayRead,
				storageRead ? "Buffer Read" : "Array Read", type, path);
			owner->data.syntax = expression.dump();
			input(owner, base, "Array"); input(owner, index, "Index");
			if (storageRead && m_effect)
			{
				input(owner, m_effect, "After"); owner->inputs.back()->data.effect = true;
			}
			auto* value = result(owner, type);
			if (storageRead)
			{
				schedule(owner->data.id);
				m_effect = result(owner, "effect", "Then");
				m_effect->data.id = "effect"; m_effect->data.effect = true;
				m_hasResourceEffect = true;
			}
			return value;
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
		const auto& function = content(item.at(0));
		if (function.contains("TypeSpecifier"))
		{
			const auto& specifier = content(function.at("TypeSpecifier"));
			if (specifier.contains("array_specifier") && !specifier.at("array_specifier").is_null())
			{
				type = arrayType(name, specifier.at("array_specifier"));
				auto* owner = node(ShaderNodeKind::ArrayConstruct, name, type, path);
				owner->data.syntax = wrap(Json{{"FunCall", item}}).dump();
				for (std::size_t i = 0; i < arguments.size(); ++i)
					input(owner, arguments[i], "Element " + std::to_string(i));
				return result(owner, type);
			}
		}
		const auto helper = m_pureFunctions.find(name);
		if (m_structs.contains(name)) type = name;
		else if (helper != m_pureFunctions.end()) type = helper->second.returnType;
		else type = callType(name, types);
		ShaderNodeKind kind = ShaderNodeKind::Math;
		if (m_structs.contains(name)) kind = ShaderNodeKind::MakeStruct;
		else if (name == type) kind = ShaderNodeKind::Combine;
		else if (name.starts_with("texture") || name == "texelFetch")
		{
			if (m_wroteResource) throw std::invalid_argument("Resource read after a write requires ordered memory analysis");
			kind = ShaderNodeKind::TextureSample;
		}
		else if (helper != m_pureFunctions.end()) kind = ShaderNodeKind::FunctionCall;
		else if (name == "normalize" || name == "dot" || name == "cross" || name == "length"
			|| name == "reflect" || name == "refract" || name == "distance") kind = ShaderNodeKind::VectorMath;
		else if (isMatrix(type)) kind = ShaderNodeKind::MatrixMath;
		if (m_resourceReadFunctions.contains(name))
		{
			if (m_wroteResource) throw std::invalid_argument("Resource read after a write requires ordered memory analysis");
			m_hasResourceEffect = true;
		}
		auto* owner = node(kind, name, type, path);
		owner->data.properties["call"] = "true";
		for (std::size_t i = 0; i < arguments.size(); ++i)
		{
			if (kind == ShaderNodeKind::FunctionCall && helper->second.parameterNames.size() == arguments.size())
				input(owner, arguments[i], helper->second.parameterNames[i]);
			else
				input(owner, arguments[i], "Argument " + std::to_string(i + 1));
		}
		if (name != "imageLoad") return result(owner, type);
		schedule(owner->data.id);
		m_hasResourceEffect = true;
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
		Value* indexed = nullptr;
		if (destination.contains("Variable")) name = identifier(destination.at("Variable"));
		else if (destination.contains("Dot"))
		{
			const auto& dot = destination.at("Dot");
			const auto& root = content(dot.at(0));
			if (!root.contains("Variable")) throw std::invalid_argument("Nested writable access requires Code mode");
			name = identifier(root.at("Variable")); mask = identifier(dot.at(1));
		}
		else if (destination.contains("Bracket"))
		{
			const auto& bracket = destination.at("Bracket");
			const auto& root = content(bracket.at(0));
			if (!root.contains("Variable")) throw std::invalid_argument("Nested indexed writes require Code mode");
			name = identifier(root.at("Variable"));
			indexed = expression(bracket.at(1), path + "/index");
		}
		else throw std::invalid_argument("Writable access requires Code mode");
		if (!m_symbols.contains(name))
		{
			if (name == "gl_Position") m_symbols[name] = {name, "vec4", "Output", name, {}, nullptr, true, true};
			else if (name == "gl_FragDepth" || name == "gl_PointSize")
				m_symbols[name] = {name, "float", "Output", name, {}, nullptr, true, true};
			else throw std::invalid_argument("Assignment to unresolved variable " + name);
		}
		auto& symbol = m_symbols.at(name);
		if (symbol.global && !symbol.output) throw std::invalid_argument("Assignment to shared state requires ordered memory analysis");
		if (indexed)
		{
			m_mutatedNames.insert(name);
			if (symbol.type.find('[') == std::string::npos)
				throw std::invalid_argument("Indexed write needs an array value");
			const auto elementType = symbol.type.substr(0, symbol.type.find('['));
			if (!assignable(value->data.type, elementType))
				throw std::invalid_argument("Indexed write changes array element type");
			auto* old = read(name, path + "/previous");
			if (operation != "Equal")
			{
				auto* previous = node(ShaderNodeKind::ArrayRead, "Array Read", elementType, path);
				input(previous, old, "Array"); input(previous, indexed, "Index");
				const auto op = binaryName(operation);
				auto* combine = node(vectorSize(elementType) > 1 ? ShaderNodeKind::VectorMath
					: ShaderNodeKind::Math, op, elementType, path);
				input(combine, result(previous, elementType), "A"); input(combine, value, "B");
				value = result(combine, elementType);
			}
			auto* update = node(ShaderNodeKind::ArrayUpdate, "Array Update", symbol.type, path);
			update->data.syntax = wrap(Json{{"Assignment", item}}).dump();
			input(update, old, "Array"); input(update, indexed, "Index"); input(update, value, "Value");
			symbol.value = result(update, symbol.type);
			return symbol.value;
		}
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
			m_mutatedNames.insert(name);
			auto* old = read(name, path);
			const auto selected = swizzleType(old->data.type, mask, true);
			if (!assignable(value->data.type, selected)) throw std::invalid_argument("Writable dimensions have incompatible types");
			auto* owner = node(ShaderNodeKind::ReplaceDimensions, "Replace Dimensions", old->data.type, path);
			owner->data.member = mask;
			input(owner, old, "Vector"); input(owner, value, "Replacement"); value = result(owner, old->data.type);
		}
		if (!assignable(value->data.type, symbol.type)) throw std::invalid_argument("Assignment changes declared type of " + name);
		symbol.value = convert(value, symbol.type, path);
		if (!symbol.global && mask.empty()) markNamed(symbol.value, name);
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
			const auto declaredType = arrayType(type, array);
			Value* value = nullptr;
			if (!initializer.is_null())
			{
				const auto& init = content(initializer);
				if (!init.contains("Simple")) throw std::invalid_argument("Aggregate initializer requires Code mode");
				value = expression(init.at("Simple"), path + "/initializer");
				if (!assignable(value->data.type, declaredType))
					throw std::invalid_argument("Initializer type differs from declaration");
				value = convert(value, declaredType, path);
				markNamed(value, name);
			}
			m_symbols[name] = {name, declaredType, "Local", path + ":" + name, {}, value, false, false};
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
	Value* increment(const Json& expression, const std::string& path)
	{
		const auto& value = content(expression);
		std::string operation;
		Json operand;
		if (value.contains("PostInc") || value.contains("PreInc"))
		{
			operation = "Add";
			operand = value.contains("PostInc") ? value.at("PostInc") : value.at("PreInc");
		}
		else if (value.contains("PostDec") || value.contains("PreDec"))
		{
			operation = "Subtract";
			operand = value.contains("PostDec") ? value.at("PostDec") : value.at("PreDec");
		}
		else if (value.contains("Unary"))
		{
			const auto& unary = value.at("Unary");
			const auto op = identifier(unary.at(0));
			if (op != "Inc" && op != "Dec") throw std::invalid_argument("Unsupported loop step");
			operation = op == "Inc" ? "Add" : "Subtract";
			operand = unary.at(1);
		}
		else throw std::invalid_argument("Loop step needs an increment or decrement");
		const auto& target = content(operand);
		if (!target.contains("Variable")) throw std::invalid_argument("Loop step needs a variable");
		const auto name = identifier(target.at("Variable"));
		if (!m_symbols.contains(name) || m_symbols.at(name).global)
			throw std::invalid_argument("Loop step needs a local variable");
		m_mutatedNames.insert(name);
		auto* previous = read(name, path + "/previous");
		if (previous->data.type != "int" && previous->data.type != "uint")
			throw std::invalid_argument("Loop counter needs an integer type");
		auto* one = node(ShaderNodeKind::Constant, {}, previous->data.type, path + "/one");
		one->data.value = "1";
		auto* math = node(ShaderNodeKind::Math, operation, previous->data.type, path);
		input(math, previous, "A"); input(math, result(one, one->data.type), "B");
		m_symbols.at(name).value = result(math, math->data.type);
		return m_symbols.at(name).value;
	}
	void iteration(const Json& statement, const Json& item, const std::string& path)
	{
		const auto& iteration = content(item);
		if (!iteration.contains("For")) throw std::invalid_argument("Only for loops have editable zones");
		const auto& parts = iteration.at("For");
		const auto before = m_symbols;
		const auto& init = content(parts.at(0));
		if (init.contains("Declaration")) localDeclaration(init.at("Declaration"), path + "/init");
		else if (init.contains("Expression") && !init.at("Expression").is_null())
			throw std::invalid_argument("Expression-initialized loops require Code mode");
		const auto& rest = content(parts.at(1));
		if (rest.at("condition").is_null() || rest.at("post_expr").is_null())
			throw std::invalid_argument("Loop needs a condition and step");
		const auto parent = m_region;
		const auto id = ShaderGraphTranslator::AddLoopZone(*m_graph, m_function, parent, 0.0f, 0.0f, false);
		auto loop = *std::ranges::find(m_graph->loops, id, &ShaderGraphLoop::id);
		auto* begin = m_graph->Find(loop.beginNode);
		auto* end = m_graph->Find(loop.endNode);
		begin->data.syntax = statement.dump();
		begin->data.sourcePath = path;
		begin->data.positioned = end->data.positioned = false;
		if (m_effect)
		{
			input(begin, m_effect, "After"); begin->inputs.back()->data.effect = true;
		}
		m_effect = result(begin, "effect", "Then");
		m_effect->data.id = "effect"; m_effect->data.effect = true;
		schedule(begin->data.id);
		std::set<std::string> changed;
		const auto collect = [&](auto&& self, const Json& value) -> void {
			const auto& payload = content(value);
			if (payload.is_object() && payload.contains("Assignment"))
			{
				const auto& target = content(payload.at("Assignment").at(0));
				if (target.contains("Variable")) changed.insert(identifier(target.at("Variable")));
				else if (target.contains("Bracket"))
				{
					const auto& base = content(target.at("Bracket").at(0));
					if (base.contains("Variable")) changed.insert(identifier(base.at("Variable")));
				}
			}
			if (payload.is_structured()) for (const auto& child : payload) self(self, child);
		};
		collect(collect, parts.at(2));
		const auto& step = content(rest.at("post_expr"));
		std::string stepSymbol;
		if (step.contains("PostInc") || step.contains("PreInc") || step.contains("PostDec")
			|| step.contains("PreDec"))
		{
			const auto& operand = step.begin().value();
			const auto& target = content(operand);
			if (target.contains("Variable")) stepSymbol = identifier(target.at("Variable"));
		}
		else if (step.contains("Unary"))
		{
			const auto& target = content(step.at("Unary").at(1));
			if (target.contains("Variable")) stepSymbol = identifier(target.at("Variable"));
		}
		if (stepSymbol.empty()) throw std::invalid_argument("Loop step needs a variable");
		changed.insert(stepSymbol);
		for (const auto& name : changed)
		{
			m_mutatedNames.insert(name);
			if (!m_symbols.contains(name) || m_symbols.at(name).global) continue;
			const auto type = m_symbols.at(name).type;
			const auto slotId = ShaderGraphTranslator::AddLoopSlot(*m_graph, id, name, type);
			loop = *std::ranges::find(m_graph->loops, id, &ShaderGraphLoop::id);
			const auto& slot = *std::ranges::find(loop.carried, slotId, &ShaderGraphLoopSlot::id);
			auto* initial = read(name, path + "/initial");
			auto* socket = begin->FindInputIf([&](const auto& value) { return value.data.id == slot.beginInput; });
			if (!m_graph->Connect(initial, socket)) throw std::invalid_argument("Invalid loop initial value");
			auto* current = begin->FindOutputIf([&](const auto& value) { return value.data.id == slot.beginOutput; });
			m_symbols.at(name).value = current;
		}
		loop = *std::ranges::find(m_graph->loops, id, &ShaderGraphLoop::id);
		m_region = loop.headerRegion;
		const auto& condition = content(rest.at("condition"));
		if (!condition.contains("Expr")) throw std::invalid_argument("Loop condition declaration requires Code mode");
		auto* predicate = expression(condition.at("Expr"), path + "/condition");
		if (predicate->data.type != "bool") throw std::invalid_argument("Loop condition must be bool");
		if (std::ranges::any_of(m_graph->nodes, [&](const auto& node) {
			return node->data.region == loop.headerRegion && node->data.kind == ShaderNodeKind::IfElse;
		}))
			throw std::invalid_argument("Loop conditions with conditional expressions require Code mode");
		auto* conditionInput = end->AddInput("Condition");
		conditionInput->data = {"condition", "bool", {}, {}, false};
		if (!m_graph->Connect(predicate, conditionInput)) throw std::invalid_argument("Invalid loop condition");
		m_region = loop.bodyRegion;
		m_loopIds.push_back(id);
		m_returned = false;
		this->statement(parts.at(2), path + "/body");
		m_loopIds.pop_back();
		loop = *std::ranges::find(m_graph->loops, id, &ShaderGraphLoop::id);
		m_returned = false; // The condition may be false before the first iteration.
		input(end, m_effect, "After"); end->inputs.back()->data.effect = true;
		m_effect = result(end, "effect", "Then");
		m_effect->data.id = "effect"; m_effect->data.effect = true;
		m_region = loop.stepRegion;
		auto* stepValue = increment(rest.at("post_expr"), path + "/step");
		end->data.properties["stepSymbol"] = stepSymbol;
		auto* stepInput = end->AddInput("Step");
		stepInput->data = {"step", stepValue->data.type, stepSymbol, {}, false};
		if (!m_graph->Connect(stepValue, stepInput)) throw std::invalid_argument("Invalid loop step");
		for (const auto& slot : loop.carried)
		{
			auto* next = m_symbols.at(slot.name).value;
			auto* socket = end->FindInputIf([&](const auto& value) { return value.data.id == slot.endInput; });
			if (!m_graph->Connect(next, socket)) throw std::invalid_argument("Invalid loop carried value");
		}
		m_region = parent;
		for (const auto& slot : loop.carried)
			if (before.contains(slot.name))
			{
				auto* final = end->FindOutputIf([&](const auto& value) { return value.data.id == slot.endOutput; });
				m_symbols.at(slot.name).value = final;
			}
		for (auto it = m_symbols.begin(); it != m_symbols.end();)
		{
			if (!before.contains(it->first)) it = m_symbols.erase(it);
			else ++it;
		}
	}
	void statement(const Json& statement, const std::string& path)
	{
		const auto& value = content(statement);
		if (value.contains("Iteration")) { iteration(statement, value.at("Iteration"), path); return; }
		if (value.contains("Compound")) { block(value.at("Compound"), path, true); return; }
		if (value.contains("Declaration")) { localDeclaration(value.at("Declaration"), path); return; }
		if (value.contains("Expression"))
		{
			const auto& expressionNode = content(value.at("Expression"));
			if (expressionNode.is_null()) return;
			const auto& expression = content(expressionNode);
			if (expression.contains("Assignment")) { assignment(expression.at("Assignment"), path); return; }
			if (expression.contains("PostInc") || expression.contains("PreInc")
				|| expression.contains("PostDec") || expression.contains("PreDec"))
			{ increment(expressionNode, path); return; }
			if (expression.contains("FunCall") && callee(expression.at("FunCall").at(0)) == "imageStore")
			{
				auto* owner = node(ShaderNodeKind::Output, "imageStore", "void", path);
				schedule(owner->data.id);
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
				m_hasResourceEffect = true;
				m_hasResourceWrite = true;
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
			schedule(branch->data.id);
			input(branch, conditionValue, "Condition"); auto* condition = result(branch, "bool");
			if (m_effect)
			{
				input(branch, m_effect, "After"); branch->inputs.back()->data.effect = true;
			}
			auto* continuation = result(branch, "effect", "Then");
			continuation->data.id = "effect"; continuation->data.effect = true;
			const auto parent = m_region;
			const auto before = m_symbols;
			const bool beforeWrite = m_wroteResource;
			const auto& rest = content(selection.at("rest"));
			m_region = branch->data.id + "/true";
			m_graph->regions.push_back({m_region, parent, m_function, branch->data.id, true,
				ShaderGraphRegionKind::IfTrue, {}});
			m_effect = continuation;
			this->statement(rest.contains("Else") ? rest.at("Else").at(0) : rest.at("Statement"), path + "/true");
			const bool yesReturned = m_returned, yesWrite = m_wroteResource;
			const auto yes = m_symbols;
			m_symbols = before;
			m_region = branch->data.id + "/false";
			m_graph->regions.push_back({m_region, parent, m_function, branch->data.id, false,
				ShaderGraphRegionKind::IfFalse, {}});
			m_effect = continuation; m_wroteResource = beforeWrite; m_returned = false;
			if (rest.contains("Else")) this->statement(rest.at("Else").at(1), path + "/false");
			const bool noReturned = m_returned, noWrite = m_wroteResource;
			const auto no = m_symbols;
			// Region statement order keeps effects in their guarded branches. The
			// continuation token orders subsequent effects after the entire branch.
			m_symbols = before; m_region = parent;
			m_effect = continuation;
			m_wroteResource = beforeWrite || (!yesReturned && yesWrite) || (!noReturned && noWrite);
			m_returned = yesReturned && noReturned;
			for (auto& [name, symbol] : m_symbols)
			{
				const auto* a = yes.contains(name) ? &yes.at(name) : nullptr;
				const auto* b = no.contains(name) ? &no.at(name) : nullptr;
				if (yesReturned && !noReturned && b) symbol.value = b->value;
				else if (noReturned && !yesReturned && a) symbol.value = a->value;
				else if (a && b && a->value != b->value) symbol.value = merge(branch, condition, a->value, b->value, path);
				else if (a) symbol.value = a->value;
			}
			return;
		}
		if (value.contains("Jump"))
		{
			const auto& jump = content(value.at("Jump"));
			if (jump.is_string() && (jump == "Continue" || jump == "Break"))
			{
				if (m_loopIds.empty()) throw std::invalid_argument("Loop exit is outside a loop");
				const auto& loop = *std::ranges::find(m_graph->loops, m_loopIds.back(), &ShaderGraphLoop::id);
				auto* exit = node(jump == "Continue" ? ShaderNodeKind::LoopContinue
					: ShaderNodeKind::LoopBreak, jump.get<std::string>(), "void", path);
				exit->data.properties["loop"] = loop.id;
				for (const auto& slot : loop.carried)
				{
					input(exit, read(slot.name, path + "/exit"), slot.name);
					exit->inputs.back()->data.id = slot.id;
				}
				if (m_effect)
				{
					input(exit, m_effect, "After"); exit->inputs.back()->data.effect = true;
				}
				schedule(exit->data.id);
				m_returned = true;
				return;
			}
			if (jump.is_object() && jump.contains("Return"))
			{
				if (m_region != "root" || jump.at("Return").is_null())
				{
					auto* owner = node(ShaderNodeKind::Effect, "return", "void", path);
					schedule(owner->data.id);
					if (!jump.at("Return").is_null())
						input(owner, expression(jump.at("Return"), path + "/return"), "Value");
					if (m_effect)
					{
						input(owner, m_effect, "After"); owner->inputs.back()->data.effect = true;
					}
					m_effect = result(owner, "effect", "Then");
					m_effect->data.id = "effect"; m_effect->data.effect = true;
					m_returned = true; return;
				}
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
		const auto loopStart = m_graph->loops.size();
		const auto functionIndex = m_graph->functions.size();
		m_graph->functions.push_back(info);
		m_graph->regions.push_back({"root", {}, m_function, {}, true,
			ShaderGraphRegionKind::IfTrue, {}});
		m_symbols = m_globals; m_sources.clear(); m_region = "root"; m_returned = false;
		m_namedValues.clear(); m_mutatedNames.clear();
		m_effect = nullptr; m_effectOrder = 0; m_wroteResource = false;
		m_hasResourceEffect = false; m_hasResourceWrite = false;
		if (m_graph->stage == ShaderType::VERTEX)
		{
			m_symbols["gl_Position"] = {"gl_Position", "vec4", "Output", "gl_Position", {}, nullptr, true, true};
			m_symbols["gl_PointSize"] = {"gl_PointSize", "float", "Output", "gl_PointSize", {}, nullptr, true, true};
		}
		if (m_graph->stage == ShaderType::FRAGMENT)
			m_symbols["gl_FragDepth"] = {"gl_FragDepth", "float", "Output", "gl_FragDepth", {}, nullptr, true, true};
		try
		{
			std::vector<std::string> parameterNames;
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
				parameterNames.push_back(name);
				m_symbols[name] = {name, typeName(declaration.at("ty")), "Function Input", m_function + ":" + name,
					{}, nullptr, true, false};
			}
			// Declared parameters remain available to author new computations even when unused by imported code.
			for (auto& [symbolName, symbol] : m_symbols)
				if (!symbol.output && symbol.initializer.is_null() && symbol.storage != "Global"
					&& symbol.storage != "Storage Buffer") source(symbol);
			block(body.at("statement"), path + "/statement", false);
			// A tag belongs to one producer and one source definition. Mutable or
			// region-carried symbols need an explicit store model before they can be tagged.
			for (const auto& [variableName, values] : m_namedValues)
			{
				if (values.size() != 1 || m_mutatedNames.contains(variableName)) continue;
				auto* value = values.front();
				auto* owner = value->owner;
				if (owner->data.region != "root" || owner->outputs.size() != 1
					|| owner->outputs.front().get() != value || !owner->data.variableTag.empty()) continue;
				if (owner->data.kind == ShaderNodeKind::Input || owner->data.kind == ShaderNodeKind::Select
					|| owner->data.kind == ShaderNodeKind::LoopBegin || owner->data.kind == ShaderNodeKind::LoopEnd)
					continue;
				owner->data.variableTag = variableName;
			}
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
			if (!m_hasResourceWrite && !writesOutput && name != "main"
				&& m_functionCounts[name] == 1)
			{
				m_pureFunctions[name] = {info.returnType, std::move(parameterNames)};
				if (m_hasResourceEffect) m_resourceReadFunctions.insert(name);
			}
		}
		catch (const std::exception& error)
		{
			while (m_graph->nodes.size() > start)
			{
				m_sourceConstants.erase(m_graph->nodes.back().get());
				m_graph->RemoveNode(m_graph->nodes.back().get());
			}
			m_graph->regions.resize(regionStart);
			m_graph->loops.resize(loopStart);
			info.editable = false; info.diagnostic = error.what();
			auto* owner = node(ShaderNodeKind::Code, "Code-only", info.returnType, path);
			owner->data.label = name; owner->data.editable = false;
			owner->data.properties["diagnostic"] = info.diagnostic;
			m_graph->diagnostics.push_back(name + ": " + info.diagnostic);
		}
		m_graph->functions[functionIndex] = std::move(info);
	}

	Json m_tree;
	std::shared_ptr<ShaderGraphData> m_graph;
	std::map<std::string, Symbol> m_globals, m_symbols;
	std::map<std::string, Node*> m_sources;
	std::map<std::string, std::vector<Value*>> m_namedValues;
	std::set<std::string> m_mutatedNames;
	std::set<Node*> m_sourceConstants;
	std::map<std::string, std::vector<std::pair<std::string, std::string>>> m_structs;
	std::map<std::string, PureFunction> m_pureFunctions;
	std::set<std::string> m_resourceReadFunctions;
	std::map<std::string, int> m_functionCounts;
	std::string m_function, m_region;
	std::vector<std::string> m_loopIds;
	bool m_returned = false;
	Value* m_effect = nullptr;
	int m_effectOrder = 0;
	bool m_wroteResource = false;
	bool m_hasResourceEffect = false, m_hasResourceWrite = false;
};
} // namespace

std::shared_ptr<ShaderGraphData> importAST(const ShaderAST& ast, ShaderType stage)
{
	return Importer(ast, stage).Run();
}
} // namespace neurus::shader_graph
