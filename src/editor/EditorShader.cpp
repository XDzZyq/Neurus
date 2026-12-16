#include "editor/Editor.hpp"

#include "asset/data/render_graph/PassKinds.hpp"
#include "editor/RenderManager.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/SceneEvents.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/RenderShader.hpp"
#include "shader/NeuralShader.hpp"

#include <algorithm>
#include <string_view>

namespace neurus {
namespace {

struct OwnerShader
{
	const ShaderData* shader = nullptr;
	int assignedUid = 0;
	std::string_view label;
};

OwnerShader findOwnerShader(const Scene* scene, const RenderManager& render, const ShaderEditorTarget& target)
{
	const ShaderData* assigned = nullptr;
	std::string_view label, defaultName;
	if (target.graphUid && !target.objectUid)
	{
		const auto& graph = render.GraphData();
		if (!graph || graph.id() != target.graphUid)
			return {};
		const auto found = std::ranges::find_if(graph->nodes, [&](const auto& n) { return n->name == target.node; });
		if (found == graph->nodes.end())
			return {};
		const auto& node = **found;
		if (!node.data.Pass()) return {};
		label = node.data.alias.empty() ? node.name : node.data.alias;
		assigned = node.data.Pass()->shader.get();
		if (!assigned)
			if (const auto* kind = FindPassKind(node.data.Kind()); kind && !kind->shaders.empty())
				defaultName = kind->shaders.front().name;
	}
	else if (target.objectUid && !target.graphUid && target.node.empty())
	{
		const auto* mesh = scene ? dynamic_cast<const Mesh*>(scene->GetObjectID(target.objectUid)) : nullptr;
		if (!mesh)
			return {};
		label = mesh->o_name;
		assigned = mesh->o_shader.get();
		defaultName = "GeometryPass";
	}
	if (assigned)
		return {assigned, assigned->GetObjectID(), label};
	const auto* builtin = !defaultName.empty() ? render.Defaults().ShaderFor(defaultName).get() : nullptr;
	return {builtin, 0, label};
}

} // namespace

bool Editor::MatchesShaderTarget(const ShaderEditorTarget& target) const
{
	if (target.projectEpoch != ed_projectEpoch)
		return false;
	const auto owner = findOwnerShader(ed_scene.get(), *ed_renderManager, target);
	return owner.shader && owner.assignedUid == target.shaderUid;
}

void Editor::InitializeShaderEditing()
{
	// Flush a typing gesture before the selection controller records the switch.
	ed_eventBus.Subscribe<editor::intent::SelectObject>([this](const auto&) { ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{}); });
	ed_eventBus.Subscribe<editor::intent::DeselectObject>([this](const auto&) { ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{}); });
	ed_eventBus.Subscribe<editor::event::GraphNodeSelectionRequested>([this](const auto&) { ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{}); });

	ed_eventBus.Subscribe<editor::intent::SetEditorShaderCode>([this](const auto& e) {
		if (MatchesShaderTarget(e.target))
			ed_eventBus.Emit(editor::event::ShaderCodeSetRequested{e.target.shaderUid, e.stage, e.code});
	});
	ed_eventBus.Subscribe<editor::intent::SetNeuralCode>([this](const auto& e) {
		if (e.target.shaderUid && MatchesShaderTarget(e.target))
			ed_eventBus.Emit(editor::event::NeuralCodeSetRequested{e.target.shaderUid, e.code});
	});
	ed_eventBus.Subscribe<editor::intent::CompileNeuralCode>([this](const auto& e) {
		if (e.target.shaderUid && MatchesShaderTarget(e.target))
			ed_eventBus.Emit(editor::event::NeuralCompileRequested{e.target.shaderUid});
	});
	ed_eventBus.Subscribe<editor::intent::CreateEditorShaderGraph>([this](const auto& e) {
		if (e.target.shaderUid && MatchesShaderTarget(e.target))
			ed_eventBus.Emit(editor::event::ShaderGraphCreateRequested{e.target.shaderUid});
	});
	ed_eventBus.Subscribe<editor::intent::EditEditorShaderGraph>([this](const auto& e) {
		if (e.target.shaderUid && MatchesShaderTarget(e.target))
			ed_eventBus.Emit(editor::event::ShaderGraphEditRequested{e.target.shaderUid, e.stage,
				e.revision, e.edit});
	});
	ed_eventBus.Subscribe<editor::intent::SetEditorShaderField>([this](const auto& e) {
		if (MatchesShaderTarget(e.target))
			ed_eventBus.Emit(editor::event::ShaderFieldSetRequested{e.target.shaderUid, e.stage,
				e.section, e.fieldIndex, e.subFieldIndex, e.field, e.value});
	});
	ed_eventBus.Subscribe<editor::intent::AddEditorShaderField>([this](const auto& e) {
		if (MatchesShaderTarget(e.target))
			ed_eventBus.Emit(editor::event::ShaderFieldAddRequested{e.target.shaderUid, e.stage, e.section, e.subFieldIndex});
	});
	ed_eventBus.Subscribe<editor::intent::RemoveEditorShaderField>([this](const auto& e) {
		if (MatchesShaderTarget(e.target))
			ed_eventBus.Emit(editor::event::ShaderFieldRemoveRequested{e.target.shaderUid, e.stage,
				e.section, e.fieldIndex, e.subFieldIndex});
	});
	ed_eventBus.Subscribe<editor::intent::BeginEditorShaderEdit>([this](const auto& e) {
		if (MatchesShaderTarget(e.target))
			ed_eventBus.Emit(editor::event::ShaderEditBeginRequested{e.target.shaderUid, e.stage});
	});
	ed_eventBus.Subscribe<editor::intent::EndEditorShaderEdit>([this](const auto& e) {
		if (MatchesShaderTarget(e.target))
			ed_eventBus.Emit(editor::event::ShaderEditEndRequested{e.target.shaderUid, e.stage});
	});
	ed_eventBus.Subscribe<editor::intent::CompileEditorShader>([this](const auto& e) {
		if (MatchesShaderTarget(e.target))
			ed_eventBus.Emit(editor::event::ShaderCompileRequested{e.target.shaderUid, e.stage, e.fromStructure});
	});

	ed_eventBus.Subscribe<editor::intent::CreateEditorShader>([this](const auto& request) {
		if (request.target.shaderUid || !MatchesShaderTarget(request.target))
			return;
		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		std::string error;
		if (request.target.graphUid)
		{
			ed_eventBus.Emit(editor::intent::CreateRenderGraphShader{request.target.node, nullptr, &error});
			ed_renderManager->SetGraphEditError(error);
		}
		else
		{
			ShaderRequestResult result;
			editor::intent::CreateMeshShader create;
			create.objectUid = request.target.objectUid;
			create.result = &result;
			ed_eventBus.Emit(create);
			error = std::move(result.error);
		}
		if (error.empty())
			ed_shaderCreateError.reset();
		else
			ed_shaderCreateError = std::pair{request.target, std::move(error)};
	});
}

ShaderEditorView Editor::GetActiveShaderView()
{
	ShaderEditorView view;
	view.target.projectEpoch = ed_projectEpoch;
	const auto* graph = ed_renderManager->GraphData().get();
	if (graph && !graph->selections.GetActiveObject().empty())
	{
		view.target.graphUid = graph->GetObjectID();
		view.target.node = graph->selections.GetActiveObject();
	}
	else
	{
		const auto* active = ed_scene ? ed_scene->selections.GetActiveObject() : nullptr;
		if (!dynamic_cast<const Mesh*>(active))
			return view;
		view.target.objectUid = active->GetObjectID();
	}

	const auto owner = findOwnerShader(ed_scene.get(), *ed_renderManager, view.target);
	if (!owner.shader)
		return view;
	view.target.shaderUid = owner.assignedUid;
	view.label = owner.label;
	view.readOnly = owner.assignedUid == 0;
	view.canCreate = view.readOnly;
	if (view.canCreate && ed_shaderCreateError && ed_shaderCreateError->first == view.target)
		view.error = ed_shaderCreateError->second;
	if (view.readOnly) return view;
	if (const auto* neural = dynamic_cast<const NeuralShader*>(owner.shader))
	{
		view.neural = NeuralEditorCodeView{neural->GetCode(), neural->GetRevision(), neural->IsCompileDirty()};
		view.error = neural->GetErrorMessage();
		return view;
	}
	for (const auto stage : {ShaderType::VERTEX, ShaderType::FRAGMENT, ShaderType::COMPUTE, ShaderType::GEOMETRY})
	{
		if (const auto* unit = owner.shader->FindStage(stage))
		{
			if (view.error.empty() && !unit->parsed.ast.error.empty())
				view.error = unit->parsed.ast.error;
			if (view.error.empty() && !unit->compileError.empty())
				view.error = unit->compileError;
			if (view.error.empty() && !unit->graphError.empty())
				view.error = unit->graphError;
			view.stages.push_back({stage, unit});
		}
	}
	return view;
}

} // namespace neurus
