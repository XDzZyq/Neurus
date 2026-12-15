/**
 * @file SceneController.cpp
 * @brief Event-driven scene document handlers: selection and membership.
 *
 * This controller owns what the scene DOCUMENT contains and what is selected in
 * it - add, delete, select, deselect and camera activation. Object property
 * writes (visibility, transforms, camera / mesh / light / environment / debug
 * knobs) live in ObjectController, which resolves through the resource pool
 * instead of the scene, so a property edit does not require scene membership.
 *
 * Every handler resolves an integer UID against the current scene and routes the
 * consequences through neurus::notify - the shared mutation policy - rather than
 * deciding them locally.
 */

#include "editor/controllers/SceneController.hpp"

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <vector>

#include "asset/data/ShaderData.hpp"
#include "editor/controllers/MutationNotify.hpp"
#include "editor/events/CameraEvents.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/events/EditorEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "editor/operations/SceneOperations.hpp"
#include "editor/operations/ShaderOperations.hpp"
#include "editor/Input.hpp"
#include "editor/RenderManager.hpp"
#include "editor/events/GraphEvents.hpp"

#include "scene/Camera.hpp"
#include "scene/Environment.hpp"
#include "scene/Light.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "scene/ObjectID.hpp"

namespace {

// ---------------------------------------------------------------------------
// Selection
// ---------------------------------------------------------------------------

/** @brief Captures the current selection set as an absolute UID endpoint. */
neurus::SelectionState SnapshotSelection(const neurus::Scene& scene, const neurus::ControllerContext& ctx)
{
	neurus::SelectionState state;
	neurus::SnapshotSelectionUids(scene.selections, state.selectedUids, state.activeUid);
	if (ctx.render && ctx.render->GraphData())
	{
		const auto& graph = *ctx.render->GraphData();
		state.graphUid = graph.GetObjectID();
		for (const auto& name : graph.selections.GetSelectedList())
			if (const auto* node = graph.FindNode(name))
				state.selectedNodeUids.push_back(graph.NodeUid(*node));
		if (const auto* node = graph.FindNode(graph.selections.GetActiveObject()))
			state.activeNodeUid = graph.NodeUid(*node);
	}
	return state;
}

/** @brief Records a selection edit if it changed the set (keeps redo intact). */
void RecordSelection(neurus::Scene& scene, neurus::SelectionState before, const neurus::ControllerContext& ctx)
{
	neurus::SelectionState after = SnapshotSelection(scene, ctx);
	if (before == after)
		return; // No-op edit (e.g. re-select active object): nothing to record.
	ctx.ops.Submit(std::make_unique<neurus::SetSelectionOp>(std::move(before), std::move(after)));
}

void OnSelectObject(const neurus::editor::intent::SelectObject& e, const neurus::ControllerContext& ctx)
{
	neurus::Scene* scene = ctx.scene();
	if (!scene) return;

	const bool increment = (e.modifiers & (neurus::Input::Mod_Shift | neurus::Input::Mod_Ctrl)) != 0;

	neurus::SelectionState before = SnapshotSelection(*scene, ctx);

	if (e.objectUid == 0)
	{
		// Background click (objectUid 0) -> clear selection
		if (!increment) scene->selections.ClearSelection();
	}
	else if (neurus::ObjectID* obj = scene->GetObjectID(e.objectUid))
	{
		scene->selections.Select(obj, increment);
		if (ctx.render && ctx.render->GraphData())
			ctx.render->GraphData()->selections.ClearSelection();
	}

	RecordSelection(*scene, std::move(before), ctx);
}

void OnDeselectObject(const neurus::editor::intent::DeselectObject& e, const neurus::ControllerContext& ctx)
{
	neurus::Scene* scene = ctx.scene();
	if (!scene) return;
	neurus::ObjectID* obj = scene->GetObjectID(e.objectUid);
	if (!obj) return;

	neurus::SelectionState before = SnapshotSelection(*scene, ctx);
	scene->selections.Deselect(obj, false);
	RecordSelection(*scene, std::move(before), ctx);
}

void OnSelectionRestoreRequested(const neurus::editor::event::SelectionRestoreRequested& e, const neurus::ControllerContext& ctx)
{
	neurus::Scene* scene = ctx.scene();
	if (!scene) return;

	// Replay path for SetSelectionOp: resolve stored UIDs to live objects and
	// restore the whole set at once. Skip stale UIDs (object gone).
	neurus::RestoreSelectionUids(*scene, e.selectedUids, e.activeUid);
	if (ctx.render && ctx.render->GraphData())
	{
		auto& graph = *ctx.render->GraphData();
		std::vector<std::string> nodes;
		if (e.graphUid == graph.GetObjectID() && scene->selections.GetSelectionCount() == 0)
			for (const int uid : e.selectedNodeUids)
				if (const auto* node = graph.FindNodeUid(uid)) nodes.push_back(node->name);
		const auto* activeNode = e.graphUid == graph.GetObjectID() && e.activeNodeUid
			? graph.FindNodeUid(e.activeNodeUid) : nullptr;
		std::string active;
		if (e.activeNodeUid)
		{
			if (activeNode && std::ranges::find(nodes, activeNode->name) != nodes.end())
				active = activeNode->name;
			else if (!nodes.empty())
				active = nodes.back(); // Nonzero UID no longer resolves to a selected node.
		}
		graph.selections.RestoreState(std::move(nodes), active);
	}
}

void OnGraphSelectionRestoreRequested(const neurus::editor::event::GraphSelectionRestoreRequested& e,
                                      const neurus::ControllerContext& ctx)
{
	auto* scene = ctx.scene();
	if (!scene) return;
	neurus::RestoreSelectionUids(*scene, e.selectedUids, e.activeUid);
	if (!ctx.render || !ctx.render->GraphData()) return;
	auto& graph = *ctx.render->GraphData();
	if (graph.GetObjectID() != e.graphUid) return;
	std::vector<std::string> selected;
	if (scene->selections.GetSelectionCount() == 0)
		for (int uid : e.selectedNodeUids)
			if (const auto* node = graph.FindNodeUid(uid))
				if (std::ranges::find(selected, node->name) == selected.end())
					selected.push_back(node->name);
	const auto* activeNode = e.activeNodeUid ? graph.FindNodeUid(e.activeNodeUid) : nullptr;
	std::string active;
	if (e.activeNodeUid)
	{
		if (activeNode && std::ranges::find(selected, activeNode->name) != selected.end())
			active = activeNode->name;
		else if (!selected.empty())
			active = selected.back(); // Nonzero UID no longer resolves to a selected node.
	}
	graph.selections.RestoreState(std::move(selected), active);
}

// ---------------------------------------------------------------------------
// Active camera
// ---------------------------------------------------------------------------

/**
 * @brief Activates a scene camera (or deactivates with uid 0) as ONE undo entry.
 *
 * Gesture and replay path both. The op is recorded only when the value actually
 * changes. Activating a UID that is not scene content is refused, which keeps the
 * viewport camera unactivatable. The Editor republishes the active camera after
 * the dispatch, which also applies the current viewport aspect to it; this
 * controller does not need a resize event of its own.
 */
void OnSetActiveCamera(const neurus::editor::intent::SetActiveCamera& e, const neurus::ControllerContext& ctx)
{
	neurus::Scene* scene = ctx.scene();
	if (!scene) return;

	const int before = scene->ActiveCameraID();
	if (e.camUid == 0)
		scene->DeactivateCamera();
	else if (!scene->ActivateCamera(e.camUid))
		return; // not a scene camera: Scene logged it, nothing changed

	const int after = scene->ActiveCameraID();
	if (after == before) return; // no-op toggle: record nothing, emit nothing

	ctx.ops.Submit(std::make_unique<neurus::SetActiveCameraOp>(before, after));

	neurus::notify::Mutated(ctx.events);
}

// ---------------------------------------------------------------------------
// Scene membership (Add / Delete)
// ---------------------------------------------------------------------------

/** @brief Registers a pooled object into the scene by type (camera/mesh/light/env). */
void UsePooledObject(neurus::Scene& scene, neurus::IResourceLookup& resources, int uid)
{
	auto obj = resources.Get<neurus::ObjectID>(uid);
	if (!obj) return;
	switch (obj->o_type)
	{
	case neurus::ObjectID::GOType::GO_CAM:
		scene.UseCamera(resources.Get<neurus::Camera>(uid));
		break;
	case neurus::ObjectID::GOType::GO_MESH:
		scene.UseMesh(resources.Get<neurus::Mesh>(uid));
		break;
	case neurus::ObjectID::GOType::GO_LIGHT:
	case neurus::ObjectID::GOType::GO_POLYLIGHT:
		scene.UseLight(resources.Get<neurus::Light>(uid));
		break;
	case neurus::ObjectID::GOType::GO_ENVIR:
		scene.UseEnvironment(resources.Get<neurus::Environment>(uid));
		break;
	default:
		break; // sprites / debug primitives: no add flow
	}
}

/** @brief Drops one object's scene reference by UID (typed erase; stale = no-op). */
bool RemoveSceneObject(neurus::Scene& scene, int uid)
{
	return scene.RemoveCamera(uid)
	    || scene.RemoveMesh(uid)
	    || scene.RemoveLight(uid)
	    || scene.RemoveEnvironment(uid);
}

/** @brief Adds a pooled object to the scene, selects it, and records ONE composite op. */
void OnSceneObjectAddRequested(const neurus::editor::event::SceneObjectAddRequested& e,
                               const neurus::ControllerContext& ctx)
{
	neurus::Scene* scene = ctx.scene();
	if (!scene) return;
	if (scene->GetObjectID(e.objectUid)) return; // already registered

	auto obj = ctx.resources.Get<neurus::ObjectID>(e.objectUid);
	if (!obj) return; // stale UID: resource no longer pooled

	const neurus::SelectionState before = SnapshotSelection(*scene, ctx);
	UsePooledObject(*scene, ctx.resources, e.objectUid);

	// GPU caches are scene-scoped, so an object entering the scene - live add or
	// undo/redo replay - must have its GPU resources uploaded on demand.
	const auto objType = obj->o_type;
	if (objType == neurus::ObjectID::GOType::GO_MESH
	    || objType == neurus::ObjectID::GOType::GO_LIGHT
	    || objType == neurus::ObjectID::GOType::GO_POLYLIGHT
	    || objType == neurus::ObjectID::GOType::GO_ENVIR)
	{
		ctx.events.Emit(neurus::editor::event::SceneObjectGpuUploadRequested{e.objectUid});
	}

	// Select the added object (set, non-incremental).
	scene->selections.Select(obj.get(), false);
	if (ctx.render && ctx.render->GraphData())
		ctx.render->GraphData()->selections.ClearSelection();

	// Light SSBO mirrors scene->light_list: rebuild after the light is in.
	neurus::notify::ObjectMutated(*obj, ctx.events);

	// One undo entry: add + select (composed selection op restores on undo).
	std::vector<std::unique_ptr<neurus::Operation>> seq;
	seq.push_back(std::make_unique<neurus::SceneObjectAddOp>(
		std::vector<int>{e.objectUid}, true));
	const neurus::SelectionState after = SnapshotSelection(*scene, ctx);
	seq.push_back(std::make_unique<neurus::SetSelectionOp>(before, after));
	ctx.ops.Submit(std::make_unique<neurus::CompositeOp>(std::move(seq)));
}

/** @brief Sets a mesh's pooled shader reference for both live edits and history. */
void OnObjectShaderSetRequested(const neurus::editor::event::ObjectShaderSetRequested& e,
                           const neurus::ControllerContext& ctx)
{
	auto mesh = ctx.resources.Get<neurus::Mesh>(e.objectUid);
	if (!mesh) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External mesh is read-only; Make Local before editing its shader");
	if (e.shaderId && ctx.isTransientDependency && ctx.isTransientDependency(e.shaderId))
		throw std::invalid_argument("A reference's transient shader cannot be linked to a local mesh; Make Local first");
	if (mesh->o_shader.id() == e.shaderId) return;
	auto shader = e.shaderId ? ctx.resources.Get<neurus::ShaderData>(e.shaderId) : nullptr;
	if (e.shaderId && !shader) return;

	const int oldShaderId = mesh->o_shader.id();
	mesh->SetObjShader(shader);
	ctx.ops.Submit(std::make_unique<neurus::ShaderReplaceOp>(
		e.objectUid, oldShaderId, e.shaderId));
	neurus::notify::Mutated(ctx.events);
}

/**
 * @brief Explicit-UID delete gesture: remove the listed scene objects as ONE undo entry.
 *
 * FORWARD-ONLY. The removal itself runs through the shared batched handler
 * (editor::event::SceneObjectDeleteRequested), so a command, a script and the Delete key share
 * one removal implementation. Stale and duplicate UIDs are ignored; an empty or
 * fully stale list records nothing.
 *
 * The selection op is recorded BEFORE the removal op so that undo reverses it
 * last: re-registering a deleted object selects it, and the selection restore
 * then overwrites that with the exact pre-delete set (this is what makes a
 * multi-selection restore correctly).
 */
void OnDeleteObjects(const neurus::editor::intent::DeleteObjects& e,
                              const neurus::ControllerContext& ctx)
{
	neurus::Scene* scene = ctx.scene();
	if (!scene) return;

	std::vector<int> removed;
	removed.reserve(e.uids.size());
	for (int uid : e.uids)
	{
		if (uid == 0 || !scene->GetObjectID(uid)) continue;
		if (std::find(removed.begin(), removed.end(), uid) != removed.end()) continue;
		removed.push_back(uid);
	}
	if (removed.empty()) return;

	const neurus::SelectionState before = SnapshotSelection(*scene, ctx);
	ctx.events.Emit(neurus::editor::event::SceneObjectDeleteRequested{removed});
	const neurus::SelectionState after = SnapshotSelection(*scene, ctx);

	std::vector<std::unique_ptr<neurus::Operation>> seq;
	// Undo re-adds and selects objects even when deleting them did not alter selection.
	// Always restore both selection domains after membership has been restored.
	seq.push_back(std::make_unique<neurus::SetSelectionOp>(before, after));
	seq.push_back(std::make_unique<neurus::SceneObjectAddOp>(removed, false));
	ctx.ops.Submit(std::make_unique<neurus::CompositeOp>(std::move(seq)));
}

/**
 * @brief The removal path (forward gesture + replay, never "replay-only").
 *
 * Removes the given scene references as a batch and emits the
 * dirty/reset/lighting events once. No selection logic and no recording: the
 * gesture records the composite, replay is muted. Stale UIDs are safe no-ops.
 */
void OnSceneObjectDeleteRequested(const neurus::editor::event::SceneObjectDeleteRequested& e,
                                  const neurus::ControllerContext& ctx)
{
	neurus::Scene* scene = ctx.scene();
	if (!scene) return;

	bool removedLight = false;
	bool removedAny = false;
	for (int uid : e.uids)
	{
		const neurus::ObjectID* obj = scene->GetObjectID(uid);
		if (obj && obj->IsLight())
			removedLight = true;
		if (RemoveSceneObject(*scene, uid))
			removedAny = true;
	}
	if (!removedAny) return; // all stale - safe no-op

	// The one site that branches by hand rather than through neurus::notify: a
	// delete is a batch, so the question is "was ANY of them a light", which no
	// single-object policy can answer.
	if (removedLight)
		neurus::notify::LightingRebuilt(ctx.events);
	else
		neurus::notify::Mutated(ctx.events);
}

} // anonymous namespace

namespace neurus {

void SceneController::Init(ControllerContext& ctx)
{
	// The context is captured BY VALUE so the stored handler lambdas are fully
	// self-contained.
	ctx.events.Subscribe<editor::event::GraphNodeSelectionRequested>([ctx](const editor::event::GraphNodeSelectionRequested& e) {
		auto* scene = ctx.scene();
		if (!scene || !ctx.render || !ctx.render->GraphData()) return;
		auto& graph = *ctx.render->GraphData();
		if (graph.GetObjectID() != e.graphUid) return;
		if (!e.node.empty() && !std::ranges::any_of(graph.nodes, [&](const auto& node) { return node->name == e.node; }))
			return;
		auto before = SnapshotSelection(*scene, ctx);
		if (e.node.empty()) graph.selections.ClearSelection();
		else
		{
			graph.selections.Select(e.node, false);
			scene->selections.ClearSelection();
		}
		RecordSelection(*scene, std::move(before), ctx);
	});
	ctx.events.Subscribe<editor::intent::SelectObject>([ctx](const editor::intent::SelectObject& e) { OnSelectObject(e, ctx); });
	ctx.events.Subscribe<editor::intent::DeselectObject>([ctx](const editor::intent::DeselectObject& e) { OnDeselectObject(e, ctx); });
	ctx.events.Subscribe<editor::event::SelectionRestoreRequested>([ctx](const editor::event::SelectionRestoreRequested& e) { OnSelectionRestoreRequested(e, ctx); });
	ctx.events.Subscribe<editor::event::GraphSelectionRestoreRequested>([ctx](const editor::event::GraphSelectionRestoreRequested& e) { OnGraphSelectionRestoreRequested(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetActiveCamera>([ctx](const editor::intent::SetActiveCamera& e) { OnSetActiveCamera(e, ctx); });

	// --- Scene membership (add / delete) ---
	ctx.events.Subscribe<editor::event::SceneObjectAddRequested>([ctx](const editor::event::SceneObjectAddRequested& e) {
		OnSceneObjectAddRequested(e, ctx);
	});
	ctx.events.Subscribe<editor::event::SceneObjectDeleteRequested>([ctx](const editor::event::SceneObjectDeleteRequested& e) {
		OnSceneObjectDeleteRequested(e, ctx);
	});
	ctx.events.Subscribe<editor::intent::DeleteObjects>([ctx](const editor::intent::DeleteObjects& e) {
		OnDeleteObjects(e, ctx);
	});

	// --- Mesh shader link/remove (Editor imports the pool asset first) ---
	ctx.events.Subscribe<editor::event::ObjectShaderSetRequested>([ctx](const editor::event::ObjectShaderSetRequested& e) {
		OnObjectShaderSetRequested(e, ctx);
	});
	ctx.events.Subscribe<editor::event::ObjectShaderAddRequested>([ctx](const editor::event::ObjectShaderAddRequested& e) {
		ctx.events.Emit(editor::event::ObjectShaderSetRequested{e.objectUid, e.shaderId});
	});
	ctx.events.Subscribe<editor::intent::RemoveMeshShader>([ctx](const editor::intent::RemoveMeshShader& e) {
		ctx.events.Emit(editor::event::ObjectShaderSetRequested{e.objectUid, 0});
	});
}

} // namespace neurus
