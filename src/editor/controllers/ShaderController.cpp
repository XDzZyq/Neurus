/**
 * @file ShaderController.cpp
 * @brief Event-driven shader lifecycle: create, compile, code edit, struct edit.
 *
 * Handlers edit pooled CPU shaders directly; gestures stay private to the controller.
 * Scene/graph ownership and active selection stay at the Editor boundary.
 * Shader compilation uses the existing transactional publication path.
 */

#include "editor/controllers/ShaderController.hpp"
#include "editor/operations/ShaderEditOperations.hpp"
#include "editor/RenderManager.hpp"
#include "editor/controllers/MutationNotify.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/OperationEvents.hpp"
#include "editor/events/EditorEvents.hpp"
#include "editor/operations/IOperationSink.hpp"
#include "editor/operations/ShaderOperations.hpp"
#include "editor/operations/PassShaderStageOperation.hpp"

#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "asset/data/shader/ShaderUnit.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/ShaderLibrary.hpp"
#include "shader/ShaderGenerator.hpp"
#include "shader/ShaderParser.hpp"
#include "shader/ShaderAstBackend.hpp"
#include "shader/ShaderGraphTranslator.hpp"
#include "shader/NeuralShader.hpp"

#include "core/Log.hpp"
#include "asset/data/render_graph/PassKinds.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/RenderShader.hpp"

#include <algorithm>
#include <cctype>
#include <memory>
#include <string>
#include <variant>
#include <type_traits>
#include <charconv>
#include <cmath>
#include <map>
#include <set>

namespace {
void reportCompileError(int shaderUid, neurus::ShaderType stage, const std::string& error)
{
	NEURUS_ERR("[ShaderController] Shader compile failed: shader=" << shaderUid
	           << " stage=" << neurus::ShaderData::TypeToString(stage) << ": " << error);
}

// The same container addressing is used for initial edits and history replay.
template<class Fn>
bool visitShaderList(neurus::ShaderStruct& parsed, neurus::ShaderSection section, int parentIndex, Fn&& fn)
{
	if (parentIndex >= 0)
	{
		auto* blocks = section == neurus::ShaderSection::StructDefs ? &parsed.struct_def_list
			: section == neurus::ShaderSection::UniformBuffers ? &parsed.ubuffer_list
			: section == neurus::ShaderSection::StorageBuffers ? &parsed.SB_list : nullptr;
		if (!blocks || parentIndex >= static_cast<int>(blocks->size()))
			return false;
		return fn((*blocks)[parentIndex].fields);
	}
	switch (section)
	{
	case neurus::ShaderSection::Attributes:    return fn(parsed.AB_list);
	case neurus::ShaderSection::PassOutputs:   return fn(parsed.pass_list);
	case neurus::ShaderSection::Inputs:        return fn(parsed.input_list);
	case neurus::ShaderSection::Outputs:       return fn(parsed.output_list);
	case neurus::ShaderSection::Uniforms:      return fn(parsed.uniform_list);
	case neurus::ShaderSection::Functions:     return fn(parsed.func_list);
	case neurus::ShaderSection::PushConstants: return fn(parsed.push_constants);
	case neurus::ShaderSection::StructDefs:    return fn(parsed.struct_def_list);
	case neurus::ShaderSection::UniformBuffers: return fn(parsed.ubuffer_list);
	case neurus::ShaderSection::StorageBuffers: return fn(parsed.SB_list);
	case neurus::ShaderSection::SpecializationConstants: return fn(parsed.spec_constants);
	case neurus::ShaderSection::StageSettings: return false;
	}
	return false;
}

template<class Fn>
bool visitShaderProperty(neurus::ShaderStruct& parsed, neurus::ShaderSection section,
                        int index, int subIndex, const std::string& field, Fn&& fn)
{
	if (section == neurus::ShaderSection::StageSettings)
	{
		if (field == "version") return fn(parsed.version);
		if (field == "local_size_x") return fn(parsed.local_size_x);
		if (field == "local_size_y") return fn(parsed.local_size_y);
		if (field == "local_size_z") return fn(parsed.local_size_z);
		return false;
	}
	const bool member = subIndex >= 0 && (section == neurus::ShaderSection::StructDefs
		|| section == neurus::ShaderSection::UniformBuffers || section == neurus::ShaderSection::StorageBuffers);
	return visitShaderList(parsed, section, member ? index : -1, [&](auto& list) {
		const int elementIndex = member ? subIndex : index;
		if (elementIndex < 0 || elementIndex >= static_cast<int>(list.size()))
			return false;
		auto& element = list[elementIndex];
		using T = std::decay_t<decltype(element)>;
		if (field == "name")
			return fn(element.name);
		if constexpr (requires { element.location; })
			if (field == "location") return fn(element.location);
		if constexpr (requires { element.binding; })
			if (field == "binding") return fn(element.binding);
		if constexpr (requires { element.count; })
			if (field == "count") return fn(element.count);
		if constexpr (requires { element.offset; })
			if (field == "offset") return fn(element.offset);
		if constexpr (requires { element.defaultVal; })
			if (field == "default") return fn(element.defaultVal);
		if constexpr (requires { element.varName; })
			if (field == "varName") return fn(element.varName);
		if constexpr (requires { element.body; })
			if (field == "body") return fn(element.body);
		if (field != "type")
			return false;
		if constexpr (std::is_same_v<T, neurus::S_IO> || std::is_same_v<T, neurus::S_Uniform>)
		{
			auto& spelling = [&]() -> std::string& {
				if constexpr (std::is_same_v<T, neurus::S_IO>) return element.typeName;
				else return element.actualType;
			}();
			// Preserve empty/custom spellings exactly instead of round-tripping through the parser.
			auto value = std::pair{element.type, spelling};
			if (!fn(value)) return false;
			element.type = value.first;
			spelling = std::move(value.second);
			return true;
		}
		else if constexpr (std::is_same_v<T, neurus::S_Func>)
		{
			auto value = std::pair{element.returnType, element.returnTypeName};
			if (!fn(value)) return false;
			element.returnType = value.first;
			element.returnTypeName = std::move(value.second);
			return true;
		}
		else if constexpr (std::is_same_v<T, neurus::S_PushConstant>) return fn(element.typeName);
		else if constexpr (std::is_same_v<T, neurus::S_SpecConstant>) return fn(element.type);
		else return fn(element.varName);
	});
}


std::string UniqueName(const std::string& base, const std::vector<std::string>& existing)
{
	auto exists = [&](const std::string& n) {
		return std::find(existing.begin(), existing.end(), n) != existing.end();
	};
	if (!exists(base)) return base;
	for (int i = 2; ; ++i)
	{
		std::string candidate = base + "_" + std::to_string(i);
		if (!exists(candidate)) return candidate;
	}
}

// Default generation is an intention: the resulting exact element is emitted as a change.
template<class T>
T makeShaderElement(neurus::ShaderSection section, const std::vector<T>& list)
{
	std::vector<std::string> names;
	for (const auto& element : list) names.push_back(element.name);
	if constexpr (std::is_same_v<T, neurus::S_IO>)
	{
		const bool attribute = section == neurus::ShaderSection::Attributes;
		const bool output = section == neurus::ShaderSection::PassOutputs;
		return {attribute || output ? static_cast<int>(list.size()) : 0,
			UniqueName(attribute ? "new_attr" : output ? "new_output" : "new_field", names),
			neurus::ParaType::FLOAT, "", neurus::Interp::Smooth};
	}
	else if constexpr (std::is_same_v<T, neurus::S_Uniform>)
	{
		const auto* name = section == neurus::ShaderSection::Inputs ? "new_input"
		                 : section == neurus::ShaderSection::Outputs ? "new_output" : "new_uniform";
		return {UniqueName(name, names), neurus::ParaType::FLOAT, 1, -1, "", ""};
	}
	else if constexpr (std::is_same_v<T, neurus::S_Func>)
		return {neurus::ParaType::FLOAT, UniqueName("new_func", names), "", {}};
	else if constexpr (std::is_same_v<T, neurus::S_PushConstant>)
		return {UniqueName("new_pc", names), 0, 0, "float"};
	else if constexpr (std::is_same_v<T, neurus::S_SpecConstant>)
		return {static_cast<uint32_t>(list.size()), UniqueName("new_constant", names), neurus::ParaType::FLOAT, 0.0f};
	else
		return {0, UniqueName("NewStruct", names), {}, ""};
}

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------

/**
 * @brief Resolves a pooled shader by UID for the shader-keyed event family.
 * @return Non-owning ShaderData*, or nullptr if the id is stale or not a shader.
 */
neurus::ShaderData* ResolveShaderData(const neurus::ControllerContext& ctx, int shaderUid)
{
	auto shader = ctx.resources.Get<neurus::ShaderData>(shaderUid);
	return shader.get();
}

// Pooled edits use the same UID whether the caller reached it from a mesh or a pass.
using neurus::PassShaderEditSource;

// Check parsed declarations, not the previous artifact. Built-in buffers that
// aren't graph ports still occupy fixed descriptor bindings (including cameras).
void ValidateStageInterface(const neurus::ControllerContext& ctx, int uid, neurus::ShaderType stage,
                            const neurus::ShaderStruct& parsed)
{
	using namespace neurus;
	if (!ctx.render || !ctx.render->ReferencesShader(uid)) return;
	const auto shader = ctx.resources.Get<ShaderData>(uid);
	std::unique_ptr<ShaderData> candidate;
	for (const auto& node : ctx.render->Graph().nodes)
	{
		const auto* pass = node->data.Pass();
		if (!pass || pass->shader.get() != shader.get()
		    || pass->kind == "CustomComputePass" || pass->kind == "NeuralPass") continue;
		const auto* kind = FindPassKind(pass->kind);
		if (!kind || kind->shaders.empty()) throw std::invalid_argument(node->name + ": no shader recipe");
		const auto expected = ctx.render->Defaults().ShaderFor(kind->shaders.front().name);
		if (!expected || !expected->HasStage(stage)) throw std::invalid_argument(node->name + ": incompatible shader stage");
		const auto& reference = expected->GetStage(stage).parsed;
		if (const auto problem = BuiltInStageBindingProblem(reference, parsed); !problem.empty())
			throw std::invalid_argument(node->name + ": " + problem);
		if (!candidate)
		{
			if (shader->GetType() == ShaderType::COMPUTE) candidate = std::make_unique<ComputeShader>();
			else candidate = std::make_unique<RenderShader>();
			for (const auto type : {ShaderType::VERTEX, ShaderType::FRAGMENT, ShaderType::COMPUTE, ShaderType::GEOMETRY})
				if (const auto* unit = shader->FindStage(type))
					candidate->GetStage(type).parsed = type == stage ? parsed : unit->parsed;
		}
		const ShaderData* selected[] = {candidate.get()};
		const ShaderData* builtin[] = {expected.get()};
		const auto ports = ExtractPassPorts(pass->kind, selected);
		if (!ports.problems.empty() || !ports.SameRoles(ExtractPassPorts(pass->kind, builtin)))
			throw std::invalid_argument(node->name + ": shader changes the built-in port contract");
	}
}

void QueueStage(const neurus::ControllerContext& ctx, int uid, neurus::ShaderType type,
                const neurus::ShaderUnit& before, const neurus::ShaderUnit& after,
                PassShaderEditSource source, bool portsChanged, const std::string& origin = {})
{
	using namespace neurus;
	auto transition = std::make_shared<ShaderStageTransition>(ShaderStageTransition{uid, type, before, after, portsChanged});
	ctx.events.Emit(editor::event::ShaderDraftQueued{std::make_shared<ShaderDraft>(ShaderDraft{source, transition, origin})});
	ctx.ops.Submit(std::make_unique<SetPassShaderStageOp>(std::move(transition)));
}

template<class Write>
bool EditPassStage(const neurus::ControllerContext& ctx, int uid, int stage, neurus::ShaderUnit& live,
                   PassShaderEditSource source, Write write, std::string* error = nullptr, const std::string& origin = {})
{
	if (!ctx.render || !ctx.render->ReferencesShader(uid))
		return false;
	try
	{
		const auto type = static_cast<neurus::ShaderType>(stage);
		const auto before = live;
		const bool structure = source == PassShaderEditSource::Structure;
		if (structure)
		{
			auto draft = before;
			write(draft);
			ValidateStageInterface(ctx, uid, type, draft.parsed);
			draft.compileDirty = true;
			ctx.events.Emit(neurus::editor::event::PassShaderStageSetRequested{uid, type, draft, true, false});
		}
		QueueStage(ctx, uid, type, before, live, source, structure, origin);
	}
	catch (const std::exception& failure)
	{
		ctx.events.Emit(neurus::editor::event::OperationRejected{failure.what()});
		if (!error)
			throw;
		*error = failure.what();
	}
	return true;
}

neurus::ShaderUnit* FindUnit(const neurus::ControllerContext& ctx, int uid, int stage,
                             std::string* error = nullptr)
{
	if (ctx.isReadOnly && ctx.isReadOnly(uid))
	{
		const std::string message = "External shader is read-only; Make Local before editing UID " +
			std::to_string(uid);
		ctx.events.Emit(neurus::editor::event::OperationRejected{message});
		if (error) *error = message;
		return nullptr;
	}
	const auto type = static_cast<neurus::ShaderType>(stage);
	auto* shader = ResolveShaderData(ctx, uid);
	auto* unit = shader ? shader->FindStage(type) : nullptr;
	if (!unit && error)
		*error = "shader stage not found for UID " + std::to_string(uid);
	return unit;
}

/**
 * @brief Handles editor::intent::SetShaderUnitCode: assigns a stage's code and records one op.
 *
 * Addresses the pooled ShaderData UID, so it works for a mesh shader and for a
 * standalone ComputeShader. The unit version bumps so the panel refreshes.
 */
void OnUnitCodeSet(const neurus::editor::intent::SetShaderUnitCode& e, const neurus::ControllerContext& ctx)
{
	auto* unit = FindUnit(ctx, e.shaderUid, e.stage, e.error);
	if (!unit || unit->code == e.code) return;
	// Checked assignments (including scripts) reject definite grammar errors.
	// UI typing uses ShaderCodeSetRequested directly and may remain incomplete.
	if (e.error || (ctx.render && ctx.render->ReferencesShader(e.shaderUid)))
	{
		const auto parsed = neurus::ShaderParser::ParseShaderStructure(e.code);
		try
		{
			if (neurus::ShaderAstBackend::IsDefiniteSyntaxError(parsed.ast.error))
				throw std::invalid_argument(parsed.ast.error);
			if (parsed.ast.error.empty())
				ValidateStageInterface(ctx, e.shaderUid, static_cast<neurus::ShaderType>(e.stage), parsed);
		}
		catch (const std::invalid_argument& failure)
		{
			ctx.events.Emit(neurus::editor::event::OperationRejected{failure.what()});
			if (!e.error) throw;
			*e.error = failure.what();
			return;
		}
	}
	ctx.events.Emit(neurus::editor::event::ShaderCodeSetRequested{
		e.shaderUid, static_cast<neurus::ShaderType>(e.stage), e.code});
}

/**
 * @brief Handles editor::intent::SetShaderUnitStruct: assigns a stage's whole IR and records one op.
 */
void OnUnitStructSet(const neurus::editor::intent::SetShaderUnitStruct& e, const neurus::ControllerContext& ctx)
{
	auto* unit = FindUnit(ctx, e.shaderUid, e.stage, e.error);
	if (!unit) return;
	if (EditPassStage(ctx, e.shaderUid, e.stage, *unit, PassShaderEditSource::Structure,
	                  [&](auto& stage) {
			const bool bodyChanged = stage.parsed.Main != e.parsed.Main || stage.parsed.func_list != e.parsed.func_list;
			auto previousAST = stage.parsed.ast;
			stage.parsed = e.parsed;
			if (stage.parsed.ast.tree.empty()) stage.parsed.ast = std::move(previousAST);
			if (bodyChanged) { stage.graphAuthored = false; stage.graphError.clear(); }
			if (stage.graphAuthored && stage.graph)
			{
				const auto source = neurus::ShaderGenerator::Generate(stage.parsed);
				auto ast = neurus::ShaderParser::ParseShaderCode(source, static_cast<neurus::ShaderType>(e.stage)).ast;
				auto graph = stage.graph->Clone();
				neurus::ShaderGraphTranslator::UpdateInterface(*graph, ast);
				stage.graph = std::move(graph);
			}
		}, e.error, e.origin))
		return;

	ctx.events.Emit(neurus::editor::event::ShaderUnitStructSetRequested{e.shaderUid, e.stage, e.parsed});
}

/**
 * @brief Handles editor::intent::CompileShaderUnit: parses/generates and compiles a stage.
 *
 * Returns compiler diagnostics through the request. For a pass shader, this
 * also flushes earlier edits to that stage. editor::event::ShaderCompiled identifies
 * the pooled resource when its compiled version becomes available.
 */
void OnUnitCompile(const neurus::editor::intent::CompileShaderUnit& e,
                   const neurus::ControllerContext& ctx)
{
	if (e.result)
		*e.result = {};
	if (ctx.isReadOnly && ctx.isReadOnly(e.shaderUid))
	{
		const std::string message = "External shader is read-only; Make Local before editing UID " +
			std::to_string(e.shaderUid);
		ctx.events.Emit(neurus::editor::event::OperationRejected{message});
		if (e.result) e.result->error = message;
		return;
	}
	neurus::ShaderData* shader = ResolveShaderData(ctx, e.shaderUid);
	neurus::ShaderUnit* unit =
		shader ? shader->FindStage(static_cast<neurus::ShaderType>(e.stage)) : nullptr;
	if (!unit)
	{
		if (e.result != nullptr) e.result->error = "shader stage not found";
		return;
	}

	const auto type = static_cast<neurus::ShaderType>(e.stage);
	std::string* error = e.result ? &e.result->error : nullptr;

	try
	{
		if (EditPassStage(ctx, e.shaderUid, e.stage, *unit,
		                  e.unitType == 0 ? PassShaderEditSource::CompileCode : PassShaderEditSource::Structure, [](auto&) {}, error))
		{
			if (error && !error->empty())
			{
				reportCompileError(e.shaderUid, type, *error);
				return;
			}
			ctx.events.Emit(neurus::editor::event::GraphFlushRequested{e.shaderUid, type, error});
			if (error && !error->empty())
				reportCompileError(e.shaderUid, type, *error);
			if (e.result)
				e.result->ok = e.result->error.empty();
			return;
		}
		auto compiled = *unit;
		neurus::ShaderLibrary::CompileEditedUnit(compiled, type, shader->GetName(), e.unitType != 0);
		*unit = std::move(compiled);
		unit->compileError.clear();
		unit->compileDirty = false;

		unit->BumpVersion();
		neurus::notify::Mutated(ctx.events);

		shader->BumpVersion();
		ctx.events.Emit(neurus::editor::event::ShaderCompiled{ shader->GetObjectID() });

		if (e.result != nullptr) e.result->ok = true;
		NEURUS_LOG("[ShaderController] Unit compiled: shader=" << e.shaderUid
		           << " stage=" << e.stage << " (unitType=" << e.unitType << ")");
	}
	catch (const std::exception& ex)
	{
		unit->compileError = ex.what();
		if (e.result != nullptr) e.result->error = ex.what();
		reportCompileError(e.shaderUid, type, unit->compileError);
	}
}

} // anonymous namespace

namespace neurus {

namespace {

void recordCode(const ControllerContext& ctx, int uid, ShaderType stage,
	            std::string before, const ShaderUnit& after)
{
	if (before == after.code) return;
	ctx.ops.Submit(std::make_unique<SetShaderCodeOp>(uid, stage, std::move(before), after.code));
}

void markGraphEdited(ShaderUnit& unit, bool authored)
{
	unit.graphAuthored = authored;
	unit.graphError.clear();
	unit.compileError.clear();
	unit.compileDirty = true;
}

bool SameNodeFields(const ShaderGraphData::NodeType* a, const ShaderGraphData::NodeType* b)
{
	if (!a || !b) return a == b;
	if (a->name != b->name || a->data != b->data
	    || a->inputs.size() != b->inputs.size() || a->outputs.size() != b->outputs.size()) return false;
	for (std::size_t i = 0; i < a->inputs.size(); ++i)
		if (a->inputs[i]->name != b->inputs[i]->name || a->inputs[i]->data != b->inputs[i]->data) return false;
	for (std::size_t i = 0; i < a->outputs.size(); ++i)
		if (a->outputs[i]->name != b->outputs[i]->name || a->outputs[i]->data != b->outputs[i]->data) return false;
	return true;
}

using GraphLinkKey = std::pair<std::string, std::string>;
using GraphLinks = std::map<GraphLinkKey, ShaderGraphConnectionValue>;

GraphLinks ConnectedInputs(const ShaderGraphData& graph)
{
	GraphLinks links;
	for (const auto& node : graph.nodes)
		for (const auto& input : node->inputs)
			if (input->incoming.from)
				links.emplace(GraphLinkKey{node->data.id, input->data.id},
				              graph.ConnectionValue(node->data.id, input->data.id));
	return links;
}

/// Build replayable deltas from the controller's two CPU snapshots, with links detached
/// before boundary sockets change and reconnected after both boundaries exist.
std::vector<std::unique_ptr<Operation>> LoopZoneOperations(
	int uid, ShaderType stage, const ShaderGraphData& before, const ShaderGraphData& after,
	bool beforeAuthored, bool afterAuthored)
{
	std::vector<std::unique_ptr<Operation>> disconnects, nodes, metadata, connects;
	std::set<std::string> nodeIds, changedNodes;
	std::map<std::string, std::size_t> beforePositions, afterPositions;
	for (std::size_t i = 0; i < before.nodes.size(); ++i)
	{
		const auto& id = before.nodes[i]->data.id;
		nodeIds.insert(id); beforePositions.emplace(id, i);
	}
	for (std::size_t i = 0; i < after.nodes.size(); ++i)
	{
		const auto& id = after.nodes[i]->data.id;
		nodeIds.insert(id); afterPositions.emplace(id, i);
	}
	std::vector<std::string> orderedNodeIds(nodeIds.begin(), nodeIds.end());
	// A composite undo reverses its children: remove in descending old order so
	// undo restores ascending old order, and add in ascending new order for redo.
	std::ranges::sort(orderedNodeIds, [&](const auto& a, const auto& b) {
		const auto order = [&](const auto& id) {
			const auto old = beforePositions.find(id), now = afterPositions.find(id);
			if (now == afterPositions.end()) return std::pair{0, before.nodes.size() - old->second};
			if (old != beforePositions.end()) return std::pair{1, old->second};
			return std::pair{2, now->second};
		};
		return order(a) < order(b);
	});
	for (const auto& id : orderedNodeIds)
	{
		if (SameNodeFields(before.Find(id), after.Find(id))) continue;
		changedNodes.insert(id);
		auto oldValue = before.NodeValue(id), newValue = after.NodeValue(id);
		if (oldValue) oldValue->links.clear();
		if (newValue) newValue->links.clear();
		nodes.push_back(std::make_unique<ShaderGraphNodeOp>(uid, stage, id,
			std::move(oldValue), std::move(newValue), before.nextId, after.nextId,
			beforeAuthored, afterAuthored));
	}
	const auto oldLinks = ConnectedInputs(before), newLinks = ConnectedInputs(after);
	std::set<GraphLinkKey> linkKeys;
	for (const auto& [key, value] : oldLinks) linkKeys.insert(key);
	for (const auto& [key, value] : newLinks) linkKeys.insert(key);
	for (const auto& key : linkKeys)
	{
		const auto old = oldLinks.find(key), now = newLinks.find(key);
		const bool oldExists = old != oldLinks.end(), newExists = now != newLinks.end();
		const bool touched = changedNodes.contains(key.first)
			|| (oldExists && changedNodes.contains(old->second.sourceNode))
			|| (newExists && changedNodes.contains(now->second.sourceNode));
		if (oldExists && newExists && !touched
		    && old->second.sourceNode == now->second.sourceNode
		    && old->second.output == now->second.output
		    && old->second.inputType == now->second.inputType
		    && old->second.nodeType == now->second.nodeType
		    && old->second.outputType == now->second.outputType) continue;
		if (oldExists)
		{
			auto blank = old->second;
			blank.sourceNode.clear(); blank.output.clear();
			disconnects.push_back(std::make_unique<ShaderGraphConnectionOp>(uid, stage,
				key.first, key.second, old->second, blank, beforeAuthored, afterAuthored));
		}
		if (newExists)
		{
			auto blank = now->second;
			blank.sourceNode.clear(); blank.output.clear();
			connects.push_back(std::make_unique<ShaderGraphConnectionOp>(uid, stage,
				key.first, key.second, blank, now->second, beforeAuthored, afterAuthored));
		}
	}
	using RegionKey = std::pair<std::string, std::string>;
	std::set<RegionKey> regionIds;
	for (const auto& region : before.regions) regionIds.emplace(region.function, region.id);
	for (const auto& region : after.regions) regionIds.emplace(region.function, region.id);
	for (const auto& [function, id] : regionIds)
	{
		const auto old = std::ranges::find_if(before.regions, [&](const auto& region) {
			return region.function == function && region.id == id;
		});
		const auto now = std::ranges::find_if(after.regions, [&](const auto& region) {
			return region.function == function && region.id == id;
		});
		if (old != before.regions.end() && now != after.regions.end() && *old == *now) continue;
		metadata.push_back(std::make_unique<ShaderGraphRegionOp>(uid, stage, function, id,
			old == before.regions.end() ? std::nullopt : std::optional<ShaderGraphRegion>{*old},
			now == after.regions.end() ? std::nullopt : std::optional<ShaderGraphRegion>{*now},
			old == before.regions.end() ? 0 : static_cast<std::size_t>(old - before.regions.begin()),
			now == after.regions.end() ? 0 : static_cast<std::size_t>(now - after.regions.begin()),
			beforeAuthored, afterAuthored));
	}
	std::set<std::string> loopIds;
	for (const auto& loop : before.loops) loopIds.insert(loop.id);
	for (const auto& loop : after.loops) loopIds.insert(loop.id);
	for (const auto& id : loopIds)
	{
		const auto old = std::ranges::find(before.loops, id, &ShaderGraphLoop::id);
		const auto now = std::ranges::find(after.loops, id, &ShaderGraphLoop::id);
		if (old != before.loops.end() && now != after.loops.end() && *old == *now) continue;
		if (old != before.loops.end() && now != after.loops.end())
		{
			auto oldBase = *old, newBase = *now;
			oldBase.carried.clear(); newBase.carried.clear();
			if (oldBase == newBase)
			{
				std::set<std::string> slotIds;
				for (const auto& slot : old->carried) slotIds.insert(slot.id);
				for (const auto& slot : now->carried) slotIds.insert(slot.id);
				for (const auto& slotId : slotIds)
				{
					const auto oldSlot = std::ranges::find(old->carried, slotId, &ShaderGraphLoopSlot::id);
					const auto newSlot = std::ranges::find(now->carried, slotId, &ShaderGraphLoopSlot::id);
					if (oldSlot != old->carried.end() && newSlot != now->carried.end() && *oldSlot == *newSlot) continue;
					metadata.push_back(std::make_unique<ShaderGraphLoopSlotOp>(uid, stage, id, slotId,
						oldSlot == old->carried.end() ? std::nullopt : std::optional<ShaderGraphLoopSlot>{*oldSlot},
						newSlot == now->carried.end() ? std::nullopt : std::optional<ShaderGraphLoopSlot>{*newSlot},
						oldSlot == old->carried.end() ? 0 : static_cast<std::size_t>(oldSlot - old->carried.begin()),
						newSlot == now->carried.end() ? 0 : static_cast<std::size_t>(newSlot - now->carried.begin()),
						beforeAuthored, afterAuthored));
				}
				continue;
			}
		}
		metadata.push_back(std::make_unique<ShaderGraphLoopOp>(uid, stage, id,
			old == before.loops.end() ? std::nullopt : std::optional<ShaderGraphLoop>{*old},
			now == after.loops.end() ? std::nullopt : std::optional<ShaderGraphLoop>{*now},
			old == before.loops.end() ? 0 : static_cast<std::size_t>(old - before.loops.begin()),
			now == after.loops.end() ? 0 : static_cast<std::size_t>(now - after.loops.begin()),
			beforeAuthored, afterAuthored));
	}
	std::vector<std::unique_ptr<Operation>> edits;
	auto append = [&](auto& source) {
		for (auto& op : source) edits.push_back(std::move(op));
	};
	append(disconnects); append(nodes); append(metadata); append(connects);
	return edits;
}

void compileEditorShader(const ControllerContext& ctx, int shaderUid, ShaderType stage, bool fromStructure)
{
	if (ctx.isReadOnly && ctx.isReadOnly(shaderUid))
	{
		ctx.events.Emit(editor::event::OperationRejected{
			"External shader is read-only; Make Local before editing UID " + std::to_string(shaderUid)});
		return;
	}
	auto shader = ctx.resources.Get<ShaderData>(shaderUid);
	auto* unit = shader ? shader->FindStage(stage) : nullptr;
	if (!unit)
		return;
	try
	{
		QueueStage(ctx, shaderUid, stage, *unit, *unit,
			fromStructure ? PassShaderEditSource::Structure : PassShaderEditSource::CompileCode, false);
		unit->compileError.clear();
		unit->compileDirty = false;
	}
	catch (const std::exception& failure)
	{
		unit->compileError = failure.what();
		reportCompileError(shaderUid, stage, unit->compileError);
	}
}

ShaderData& RequireShader(const ControllerContext& ctx, int uid, ShaderType stage)
{
	if (ctx.isReadOnly && ctx.isReadOnly(uid))
		throw std::invalid_argument("External shader is read-only; Make Local before editing UID " +
			std::to_string(uid));
	const auto shader = ctx.resources.Get<ShaderData>(uid);
	if (!shader || !shader->HasStage(stage))
		throw std::invalid_argument("Missing shader stage for UID " + std::to_string(uid));
	return *shader;
}

// Resolve every use before renaming any socket. A shared shader with an
// incompatible interface must leave the links of all its consumers intact.
bool ReconcileStagePorts(const ControllerContext& ctx, const ShaderData& shader)
{
	auto graph = ctx.render ? ctx.render->GraphData() : ResourceRef<RenderGraphData>{};
	if (!graph)
		return false;
	std::vector<std::pair<RenderGraphData::NodeType*, CPUPorts>> changed;
	for (const auto& node : graph->nodes)
	{
		if (!node->data.Pass() || node->data.Pass()->shader.get() != &shader)
			continue;
		const auto& catalog = ctx.render->Defaults().Ports();
		auto ports = EffectivePassPorts(node->data, catalog);
		if (!ports.problems.empty())
			throw std::invalid_argument(node->name + ": " + ports.problems.front());
		if (node->data.Kind() == "CustomComputePass" || node->data.Kind() == "NeuralPass")
		{
			changed.emplace_back(node.get(), std::move(ports));
			continue;
		}

		bool renamed = false;
		const auto check = [&](const auto& sockets) {
			for (const auto& socket : sockets)
			{
				const auto& data = socket->data;
				const auto* port = ports.FindRole({data.name, data.direction, data.type, data.binding, data.location});
				if (!port)
					throw std::invalid_argument(node->name + "." + socket->name + ": incompatible shader socket");
				renamed |= socket->name != port->name;
			}
		};
		check(node->inputs);
		check(node->outputs);
		if (renamed)
			changed.emplace_back(node.get(), std::move(ports));
	}
	bool reconciled = false;
	for (auto& [node, ports] : changed)
	{
		const auto beforePresentation = project::ToRecord(*node);
		const auto beforeSceneOutputs = graph->sceneOutputs;
		const auto beforeInputs = [&] {
			std::vector<CPUPort> result;
			for (const auto& socket : node->inputs) result.push_back(socket->data);
			return result;
		}();
		const auto beforeOutputs = [&] {
			std::vector<CPUPort> result;
			for (const auto& socket : node->outputs) result.push_back(socket->data);
			return result;
		}();
		ReconcilePassPorts(*graph, *node, ports);
		const auto changedInterface = [&](const auto& sockets, const auto& before) {
			if (sockets.size() != before.size()) return true;
			for (std::size_t i = 0; i < sockets.size(); ++i)
				if (sockets[i]->data != before[i]) return true;
			return false;
		};
		if (changedInterface(node->inputs, beforeInputs) || changedInterface(node->outputs, beforeOutputs))
		{
			graph->SyncMember(*node);
			reconciled = true;
		}
		reconciled |= beforePresentation != project::ToRecord(*node)
		           || beforeSceneOutputs != graph->sceneOutputs;
	}
	return reconciled;
}

// Structure edits are CPU document edits. Keep their graph feedback independent of compilation.
void refreshShaderStructure(const ControllerContext& ctx, int shaderUid)
{
	if (!ctx.render || !ctx.render->ReferencesShader(shaderUid))
		return;
	ctx.render->InvalidateGraphView();
	const auto shader = ctx.resources.Get<ShaderData>(shaderUid);
	if (!shader)
		return;
	try
	{
		ReconcileStagePorts(ctx, *shader);
	}
	catch (const std::invalid_argument& failure)
	{
		// An unsupported interface remains editable and is reported in the graph panel.
		ctx.render->SetGraphEditError(failure.what());
	}
}

// Source is a CPU draft; only explicit compilation replaces bytecode.
void markCodeEdited(ShaderUnit& unit)
{
	unit.graphAuthored = false;
	unit.compileError.clear();
	unit.graphError.clear();
	unit.parsed.ast = {};
	unit.compileDirty = true;
}

void refreshShaderCode(const ControllerContext& ctx, int uid, ShaderUnit& unit, ShaderType stage)
{
	if (!ctx.render || !ctx.render->ReferencesShader(uid)) return;
	auto parsed = unit.graph ? ShaderParser::ParseShaderCode(unit.code, stage)
		: ShaderParser::ParseShaderStructure(unit.code);
	if (parsed.ast.error.empty())
	{
		unit.parsed = std::move(parsed);
		if (unit.graph)
			ShaderLibrary::RefreshGraph(unit, stage);
	}
	else
		unit.parsed.ast = std::move(parsed.ast);
	refreshShaderStructure(ctx, uid);
}

// Legacy field operations remain replayable; their edits also become visible in
// the code and AST views without compiling or replacing the last working SPIR-V.
void generateEditedStructure(ShaderUnit& unit, ShaderType stage,
	const std::map<std::string, std::string>& symbolRenames = {},
	const std::map<std::string, std::string>& memberRenames = {},
	const std::optional<std::string>& replaySource = std::nullopt)
{
	unit.compileDirty = true;
	try
	{
		// History replays the exact source produced by a field edit. The bridge's
		// emitter canonicalizes GLSL, so an inverse field value alone loses formatting.
		const auto code = replaySource ? *replaySource : ShaderLibrary::GenerateEditedStructure(unit);
		if (replaySource)
			unit.code = code;
		auto parsed = unit.graph ? ShaderParser::ParseShaderCode(code, stage)
			: ShaderParser::ParseShaderStructure(code);
		if (!parsed.ast.error.empty())
			throw std::invalid_argument(parsed.ast.error);
		// Fine-grained field history owns exact spellings and list ordering.
		// Refresh the AST without normalizing those editable legacy values.
		if (unit.graph)
		{
			auto projection = unit.parsed;
			projection.ast = {};
			parsed.ast.legacySource = ShaderGenerator::Generate(projection);
		}
		unit.code = code;
		unit.parsed.ast = std::move(parsed.ast);
		unit.compileError.clear();
		if (unit.graphAuthored && unit.graph)
		{
			auto graph = unit.graph->Clone();
			ShaderGraphTranslator::UpdateInterface(*graph, unit.parsed.ast, symbolRenames, memberRenames);
			unit.graph = std::move(graph);
			const auto lowered = ShaderGraphTranslator::ToAST(*unit.graph);
			unit.graphError = lowered.Ok() ? std::string{} : lowered.diagnostics.empty()
				? lowered.ast.error : lowered.diagnostics.front();
			if (lowered.Ok())
			{
				unit.code = ShaderAstBackend::Generate(lowered.ast);
				unit.parsed.ast = ShaderParser::ParseShaderCode(unit.code, stage).ast;
			}
		}
		else if (unit.graph)
			ShaderLibrary::RefreshGraph(unit, stage);
	}
	catch (const std::exception& failure)
	{
		// Keep the last lossless tree so correcting or undoing the field edit
		// can patch it again without regenerating unsupported declarations.
		unit.parsed.ast.error = failure.what();
	}
}

// A pooled stage can acquire a graph consumer after a mesh-only edit was recorded.
template<class Write>
void applyUnitEdit(const neurus::ControllerContext& ctx, int uid, int stage, PassShaderEditSource source, Write write)
{
	auto* live = FindUnit(ctx, uid, stage);
	if (!live)
		return;
	if (!ctx.render || !ctx.render->ReferencesShader(uid))
	{
		write(*live);
		if (source == PassShaderEditSource::Code)
			markCodeEdited(*live);
		else
			generateEditedStructure(*live, static_cast<ShaderType>(stage));
		live->BumpVersion();
		neurus::notify::Mutated(ctx.events);
		return;
	}

	const auto before = *live;
	const auto type = static_cast<neurus::ShaderType>(stage);
	const neurus::ShaderUnit* changed = nullptr;
	bool portsChanged = false;
	try
	{
		write(*live);
		ctx.events.Emit(neurus::editor::event::PassShaderDraftCompileRequested{uid, type, source, before, changed, portsChanged});
		if (changed)
			ctx.events.Emit(neurus::editor::event::ShaderArtifactChanged{uid, portsChanged});
	}
	catch (...)
	{
		ctx.events.Emit(neurus::editor::event::PassShaderStageSetRequested{uid, type, before, portsChanged});
		throw;
	}
}


void CompileDraft(const ControllerContext& ctx, const editor::event::PassShaderDraftCompileRequested& e)
{
	e.changed = nullptr;
	e.portsChanged = false;
	auto& shader = RequireShader(ctx, e.shaderUid, e.stage);
	auto& live = shader.GetStage(e.stage);
	try
	{
		if (e.source == PassShaderEditSource::Code && live.code == e.before.code && !e.before.spv.empty())
		{
			live = e.before;
			return;
		}

		auto compiled = live;
		ShaderLibrary::CompileEditedUnit(compiled, e.stage, shader.GetName(), e.source == PassShaderEditSource::Structure);
		if (compiled.code == e.before.code && compiled.spv == e.before.spv
		    && (e.source == PassShaderEditSource::Code || (e.source == PassShaderEditSource::Structure
		        && !e.before.compileDirty && !e.before.graphAuthored && e.before.compileError.empty())))
		{
			live = e.before;
			if (ReconcileStagePorts(ctx, shader)) ctx.render->InvalidateGraphView();
			return;
		}

		compiled.m_version = e.before.m_version + 1;
		compiled.compileDirty = false;
		std::swap(live, compiled);
		try
		{
			e.portsChanged = ReconcileStagePorts(ctx, shader);
		}
		catch (...)
		{
			std::swap(live, compiled);
			throw;
		}
		e.changed = &live;
	}
	catch (const std::exception& error)
	{
		std::string node = shader.GetName();
		if (ctx.render)
		{
			const auto& nodes = ctx.render->Graph().nodes;
			const auto use = std::ranges::find_if(nodes, [&](const auto& n) { return n->data.Pass() && n->data.Pass()->shader.get() == &shader; });
			if (use != nodes.end()) node = (*use)->name;
		}
		const auto port = ShaderData::TypeToString(e.stage);
		if (!e.diagnostics)
			throw std::invalid_argument(node + "." + port + ": " + error.what());
		e.diagnostics->push_back({node, port, error.what()});
	}
}

void SetShaderGraphPresence(const ControllerContext& ctx,
	const editor::event::ShaderGraphPresenceSetRequested& e)
{
	std::vector<std::pair<ShaderUnit*, ShaderUnit>> stages;
	for (const auto stage : e.stages)
	{
		auto& live = RequireShader(ctx, e.shaderUid, stage).GetStage(stage);
		if (static_cast<bool>(live.graph) == e.present)
			continue;
		auto draft = live;
		draft.graphError.clear();
		if (e.present)
		{
			ShaderLibrary::CreateGraph(draft, stage);
			if (!draft.graph)
			{
				live.graphError = !draft.parsed.ast.error.empty()
					? draft.parsed.ast.error : draft.graphError;
				live.BumpVersion();
				throw std::invalid_argument(live.graphError);
			}
		}
		else
		{
			draft.graph.reset();
			draft.graphAuthored = false;
			draft.parsed.ast = {};
		}
		draft.BumpVersion();
		stages.emplace_back(&live, std::move(draft));
	}
	for (auto& [live, draft] : stages)
		*live = std::move(draft);
	if (!stages.empty())
		ctx.events.Emit(editor::event::SceneModified{});
}

void SetPassShaderStage(const ControllerContext& ctx, const editor::event::PassShaderStageSetRequested& event)
{
	auto& shader = RequireShader(ctx, event.shaderUid, event.stage);
	auto& live = shader.GetStage(event.stage);
	auto target = event.unit;
	// A grouped CPU draft does not advance the compiled revision on every edit.
	target.m_version = live.m_version + (event.artifactChanged ? 1 : 0);
	std::swap(live, target);
	if (event.portsChanged)
	{
		try
		{
			if (ReconcileStagePorts(ctx, shader)) ctx.render->InvalidateGraphView();
		}
		catch (...)
		{
			std::swap(live, target);
			throw;
		}
	}
	if (event.artifactChanged)
		ctx.events.Emit(editor::event::ShaderArtifactChanged{event.shaderUid, event.portsChanged});
}

void SetNeuralCompileError(NeuralShader& shader, const std::string& message)
{
	auto& unit = shader.GetStage(ShaderType::NEURAL);
	unit.compileError = message;
	unit.compileDirty = shader.IsCompileDirty();
	shader.SetErrorMessage(message);
}

void ClearNeuralCompileError(NeuralShader& shader)
{
	auto& unit = shader.GetStage(ShaderType::NEURAL);
	unit.compileError.clear();
	unit.compileDirty = shader.IsCompileDirty();
	shader.SetErrorMessage({});
}

// Applies one published neural program and reconciles every graph consumer.
// Forward compile and history replay share this path, including rollback.
bool ApplyNeuralProgram(const ControllerContext& ctx, NeuralShader& shader, const NeuralProgram& program)
{
	const NeuralProgram before{shader.GetCompiledCode(), shader.GetManifest()};
	const std::string previousError = shader.GetErrorMessage();
	auto& current = shader.GetStage(ShaderType::NEURAL);
	const std::string previousUnitError = current.compileError;
	const bool previousUnitDirty = current.compileDirty;
	shader.SetCompiledProgram(program.source, program.manifest);
	ClearNeuralCompileError(shader);
	bool portsChanged = false;
	try
	{
		portsChanged = ReconcileStagePorts(ctx, shader);
	}
	catch (...)
	{
		shader.SetCompiledProgram(before.source, before.manifest);
		shader.SetErrorMessage(previousError);
		auto& unit = shader.GetStage(ShaderType::NEURAL);
		unit.compileError = previousUnitError;
		unit.compileDirty = previousUnitDirty;
		try
		{
			ReconcileStagePorts(ctx, shader);
		}
		catch (...)
		{
		}
		throw;
	}
	if (portsChanged && ctx.render)
		ctx.render->InvalidateGraphView();
	ctx.events.Emit(editor::event::SceneModified{});
	ctx.events.Emit(editor::event::ShaderArtifactChanged{shader.GetObjectID(), portsChanged});
	// Controller-only tests have no publication controller to notify.
	if (!ctx.render)
		ctx.events.Emit(editor::event::ShaderCompiled{shader.GetObjectID()});
	return portsChanged;
}

void CompileNeuralShader(const ControllerContext& ctx, int shaderUid, std::string* error)
{
	auto shader = ctx.resources.Get<NeuralShader>(shaderUid);
	const auto fail = [&](const std::string& message) {
		if (shader)
		{
			SetNeuralCompileError(*shader, message);
			reportCompileError(shaderUid, ShaderType::NEURAL, message);
		}
		if (error)
			*error = message;
		else
			ctx.events.Emit(editor::event::OperationRejected{message});
	};
	if (!shader)
	{
		fail("Neural shader does not exist");
		return;
	}
	if (ctx.isReadOnly && ctx.isReadOnly(shaderUid))
	{
		fail("External shader is read-only; Make Local before editing UID " + std::to_string(shaderUid));
		return;
	}
	const std::string& source = shader->GetCode();
	if (std::ranges::all_of(source, [](const unsigned char c) { return std::isspace(c); }))
	{
		fail("Neural pass source is empty");
		return;
	}
	if (!ctx.neuralManifestExtractor)
	{
		fail("Neural manifest extraction is unavailable");
		return;
	}
	NeuralManifest manifest;
	try
	{
		manifest = ctx.neuralManifestExtractor(source);
		const auto validated = ParseNeuralManifest(SerializeNeuralManifest(manifest));
		if (validated != manifest)
			throw std::invalid_argument("Neural manifest failed validation");
	}
	catch (const std::exception& failure)
	{
		fail(failure.what());
		return;
	}
	const NeuralProgram before{shader->GetCompiledCode(), shader->GetManifest()};
	const NeuralProgram after{source, manifest};
	if (before == after)
	{
		if (!shader->GetErrorMessage().empty() || !shader->GetStage(ShaderType::NEURAL).compileError.empty())
			ClearNeuralCompileError(*shader);
		return;
	}
	try
	{
		ApplyNeuralProgram(ctx, *shader, after);
	}
	catch (const std::exception& failure)
	{
		fail(failure.what());
		return;
	}
	try
	{
		ctx.ops.Submit(std::make_unique<SetNeuralCompiledProgramOp>(shaderUid, before, after));
	}
	catch (const std::exception& failure)
	{
		if (shader->GetCompiledCode() != before.source || shader->GetManifest() != before.manifest)
		{
			try
			{
				ApplyNeuralProgram(ctx, *shader, before);
			}
			catch (...)
			{
			}
		}
		fail(failure.what());
		return;
	}
	NEURUS_LOG("[ShaderController] Neural shader compiled: shader=" << shaderUid
	           << " inputs=" << manifest.inputs.size() << " outputs=" << manifest.outputs.size());
}

} // namespace

bool ShaderController::IsEditing(int shaderUid, ShaderType stage) const
{
	return m_gesture && m_gesture->shaderUid == shaderUid && m_gesture->stage == stage;
}

void ShaderController::FinishEditing(const ControllerContext& ctx)
{
	if (!m_gesture)
		return;
	auto gesture = std::move(*m_gesture);
	m_gesture.reset();
	const auto* unit = FindUnit(ctx, gesture.shaderUid, static_cast<int>(gesture.stage));
	if (unit)
		recordCode(ctx, gesture.shaderUid, gesture.stage, std::move(gesture.before), *unit);
}

// ---------------------------------------------------------------------------
// Init - register the shader event handlers
// ---------------------------------------------------------------------------

void ShaderController::Init(ControllerContext& ctx)
{
	ctx.events.Subscribe<editor::intent::SetNeuralShaderCode>([this, ctx](const auto& e) {
		FinishEditing(ctx);
		if (!ctx.resources.Get<NeuralShader>(e.shaderUid))
			throw std::invalid_argument("Neural shader does not exist");
		ctx.events.Emit(editor::event::NeuralCodeSetRequested{e.shaderUid, e.code});
	});
	ctx.events.Subscribe<editor::intent::CompileNeuralShader>([ctx](const auto& e) {
		if (!ctx.resources.Get<NeuralShader>(e.shaderUid))
		{
			if (e.error)
			{
				*e.error = "Neural shader does not exist";
				return;
			}
			throw std::invalid_argument("Neural shader does not exist");
		}
		ctx.events.Emit(editor::event::NeuralCompileRequested{e.shaderUid, e.error});
	});
	ctx.events.Subscribe<editor::event::NeuralCodeSetRequested>([ctx](const auto& e) {
		auto shader = ctx.resources.Get<NeuralShader>(e.shaderUid);
		if (!shader || shader->GetCode() == e.code) return;
		const auto before = shader->GetCode();
		auto& unit = shader->GetStage(ShaderType::NEURAL);
		unit.compileError.clear();
		shader->SetErrorMessage({});
		shader->SetCode(e.code);
		ctx.ops.Submit(std::make_unique<SetNeuralCodeOp>(e.shaderUid, before, e.code));
		ctx.events.Emit(editor::event::SceneModified{});
	});
	ctx.events.Subscribe<editor::event::NeuralCompiledProgramSetRequested>([ctx](const auto& e) {
		auto shader = ctx.resources.Get<NeuralShader>(e.shaderUid);
		if (!shader) return;
		ApplyNeuralProgram(ctx, *shader, NeuralProgram{e.code, e.manifest});
	});
	ctx.events.Subscribe<editor::event::NeuralCompileRequested>([ctx](const auto& e) {
		CompileNeuralShader(ctx, e.shaderUid, e.error);
	});
	ctx.events.Subscribe<editor::event::ShaderEditingFinishRequested>([this, ctx](const auto&) { FinishEditing(ctx); });
	ctx.events.Subscribe<editor::event::ShaderEditingCancelRequested>([this](const auto&) { m_gesture.reset(); });
	ctx.events.Subscribe<editor::event::ShaderEditBeginRequested>([this, ctx](const auto& e) {
		if (auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage)))
		{
			if (IsEditing(e.shaderUid, e.stage)) return;
			FinishEditing(ctx);
			m_gesture = Gesture{e.shaderUid, e.stage, unit->code};
		}
	});
	ctx.events.Subscribe<editor::event::ShaderEditEndRequested>([this, ctx](const auto& e) {
		if (IsEditing(e.shaderUid, e.stage)) FinishEditing(ctx);
	});
	ctx.events.Subscribe<editor::event::ShaderCodeSetRequested>([this, ctx](const auto& e) {
		if (ctx.isReadOnly && ctx.isReadOnly(e.shaderUid))
		{
			ctx.events.Emit(editor::event::OperationRejected{
				"External shader is read-only; Make Local before editing UID " + std::to_string(e.shaderUid)});
			return;
		}
		if (auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage)))
		{
			if (!IsEditing(e.shaderUid, e.stage))
				FinishEditing(ctx);
			if (unit->code == e.code)
				return;
			auto before = unit->code;
			unit->code = e.code;
			markCodeEdited(*unit);
			unit->BumpVersion();
			refreshShaderCode(ctx, e.shaderUid, *unit, e.stage);
			ctx.events.Emit(editor::event::ShaderSourceReplaced{e.shaderUid, e.stage});
			ctx.events.Emit(editor::event::SceneModified{});
			if (!IsEditing(e.shaderUid, e.stage))
				recordCode(ctx, e.shaderUid, e.stage, std::move(before), *unit);
		}
	});
	ctx.events.Subscribe<editor::event::ShaderGraphNodeSetRequested>([ctx](const auto& e) {
		auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage));
		if (!unit || !unit->graph) return;
		auto graph = unit->graph->Clone();
		graph->SetNodeValue(e.node, e.value);
		graph->nextId = e.nextId;
		unit->graph = std::move(graph);
		markGraphEdited(*unit, e.authored);
		unit->BumpVersion();
		ctx.events.Emit(editor::event::SceneModified{});
	});
	ctx.events.Subscribe<editor::event::ShaderGraphConnectionSetRequested>([ctx](const auto& e) {
		auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage));
		if (!unit || !unit->graph) return;
		auto graph = unit->graph->Clone();
		graph->SetConnectionValue(e.node, e.input, e.value);
		unit->graph = std::move(graph);
		markGraphEdited(*unit, e.authored);
		unit->BumpVersion();
		ctx.events.Emit(editor::event::SceneModified{});
	});
	ctx.events.Subscribe<editor::event::ShaderGraphRegionSetRequested>([ctx](const auto& e) {
		auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage));
		if (!unit || !unit->graph) return;
		auto graph = unit->graph->Clone();
		std::erase_if(graph->regions, [&](const auto& region) {
			return region.function == e.function && region.id == e.region;
		});
		if (e.value) graph->regions.insert(graph->regions.begin() + std::min(e.index, graph->regions.size()), *e.value);
		unit->graph = std::move(graph);
		markGraphEdited(*unit, e.authored);
		unit->BumpVersion();
		ctx.events.Emit(editor::event::SceneModified{});
	});
	ctx.events.Subscribe<editor::event::ShaderGraphLoopSetRequested>([ctx](const auto& e) {
		auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage));
		if (!unit || !unit->graph) return;
		auto graph = unit->graph->Clone();
		std::erase_if(graph->loops, [&](const auto& loop) { return loop.id == e.loopId; });
		if (e.value) graph->loops.insert(graph->loops.begin() + std::min(e.index, graph->loops.size()), *e.value);
		unit->graph = std::move(graph);
		markGraphEdited(*unit, e.authored);
		unit->BumpVersion();
		ctx.events.Emit(editor::event::SceneModified{});
	});
	ctx.events.Subscribe<editor::event::ShaderGraphLoopSlotSetRequested>([ctx](const auto& e) {
		auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage));
		if (!unit || !unit->graph) return;
		auto graph = unit->graph->Clone();
		auto loop = std::ranges::find(graph->loops, e.loopId, &ShaderGraphLoop::id);
		if (loop == graph->loops.end()) return;
		std::erase_if(loop->carried, [&](const auto& slot) { return slot.id == e.slotId; });
		if (e.value)
			loop->carried.insert(loop->carried.begin() + std::min(e.index, loop->carried.size()), *e.value);
		unit->graph = std::move(graph);
		markGraphEdited(*unit, e.authored);
		unit->BumpVersion();
		ctx.events.Emit(editor::event::SceneModified{});
	});
	ctx.events.Subscribe<editor::event::ShaderGraphNodePositionSetRequested>([ctx](const auto& e) {
		auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage));
		if (!unit || !unit->graph) return;
		auto graph = unit->graph->Clone();
		auto* node = graph->Find(e.node);
		if (!node) return;
		node->data.x = e.x; node->data.y = e.y; node->data.positioned = e.positioned;
		unit->graph = std::move(graph);
		unit->BumpVersion();
		ctx.events.Emit(editor::event::SceneModified{});
	});
	ctx.events.Subscribe<editor::event::ShaderGraphNodeWidthSetRequested>([ctx](const auto& e) {
		auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage));
		if (!unit || !unit->graph) return;
		auto graph = unit->graph->Clone();
		auto* node = graph->Find(e.node);
		if (!node) return;
		node->data.width = e.width;
		node->data.x = e.x; node->data.y = e.y; node->data.positioned = e.positioned;
		unit->graph = std::move(graph);
		unit->BumpVersion();
		ctx.events.Emit(editor::event::SceneModified{});
	});
	ctx.events.Subscribe<editor::event::ShaderGraphPresenceSetRequested>(
		[ctx](const auto& e) { SetShaderGraphPresence(ctx, e); });
	ctx.events.Subscribe<editor::event::ShaderGraphCreateRequested>([this, ctx](const auto& e) {
		FinishEditing(ctx);
		if (ctx.isReadOnly && ctx.isReadOnly(e.shaderUid))
		{
			ctx.events.Emit(editor::event::OperationRejected{
				"External shader is read-only; Make Local before editing UID " + std::to_string(e.shaderUid)});
			return;
		}
		auto* shader = ResolveShaderData(ctx, e.shaderUid);
		if (!shader)
			return;
		std::vector<ShaderType> stages;
		for (const auto stage : {ShaderType::VERTEX, ShaderType::FRAGMENT, ShaderType::COMPUTE, ShaderType::GEOMETRY})
			if (const auto* live = shader->FindStage(stage); live && !live->graph)
				stages.push_back(stage);
		if (stages.empty())
			return;
		try
		{
			SetShaderGraphPresence(ctx, {e.shaderUid, stages, true});
			ctx.ops.Submit(std::make_unique<SetShaderGraphPresenceOp>(e.shaderUid, std::move(stages), true));
		}
		catch (const std::exception& failure)
		{
			ctx.events.Emit(editor::event::OperationRejected{failure.what()});
		}
	});
	ctx.events.Subscribe<editor::event::ShaderGraphEditRequested>([this, ctx](const auto& e) {
		auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage));
		if (!unit || unit->GetVersion() != e.revision || !unit->graph
			|| unit->parsed.ast.tree.empty()
			|| !unit->parsed.ast.error.empty() || (!unit->graphAuthored && !unit->graphError.empty()))
			return;
		FinishEditing(ctx);
		try
		{
			const auto beforeGraph = unit->graph;
			const bool beforeAuthored = unit->graphAuthored;
			auto graph = unit->graph->Clone();
			const auto& edit = e.edit;
			const bool zoneEdit = edit.kind == ShaderGraphEditKind::AddLoopZone
				|| edit.kind == ShaderGraphEditKind::RemoveLoopZone
				|| edit.kind == ShaderGraphEditKind::AddLoopSlot
				|| edit.kind == ShaderGraphEditKind::RemoveLoopSlot;
			std::string affected = edit.node;
			const auto function = std::ranges::find(graph->functions, edit.function, &ShaderGraphFunction::id);
			if (function == graph->functions.end() || !function->editable)
				throw std::invalid_argument("This shader function is not graph-editable");
			auto* node = graph->Find(edit.node);
			if (edit.kind != ShaderGraphEditKind::Add && !zoneEdit
			    && (!node || node->data.function != edit.function))
				throw std::invalid_argument("Shader graph node is stale");
			auto inputIndex = [&]() {
				for (std::size_t i = 0; i < node->inputs.size(); ++i)
					if (node->inputs[i]->data.id == edit.input) return i;
				throw std::invalid_argument("Shader graph input is stale");
			};
			std::string error;
			switch (edit.kind)
			{
			case ShaderGraphEditKind::AddLoopZone:
				if (!std::isfinite(edit.x) || !std::isfinite(edit.y))
					throw std::invalid_argument("Shader graph position is not finite");
				if (!edit.region.empty() && edit.region != "root")
				{
					const auto parent = std::ranges::find(graph->regions, edit.region, &ShaderGraphRegion::id);
					if (parent == graph->regions.end() || parent->function != edit.function)
						throw std::invalid_argument("Shader graph region is stale");
				}
				ShaderGraphTranslator::AddLoopZone(*graph, edit.function, edit.region, edit.x, edit.y);
				break;
			case ShaderGraphEditKind::RemoveLoopZone:
			case ShaderGraphEditKind::AddLoopSlot:
			case ShaderGraphEditKind::RemoveLoopSlot:
			{
				const auto loop = std::ranges::find(graph->loops, edit.loopId, &ShaderGraphLoop::id);
				if (loop == graph->loops.end() || loop->function != edit.function)
					throw std::invalid_argument("Shader loop zone is stale");
				if (edit.kind == ShaderGraphEditKind::RemoveLoopZone)
					ShaderGraphTranslator::RemoveLoopZone(*graph, edit.loopId);
				else if (edit.kind == ShaderGraphEditKind::AddLoopSlot)
					ShaderGraphTranslator::AddLoopSlot(*graph, edit.loopId, edit.slotName, edit.slotType);
				else
				{
					if (std::ranges::find(loop->carried, edit.slotId, &ShaderGraphLoopSlot::id) == loop->carried.end())
						throw std::invalid_argument("Shader loop slot is stale");
					ShaderGraphTranslator::RemoveLoopSlot(*graph, edit.loopId, edit.slotId);
				}
				break;
			}
			case ShaderGraphEditKind::Add:
			{
				if (!edit.region.empty() && edit.region != "root")
				{
					const auto region = std::ranges::find_if(graph->regions, [&](const auto& item) {
						return item.id == edit.region && item.function == edit.function;
					});
					if (region == graph->regions.end()) throw std::invalid_argument("Shader graph region is stale");
				}
				bool found = false;
				for (int value = static_cast<int>(ShaderNodeKind::Input); value <= static_cast<int>(ShaderNodeKind::Code); ++value)
				{
					const auto kind = static_cast<ShaderNodeKind>(value);
					if (ShaderNodeKindName(kind) != edit.nodeKind) continue;
					const auto id = ShaderGraphTranslator::AddNode(*graph, kind, edit.function,
						edit.parameter, edit.value.empty() ? "float" : edit.value, edit.region);
					node = graph->Find(id);
					if (!node) throw std::invalid_argument("Shader graph node could not be created");
					node->data.x = edit.x; node->data.y = edit.y; node->data.positioned = true;
					affected = node->data.id;
					found = true;
					break;
				}
				if (!found) throw std::invalid_argument("Unknown shader graph node kind");
				break;
			}
			case ShaderGraphEditKind::Connect:
			{
				const auto* source = graph->Find(edit.sourceNode);
				if (!source || source->data.function != edit.function)
					throw std::invalid_argument("Shader graph source is stale");
				std::size_t output = 0;
				for (; output < source->outputs.size(); ++output)
					if (source->outputs[output]->data.id == edit.output) break;
				if (!ShaderGraphTranslator::Connect(*graph, edit.sourceNode, output, edit.node, inputIndex(), &error))
					throw std::invalid_argument(error);
				break;
			}
			case ShaderGraphEditKind::Remove:
				if (!node->data.editable) throw std::invalid_argument("Shader graph node is read-only");
				if (node->data.kind == ShaderNodeKind::Input || node->data.kind == ShaderNodeKind::Output
					|| node->data.kind == ShaderNodeKind::IfElse
					|| node->data.kind == ShaderNodeKind::LoopBegin || node->data.kind == ShaderNodeKind::LoopEnd
					|| node->data.kind == ShaderNodeKind::LoopContinue || node->data.kind == ShaderNodeKind::LoopBreak
					|| (node->data.kind == ShaderNodeKind::Select && node->data.properties.contains("branch")))
					throw std::invalid_argument("Shader interface and control nodes must be edited through Structure or Code");
				graph->RemoveNode(node);
				break;
			case ShaderGraphEditKind::Disconnect:
			{
				auto* input = node->inputs[inputIndex()].get();
				if (input->incoming.from) graph->Disconnect(input->incoming.from, input);
				break;
			}
			case ShaderGraphEditKind::SetParameter:
				if (!ShaderGraphTranslator::SetParameter(*graph, edit.node, edit.parameter, edit.value, &error))
					throw std::invalid_argument(error);
				break;
			case ShaderGraphEditKind::SetDefault:
				if (!ShaderGraphTranslator::SetParameter(*graph, edit.node,
					"default:" + std::to_string(inputIndex()), edit.value, &error))
					throw std::invalid_argument(error);
				break;
			case ShaderGraphEditKind::Move:
				if (!std::isfinite(edit.x) || !std::isfinite(edit.y))
					throw std::invalid_argument("Shader graph position is not finite");
				node->data.x = edit.x; node->data.y = edit.y; node->data.positioned = true;
				break;
			case ShaderGraphEditKind::Resize:
				if (!std::isfinite(edit.width) || edit.width < 80.0f || edit.width > 1200.0f)
					throw std::invalid_argument("Shader graph width is outside the editable range");
				node->data.width = edit.width;
				if (edit.moveLeft)
				{
					if (!std::isfinite(edit.x) || !std::isfinite(edit.y))
						throw std::invalid_argument("Shader graph position is not finite");
					node->data.x = edit.x; node->data.y = edit.y; node->data.positioned = true;
				}
				break;
			}
			if (*graph == *unit->graph) return;
			auto draft = *unit;
			if (edit.kind != ShaderGraphEditKind::Move && edit.kind != ShaderGraphEditKind::Resize)
				markGraphEdited(draft, true);
			draft.graph = std::move(graph);
			draft.BumpVersion();
			*unit = std::move(draft);
			ctx.events.Emit(editor::event::SceneModified{});
			std::unique_ptr<Operation> operation;
			if (zoneEdit)
			{
				auto edits = LoopZoneOperations(e.shaderUid, e.stage, *beforeGraph, *unit->graph,
					beforeAuthored, unit->graphAuthored);
				ctx.ops.Submit(std::make_unique<NamedCompositeOp>(std::move(edits), "Edit Shader Loop Zone"));
				return;
			}
			if (edit.kind == ShaderGraphEditKind::Move)
			{
				const auto* old = beforeGraph->Find(affected);
				operation = std::make_unique<SetShaderGraphNodePositionOp>(e.shaderUid, e.stage,
					affected, old->data.x, old->data.y, old->data.positioned,
					node->data.x, node->data.y, node->data.positioned);
			}
			else if (edit.kind == ShaderGraphEditKind::Resize)
			{
				const auto* old = beforeGraph->Find(affected);
				operation = std::make_unique<SetShaderGraphNodeWidthOp>(e.shaderUid, e.stage,
					affected, old->data.width, old->data.x, old->data.y, old->data.positioned,
					node->data.width, node->data.x, node->data.y, node->data.positioned);
			}
			else if (edit.kind == ShaderGraphEditKind::Connect || edit.kind == ShaderGraphEditKind::Disconnect)
				operation = std::make_unique<ShaderGraphConnectionOp>(e.shaderUid, e.stage,
					affected, edit.input, beforeGraph->ConnectionValue(affected, edit.input),
					unit->graph->ConnectionValue(affected, edit.input),
					beforeAuthored, unit->graphAuthored);
			else
				operation = std::make_unique<ShaderGraphNodeOp>(e.shaderUid, e.stage, affected,
					beforeGraph->NodeValue(affected), unit->graph->NodeValue(affected),
					beforeGraph->nextId, unit->graph->nextId,
					beforeAuthored, unit->graphAuthored);
			ctx.ops.Submit(std::move(operation));
		}
		catch (const std::exception& failure)
		{
			unit->compileError = failure.what();
			reportCompileError(e.shaderUid, e.stage, unit->compileError);
		}
	});
	ctx.events.Subscribe<editor::event::ShaderFieldSetRequested>([this, ctx](const auto& e) {
		if (auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage)))
		{
			FinishEditing(ctx);
			ShaderFieldValue before, after;
			const bool changed = visitShaderProperty(
				unit->parsed, e.section, e.fieldIndex, e.subFieldIndex, e.field, [&](auto& value) {
				using T = std::decay_t<decltype(value)>;
				T next;
				if (const auto* exact = std::get_if<T>(&e.value))
					next = *exact;
				else if constexpr (!std::is_same_v<T, std::string>)
				{
					const auto* spelling = std::get_if<std::string>(&e.value);
					if (!spelling) return false;
					if constexpr (std::is_same_v<T, ParaType>) next = ShaderStruct::ParseType(*spelling);
					else if constexpr (std::is_same_v<T, std::pair<ParaType, std::string>>)
						next = {ShaderStruct::ParseType(*spelling), *spelling};
					else
					{
						const auto [end, ec] = std::from_chars(spelling->data(), spelling->data() + spelling->size(), next);
						if (ec != std::errc{} || end != spelling->data() + spelling->size()) return false;
						if constexpr (std::is_floating_point_v<T>)
							if (!std::isfinite(next)) return false;
					}
				}
				else return false;
				if (value == next) return false;
				before = value;
				value = std::move(next);
				after = value;
				return true;
			});
			if (changed)
			{
				std::map<std::string, std::string> symbolRenames, memberRenames;
				const auto* oldName = std::get_if<std::string>(&before);
				const auto* newName = std::get_if<std::string>(&after);
				if (oldName && newName)
				{
					if (e.field == "varName" || (e.field == "name" && e.subFieldIndex < 0
						&& (e.section == ShaderSection::Attributes || e.section == ShaderSection::PassOutputs
							|| e.section == ShaderSection::Inputs || e.section == ShaderSection::Outputs
							|| e.section == ShaderSection::Uniforms)))
						symbolRenames[*oldName] = *newName;
					if (e.field == "name")
					{
						std::string instance;
						if (e.section == ShaderSection::PushConstants) instance = unit->parsed.push_constants_var;
						if (e.subFieldIndex >= 0 && e.section == ShaderSection::UniformBuffers)
							instance = unit->parsed.ubuffer_list.at(e.fieldIndex).varName;
						if (e.subFieldIndex >= 0 && e.section == ShaderSection::StorageBuffers)
							instance = unit->parsed.SB_list.at(e.fieldIndex).varName;
						if (!instance.empty()) memberRenames[instance + "." + *oldName] = instance + "." + *newName;
					}
				}
				auto beforeSource = unit->graph ? std::nullopt : std::optional{unit->code};
				generateEditedStructure(*unit, e.stage, symbolRenames, memberRenames, e.source);
				std::optional<std::string> afterSource;
				if (beforeSource && *beforeSource != unit->code)
					afterSource = unit->code;
				else
					beforeSource.reset();
				unit->BumpVersion();
				refreshShaderStructure(ctx, e.shaderUid);
				ctx.events.Emit(editor::event::SceneModified{});
				ctx.ops.Submit(std::make_unique<SetShaderFieldOp>(e.shaderUid, e.stage,
					e.section, e.fieldIndex, e.subFieldIndex, e.field, std::move(before), std::move(after),
					std::move(beforeSource), std::move(afterSource)));
			}
		}
	});
	ctx.events.Subscribe<editor::event::ShaderFieldAddRequested>([ctx](const auto& e) {
		if (auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage)))
		{
			const bool block = e.section == ShaderSection::StructDefs || e.section == ShaderSection::UniformBuffers
				|| e.section == ShaderSection::StorageBuffers;
			const int parentIndex = block ? e.subFieldIndex : -1;
			visitShaderList(unit->parsed, e.section, parentIndex, [&](auto& list) {
				ctx.events.Emit(editor::event::ShaderElementSetRequested{e.shaderUid, e.stage, e.section, parentIndex,
					static_cast<int>(list.size()), makeShaderElement(e.section, list), true});
				return true;
			});
		}
	});
	ctx.events.Subscribe<editor::event::ShaderFieldRemoveRequested>([ctx](const auto& e) {
		if (auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage)))
		{
			const bool member = e.subFieldIndex >= 0 && (e.section == ShaderSection::StructDefs
				|| e.section == ShaderSection::UniformBuffers || e.section == ShaderSection::StorageBuffers);
			const int parent = member ? e.fieldIndex : -1;
			const int index = member ? e.subFieldIndex : e.fieldIndex;
			visitShaderList(unit->parsed, e.section, parent, [&](auto& list) {
				if (index < 0 || index >= static_cast<int>(list.size())) return false;
				ctx.events.Emit(editor::event::ShaderElementSetRequested{e.shaderUid, e.stage, e.section,
					parent, index, list[index], false});
				return true;
			});
		}
	});
	ctx.events.Subscribe<editor::event::ShaderCompileRequested>([this, ctx](const auto& e) {
		FinishEditing(ctx);
		compileEditorShader(ctx, e.shaderUid, e.stage, e.fromStructure);
	});
	ctx.events.Subscribe<editor::event::ShaderElementSetRequested>([this, ctx](const auto& e) {
		if (auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage)))
		{
			FinishEditing(ctx);
			visitShaderList(unit->parsed, e.section, e.parentIndex, [&](auto& list) {
				using T = typename std::decay_t<decltype(list)>::value_type;
				const auto* element = std::get_if<T>(&e.element);
				if (!element || e.index < 0 || e.index > static_cast<int>(list.size()))
					return false;
				ShaderElement changedElement;
				if (e.insert)
				{
					changedElement = *element;
					list.insert(list.begin() + e.index, *element);
				}
				else
				{
					if (e.index == static_cast<int>(list.size())) return false;
					changedElement = list[e.index];
					list.erase(list.begin() + e.index);
				}
				auto beforeSource = unit->graph ? std::nullopt : std::optional{unit->code};
				generateEditedStructure(*unit, e.stage, {}, {}, e.source);
				std::optional<std::string> afterSource;
				if (beforeSource && *beforeSource != unit->code)
					afterSource = unit->code;
				else
					beforeSource.reset();
				unit->BumpVersion();
				refreshShaderStructure(ctx, e.shaderUid);
				ctx.events.Emit(editor::event::SceneModified{});
				ctx.ops.Submit(std::make_unique<InsertShaderElementOp>(e.shaderUid, e.stage,
					e.section, e.parentIndex, e.index, std::move(changedElement), e.insert,
					std::move(beforeSource), std::move(afterSource)));
				return true;
			});
		}
	});

	// A pooled shader can be shared by meshes and graph passes.
	ctx.events.Subscribe<editor::intent::SetShaderUnitCode>(
		[this, ctx](const editor::intent::SetShaderUnitCode& e) { FinishEditing(ctx); OnUnitCodeSet(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetShaderUnitStruct>(
		[this, ctx](const editor::intent::SetShaderUnitStruct& e) { FinishEditing(ctx); OnUnitStructSet(e, ctx); });
	ctx.events.Subscribe<editor::intent::CompileShaderUnit>(
		[this, ctx](const editor::intent::CompileShaderUnit& e) { FinishEditing(ctx); OnUnitCompile(e, ctx); });
	ctx.events.Subscribe<editor::event::ShaderUnitCodeSetRequested>(
		[ctx](const editor::event::ShaderUnitCodeSetRequested& e) {
			applyUnitEdit(ctx, e.shaderUid, e.stage, PassShaderEditSource::Code, [&](auto& live) { live.code = e.code; });
		});
	ctx.events.Subscribe<editor::event::ShaderUnitStructSetRequested>(
		[ctx](const editor::event::ShaderUnitStructSetRequested& e) {
			auto* unit = FindUnit(ctx, e.shaderUid, e.stage);
			if (!unit) return;
			const auto before = unit->parsed;
			const auto beforeSource = unit->code;
			const bool standalone = !ctx.render || !ctx.render->ReferencesShader(e.shaderUid);
			applyUnitEdit(ctx, e.shaderUid, e.stage, PassShaderEditSource::Structure, [&](auto& live) {
				if (live.parsed.Main != e.parsed.Main || live.parsed.func_list != e.parsed.func_list)
				{
					live.graphAuthored = false;
					live.graphError.clear();
				}
				auto previousAst = std::move(live.parsed.ast);
				live.parsed = e.parsed;
				if (live.parsed.ast.tree.empty())
					live.parsed.ast = std::move(previousAst);
			});
			// Forward edits may regenerate source; undo/redo instead restores the
			// authored source and IR captured together by the original operation.
			if (standalone)
			{
				if (e.source) unit->code = *e.source;
				unit->parsed = e.parsed;
			}
			ctx.ops.Submit(std::make_unique<SetShaderUnitStructOp>(
				e.shaderUid, e.stage, before, unit->parsed, beforeSource, unit->code));
		});

	ctx.events.Subscribe<editor::event::PassShaderDraftCompileRequested>(
		[ctx](const editor::event::PassShaderDraftCompileRequested& e) { CompileDraft(ctx, e); });
	ctx.events.Subscribe<editor::event::PassShaderStageSetRequested>(
		[ctx](const editor::event::PassShaderStageSetRequested& e) { SetPassShaderStage(ctx, e); });
}

} // namespace neurus
