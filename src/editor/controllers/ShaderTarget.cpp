#include "editor/controllers/ShaderTarget.hpp"

#include "asset/data/render_graph/PassKinds.hpp"
#include "editor/RenderManager.hpp"
#include "editor/ShaderEditingState.hpp"
#include "editor/controllers/ControllerContext.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/RenderShader.hpp"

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

OwnerShader FindOwnerShader(const ControllerContext& ctx, const ShaderEditorTarget& target)
{
	const ShaderData* assigned = nullptr;
	std::string_view label, defaultName;
	if (target.graphUid && !target.objectUid && ctx.render)
	{
		const auto& graph = ctx.render->GraphData();
		if (!graph || graph.id() != target.graphUid)
			return {};
		const auto found = std::ranges::find_if(graph->nodes, [&](const auto& n) { return n->name == target.node; });
		if (found == graph->nodes.end())
			return {};
		const auto& node = **found;
		label = node.data.alias.empty() ? node.name : node.data.alias;
		assigned = node.data.shader.get();
		if (!assigned)
			if (const auto* kind = FindPassKind(node.data.pass); kind && !kind->shaders.empty())
				defaultName = kind->shaders.front().name;
	}
	else if (target.objectUid && !target.graphUid && target.node.empty())
	{
		const auto* scene = ctx.scene ? ctx.scene() : nullptr;
		const auto* mesh = scene ? dynamic_cast<const Mesh*>(scene->GetObjectID(target.objectUid)) : nullptr;
		if (!mesh)
			return {};
		label = mesh->o_name;
		assigned = mesh->o_shader.get();
		defaultName = "GeometryPass";
	}
	if (assigned)
		return {assigned, assigned->GetObjectID(), label};
	const auto* builtin = ctx.render && !defaultName.empty() ? ctx.render->Defaults().ShaderFor(defaultName).get() : nullptr;
	return {builtin, 0, label};
}

} // namespace

const ShaderData* ResolveShaderTarget(const ControllerContext& ctx, const ShaderEditorTarget& target)
{
	if (!ctx.projectEpoch || target.projectEpoch != ctx.projectEpoch())
		return nullptr;
	const auto owner = FindOwnerShader(ctx, target);
	return owner.assignedUid == target.shaderUid ? owner.shader : nullptr;
}

ShaderEditorView ResolveActiveShaderTarget(const ControllerContext& ctx, std::uint64_t projectEpoch)
{
	ShaderEditorView view;
	view.target.projectEpoch = projectEpoch;
	const auto* graph = ctx.render ? ctx.render->GraphData().get() : nullptr;
	if (graph && !graph->selections.GetActiveObject().empty())
	{
		view.target.graphUid = graph->GetObjectID();
		view.target.node = graph->selections.GetActiveObject();
	}
	else
	{
		const auto* scene = ctx.scene ? ctx.scene() : nullptr;
		const auto* active = scene ? scene->selections.GetActiveObject() : nullptr;
		if (!dynamic_cast<const Mesh*>(active))
			return view;
		view.target.objectUid = active->GetObjectID();
	}

	const auto owner = FindOwnerShader(ctx, view.target);
	if (!owner.shader)
		return view;
	view.target.shaderUid = owner.assignedUid;
	view.label = owner.label;
	view.readOnly = owner.assignedUid == 0;
	view.canCreate = view.readOnly;
	if (ctx.shaderEditing)
		view.error = GetShaderEditorError(*ctx.shaderEditing, view.target);
	for (const auto stage : {ShaderType::VERTEX, ShaderType::FRAGMENT, ShaderType::COMPUTE, ShaderType::GEOMETRY})
	{
		if (const auto* unit = owner.shader->FindStage(stage))
		{
			if (!view.readOnly && ctx.shaderEditing)
				unit = &GetShaderEditorDraft(*ctx.shaderEditing, *owner.shader, stage);
			view.stages.push_back({stage, unit});
		}
	}
	return view;
}

} // namespace neurus
