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

#include "core/Log.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <variant>
#include <type_traits>
#include <charconv>
#include <cmath>

namespace {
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

template<class Write>
bool EditPassStage(const neurus::ControllerContext& ctx, int uid, int stage, neurus::ShaderUnit& live,
                   PassShaderEditSource source, Write write, std::string* error = nullptr)
{
	if (!ctx.render || !ctx.render->ReferencesShader(uid))
		return false;
	try
	{
		auto draft = live;
		write(draft);
		auto edit = std::make_unique<neurus::SetPassShaderStageOp>(
			uid, static_cast<neurus::ShaderType>(stage), live, draft, source);
		ctx.events.Emit(neurus::editor::event::PassShaderStageSetRequested{uid, static_cast<neurus::ShaderType>(stage), draft, false});
		ctx.ops.Submit(std::move(edit));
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
	if (EditPassStage(ctx, e.shaderUid, e.stage, *unit, PassShaderEditSource::Code,
	                  [&](auto& stage) {
			stage.code = e.code; stage.graphAuthored = false; stage.graph.reset(); stage.graphError.clear();
		}, e.error))
		return;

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
			if (bodyChanged) { stage.graphAuthored = false; stage.graph.reset(); stage.graphError.clear(); }
			if (stage.graphAuthored && stage.graph)
			{
				const auto source = neurus::ShaderGenerator::Generate(stage.parsed);
				auto ast = neurus::ShaderParser::ParseShaderCode(source, static_cast<neurus::ShaderType>(e.stage)).ast;
				auto graph = stage.graph->Clone();
				neurus::ShaderGraphTranslator::UpdateInterface(*graph, ast);
				stage.graph = std::move(graph);
			}
		}, e.error))
		return;

	ctx.events.Emit(neurus::editor::event::ShaderUnitStructSetRequested{e.shaderUid, e.stage, e.parsed});
}

/**
 * @brief Handles editor::intent::CompileShaderUnit: parses/generates and compiles a stage.
 *
 * Returns compiler diagnostics through the request. For a pass shader, this
 * also flushes earlier edits in the current group. editor::event::ShaderCompiled identifies
 * the pooled resource when its compiled version becomes available.
 */
void OnUnitCompile(const neurus::editor::intent::CompileShaderUnit& e,
                   const neurus::ControllerContext& ctx)
{
	if (e.result)
		*e.result = {};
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
				return;
			ctx.events.Emit(neurus::editor::event::GraphFlushRequested{nullptr, error});
			if (e.result)
				e.result->ok = e.result->error.empty();
			return;
		}
		auto compiled = *unit;
		neurus::ShaderLibrary::CompileEditedUnit(compiled, type, shader->GetName(), e.unitType != 0);
		*unit = std::move(compiled);
		unit->compileError.clear();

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

void refreshGraphDiagnostics(ShaderUnit& unit, bool authored)
{
	unit.graphAuthored = authored;
	const auto lowered = ShaderGraphTranslator::ToAST(*unit.graph);
	unit.graphError = lowered.Ok() ? std::string{} : lowered.diagnostics.empty()
		? lowered.ast.error : lowered.diagnostics.front();
	unit.compileError.clear();
}

void compileEditorShader(const ControllerContext& ctx, int shaderUid, ShaderType stage, bool fromStructure)
{
	auto shader = ctx.resources.Get<ShaderData>(shaderUid);
	auto* unit = shader ? shader->FindStage(stage) : nullptr;
	if (!unit)
		return;
	const auto before = *unit;
	try
	{
		ctx.ops.Submit(std::make_unique<SetPassShaderStageOp>(shaderUid, stage, before, before,
			fromStructure ? PassShaderEditSource::Structure : PassShaderEditSource::CompileCode));
		unit->compileError.clear();
	}
	catch (const std::exception& failure)
	{
		unit->compileError = failure.what();
	}
}

ShaderData& RequireShader(const ControllerContext& ctx, int uid, ShaderType stage)
{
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
		if (node->data.shader.get() != &shader)
			continue;
		const auto& catalog = ctx.render->Defaults().Ports();
		auto ports = EffectivePassPorts(node->data, catalog);
		if (!ports.problems.empty())
			throw std::invalid_argument(node->name + ": " + ports.problems.front());
		if (node->data.pass == "CustomComputePass")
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
		const auto before = project::ToRecord(*node);
		ReconcilePassPorts(*graph, *node, ports);
		reconciled |= before != project::ToRecord(*node);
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

// Parsing is a CPU edit, independent of shaderc and GPU publication. An incomplete
// draft keeps the previous interface, but cannot expose an editable stale AST.
void parseEditedSource(ShaderUnit& unit, ShaderType stage)
{
	unit.graphAuthored = false;
	auto parsed = ShaderParser::ParseShaderCode(unit.code, stage);
	if (parsed.ast.error.empty())
		unit.parsed = std::move(parsed);
	else
		unit.parsed.ast = std::move(parsed.ast);
	unit.compileError.clear();
	ShaderLibrary::RefreshGraph(unit, stage);
}

// Legacy field operations remain replayable; their edits also become visible in
// the code and AST views without compiling or replacing the last working SPIR-V.
void generateEditedStructure(ShaderUnit& unit, ShaderType stage,
	const std::map<std::string, std::string>& symbolRenames = {},
	const std::map<std::string, std::string>& memberRenames = {})
{
	// A legacy-only or invalid draft has no lossless AST to patch. Retain its
	// authored source and independent fields until the source is repaired.
	if (unit.parsed.ast.tree.empty())
		return;
	try
	{
		const auto code = ShaderGenerator::Generate(unit.parsed);
		auto parsed = ShaderParser::ParseShaderCode(code, stage);
		if (!parsed.ast.error.empty())
			throw std::invalid_argument(parsed.ast.error);
		// Fine-grained field history owns exact spellings and list ordering.
		// Refresh the AST without normalizing those editable legacy values.
		auto projection = unit.parsed;
		projection.ast = {};
		parsed.ast.legacySource = ShaderGenerator::Generate(projection);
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
		else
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
			parseEditedSource(*live, static_cast<ShaderType>(stage));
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
			ctx.events.Emit(neurus::editor::event::GraphCommitRequested{portsChanged, {uid}});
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
		    && e.source == PassShaderEditSource::Code)
		{
			live = e.before;
			return;
		}

		compiled.m_version = e.before.m_version + 1;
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
			const auto use = std::ranges::find_if(nodes, [&](const auto& n) { return n->data.shader.get() == &shader; });
			if (use != nodes.end()) node = (*use)->name;
		}
		const auto port = ShaderData::TypeToString(e.stage);
		if (!e.diagnostics)
			throw std::invalid_argument(node + "." + port + ": " + error.what());
		e.diagnostics->push_back({node, port, error.what()});
	}
}

void SetPassShaderStage(const ControllerContext& ctx, const editor::event::PassShaderStageSetRequested& event)
{
	auto& shader = RequireShader(ctx, event.shaderUid, event.stage);
	auto& live = shader.GetStage(event.stage);
	auto target = event.unit;
	// Project history serializes authored source and legacy metadata, not the
	// derived syntax graph. Rebuild only that graph when restoring a stage.
	if (target.parsed.ast.tree.empty())
		target.parsed.ast = ShaderParser::ParseShaderCode(target.code, event.stage).ast;
	if (!target.graph)
		ShaderLibrary::RefreshGraph(target, event.stage);

	target.m_version = live.m_version + 1;
	std::swap(live, target);
	if (event.portsChanged)
	{
		try
		{
			ReconcileStagePorts(ctx, shader);
		}
		catch (...)
		{
			std::swap(live, target);
			throw;
		}
	}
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
		if (auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage)))
		{
			if (!IsEditing(e.shaderUid, e.stage))
				FinishEditing(ctx);
			if (unit->code == e.code)
				return;
			auto before = unit->code;
			unit->code = e.code;
			parseEditedSource(*unit, e.stage);
			unit->BumpVersion();
			refreshShaderStructure(ctx, e.shaderUid);
			ctx.events.Emit(editor::event::SceneModified{});
			if (!IsEditing(e.shaderUid, e.stage))
				recordCode(ctx, e.shaderUid, e.stage, std::move(before), *unit);
		}
	});
	ctx.events.Subscribe<editor::event::ShaderGraphCodeSetRequested>([ctx](const auto& e) {
		auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage));
		if (!unit) return;
		unit->code = e.code;
		auto parsed = ShaderParser::ParseShaderCode(unit->code, e.stage);
		if (parsed.ast.error.empty()) unit->parsed = std::move(parsed);
		else unit->parsed.ast = std::move(parsed.ast);
		unit->compileError.clear();
		unit->BumpVersion();
		refreshShaderStructure(ctx, e.shaderUid);
		ctx.events.Emit(editor::event::SceneModified{});
	});
	ctx.events.Subscribe<editor::event::ShaderGraphNodeSetRequested>([ctx](const auto& e) {
		auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage));
		if (!unit || !unit->graph) return;
		auto graph = unit->graph->Clone();
		graph->SetNodeValue(e.node, e.value);
		graph->nextId = e.nextId;
		unit->graph = std::move(graph);
		refreshGraphDiagnostics(*unit, e.authored);
		unit->BumpVersion();
		refreshShaderStructure(ctx, e.shaderUid);
		ctx.events.Emit(editor::event::SceneModified{});
	});
	ctx.events.Subscribe<editor::event::ShaderGraphConnectionSetRequested>([ctx](const auto& e) {
		auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage));
		if (!unit || !unit->graph) return;
		auto graph = unit->graph->Clone();
		graph->SetConnectionValue(e.node, e.input, e.value);
		unit->graph = std::move(graph);
		refreshGraphDiagnostics(*unit, e.authored);
		unit->BumpVersion();
		refreshShaderStructure(ctx, e.shaderUid);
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
	ctx.events.Subscribe<editor::event::ShaderGraphEditRequested>([this, ctx](const auto& e) {
		auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage));
		if (!unit || unit->GetVersion() != e.revision || !unit->graph)
			return;
		FinishEditing(ctx);
		try
		{
			const auto beforeGraph = unit->graph;
			const bool beforeAuthored = unit->graphAuthored;
			const auto beforeCode = unit->code;
			auto graph = unit->graph->Clone();
			const auto& edit = e.edit;
			std::string affected = edit.node;
			const auto function = std::ranges::find(graph->functions, edit.function, &ShaderGraphFunction::id);
			if (function == graph->functions.end() || !function->editable)
				throw std::invalid_argument("This shader function is not graph-editable");
			auto* node = graph->Find(edit.node);
			if (edit.kind != ShaderGraphEditKind::Add && (!node || node->data.function != edit.function))
				throw std::invalid_argument("Shader graph node is stale");
			auto inputIndex = [&]() {
				for (std::size_t i = 0; i < node->inputs.size(); ++i)
					if (node->inputs[i]->data.id == edit.input) return i;
				throw std::invalid_argument("Shader graph input is stale");
			};
			std::string error;
			switch (edit.kind)
			{
			case ShaderGraphEditKind::Add:
			{
				bool found = false;
				for (int value = static_cast<int>(ShaderNodeKind::Input); value <= static_cast<int>(ShaderNodeKind::Code); ++value)
				{
					const auto kind = static_cast<ShaderNodeKind>(value);
					if (ShaderNodeKindName(kind) != edit.nodeKind) continue;
					const auto id = ShaderGraphTranslator::AddNode(*graph, kind, edit.function,
						edit.parameter, edit.value.empty() ? "float" : edit.value);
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
			}
			if (*graph == *unit->graph) return;
			auto draft = *unit;
			if (edit.kind != ShaderGraphEditKind::Move)
			{
				const auto lowered = ShaderGraphTranslator::ToAST(*graph);
				draft.graphAuthored = true;
				draft.graphError = lowered.Ok() ? std::string{} : lowered.diagnostics.empty()
					? lowered.ast.error : lowered.diagnostics.front();
				if (lowered.Ok())
				{
					const auto code = ShaderAstBackend::Generate(lowered.ast);
					auto parsed = ShaderParser::ParseShaderCode(code, e.stage);
					if (!parsed.ast.error.empty()) throw std::invalid_argument(parsed.ast.error);
					draft.code = code;
					draft.parsed = std::move(parsed);
				}
			}
			draft.graph = std::move(graph);
			draft.compileError.clear();
			draft.BumpVersion();
			*unit = std::move(draft);
			refreshShaderStructure(ctx, e.shaderUid);
			ctx.events.Emit(editor::event::SceneModified{});
			std::unique_ptr<Operation> operation;
			if (edit.kind == ShaderGraphEditKind::Move)
			{
				const auto* old = beforeGraph->Find(affected);
				operation = std::make_unique<SetShaderGraphNodePositionOp>(e.shaderUid, e.stage,
					affected, old->data.x, old->data.y, old->data.positioned,
					node->data.x, node->data.y, node->data.positioned);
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
			if (beforeCode != unit->code)
			{
				std::vector<std::unique_ptr<Operation>> edits;
				edits.push_back(std::move(operation));
				edits.push_back(std::make_unique<SetShaderGeneratedCodeOp>(
					e.shaderUid, e.stage, beforeCode, unit->code));
				ctx.ops.Submit(std::make_unique<NamedCompositeOp>(std::move(edits), "Edit Shader Graph"));
			}
			else ctx.ops.Submit(std::move(operation));
		}
		catch (const std::exception& failure)
		{
			unit->compileError = failure.what();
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
				generateEditedStructure(*unit, e.stage, symbolRenames, memberRenames);
				unit->BumpVersion();
				refreshShaderStructure(ctx, e.shaderUid);
				ctx.events.Emit(editor::event::SceneModified{});
				ctx.ops.Submit(std::make_unique<SetShaderFieldOp>(e.shaderUid, e.stage,
					e.section, e.fieldIndex, e.subFieldIndex, e.field, std::move(before), std::move(after)));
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
				generateEditedStructure(*unit, e.stage);
				unit->BumpVersion();
				refreshShaderStructure(ctx, e.shaderUid);
				ctx.events.Emit(editor::event::SceneModified{});
				ctx.ops.Submit(std::make_unique<InsertShaderElementOp>(e.shaderUid, e.stage,
					e.section, e.parentIndex, e.index, std::move(changedElement), e.insert));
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
			applyUnitEdit(ctx, e.shaderUid, e.stage, PassShaderEditSource::Structure, [&](auto& live) {
				if (live.parsed.Main != e.parsed.Main || live.parsed.func_list != e.parsed.func_list)
				{
					live.graphAuthored = false;
					live.graph.reset();
					live.graphError.clear();
				}
				auto previousAst = std::move(live.parsed.ast);
				live.parsed = e.parsed;
				if (live.parsed.ast.tree.empty())
					live.parsed.ast = std::move(previousAst);
			});
			ctx.ops.Submit(std::make_unique<SetShaderUnitStructOp>(
				e.shaderUid, e.stage, before, unit->parsed));
		});

	ctx.events.Subscribe<editor::event::PassShaderDraftCompileRequested>(
		[ctx](const editor::event::PassShaderDraftCompileRequested& e) { CompileDraft(ctx, e); });
	ctx.events.Subscribe<editor::event::PassShaderStageSetRequested>(
		[ctx](const editor::event::PassShaderStageSetRequested& e) { SetPassShaderStage(ctx, e); });
}

} // namespace neurus
