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

#include "core/Log.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <variant>
#include <type_traits>

namespace {
// The same container addressing is used for initial edits and history replay.
template<class Fn>
bool visitShaderList(neurus::ShaderStruct& parsed, neurus::ShaderSection section, int parentIndex, Fn&& fn)
{
	if (parentIndex >= 0)
	{
		if (section != neurus::ShaderSection::StructDefs
		    || parentIndex >= static_cast<int>(parsed.struct_def_list.size()))
			return false;
		return fn(parsed.struct_def_list[parentIndex].fields);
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
	}
	return false;
}

template<class Fn>
bool visitShaderProperty(neurus::ShaderStruct& parsed, neurus::ShaderSection section,
                        int index, int subIndex, const std::string& field, Fn&& fn)
{
	const bool member = section == neurus::ShaderSection::StructDefs && subIndex >= 0;
	return visitShaderList(parsed, section, member ? index : -1, [&](auto& list) {
		const int elementIndex = member ? subIndex : index;
		if (elementIndex < 0 || elementIndex >= static_cast<int>(list.size()))
			return false;
		auto& element = list[elementIndex];
		using T = std::decay_t<decltype(element)>;
		if (field == "name")
			return fn(element.name);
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
		else if constexpr (std::is_same_v<T, neurus::S_Func>) return fn(element.returnType);
		else if constexpr (std::is_same_v<T, neurus::S_PushConstant>) return fn(element.typeName);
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
	                  [&](auto& stage) { stage.code = e.code; }, e.error))
		return;

	std::string before = unit->code;
	ctx.events.Emit(neurus::editor::event::ShaderUnitCodeSetRequested{e.shaderUid, e.stage, e.code});
	ctx.ops.Submit(std::make_unique<neurus::SetShaderUnitCodeOp>(
		e.shaderUid, e.stage, std::move(before), e.code));
}

/**
 * @brief Handles editor::intent::SetShaderUnitStruct: assigns a stage's whole IR and records one op.
 */
void OnUnitStructSet(const neurus::editor::intent::SetShaderUnitStruct& e, const neurus::ControllerContext& ctx)
{
	auto* unit = FindUnit(ctx, e.shaderUid, e.stage, e.error);
	if (!unit) return;
	if (EditPassStage(ctx, e.shaderUid, e.stage, *unit, PassShaderEditSource::Structure,
	                  [&](auto& stage) { stage.parsed = e.parsed; }, e.error))
		return;

	neurus::ShaderStruct before = unit->parsed;
	ctx.events.Emit(neurus::editor::event::ShaderUnitStructSetRequested{e.shaderUid, e.stage, e.parsed});
	ctx.ops.Submit(std::make_unique<neurus::SetShaderUnitStructOp>(
		e.shaderUid, e.stage, std::move(before), e.parsed));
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
	auto parsed = ShaderParser::ParseShaderCode(unit.code, stage);
	if (parsed.ast.error.empty())
		unit.parsed = std::move(parsed);
	else
		unit.parsed.ast = std::move(parsed.ast);
	unit.compileError.clear();
}

// Legacy field operations remain replayable; their edits also become visible in
// the code and AST views without compiling or replacing the last working SPIR-V.
void generateEditedStructure(ShaderUnit& unit, ShaderType stage)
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
	if (unit && gesture.before != unit->code)
		ctx.ops.Submit(std::make_unique<SetShaderCodeOp>(
			gesture.shaderUid, gesture.stage, std::move(gesture.before), unit->code));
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
				ctx.ops.Submit(std::make_unique<SetShaderCodeOp>(e.shaderUid, e.stage, std::move(before), e.code));
		}
	});
	ctx.events.Subscribe<editor::event::ShaderAstEditRequested>([this, ctx](const auto& e) {
		auto* unit = FindUnit(ctx, e.shaderUid, static_cast<int>(e.stage));
		if (!unit || unit->GetVersion() != e.revision || !unit->parsed.ast.error.empty()
		    || unit->parsed.ast.tree.empty())
			return;
		FinishEditing(ctx);
		try
		{
			const auto& ast = unit->parsed.ast;
			std::string code;
			switch (e.kind)
			{
			case ShaderAstEditKind::Replace:
				code = ShaderAstBackend::Replace(ast, e.node, e.source);
				break;
			case ShaderAstEditKind::Connect:
				code = ShaderAstBackend::Connect(ast, e.sourceNode, e.node, e.input);
				break;
			case ShaderAstEditKind::Remove:
				code = ShaderAstBackend::Remove(ast, e.node);
				break;
			case ShaderAstEditKind::Append:
				code = ShaderAstBackend::Append(ast, e.node, e.source);
				break;
			}
			unit->compileError.clear();
			ctx.events.Emit(editor::event::ShaderCodeSetRequested{e.shaderUid, e.stage, std::move(code)});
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
					else next = {ShaderStruct::ParseType(*spelling), *spelling};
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
				generateEditedStructure(*unit, e.stage);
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
			const int parentIndex = e.section == ShaderSection::StructDefs ? e.subFieldIndex : -1;
			visitShaderList(unit->parsed, e.section, parentIndex, [&](auto& list) {
				ctx.events.Emit(editor::event::ShaderElementSetRequested{e.shaderUid, e.stage, e.section, parentIndex,
					static_cast<int>(list.size()), makeShaderElement(e.section, list), true});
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
			applyUnitEdit(ctx, e.shaderUid, e.stage, PassShaderEditSource::Structure, [&](auto& live) {
				auto previousAst = std::move(live.parsed.ast);
				live.parsed = e.parsed;
				if (live.parsed.ast.tree.empty())
					live.parsed.ast = std::move(previousAst);
			});
		});

	ctx.events.Subscribe<editor::event::PassShaderDraftCompileRequested>(
		[ctx](const editor::event::PassShaderDraftCompileRequested& e) { CompileDraft(ctx, e); });
	ctx.events.Subscribe<editor::event::PassShaderStageSetRequested>(
		[ctx](const editor::event::PassShaderStageSetRequested& e) { SetPassShaderStage(ctx, e); });
}

} // namespace neurus
