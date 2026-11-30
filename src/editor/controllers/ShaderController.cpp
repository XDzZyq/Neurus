/**
 * @file ShaderController.cpp
 * @brief Event-driven shader lifecycle: create, compile, code edit, struct edit.
 *
 * All handlers are free functions; each resolves an integer UID against the
 * current scene and mutates the shader data. Pure shader logic - no renderer or
 * upload dependency.
 */

#include "editor/controllers/ShaderController.hpp"
#include "editor/ShaderEditingState.hpp"
#include "editor/controllers/ShaderTarget.hpp"
#include "editor/operations/ShaderDraftOperations.hpp"
#include "editor/events/SceneEvents.hpp"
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

#include "core/Log.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <variant>
#include <type_traits>

namespace {
// The same container addressing is used for initial edits and history replay.
template<class Fn>
bool visitDraftList(neurus::ShaderStruct& parsed, neurus::ShaderSection section, int parentIndex, Fn&& fn)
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
bool visitDraftProperty(neurus::ShaderStruct& parsed, neurus::ShaderSection section,
                        int index, int subIndex, const std::string& field, Fn&& fn)
{
	const bool member = section == neurus::ShaderSection::StructDefs && subIndex >= 0;
	return visitDraftList(parsed, section, member ? index : -1, [&](auto& list) {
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

/**
 * @brief Appends a new default entry to a ShaderStruct container.
 *
 * Dispatches on ShaderSection to append a default-constructed entry to the
 * correct vector; StructDefs with subFieldIndex >= 0 appends a member field.
 * Generated GLSL is refreshed only on the next compile.
 *
 * @return true if an entry was actually appended, false otherwise.
 */
bool AppendDefault(neurus::ShaderStruct& parsed, neurus::ShaderSection section, int subFieldIndex)
{
	bool changed = false;

	switch (section)
	{
	case neurus::ShaderSection::Attributes:
	{
		std::vector<std::string> names;
		for (const auto& io : parsed.AB_list) names.push_back(io.name);
		parsed.AB_list.push_back({static_cast<int>(parsed.AB_list.size()),
		                          UniqueName("new_attr", names), neurus::ParaType::FLOAT, "", neurus::Interp::Smooth});
		changed = true;
		break;
	}
	case neurus::ShaderSection::PassOutputs:
	{
		std::vector<std::string> names;
		for (const auto& io : parsed.pass_list) names.push_back(io.name);
		parsed.pass_list.push_back({static_cast<int>(parsed.pass_list.size()),
		                            UniqueName("new_output", names), neurus::ParaType::FLOAT, "", neurus::Interp::Smooth});
		changed = true;
		break;
	}
	case neurus::ShaderSection::Inputs:
	{
		std::vector<std::string> names;
		for (const auto& u : parsed.input_list) names.push_back(u.name);
		parsed.input_list.push_back({UniqueName("new_input", names), neurus::ParaType::FLOAT, 1, -1, "", ""});
		changed = true;
		break;
	}
	case neurus::ShaderSection::Outputs:
	{
		std::vector<std::string> names;
		for (const auto& u : parsed.output_list) names.push_back(u.name);
		parsed.output_list.push_back({UniqueName("new_output", names), neurus::ParaType::FLOAT, 1, -1, "", ""});
		changed = true;
		break;
	}
	case neurus::ShaderSection::Uniforms:
	{
		std::vector<std::string> names;
		for (const auto& u : parsed.uniform_list) names.push_back(u.name);
		parsed.uniform_list.push_back({UniqueName("new_uniform", names), neurus::ParaType::FLOAT, 1, -1, "", ""});
		changed = true;
		break;
	}
	case neurus::ShaderSection::Functions:
	{
		std::vector<std::string> names;
		for (const auto& f : parsed.func_list) names.push_back(f.name);
		parsed.func_list.push_back({neurus::ParaType::FLOAT, UniqueName("new_func", names), "", {}});
		changed = true;
		break;
	}
	case neurus::ShaderSection::PushConstants:
	{
		std::vector<std::string> names;
		for (const auto& pc : parsed.push_constants) names.push_back(pc.name);
		parsed.push_constants.push_back({UniqueName("new_pc", names), 0, 0, "float"});
		changed = true;
		break;
	}
	case neurus::ShaderSection::StructDefs:
		if (subFieldIndex < 0)
		{
			// Add a new struct definition
			std::vector<std::string> names;
			for (const auto& sd : parsed.struct_def_list) names.push_back(sd.name);
			parsed.struct_def_list.push_back({0, UniqueName("NewStruct", names), {}, ""});
			changed = true;
		}
		else if (subFieldIndex < static_cast<int>(parsed.struct_def_list.size()))
		{
			// Add a member field to the specified struct definition
			auto& fields = parsed.struct_def_list[subFieldIndex].fields;
			std::vector<std::string> names;
			for (const auto& mf : fields) names.push_back(mf.name);
			fields.push_back({0, UniqueName("new_field", names), neurus::ParaType::FLOAT, "", neurus::Interp::Smooth});
			changed = true;
		}
		break;
	}

	if (changed)
	{
		NEURUS_LOG("[ShaderController] Field added: section=" << static_cast<int>(section)
		           << " subIdx=" << subFieldIndex);
	}

	return changed;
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
		ctx.events.Emit(neurus::PassShaderStageChanged{uid, static_cast<neurus::ShaderType>(stage), draft, false, false, false});
		ctx.ops.Submit(std::move(edit));
	}
	catch (const std::exception& failure)
	{
		ctx.events.Emit(neurus::OperationRejected{failure.what()});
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
 * @brief Handles ShaderUnitCodeSet: assigns a stage's code and records one op.
 *
 * Addresses the pooled ShaderData UID, so it works for a mesh shader and for a
 * standalone ComputeShader. The unit version bumps so the panel refreshes.
 */
void OnUnitCodeSet(const neurus::ShaderUnitCodeSet& e, const neurus::ControllerContext& ctx)
{
	auto* unit = FindUnit(ctx, e.shaderUid, e.stage, e.error);
	if (!unit || unit->code == e.code) return;
	if (EditPassStage(ctx, e.shaderUid, e.stage, *unit, PassShaderEditSource::Code,
	                  [&](auto& stage) { stage.code = e.code; }, e.error))
		return;

	std::string before = unit->code;
	unit->code = e.code;
	unit->BumpVersion();
	ctx.ops.Submit(std::make_unique<neurus::SetShaderUnitCodeOp>(
		e.shaderUid, e.stage, std::move(before), e.code));
	neurus::notify::Mutated(ctx.events);
}

/**
 * @brief Handles ShaderUnitStructSet: assigns a stage's whole IR and records one op.
 */
void OnUnitStructSet(const neurus::ShaderUnitStructSet& e, const neurus::ControllerContext& ctx)
{
	auto* unit = FindUnit(ctx, e.shaderUid, e.stage, e.error);
	if (!unit) return;
	if (EditPassStage(ctx, e.shaderUid, e.stage, *unit, PassShaderEditSource::Structure,
	                  [&](auto& stage) { stage.parsed = e.parsed; }, e.error))
		return;

	neurus::ShaderStruct before = unit->parsed;
	unit->parsed = e.parsed;
	unit->BumpVersion();
	ctx.ops.Submit(std::make_unique<neurus::SetShaderUnitStructOp>(
		e.shaderUid, e.stage, std::move(before), e.parsed));
	neurus::notify::Mutated(ctx.events);
}

/**
 * @brief Handles ShaderUnitCompileRequested: parses/generates and compiles a stage.
 *
 * Returns compiler diagnostics through the request. For a pass shader, this
 * also flushes earlier edits in the current group. ShaderCompiled identifies
 * the pooled resource when its compiled version becomes available.
 */
void OnUnitCompile(const neurus::ShaderUnitCompileRequested& e,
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
			ctx.events.Emit(neurus::RenderGraphFlushRequested{nullptr, error});
			if (e.result)
				e.result->ok = e.result->error.empty();
			return;
		}
		if (e.unitType == 0)
		{
			unit->parsed = neurus::ShaderParser::ParseShaderCode(unit->code, type);
			if (unit->parsed.IsEmpty())
			{
				if (e.result != nullptr) e.result->error = "failed to parse shader code";
				return;
			}
			unit->code = neurus::ShaderGenerator::Generate(unit->parsed);
		}
		else
		{
			unit->code = neurus::ShaderGenerator::Generate(unit->parsed);
		}

		std::string compileError;
		unit->spv = neurus::ShaderLibrary::Compile(*unit, type, shader->GetName(), &compileError);
		if (unit->spv.empty())
		{
			if (e.result != nullptr)
				e.result->error = compileError.empty() ? "shader compile failed" : compileError;
			return;
		}

		unit->BumpVersion();
		neurus::notify::Mutated(ctx.events);

		shader->BumpVersion();
		ctx.events.Emit(neurus::ShaderCompiled{ shader->GetObjectID() });

		if (e.result != nullptr) e.result->ok = true;
		NEURUS_LOG("[ShaderController] Unit compiled: shader=" << e.shaderUid
		           << " stage=" << e.stage << " (unitType=" << e.unitType << ")");
	}
	catch (const std::exception& ex)
	{
		if (e.result != nullptr) e.result->error = ex.what();
	}
}

// A pooled stage can acquire a graph consumer after a mesh-only edit was recorded.
template<class Write>
void RestoreUnitEdit(const neurus::ControllerContext& ctx, int uid, int stage, PassShaderEditSource source, Write write)
{
	auto* live = FindUnit(ctx, uid, stage);
	if (!live)
		return;
	if (!ctx.render || !ctx.render->ReferencesShader(uid))
	{
		write(*live);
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
		ctx.events.Emit(neurus::PassShaderDraftCompileRequested{uid, type, source, before, changed, portsChanged});
		if (changed)
			ctx.events.Emit(neurus::RenderGraphCommitRequested{portsChanged, {uid}});
	}
	catch (...)
	{
		ctx.events.Emit(neurus::PassShaderStageChanged{uid, type, before, false, portsChanged, false});
		throw;
	}
}

} // anonymous namespace

namespace neurus {
namespace {

ShaderUnit* ResolveEditorDraft(const ControllerContext& ctx, const ShaderEditorTarget& target, ShaderType stage)
{
	if (!ctx.shaderEditing || !target.shaderUid)
		return nullptr;
	const auto* shader = ResolveShaderTarget(ctx, target);
	return shader && shader->HasStage(stage) ? &GetShaderEditorDraft(*ctx.shaderEditing, *shader, stage) : nullptr;
}

void recordDraftCode(const ControllerContext& ctx, ShaderEditingState::Key key, std::string before)
{
	const auto& code = ctx.shaderEditing->drafts.at(key).unit.code;
	if (before != code)
		ctx.ops.Submit(std::make_unique<SetShaderDraftCodeOp>(key.first, key.second, std::move(before), code));
}

// Replay resolves only the pooled shader identity, independently of current selection.
template<class Write>
void restoreDraft(const ControllerContext& ctx, int uid, ShaderType stage, Write&& write)
{
	if (!ctx.shaderEditing)
		return;
	const auto shader = ctx.resources.Get<ShaderData>(uid);
	if (!shader || !shader->HasStage(stage))
		return;
	auto& draft = GetShaderEditorDraft(*ctx.shaderEditing, *shader, stage);
	if (write(draft))
	{
		draft.m_version = ++ctx.shaderEditing->revision;
		ctx.shaderEditing->gesture.reset();
	}
}

void CompileEditorDraft(const ControllerContext& ctx, const ShaderEditorTarget& target, ShaderType stage, bool fromStructure)
{
	auto* draft = ResolveEditorDraft(ctx, target, stage);
	if (!draft)
		return;
	FinishShaderEditing(ctx);
	auto shader = ctx.resources.Get<ShaderData>(target.shaderUid);
	const auto before = shader->GetStage(stage);
	auto candidate = *draft;
	// Preserve compiled data until the existing transactional stage operation succeeds.
	candidate.spv = before.spv;
	try
	{
		auto op = std::make_unique<SetPassShaderStageOp>(target.shaderUid, stage, before, candidate,
			fromStructure ? PassShaderEditSource::Structure : PassShaderEditSource::CompileCode);
		ctx.events.Emit(PassShaderStageChanged{target.shaderUid, stage, candidate, false, false, false});
		ctx.ops.Submit(std::move(op));
		SetShaderEditorError(*ctx.shaderEditing, target, {});
		GetShaderEditorDraft(*ctx.shaderEditing, *shader, stage);
	}
	catch (const std::exception& failure)
	{
		SetShaderEditorError(*ctx.shaderEditing, target, failure.what());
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
	auto graph = ctx.render->GraphData();
	if (!graph)
		return false;
	std::vector<std::pair<RenderGraphData::NodeType*, CPUPorts>> changed;
	for (const auto& node : graph->nodes)
	{
		if (node->data.shader.get() != &shader)
			continue;
		auto ports = EffectivePassPorts(node->data, ctx.render->Defaults().Ports());
		if (!ports.problems.empty())
			throw std::invalid_argument(node->name + ": " + ports.problems.front());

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
	for (auto& [node, ports] : changed)
		ReconcilePassPorts(*graph, *node, ports);
	return !changed.empty();
}

void CompileDraft(const ControllerContext& ctx, const PassShaderDraftCompileRequested& e)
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
		if (compiled.code == e.before.code && compiled.spv == e.before.spv)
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
		const auto& nodes = ctx.render->Graph().nodes;
		const auto use = std::ranges::find_if(nodes, [&](const auto& n) { return n->data.shader.get() == &shader; });
		const std::string node = use == nodes.end() ? shader.GetName() : (*use)->name;
		const auto port = ShaderData::TypeToString(e.stage);
		if (!e.diagnostics)
			throw std::invalid_argument(node + "." + port + ": " + error.what());
		e.diagnostics->push_back({node, port, error.what()});
	}
}

void SetPassShaderStage(const ControllerContext& ctx, const PassShaderStageChanged& event)
{
	auto& shader = RequireShader(ctx, event.shaderUid, event.stage);
	auto& live = shader.GetStage(event.stage);
	auto target = event.unit;
	if (event.compiled && target.spv.empty())
	{
		// Saved history stores editable shader units; bytecode is runtime data.
		ShaderLibrary::CompileEditedUnit(target, event.stage, shader.GetName(), false);
	}
	if (event.refreshVersion)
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

ShaderUnit& GetShaderEditorDraft(ShaderEditingState& state, const ShaderData& shader, ShaderType stage)
{
	const auto& live = shader.GetStage(stage);
	auto& draft = state.drafts[{shader.GetObjectID(), stage}];
	if (draft.compiledVersion != live.GetVersion())
	{
		if (state.gesture && state.gesture->key == ShaderEditingState::Key{shader.GetObjectID(), stage})
			state.gesture.reset();
		draft.unit = live;
		draft.unit.spv.clear();
		draft.unit.m_version = ++state.revision;
		draft.compiledVersion = live.GetVersion();
	}
	return draft.unit;
}

void SetShaderEditorError(ShaderEditingState& state, const ShaderEditorTarget& target, std::string error)
{
	const auto found = std::ranges::find_if(state.errors, [&](const auto& item) { return item.first == target; });
	if (found != state.errors.end())
	{
		if (error.empty())
			state.errors.erase(found);
		else
			found->second = std::move(error);
	}
	else if (!error.empty())
		state.errors.emplace_back(target, std::move(error));
}

std::string GetShaderEditorError(const ShaderEditingState& state, const ShaderEditorTarget& target)
{
	const auto found = std::ranges::find_if(state.errors, [&](const auto& item) { return item.first == target; });
	return found == state.errors.end() ? std::string{} : found->second;
}

void FinishShaderEditing(const ControllerContext& ctx)
{
	if (!ctx.shaderEditing || !ctx.shaderEditing->gesture)
		return;
	auto gesture = std::move(*ctx.shaderEditing->gesture);
	ctx.shaderEditing->gesture.reset();
	recordDraftCode(ctx, gesture.key, std::move(gesture.before));
}

// ---------------------------------------------------------------------------
// Init - register the shader event handlers
// ---------------------------------------------------------------------------

void ShaderController::Init(ControllerContext& ctx)
{
	// Finish a draft before SceneController records a selection change.
	ctx.events.Subscribe<ObjectSelected>([ctx](const auto&) { FinishShaderEditing(ctx); });
	ctx.events.Subscribe<ObjectDeselected>([ctx](const auto&) { FinishShaderEditing(ctx); });
	ctx.events.Subscribe<GraphNodeSelected>([ctx](const auto&) { FinishShaderEditing(ctx); });
	ctx.events.Subscribe<ShaderEditorCreateRequested>([ctx](const auto& request) {
		if (!ctx.shaderEditing || request.target.shaderUid != 0 || !ResolveShaderTarget(ctx, request.target))
			return;
		FinishShaderEditing(ctx);
		if (request.target.graphUid)
		{
			std::string error;
			ctx.events.Emit(RenderGraphCreateShaderRequested{request.target.node, nullptr, &error});
			SetShaderEditorError(*ctx.shaderEditing, request.target, error);
			ctx.render->SetGraphEditError(std::move(error));
		}
		else
		{
			ShaderRequestResult result;
			ShaderCreateRequested create;
			create.objectUid = request.target.objectUid;
			create.result = &result;
			ctx.events.Emit(create);
			SetShaderEditorError(*ctx.shaderEditing, request.target, result.error);
		}
	});
	ctx.events.Subscribe<ShaderEditorEditBegin>([ctx](const auto& e) {
		if (auto* draft = ResolveEditorDraft(ctx, e.target, e.stage))
		{
			const ShaderEditingState::Key key{e.target.shaderUid, e.stage};
			if (ctx.shaderEditing->gesture && ctx.shaderEditing->gesture->key == key)
				return;
			FinishShaderEditing(ctx);
			ctx.shaderEditing->gesture = ShaderEditingState::Gesture{key, draft->code};
		}
	});
	ctx.events.Subscribe<ShaderEditorEditEnd>([ctx](const auto& e) {
		if (ctx.shaderEditing && ctx.shaderEditing->gesture && ctx.shaderEditing->gesture->key == ShaderEditingState::Key{e.target.shaderUid, e.stage} && ResolveShaderTarget(ctx, e.target))
			FinishShaderEditing(ctx);
	});
	ctx.events.Subscribe<ShaderEditorCodeEdited>([ctx](const auto& e) {
		if (auto* draft = ResolveEditorDraft(ctx, e.target, e.stage))
		{
			if (ctx.shaderEditing->gesture && ctx.shaderEditing->gesture->key != ShaderEditingState::Key{e.target.shaderUid, e.stage})
				FinishShaderEditing(ctx);
			if (draft->code == e.code)
				return;
			auto before = draft->code;
			draft->code = e.code;
			draft->m_version = ++ctx.shaderEditing->revision;
			if (!ctx.shaderEditing->gesture || ctx.shaderEditing->gesture->key != ShaderEditingState::Key{e.target.shaderUid, e.stage})
				recordDraftCode(ctx, {e.target.shaderUid, e.stage}, std::move(before));
		}
	});
	ctx.events.Subscribe<ShaderEditorStructEdited>([ctx](const auto& e) {
		if (auto* draft = ResolveEditorDraft(ctx, e.target, e.stage))
		{
			FinishShaderEditing(ctx);
			ShaderDraftFieldValue before, after;
			const bool changed = visitDraftProperty(
				draft->parsed, e.section, e.fieldIndex, e.subFieldIndex, e.field, [&](auto& value) {
				using T = std::decay_t<decltype(value)>;
				T next;
				if constexpr (std::is_same_v<T, std::string>) next = e.value;
				else if constexpr (std::is_same_v<T, ParaType>) next = ShaderStruct::ParseType(e.value);
				else next = {ShaderStruct::ParseType(e.value), e.value};
				if (value == next) return false;
				before = value;
				value = std::move(next);
				after = value;
				return true;
			});
			if (changed)
			{
				draft->m_version = ++ctx.shaderEditing->revision;
				ctx.ops.Submit(std::make_unique<SetShaderDraftFieldOp>(e.target.shaderUid, e.stage,
					e.section, e.fieldIndex, e.subFieldIndex, e.field, std::move(before), std::move(after)));
			}
		}
	});
	ctx.events.Subscribe<ShaderEditorFieldAdded>([ctx](const auto& e) {
		if (auto* draft = ResolveEditorDraft(ctx, e.target, e.stage))
		{
			FinishShaderEditing(ctx);
			if (!AppendDefault(draft->parsed, e.section, e.subFieldIndex))
				return;
			const int parentIndex = e.section == ShaderSection::StructDefs ? e.subFieldIndex : -1;
			visitDraftList(draft->parsed, e.section, parentIndex, [&](auto& list) {
				draft->m_version = ++ctx.shaderEditing->revision;
				ctx.ops.Submit(std::make_unique<InsertShaderDraftElementOp>(e.target.shaderUid, e.stage,
					e.section, parentIndex, static_cast<int>(list.size()) - 1, list.back()));
				return true;
			});
		}
	});
	ctx.events.Subscribe<ShaderEditorCompileRequested>([ctx](const auto& e) {
		CompileEditorDraft(ctx, e.target, e.stage, e.fromStructure);
	});
	ctx.events.Subscribe<ShaderDraftCodeRestored>([ctx](const auto& e) {
		restoreDraft(ctx, e.shaderUid, e.stage, [&](auto& draft) {
			draft.code = e.code;
			return true;
		});
	});
	ctx.events.Subscribe<ShaderDraftFieldRestored>([ctx](const auto& e) {
		restoreDraft(ctx, e.shaderUid, e.stage, [&](auto& draft) {
			return visitDraftProperty(draft.parsed, e.section, e.fieldIndex, e.subFieldIndex, e.field, [&](auto& value) {
				const auto* restored = std::get_if<std::decay_t<decltype(value)>>(&e.value);
				if (!restored) return false;
				value = *restored;
				return true;
			});
		});
	});
	ctx.events.Subscribe<ShaderDraftElementRestored>([ctx](const auto& e) {
		restoreDraft(ctx, e.shaderUid, e.stage, [&](auto& draft) {
			return visitDraftList(draft.parsed, e.section, e.parentIndex, [&](auto& list) {
				using T = typename std::decay_t<decltype(list)>::value_type;
				const auto* element = std::get_if<T>(&e.element);
				if (!element || e.index < 0 || e.index > static_cast<int>(list.size()))
					return false;
				if (e.insert)
					list.insert(list.begin() + e.index, *element);
				else
				{
					if (e.index == static_cast<int>(list.size())) return false;
					list.erase(list.begin() + e.index);
				}
				return true;
			});
		});
	});

	// A pooled shader can be shared by meshes and graph passes.
	ctx.events.Subscribe<ShaderUnitCodeSet>(
		[ctx](const ShaderUnitCodeSet& e) { OnUnitCodeSet(e, ctx); });
	ctx.events.Subscribe<ShaderUnitStructSet>(
		[ctx](const ShaderUnitStructSet& e) { OnUnitStructSet(e, ctx); });
	ctx.events.Subscribe<ShaderUnitCompileRequested>(
		[ctx](const ShaderUnitCompileRequested& e) { OnUnitCompile(e, ctx); });
	ctx.events.Subscribe<ShaderUnitCodeRestored>(
		[ctx](const ShaderUnitCodeRestored& e) {
			RestoreUnitEdit(ctx, e.shaderUid, e.stage, PassShaderEditSource::Code, [&](auto& live) { live.code = e.code; });
		});
	ctx.events.Subscribe<ShaderUnitStructRestored>(
		[ctx](const ShaderUnitStructRestored& e) {
			RestoreUnitEdit(ctx, e.shaderUid, e.stage, PassShaderEditSource::Structure, [&](auto& live) { live.parsed = e.parsed; });
		});

	ctx.events.Subscribe<PassShaderDraftCompileRequested>(
		[ctx](const PassShaderDraftCompileRequested& e) { CompileDraft(ctx, e); });
	ctx.events.Subscribe<PassShaderStageChanged>(
		[ctx](const PassShaderStageChanged& e) { SetPassShaderStage(ctx, e); });
}

} // namespace neurus
