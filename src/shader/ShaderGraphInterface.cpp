#include "shader/ShaderGraphTranslator.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>

namespace neurus {
namespace {

std::string symbol(const ShaderComputationNode& node)
{
	const auto found = node.properties.find("symbol");
	return found == node.properties.end() ? std::string{} : found->second;
}

template<class Sockets>
void reconcileSockets(Sockets& current, const Sockets& incoming,
                      const std::map<std::string, std::string>& memberRenames, ShaderComputationNode& owner)
{
	for (auto it = current.begin(); it != current.end(); )
	{
		auto& socket = *it;
		auto semantic = socket->data.semantic;
		if (const auto renamed = memberRenames.find(semantic); renamed != memberRenames.end())
			semantic = renamed->second;
		const auto match = std::ranges::find_if(incoming, [&](const auto& candidate) {
			return candidate->data.semantic == semantic;
		});
		if (match == incoming.end())
		{
			if constexpr (requires { socket->targets; })
				if (socket->targets.empty()) { it = current.erase(it); continue; }
			owner.properties["interfaceError"] = "Shader interface member is no longer declared: " + socket->name;
			++it;
			continue;
		}
		const auto id = socket->data.id;
		socket->name = (*match)->name;
		socket->data = (*match)->data;
		socket->data.id = id;
		++it;
	}
}

std::string renamedPath(const std::string& path,
	const std::map<std::string, std::string>& symbolRenames,
	const std::map<std::string, std::string>& memberRenames)
{
	if (const auto found = memberRenames.find(path); found != memberRenames.end()) return found->second;
	const auto split = path.find('.');
	const auto root = path.substr(0, split);
	const auto found = symbolRenames.find(root);
	return (found == symbolRenames.end() ? root : found->second)
		+ (split == std::string::npos ? "" : path.substr(split));
}

std::string declaredType(const ShaderGraphData& graph, const std::string& path, bool output)
{
	const auto split = path.find('.');
	const auto root = path.substr(0, split);
	for (const auto& declaration : graph.declarations)
	{
		if (declaration.name != root && declaration.instance != root) continue;
		if (declaration.storage == "Struct" || declaration.storage == "Global"
			|| declaration.storage == "Storage Buffer") continue;
		if (output != (declaration.storage == "Output")) continue;
		if (split == std::string::npos) return declaration.type;
		for (const auto& [name, type] : declaration.fields)
			if (name == path.substr(split + 1)) return type;
	}
	return {};
}

void reconcileGrouped(ShaderGraphData& graph, ShaderGraphData::NodeType& node,
	const ShaderGraphData::NodeType* incoming,
	const std::map<std::string, std::string>& symbolRenames,
	const std::map<std::string, std::string>& memberRenames)
{
	const bool source = node.data.kind == ShaderNodeKind::Input;
	std::set<std::string> retained;
	node.data.properties.erase("interfaceError");
	if (source)
	{
		const auto uniqueId = [&](std::string candidate) {
			const auto used = [&](const std::string& id) {
				return std::ranges::any_of(node.outputs, [&](const auto& output) {
					return output->data.id == id;
				});
			};
			while (used(candidate)) candidate = "interface-socket-" + std::to_string(graph.nextId++);
			return candidate;
		};
		for (auto it = node.outputs.begin(); it != node.outputs.end();)
		{
			auto& socket = *it;
			const auto path = renamedPath(socket->data.semantic, symbolRenames, memberRenames);
			std::string type;
			if (incoming)
				for (const auto& candidate : incoming->outputs)
					if (candidate->data.semantic == path)
					{
						type = candidate->data.type;
						socket->data.sourceStorage = candidate->data.sourceStorage;
						socket->data.sourceDeclaration = candidate->data.sourceDeclaration;
						break;
					}
			if (type.empty()) type = declaredType(graph, path, false);
			if (type.empty() && path.starts_with("gl_")) type = socket->data.type;
			if (type.empty())
			{
				if (socket->targets.empty()) { it = node.outputs.erase(it); continue; }
				node.data.properties["interfaceError"] = "Shader interface value is no longer declared: " + socket->name;
				++it; continue;
			}
			socket->name = socket->data.semantic = path;
			socket->data.type = type;
			retained.insert(path);
			++it;
		}
		if (incoming)
			for (const auto& socket : incoming->outputs)
				if (!retained.contains(socket->data.semantic))
				{
					auto data = socket->data;
					data.id = uniqueId(data.id);
					node.AddOutput(socket->name)->data = std::move(data);
				}
	}
	else
	{
		for (auto it = node.inputs.begin(); it != node.inputs.end();)
		{
			auto& socket = *it;
			const auto path = renamedPath(socket->data.semantic, symbolRenames, memberRenames);
			std::string type;
			if (incoming)
				for (const auto& candidate : incoming->inputs)
					if (candidate->data.semantic == path) { type = candidate->data.type; break; }
			if (type.empty()) type = declaredType(graph, path, true);
			if (path == "return" || (path.starts_with("gl_") && type.empty())) type = socket->data.type;
			if (type.empty())
			{
				if (!socket->incoming.from) { it = node.inputs.erase(it); continue; }
				node.data.properties["interfaceError"] = "Shader interface value is no longer declared: " + socket->name;
				++it; continue;
			}
			socket->name = socket->data.semantic = path;
			socket->data.type = type;
			++it;
		}
	}
}

} // namespace

void ShaderGraphTranslator::UpdateInterface(ShaderGraphData& graph, const ShaderAST& ast,
	const std::map<std::string, std::string>& symbolRenames,
	const std::map<std::string, std::string>& renamedMembers)
{
	const auto imported = ToGraph(ast, graph.stage);
	if (!imported.graph)
		throw std::invalid_argument("Cannot reconcile an invalid shader interface");
	const auto& next = *imported.graph;
	graph.declarations = next.declarations;
	std::map<std::string, std::map<std::string, std::string>> memberRenames;
	for (const auto& [from, to] : renamedMembers)
	{
		const auto split = from.find('.');
		const auto nextSplit = to.find('.');
		if (split != std::string::npos && nextSplit != std::string::npos)
			memberRenames[from.substr(0, split)][from.substr(split + 1)] = to.substr(nextSplit + 1);
	}
	std::map<std::string, std::string> functionIds;
	std::vector<ShaderGraphData::NodeType*> removedSources;
	for (auto& function : graph.functions)
	{
		const auto match = std::ranges::find(next.functions, function.id, &ShaderGraphFunction::id);
		if (match == next.functions.end())
		{
			function.editable = false;
			function.diagnostic = "Function declaration is no longer present";
			continue;
		}
		functionIds[function.id] = match->id;
		function.sourcePath = match->sourcePath;
		function.returnType = match->returnType;
		if (function.diagnostic == "Function declaration is no longer present")
		{
			function.editable = match->editable;
			function.diagnostic = match->diagnostic;
		}
	}
	for (auto& node : graph.nodes)
	{
		if (node->data.kind != ShaderNodeKind::Input && node->data.kind != ShaderNodeKind::Output)
			continue;
		if (node->data.properties.find("symbol") == node->data.properties.end())
		{
			if (!functionIds.contains(node->data.function)) continue;
			const auto match = std::ranges::find_if(next.nodes, [&](const auto& candidate) {
				return candidate->data.kind == node->data.kind && candidate->data.function == node->data.function;
			});
			reconcileGrouped(graph, *node, match == next.nodes.end() ? nullptr : match->get(),
				symbolRenames, renamedMembers);
			continue;
		}
		const auto previousSymbol = symbol(node->data);
		if (previousSymbol.empty()) continue;
		auto name = previousSymbol;
		if (const auto renamed = symbolRenames.find(name); renamed != symbolRenames.end()) name = renamed->second;
		const auto nextFunction = functionIds.find(node->data.function);
		if (nextFunction == functionIds.end()) continue;
		const auto match = std::ranges::find_if(next.nodes, [&](const auto& candidate) {
			return candidate->data.kind == node->data.kind && symbol(candidate->data) == name
				&& candidate->data.function == nextFunction->second;
		});
		if (match == next.nodes.end())
		{
			// Renaming a declaration can make the old function body unresolvable.
			// Its authored graph still has the correct computations: update sources
			// from the declared interface and let lowering rebuild the references.
			const auto declaration = std::ranges::find_if(next.declarations, [&](const auto& item) {
				return item.storage != "Struct" && (item.instance == name || item.name == name);
			});
			if (declaration == next.declarations.end())
			{
				if (!name.starts_with("gl_"))
				{
					const bool used = std::ranges::any_of(node->outputs, [](const auto& output) { return !output->targets.empty(); });
					if (node->data.kind == ShaderNodeKind::Input && !used) removedSources.push_back(node.get());
					else node->data.properties["interfaceError"] = "Shader interface value is no longer declared: " + previousSymbol;
				}
				continue;
			}
			node->data.properties.erase("interfaceError");
			node->data.properties["symbol"] = name;
			node->data.type = declaration->type;
			node->data.label = node->data.operation + ": " + name;
			for (auto& input : node->inputs)
				if (!input->data.effect)
				{
					input->name = name;
					input->data.semantic = name;
					input->data.type = declaration->type;
				}
			for (auto& output : node->outputs)
			{
				if (output->data.semantic == "value") { output->data.type = declaration->type; continue; }
				if (const auto rename = memberRenames[previousSymbol].find(output->data.semantic);
					rename != memberRenames[previousSymbol].end())
					output->name = output->data.semantic = rename->second;
				const auto member = std::ranges::find_if(declaration->fields, [&](const auto& field) {
					return field.first == output->data.semantic;
				});
				if (member != declaration->fields.end()) output->data.type = member->second;
				else if (output->data.semantic.find('.') == std::string::npos && !output->targets.empty())
					node->data.properties["interfaceError"] = "Shader interface member is no longer declared: " + output->name;
			}
			continue;
		}
		const auto saved = node->data;
		node->data = (*match)->data;
		node->data.id = saved.id;
		node->data.function = saved.function;
		node->data.region = saved.region;
		node->data.x = saved.x; node->data.y = saved.y; node->data.positioned = saved.positioned;
		node->data.properties.erase("interfaceError");
		auto socketRenames = memberRenames[previousSymbol];
		if (node->data.kind == ShaderNodeKind::Output) socketRenames[previousSymbol] = name;
		reconcileSockets(node->inputs, (*match)->inputs, socketRenames, node->data);
		reconcileSockets(node->outputs, (*match)->outputs, memberRenames[previousSymbol], node->data);
		for (const auto& output : (*match)->outputs)
		{
			const auto exists = std::ranges::any_of(node->outputs, [&](const auto& value) {
				return value->data.semantic == output->data.semantic;
			});
			if (!exists) node->AddOutput(output->name)->data = output->data;
		}
	}
	// Even a temporarily Code-only reimport must expose newly declared sources
	// on the existing authored function graph.
	for (const auto& function : graph.functions)
	{
		if (!function.editable || !functionIds.contains(function.id)) continue;
		auto source = std::ranges::find_if(graph.nodes, [&](const auto& node) {
			return node->data.function == function.id && node->data.kind == ShaderNodeKind::Input;
		});
		if (source == graph.nodes.end()) continue;
		for (const auto& declaration : graph.declarations)
		{
			if (declaration.storage != "Input" && declaration.storage != "Uniform"
				&& declaration.storage != "Uniform Buffer"
				&& declaration.storage != "Push Constants") continue;
			const auto append = [&](const std::string& path, const std::string& type, const std::string& id) {
				if (std::ranges::any_of((*source)->outputs, [&](const auto& socket) {
					return socket->data.semantic == path;
				})) return;
				auto unique = id;
				const auto used = [&](const std::string& candidate) {
					return std::ranges::any_of((*source)->outputs, [&](const auto& socket) {
						return socket->data.id == candidate;
					});
				};
				while (used(unique)) unique = "interface-socket-" + std::to_string(graph.nextId++);
				auto* socket = (*source)->AddOutput(path);
				socket->data = {unique, type, path, {}, false};
				socket->data.sourceStorage = declaration.storage;
				socket->data.sourceDeclaration = declaration.id;
			};
			append(declaration.name, declaration.type, "source:" + declaration.id + ":value");
			for (const auto& [field, type] : declaration.fields)
				append(declaration.name + "." + field, type,
					"source:" + declaration.id + ":field:" + field);
		}
	}
	for (auto* node : removedSources) graph.RemoveNode(node);
	// A declaration added in Structure must be available as a source in an
	// already-authored function, even before the user connects it.
	for (const auto& source : next.nodes)
	{
		if (source->data.kind != ShaderNodeKind::Input || !functionIds.contains(source->data.function)) continue;
		const auto function = std::ranges::find(graph.functions, source->data.function, &ShaderGraphFunction::id);
		if (function == graph.functions.end() || !function->editable) continue;
		const auto exists = std::ranges::any_of(graph.nodes, [&](const auto& current) {
			return current->data.kind == ShaderNodeKind::Input && current->data.function == source->data.function
				&& symbol(current->data) == symbol(source->data);
		});
		if (exists) continue;
		auto data = source->data;
		data.id = "interface-node-" + std::to_string(graph.nextId++);
		const auto id = data.id;
		auto* target = graph.AddNode(id, std::move(data));
		for (const auto& output : source->outputs)
			target->AddOutput(output->name)->data = output->data;
	}
	for (const auto& function : next.functions)
	{
		if (std::ranges::find(graph.functions, function.id, &ShaderGraphFunction::id) != graph.functions.end()) continue;
		graph.functions.push_back(function);
		std::map<const ShaderGraphData::SocketOutT*, ShaderGraphData::SocketOutT*> outputs;
		std::map<const ShaderGraphData::SocketInT*, ShaderGraphData::SocketInT*> inputs;
		std::map<std::string, std::string> nodeIds;
		for (const auto& source : next.nodes)
			if (source->data.function == function.id)
				nodeIds[source->data.id] = "interface-node-" + std::to_string(graph.nextId++);
		const auto remap = [&](const std::string& id) {
			const auto split = id.find('/');
			const auto found = nodeIds.find(id.substr(0, split));
			return found == nodeIds.end() ? id : found->second + (split == std::string::npos ? "" : id.substr(split));
		};
		for (const auto& source : next.nodes)
		{
			if (source->data.function != function.id) continue;
			auto data = source->data;
			data.id = nodeIds.at(source->data.id);
			data.region = remap(data.region);
			if (data.properties.contains("branch")) data.properties["branch"] = remap(data.properties.at("branch"));
			const auto id = data.id;
			auto* target = graph.AddNode(id, std::move(data));
			for (const auto& socket : source->inputs)
			{
				auto* copy = target->AddInput(socket->name); copy->data = socket->data;
				inputs[socket.get()] = copy;
			}
			for (const auto& socket : source->outputs)
			{
				auto* copy = target->AddOutput(socket->name); copy->data = socket->data;
				outputs[socket.get()] = copy;
			}
		}
		for (const auto& [source, target] : inputs)
			if (source->incoming.from && outputs.contains(source->incoming.from))
				graph.Connect(outputs.at(source->incoming.from), target);
		// New function bodies may contain nested regions, identified independently
		// of computation socket identities. Existing function regions are untouched.
		for (const auto& region : next.regions)
			if (region.function == function.id)
			{
				auto copy = region;
				copy.id = remap(copy.id); copy.parent = remap(copy.parent); copy.conditionNode = remap(copy.conditionNode);
				graph.regions.push_back(std::move(copy));
			}
	}
	graph.sourceTree = ast.tree;
	graph.declarations = next.declarations;
	graph.CompleteTerminals();
}

} // namespace neurus
