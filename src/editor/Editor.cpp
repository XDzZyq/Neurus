#include "Editor.hpp"
#include "RenderManager.hpp"
#include "editor/GraphEditCoordinator.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"

#include "editor/events/InputEvents.hpp"
#include "editor/events/AssetEvents.hpp"
#include "editor/events/OperationEvents.hpp"
#include "editor/events/ConfigEvents.hpp"
#include "editor/events/CameraEvents.hpp"
#include "editor/events/EditorEvents.hpp"
#include "editor/events/GizmoEvents.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "editor/events/SceneEvents.hpp"

#include "editor/controllers/CameraController.hpp"
#include "editor/controllers/MutationNotify.hpp"
#include "editor/controllers/ObjectController.hpp"
#include "editor/controllers/RenderConfigController.hpp"
#include "editor/controllers/RenderGraphController.hpp"
#include "editor/controllers/ScriptController.hpp"
#include "editor/controllers/ShaderController.hpp"
#include "editor/controllers/SceneController.hpp"
#include "editor/controllers/TransformGizmoController.hpp"
#include "editor/events/EventBus.hpp"

#include "render_api/RenderRequestSink.hpp"
#include "render_api/RenderRequests.hpp"

#include "render_api/RenderFrameSnapshot.hpp"
#include "shader/RenderShader.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "script/ScriptContext.hpp"

#include "core/Log.hpp"
#include "asset/data/ImageData.hpp"
#include "asset/data/AssetPath.hpp"
#include "asset/data/MeshData.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/shader/ShaderStage.hpp"
#include "asset/data/shader/ShaderUnit.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/ShaderLibrary.hpp"
#include "scene/Camera.hpp"
#include "scene/DebugLine.hpp"
#include "scene/DebugMesh.hpp"
#include "scene/DebugPoints.hpp"
#include "scene/Environment.hpp"
#include "scene/Light.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "scene/Transform.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace neurus {

namespace {

/**
 * @brief Uniform scale applied to the starter mesh (and its wireframe copy).
 *
 * The asset is exported at a ~7.44-unit radius while the starter scene is
 * authored in unit space, so left raw the camera sits INSIDE the mesh and every
 * debug object is buried in it. Normalising the mesh is the fix rather than
 * pushing the camera back, because the debug overlay is the point of this scene.
 */
constexpr float kStarterMeshScale = 0.135f;

bool HasMeshContent(const MeshData* data)
{
	return data && data->GetVertexCount() > 0 && data->GetIndexCount() > 0;
}

/**
 * @brief Posts a mesh geometry upload into the slot keyed by @p objectId.
 *
 * Shared by Mesh and DebugMesh, which carry the same MeshData and land in the
 * same slot. The renderer skips an already-resident slot, so the Editor no
 * longer checks residency - it cannot see it. Skip empty geometry, including pooled meshes whose source file failed to load.
 */
void PostMeshUpload(render::RenderRequestSink& renderer, int objectId, std::shared_ptr<const MeshData> data)
{
	if (HasMeshContent(data.get()))
		renderer.Post(render::UploadMeshRequest{objectId, std::move(data)});
}

/**
 * @brief Posts a shadow-map allocation when the light casts shadows.
 *
 * The use_shadow test reads the Scene, so it stays here; the renderer only
 * allocates the GPU-only maps for the light type.
 */
void PostLightUpload(render::RenderRequestSink& renderer, const Light& light)
{
	if (!light.use_shadow) return;
	renderer.Post(render::CreateLightGpuRequest{light.GetObjectID(), light.light_type});
}

/**
 * @brief Posts an environment's equirect upload and IBL (re)generation.
 *
 * @p regenerate is false on the idempotent scene-upload path (skip if resident)
 * and true when the environment itself changed and its cubemaps are stale.
 */
void PostEnvironmentUpload(render::RenderRequestSink& renderer, const Environment& env, bool regenerate)
{
	renderer.Post(render::UploadEnvironmentRequest{env.GetObjectID(), env.GetEquirectData(), regenerate});
}

/**
 * @brief UID of the scene's active object, or 0 when nothing is selected.
 *
 * The intent events carry a uid rather than a pointer; 0 is legal to emit,
 * and the controller drops an intent it cannot resolve.
 */
int ActiveUid(const Scene& scene)
{
	const ObjectID* active = scene.selections.GetActiveObject();
	return active ? active->GetObjectID() : 0;
}

/**
 * @brief Resolves one shader stage from a pooled source or a source path.
 *
 * Editor-owned import helper: it reads the pool and the pool write follows this
 * resolution. A pooled source contributes the stage matching @p type; a path
 * must carry the matching extension; an empty path uses @p defaultPath.
 *
 * @param resources Editor-owned pool.
 * @param sourceUid Pooled shader supplying the stage, or 0 to use @p path.
 * @param path Source path; empty uses @p defaultPath.
 * @param type Stage to resolve.
 * @param defaultPath Fallback when @p path is empty.
 * @param error Reason on failure.
 * @return The resolved stage, or std::nullopt on failure.
 */
std::optional<neurus::ShaderUnit> ResolveShaderStage(neurus::ResourceManager& resources,
                                                     int sourceUid, const std::string& path,
                                                     neurus::ShaderType type,
                                                     const std::string& defaultPath,
                                                     std::string& error)
{
	if (sourceUid != 0)
	{
		auto source = resources.Get<neurus::ShaderData>(sourceUid);
		if (!source)
		{
			error = "shader source not found: " + std::to_string(sourceUid);
			return std::nullopt;
		}
		const neurus::ShaderUnit* unit = source->FindStage(type);
		if (!unit)
		{
			error = "shader source has no " +
			        neurus::ShaderData::TypeToString(type) + " stage";
			return std::nullopt;
		}
		auto stage = *unit;
		neurus::ShaderLibrary::CreateGraph(stage, type);
		return stage;
	}

	return neurus::ShaderLibrary::LoadStageUnit(path.empty() ? defaultPath : path, type,
	                                            &error);
}

/**
 * @brief Registers a constructed shader in the pool under a unique name.
 *
 * A shader is built and compiled off-pool, so a failure never leaves a
 * half-made entry behind; the pool owns it from this call on. The unique name
 * is mirrored into the shader, the same way Load<T> does for a scene object.
 *
 * @param resources Editor-owned pool.
 * @param shader Constructed, compiled shader.
 * @param name Requested name; a collision gains the usual ".001" suffix.
 * @return The pooled uid carried by the link request and the undo operation.
 */
int PoolShader(neurus::ResourceManager& resources,
               const std::shared_ptr<neurus::ShaderData>& shader,
               const std::string& name)
{
	const int uid = resources.Register(shader);
	const std::string unique = resources.SetName(uid, name);
	shader->SetName(unique.empty() ? name : unique);
	return uid;
}

} // anonymous namespace

Editor::Editor(render::RenderRequestSink* renderer, std::shared_ptr<const BuiltInRenderData> renderDefaults)
	: ed_scene(std::make_unique<Scene>())
	, ed_resources(std::make_unique<ResourceManager>())
	, ed_operations(ed_eventBus)
	, ed_renderer(renderer)
{
	ed_renderManager = std::make_unique<RenderManager>(*ed_resources, renderer, std::move(renderDefaults));
	ed_ctx.render = ed_renderManager.get();
	ed_graphEdits = std::make_unique<GraphEditCoordinator>(ed_eventBus);
}

Editor::~Editor()
{
	// Nothing owned here needs a manual release.
}

void Editor::Initialize()
{
	// Mesh/light GPU upload happens after the window is shown and the surface is
	// ready: see UploadSceneResources(), called from the scene load lifecycle.

	ed_eventBus.Subscribe<editor::intent::ImportMeshFile>([this](const editor::intent::ImportMeshFile& e) {
		OnMeshImport(e.path);
		neurus::notify::Repaint(ed_eventBus);
	});

	// Shader lifecycle: the Editor owns the pool, so it creates/imports shader
	// assets here and emits editor::event::ObjectShaderAddRequested for SceneController to
	// link. The UI asks for the default pair (editor::intent::CreateDefaultMeshShader), a script
	// composes a new bundle (editor::intent::CreateMeshShader), and load_shader imports an
	// asset with no mesh (editor::intent::ImportShader).
	ed_eventBus.Subscribe<editor::intent::CreateDefaultMeshShader>([this](const editor::intent::CreateDefaultMeshShader& e) {
		OnCreateDefaultMeshShader(e);
	});
	ed_eventBus.Subscribe<editor::intent::CreateMeshShader>([this](const editor::intent::CreateMeshShader& e) {
		OnShaderCreate(e);
	});
	ed_eventBus.Subscribe<editor::intent::ImportShader>([this](const editor::intent::ImportShader& e) {
		OnImportShader(e);
	});
	ed_eventBus.Subscribe<editor::intent::AddDefaultCamera>([this](const editor::intent::AddDefaultCamera&) {
		OnCameraAdd();
		neurus::notify::Repaint(ed_eventBus);
	});
	ed_eventBus.Subscribe<editor::intent::AddPointLight>([this](const editor::intent::AddPointLight&) {
		OnLightAdd();
		neurus::notify::Repaint(ed_eventBus);
	});
	ed_eventBus.Subscribe<editor::intent::AddSunLight>([this](const editor::intent::AddSunLight&) {
		OnSunLightAdd();
		neurus::notify::Repaint(ed_eventBus);
	});
	ed_eventBus.Subscribe<editor::intent::AddAreaLight>([this](const editor::intent::AddAreaLight&) {
		OnAreaLightAdd();
	});
	ed_eventBus.Subscribe<editor::intent::AddSpotLight>([this](const editor::intent::AddSpotLight&) {
		OnSpotLightAdd();
		neurus::notify::Repaint(ed_eventBus);
	});

	// Script/command content creation. The Editor owns the ResourceManager, so
	// these requests land here; the creation itself still forwards the usual
	// editor::event::SceneObjectAddRequested, which keeps the undo entry unchanged.
	ed_eventBus.Subscribe<editor::intent::ImportMesh>([this](const editor::intent::ImportMesh& e) {
		OnImportMesh(e);
		neurus::notify::Repaint(ed_eventBus);
	});
	ed_eventBus.Subscribe<editor::intent::AddCamera>([this](const editor::intent::AddCamera& e) {
		OnAddCamera(e);
		neurus::notify::Repaint(ed_eventBus);
	});
	ed_eventBus.Subscribe<editor::intent::DuplicateObject>([this](const editor::intent::DuplicateObject& e) {
		OnDuplicateObject(e);
		neurus::notify::Repaint(ed_eventBus);
	});

	// Undo/redo replay their inverse events synchronously (never queued), so
	// the mutation applies in-place and cannot reorder against live input.
	ed_eventBus.Subscribe<editor::event::OperationRejected>([this](const editor::event::OperationRejected& request) {
		ed_operations.RejectScope(request.error);
	});
	ed_eventBus.Subscribe<editor::intent::CreateGraphDocument>([this](const auto& request) {
		if (request.projectEpoch != ed_projectEpoch || ed_renderManager->GraphData())
			return;
		std::string error;
		ed_eventBus.Emit(editor::intent::CreateRenderGraph{&error});
		if (!error.empty())
			NEURUS_ERR("[Editor] Could not create project render graph: " << error);
	});
	const auto matchesGraph = [this](const GraphDocumentTarget& target) {
		const auto view = GetRenderGraphView();
		return view.graph && view.projectEpoch == target.projectEpoch && view.revision == target.revision
		    && view.graph->GetObjectID() == target.graphUid;
	};
	ed_eventBus.Subscribe<editor::intent::AddGraphDocumentNode>([this](const auto& request) {
		const auto view = GetRenderGraphView();
		const int uid = view.graph ? view.graph->GetObjectID() : 0;
		if (request.target.projectEpoch != view.projectEpoch || request.target.graphUid != uid
		    || request.target.revision != view.revision)
			return;
		if (!std::isfinite(request.x) || !std::isfinite(request.y))
		{
			ed_renderManager->SetGraphEditError("Graph layout coordinates must be finite");
			return;
		}
		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		ed_operations.BeginCommandScope("Add Graph Node");
		std::string error, node;
		try
		{
			if (!uid)
				ed_eventBus.Emit(editor::intent::CreateRenderGraph{&error});
			if (error.empty())
				ed_eventBus.Emit(editor::intent::AddRenderGraphNode{
					request.kind, {}, &node, &error, std::pair{request.x, request.y}});
			if (error.empty())
			{
				const auto diagnostics = ValidateCPUGraph(*ed_renderManager->GraphData(), ed_renderManager->Defaults());
				if (!diagnostics.empty()) error = diagnostics.front().message;
			}
			if (error.empty())
				ed_eventBus.Emit(editor::event::GraphNodeSelectionRequested{
					ed_renderManager->GraphData()->GetObjectID(), node});
		}
		catch (const std::exception& failure)
		{
			error = failure.what();
		}
		const auto commitError = ed_operations.EndCommandScope(error.empty());
		if (error.empty()) error = commitError;
		ed_renderManager->SetGraphEditError(std::move(error));
	});
	ed_eventBus.Subscribe<editor::intent::MoveGraphDocumentNode>([this, matchesGraph](const auto& request) {
		if (!matchesGraph(request.target))
			return;
		try
		{
			ed_eventBus.Emit(editor::event::GraphNodePositionSetRequested{request.target.graphUid, request.node, request.x, request.y});
			ed_renderManager->SetGraphEditError({});
		}
		catch (const std::exception& failure)
		{
			ed_renderManager->SetGraphEditError(failure.what());
		}
	});
	ed_eventBus.Subscribe<editor::intent::ResizeGraphDocumentNode>([this, matchesGraph](const auto& request) {
		if (!matchesGraph(request.target)) return;
		try
		{
			ed_eventBus.Emit(editor::event::GraphNodeWidthSetRequested{
				request.target.graphUid, request.node, request.width, request.x});
			ed_renderManager->SetGraphEditError({});
		}
		catch (const std::exception& failure)
		{
			ed_renderManager->SetGraphEditError(failure.what());
		}
	});
	ed_eventBus.Subscribe<editor::intent::SelectGraphDocumentNode>([this, matchesGraph](const auto& request) {
		if (matchesGraph(request.target))
			ed_eventBus.Emit(editor::event::GraphNodeSelectionRequested{request.target.graphUid, request.node});
	});
	ed_eventBus.Subscribe<editor::intent::SetGraphDocumentConnection>([this, matchesGraph](const auto& request) {
		if (!matchesGraph(request.target))
			return;
		std::string error;
		if (request.source)
			ed_eventBus.Emit(editor::intent::ConnectRenderGraph{*request.source, request.destination, &error});
		else
			ed_eventBus.Emit(editor::intent::DisconnectRenderGraph{request.destination, &error});
		ed_renderManager->SetGraphEditError(std::move(error));
	});
	ed_eventBus.Subscribe<editor::intent::SetGraphDocumentAlias>([this, matchesGraph](const auto& request) {
		if (!matchesGraph(request.target))
			return;
		try
		{
			ed_eventBus.Emit(editor::event::GraphAliasSetRequested{request.target.graphUid, request.item, request.alias});
			ed_renderManager->SetGraphEditError({});
		}
		catch (const std::exception& failure)
		{
			ed_renderManager->SetGraphEditError(failure.what());
		}
	});
	ed_eventBus.Subscribe<editor::event::GraphFlushRequested>([this](const editor::event::GraphFlushRequested& request) {
		try
		{
			ed_graphEdits->FlushDrafts(request.diagnostics);
		}
		catch (const std::exception& failure)
		{
			ed_operations.RejectScope(failure.what());
			if (!request.error)
				throw;
			*request.error = failure.what();
		}
	});
	ed_eventBus.Subscribe<editor::intent::PublishRenderGraph>([this](const editor::intent::PublishRenderGraph& request) {
		std::vector<CPUGraphDiagnostic> diagnostics;
		ed_graphEdits->FlushDrafts(&diagnostics);
		const auto graphDiagnostics = ed_renderManager->Diagnostics();
		diagnostics.insert(diagnostics.end(), graphDiagnostics.begin(), graphDiagnostics.end());
		for (const auto& node : ed_renderManager->Graph().nodes)
		{
			if (!node->data.Pass() || !node->data.Pass()->shader) continue;
			for (const auto stage : {ShaderType::VERTEX, ShaderType::FRAGMENT, ShaderType::COMPUTE})
			{
				const auto* unit = node->data.Pass()->shader->FindStage(stage);
				if (unit && unit->compileDirty)
					diagnostics.push_back({node->name, ShaderData::TypeToString(stage),
						"Shader source has uncompiled edits; call compile() before publishing"});
			}
		}
		if (request.diagnostics) *request.diagnostics = diagnostics;
		if (diagnostics.empty()) ed_graphEdits->RequestPublication();
	});
	ed_eventBus.Subscribe<editor::intent::Undo>([this](const editor::intent::Undo&) {
		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		ed_operations.Undo();
	});
	ed_eventBus.Subscribe<editor::intent::Redo>([this](const editor::intent::Redo&) {
		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		ed_operations.Redo();
	});


	InitializeShaderEditing();

	// --- Register controllers ---
	// Controllers take only the ControllerContext, which carries the event dispatch,
	// the pooled-object lookup, the operation sink, the scene, the render config,
	// the viewport and the gizmo state.
	//
	// TransformGizmoController and CameraController share no event type, so their
	// relative order has no dispatch consequence: the gizmo handles editor::intent::MouseMove
	// and reads the cursor from e.position, while the camera controller handles the
	// Camera* events the Editor derives from that same event.
	RegisterController<CameraController>();
	RegisterController<TransformGizmoController>();
	RegisterController<ShaderController>();
	RegisterController<SceneController>();
	RegisterController<ObjectController>();
	RegisterController<RenderConfigController>();
	RegisterController<RenderGraphController>();
	RegisterController<ScriptController>();

	// --- Keep the published camera correct across a deletion ---
	// Registered after the controllers, because both subscribers to this event run
	// inside ONE synchronous dispatch, in registration order: SceneController's
	// handler removes the objects, then this one republishes the active camera.
	// Without it, deleting the activated camera would leave the viewport pointing
	// at a camera that is no longer the document's view for the rest of Process().
	ed_eventBus.Subscribe<editor::event::SceneObjectDeleteRequested>([this](const editor::event::SceneObjectDeleteRequested&) {
		PublishActiveCamera();
	});

	// --- Subscribe to editor::event::EnvironmentChanged to regenerate IBL cubemaps on demand ---
	ed_eventBus.Subscribe<editor::event::EnvironmentChanged>([this](const editor::event::EnvironmentChanged& e) {
		neurus::notify::Repaint(ed_eventBus);
		if (!ed_renderer) return;
		auto it = GetScene().env_list.find(e.envId);
		if (it != GetScene().env_list.end())
		{
			// regenerate=true: the environment itself changed, so its cached
			// cubemaps are exactly what has gone stale.
			PostEnvironmentUpload(*ed_renderer, *it->second, true);
		}
		else
		{
			NEURUS_ERR("[Editor] EnvironmentChanged: env ID " << e.envId << " not found");
		}
	});

	// --- On-demand GPU upload for objects entering the scene (live add or
	// undo/redo replay) and lights whose shadow was just enabled ---
	ed_eventBus.Subscribe<editor::event::SceneObjectGpuUploadRequested>([this](const editor::event::SceneObjectGpuUploadRequested& e) {
		OnSceneObjectGpuUpload(e.objectUid);
	});

	ed_eventBus.Subscribe<editor::intent::MouseMove>([this](const editor::intent::MouseMove& e) {
		// Retained FIRST and unconditionally: the cursor is a property of the
		// viewport, not of the scene, and the null-camera return below would
		// otherwise swallow it. The viewport dirties its own gizmo guide from
		// here - a live gesture follows the cursor through a pixel budget.
		ed_viewport.SetCursor(e.position);

		const Camera* cam = ed_viewport.GetCamera();
		if (!cam) return;

		// Orbit is suppressed for the duration of a modal gesture, which also keeps
		// the drag's anchor math camera-invariant.
		if (ed_viewport.IsGizmoActive()) return;

		if (e.middleHeld)
		{
			if (e.modifiers & Input::Mod_Ctrl)
				ed_eventBus.Emit(editor::event::CameraPushRequested{cam->GetObjectID(), e.delta.x, e.delta.y});
			else if (e.modifiers & Input::Mod_Shift)
				ed_eventBus.Emit(editor::event::CameraSlideRequested{cam->GetObjectID(), e.delta.x, e.delta.y});
			else
				ed_eventBus.Emit(editor::event::CameraRotateRequested{cam->GetObjectID(), e.delta.x, e.delta.y});
		}
	});

	// Middle-button press/release bound the orbit/pan/dolly drag gesture so it
	// collapses to one undo entry. Left and right close a modal transform gesture
	// instead - emitted unconditionally and dropped by the controller when no
	// gesture is live.
	ed_eventBus.Subscribe<editor::intent::MousePress>([this](const editor::intent::MousePress& e) {
		if (e.button == Input::Left)  { ed_eventBus.Emit(editor::intent::ConfirmGizmo{}); return; }
		if (e.button == Input::Right) { ed_eventBus.Emit(editor::intent::CancelGizmo{}); return; }
		if (e.button != Input::Middle) return;
		if (const Camera* cam = ed_viewport.GetCamera())
			ed_eventBus.Emit(editor::event::CameraDragBeginRequested{cam->GetObjectID()});
	});
	ed_eventBus.Subscribe<editor::intent::MouseRelease>([this](const editor::intent::MouseRelease& e) {
		if (e.button != Input::Middle) return;
		if (const Camera* cam = ed_viewport.GetCamera())
			ed_eventBus.Emit(editor::event::CameraDragEndRequested{cam->GetObjectID()});
	});

	ed_eventBus.Subscribe<editor::intent::MouseScroll>([this](const editor::intent::MouseScroll& e) {
		const Camera* cam = ed_viewport.GetCamera();
		if (!cam) return;

		if (std::abs(e.delta) > 0.001f)
			ed_eventBus.Emit(editor::event::CameraZoomRequested{cam->GetObjectID(), e.delta});
	});

	// --- Pure UI->Editor intents: wrap the active scene, forward dedicated events ---
	ed_eventBus.Subscribe<editor::intent::ObjectClicked>([this](const editor::intent::ObjectClicked& e) {
		ed_eventBus.Emit(editor::intent::SelectObject{ e.objectUid, e.modifiers });
	});
	ed_eventBus.Subscribe<editor::intent::DeleteSelection>([this](const editor::intent::DeleteSelection&) {
		// Stamp the gesture with the current selection: the controller takes an
		// explicit UID list, so the Delete key and a command share one handler.
		// An empty selection does nothing.
		std::vector<int> selected;
		for (const ObjectID* obj : GetScene().selections.GetSelectedList())
		{
			if (obj != nullptr)
				selected.push_back(obj->GetObjectID());
		}
		if (selected.empty()) return;
		ed_eventBus.Emit(editor::intent::DeleteObjects{std::move(selected)});
	});

	// --- Viewport keystrokes -> modal transform intents ---
	// Every branch emits UNCONDITIONALLY: an intent is a request, and the
	// controller is the single place that decides it is meaningless. Dispatch is
	// synchronous, so a mode key that arrived in the same frame has already been
	// applied to the gesture before the axis key behind it is emitted.
	ed_eventBus.Subscribe<editor::intent::KeyPress>([this](const editor::intent::KeyPress& e) {
		switch (e.key)
		{
		case Input::Key_G: ed_eventBus.Emit(editor::intent::SetGizmoMode{ActiveUid(GetScene()), GizmoMode::Move});   break;
		case Input::Key_R: ed_eventBus.Emit(editor::intent::SetGizmoMode{ActiveUid(GetScene()), GizmoMode::Rotate}); break;
		case Input::Key_S: ed_eventBus.Emit(editor::intent::SetGizmoMode{ActiveUid(GetScene()), GizmoMode::Scale});  break;

		case Input::Key_X: ed_eventBus.Emit(editor::intent::SetGizmoAxis{GizmoAxis::X}); break;
		case Input::Key_Y: ed_eventBus.Emit(editor::intent::SetGizmoAxis{GizmoAxis::Y}); break;
		case Input::Key_Z: ed_eventBus.Emit(editor::intent::SetGizmoAxis{GizmoAxis::Z}); break;

		// W is the fourth member of that set, not a separate feature: it names the
		// screen as the constraint, which is exactly GizmoAxis::None - the view plane
		// for Move, uniform for Scale, the view axis for Rotate.
		case Input::Key_W: ed_eventBus.Emit(editor::intent::SetGizmoAxis{GizmoAxis::None}); break;

		case Input::Key_Return: ed_eventBus.Emit(editor::intent::ConfirmGizmo{}); break;
		case Input::Key_Escape: ed_eventBus.Emit(editor::intent::CancelGizmo{}); break;

		default: break;
		}
	});

	// --- Subscribe to editor::event::RenderInvalidated to reset temporal accumulation ---
	ed_eventBus.Subscribe<editor::event::RenderInvalidated>([this](const editor::event::RenderInvalidated&) {
		if (ed_renderer)
			ed_renderer->Post(render::ResetAccumulationRequest{});

		// Second consumer on the same signal: this is the "something visible
		// changed" broadcast, so it is exactly when the overlays may have gone
		// stale. Marking is O(1); the rebuild happens once in Edit(). The gizmo
		// guide rides the same broadcast, which is what makes it appear on arm,
		// follow a drag and vanish on confirm or cancel.
		ed_viewport.MarkOverlaysDirty();
	});

	ed_eventBus.Subscribe<editor::event::GraphCommitRequested>([this](const editor::event::GraphCommitRequested& change) {
		ed_renderManager->InvalidateGraphView();
		auto diagnostics = ed_renderManager->Diagnostics();
		if (change.requireCompiledDrafts)
			for (const auto& node : ed_renderManager->Graph().nodes)
			{
				if (!node->data.Pass() || !node->data.Pass()->shader) continue;
				for (const auto stage : {ShaderType::VERTEX, ShaderType::FRAGMENT, ShaderType::COMPUTE})
					if (const auto* unit = node->data.Pass()->shader->FindStage(stage); unit && unit->compileDirty)
						diagnostics.push_back({node->name, ShaderData::TypeToString(stage),
							"Shader source has uncompiled edits; call compile() before publishing"});
			}
		if (change.allowCustomShaderDrafts)
		{
			// A structure draft can add a required input before it has matching
			// bytecode. Let interactive wiring repair that node; publication below
			// still requires a completely valid executable graph.
			std::set<std::string> drafts;
			for (const auto& node : ed_renderManager->Graph().nodes)
			{
				if (!node->data.Pass() || !node->data.Pass()->shader) continue;
				if (node->data.Kind() != "CustomComputePass"
				    && !HasDataInputExtensions(*node, ed_renderManager->Defaults().Ports())) continue;
				try
				{
					ValidatePassShader(node->data.Kind(), *node->data.Pass()->shader, ed_renderManager->Defaults());
				}
				catch (const std::invalid_argument& failure)
				{
					NEURUS_LOG("[Editor] Keeping shader input draft while editing connections: " << failure.what());
					drafts.insert(node->name);
				}
			}
			std::erase_if(diagnostics, [&](const auto& diagnostic) { return drafts.contains(diagnostic.node); });
		}
		if (!diagnostics.empty())
		{
			const auto& d = diagnostics.front();
			const auto location = d.port.empty() ? d.node : d.node + "." + d.port;
			throw std::invalid_argument(location + ": " + d.message);
		}

		for (int uid : change.shaderUids)
			if (const auto shader = ed_resources->Get<ShaderData>(uid))
				shader->BumpVersion();
		// A graph snapshot names shader versions as well as topology. Publish the
		// updated identity together with its upload, even when sockets did not change.
		const bool publishGraph = change.requireCompiledDrafts || change.topologyChanged || std::ranges::any_of(change.shaderUids,
			[this](int uid) { return ed_renderManager->ReferencesShader(uid); });
		if (publishGraph)
			ed_renderManager->Publish();
		for (int uid : change.shaderUids)
			if (const auto shader = ed_resources->Get<ShaderData>(uid); shader && shader->IsValid())
			{
				if (!publishGraph || !ed_renderManager->ReferencesShader(uid))
					ed_renderManager->UploadShader(*shader);
				ed_eventBus.Emit(editor::event::ShaderCompiled{uid, true});
			}
		if (change.topologyChanged || !change.shaderUids.empty())
			notify::Mutated(ed_eventBus);
	});

	// --- Warm the per-mesh pipeline when a shader actually compiled ---
	//
	// A controller cannot reach the renderer by design, so the Editor subscribes
	// and warms. The compile handlers emit synchronously, so the request is
	// already posted when the compile returns - before the frame is handed off -
	// and no frame draws with the pass default. Keyed on the shader's object id.
	ed_eventBus.Subscribe<editor::event::ShaderCompiled>([this](const editor::event::ShaderCompiled& e) {
		const bool usedByGraph = ed_renderManager->ReferencesShader(e.shaderObjectId);
		if (usedByGraph)
			ed_renderManager->InvalidateGraphView();
		if (!ed_renderer) return;
		auto shader = ed_resources->Get<ShaderData>(e.shaderObjectId);
		if (!shader || !shader->IsValid()) return;
		bool usedByMesh = false;
		// Live meshes only: a deferred mesh reads its current shader when the
		// pool materializes it, so it already sees this compile and must not be
		// loaded merely to warm a pipeline.
		ed_resources->ForEachLive<Mesh>([&](const std::shared_ptr<Mesh>& mesh)
		{
			if (mesh && mesh->o_shader && mesh->o_shader->GetObjectID() == e.shaderObjectId)
				usedByMesh = true;
		});
		if (usedByGraph && !e.uploaded)
			ed_renderManager->Publish();
		if (usedByMesh && shader->GetType() == ShaderType::VERTEX)
		{
			if (!usedByGraph && !e.uploaded)
				ed_renderer->Post(render::MakeUploadShaderRequest(*shader));
			ed_renderer->Post(render::MakeEnsurePipelineRequest(*shader));
		}
	});

	// --- Selection moves the resting handle, and selection alone emits no
	// editor::event::RenderInvalidated ---
	//
	// Selecting an object is not a scene modification, so the broadcast above
	// never fires for it; the handle still has to move to the newly active object.
	// All three paths are covered: a live click, an explicit deselect, and the
	// absolute set an undo/redo replay applies.
	ed_eventBus.Subscribe<editor::intent::SelectObject>([this](const editor::intent::SelectObject&) {
		ed_viewport.MarkGizmoDirty();
	});
	ed_eventBus.Subscribe<editor::intent::DeselectObject>([this](const editor::intent::DeselectObject&) {
		ed_viewport.MarkGizmoDirty();
	});
	ed_eventBus.Subscribe<editor::event::SelectionRestoreRequested>([this](const editor::event::SelectionRestoreRequested&) {
		ed_viewport.MarkGizmoDirty();
	});
	ed_eventBus.Subscribe<editor::event::GraphNodeSelectionRequested>([this](const editor::event::GraphNodeSelectionRequested&) {
		ed_viewport.MarkGizmoDirty();
	});

	// --- A native-window expose asks for one fresh present ---
	// Qt cannot repaint the Vulkan surface, and a converged renderer presents
	// nothing on its own, so the overlays are marked stale: Edit() then posts
	// render::RedrawOverlaysRequest and the image already drawn is presented again.
	ed_eventBus.Subscribe<editor::intent::ViewportExposed>([this](const editor::intent::ViewportExposed&) {
		ed_viewport.MarkOverlaysDirty();
	});

	// --- Scene mutation GPU-sync + dirty subscriptions (SceneController /
	// ObjectController) ---
	ed_eventBus.Subscribe<editor::event::SceneModified>([this](const editor::event::SceneModified&) {
		ed_dirty = true;
	});

	ed_eventBus.Subscribe<editor::event::LightDataInvalidated>([this](const editor::event::LightDataInvalidated& e) {
		if (!ed_renderer) return;
		auto light = ed_resources->Get<Light>(e.objectUid);
		if (!light) return;
		// Snapshot scene values; the renderer converts and rewrites the SSBO entry.
		ed_renderer->Post(render::UpdateLightRequest{e.objectUid, render::MakeLightSnapshot(*light)});
	});

	ed_eventBus.Subscribe<editor::event::LightingInvalidated>([this](const editor::event::LightingInvalidated&) {
		UploadLighting();
	});

	NEURUS_LOG("[Editor] Initialized");
}

Scene& Editor::GetScene()
{
	return *ed_scene;
}

const RenderConfig& Editor::GetRenderConfig()
{
	return ed_renderManager->Config();
}

RenderConfig& Editor::EditRenderConfig()
{
	return ed_renderManager->EditConfig();
}
std::shared_ptr<RenderConfig>& Editor::GetRenderConfigData()
{
	return ed_renderManager->ConfigData();
}
const std::shared_ptr<RenderConfig>& Editor::GetRenderConfigData() const
{
	return ed_renderManager->ConfigData();
}

RenderConfig* Editor::ConfigForControllers()
{
	return &ed_renderManager->EditConfig();
}

const RenderConfig& Editor::GetRenderConfig() const
{
	return ed_renderManager->Config();
}

const RenderGraphData& Editor::GetRenderGraph() const
{
	return ed_renderManager->Graph();
}

RenderGraphView Editor::GetRenderGraphView() const
{
	return ed_renderManager->GraphView(ed_projectEpoch);
}

RenderManager& Editor::GetRenderManager()
{
	return *ed_renderManager;
}

const RenderManager& Editor::GetRenderManager() const
{
	return *ed_renderManager;
}

// =========================================================================
// Active camera - selection, not synchronization
// =========================================================================

const Camera* Editor::ActiveCamera() const
{
	// The scene's activated camera wins; the viewport camera is the fallback. The
	// two stay independent: this chooses one, it never copies state between them.
	const Scene& scene = *ed_scene;
	if (const Camera* sceneCam = scene.GetActiveCamera())
		return sceneCam;
	return ed_viewport.ViewportCamera();
}

void Editor::PublishActiveCamera(bool extentChanged)
{
	const Camera* active = ActiveCamera();
	const bool changed = active != ed_viewport.GetCamera();

	ed_viewport.SetCamera(active);
	if (!active) return;

	// A camera becoming active needs the current viewport aspect once (a fresh
	// Camera is 1x1); a resize needs it re-applied to the same camera. Both go
	// through the same event, and CameraController is the only writer.
	const glm::uvec2 size = ed_viewport.Size();
	if ((changed || extentChanged) && size.x != 0u && size.y != 0u)
	{
		ed_eventBus.Emit(editor::event::CameraResizeRequested{
			active->GetObjectID(),
			static_cast<int>(size.x), static_cast<int>(size.y)});
	}

	// A camera change rescales every fixed-pixel gizmo handle.
	if (changed)
		ed_viewport.MarkGizmoDirty();
}

void Editor::HandleViewportResize(glm::uvec2 logical, glm::uvec2 renderExtent)
{
	ed_viewport.HandleResize(logical, renderExtent);
	PublishActiveCamera(true);
}

// =========================================================================
// BuildSnapshot - the renderer publication path
// of the frame
// =========================================================================

void Editor::BuildSnapshot(RenderFrameSnapshot& out) const
{
	// Supply the five sources and gate the debug list here, so production
	// behaviour is unchanged: r_debug_draw decides whether the overlay is
	// published.
	BuildSnapshot(ed_scene.get(),
	              ed_renderManager->Config(),
	              ed_viewport.GetCamera(),
	              ed_renderManager->Config().RequiresDebugDraw() ? &ed_viewport.DebugList() : nullptr,
	              &ed_viewport.GizmoList(),
	              out);
}

void Editor::BuildSnapshot(const Scene* scene,
                           const RenderConfig& config,
                           const Camera* camera,
                           const DebugDrawList* debugDraw,
                           const GizmoDrawList* gizmoDraw,
                           RenderFrameSnapshot& out)
{
	// Cleared rather than default-constructed: the draw lists keep their
	// capacity, which is the whole point of refilling one snapshot per frame.
	out.Clear();

	// The frame the render layer reads, resolved to stable UIDs and read by
	// value rather than borrowed by pointer. This is the one producer of that
	// view: a reader may keep the result while the Editor edits on.
	out.config = config;

	if (camera)
	{
		out.hasCamera = true;
		// Matrices are copied, not re-derived from the scalars below: the Camera
		// caches them, and recomputing is how a reader ends up disagreeing with
		// the CameraGPU the vertex stage used.
		out.camera.view       = camera->GetViewMatrix();
		out.camera.projection = camera->GetProjectionMatrix();
		out.camera.position   = camera->GetPosition();
		out.camera.target     = camera->cam_tar;
		out.camera.width      = camera->cam_w;
		out.camera.height     = camera->cam_h;
		out.camera.fovDegrees = camera->cam_pers;
		out.camera.nearPlane  = camera->cam_near;
		out.camera.farPlane   = camera->cam_far;
	}

	// The caller gates the debug overlay: a non-null list is published, a null
	// one (debug draw off, or no scene yet) costs the snapshot nothing.
	if (debugDraw)
	{
		out.hasDebugDraw = true;
		out.debugDraw = *debugDraw;
	}

	// Copied when published; a null gizmo list leaves the cleared payload above.
	if (gizmoDraw)
		out.gizmoDraw = *gizmoDraw;

	if (!scene)
		return;   // a frame with no scene is legal, and is now complete

	out.hasScene = true;

	out.meshes.reserve(scene->mesh_list.size());
	for (const auto& [id, mesh] : scene->mesh_list)
	{
		if (!mesh) continue;

		MeshInstanceSnapshot inst;
		inst.objectId          = mesh->GetObjectID();
		inst.model             = mesh->GetModelMatrix();
		inst.normalMatrix      = mesh->GetNormalMatrix();
		inst.hasGeometry       = HasMeshContent(mesh->o_mesh.get());
		inst.visibleInViewport = mesh->is_viewport;
		inst.rendered          = mesh->is_rendered;
		// The per-mesh pipeline is cached under the shader id plus the shader
		// version, so those two numbers are the whole reference - the Shader
		// object itself never travels.
		if (mesh->o_shader && mesh->o_shader->IsValid())
		{
			inst.shaderObjectId = mesh->o_shader->GetObjectID();
			inst.shaderVersion  = mesh->o_shader->GetVersion();
		}
		out.meshes.push_back(inst);
	}

	out.lights.reserve(scene->light_list.size());
	for (const auto& [uid, light] : scene->light_list)
	{
		if (!light) continue;

		LightSnapshot ls;
		ls.objectId          = light->GetObjectID();
		ls.type              = light->light_type;
		ls.position          = light->GetPosition();
		ls.direction         = light->GetDirection();
		ls.color             = light->light_color;
		ls.power             = light->light_power;
		ls.radius            = light->light_radius;
		ls.spotCutoff        = light->spot_cutoff;
		ls.spotOuterCutoff   = light->spot_outer_cutoff;
		ls.areaRatio         = light->area_ratio;
		const glm::mat4 lightModel = light->GetModelMatrix();
		ls.areaRight = glm::vec3(lightModel[0]) * light->area_ratio;
		ls.areaUp = -glm::vec3(lightModel[2]);
		ls.useShadow         = light->use_shadow;
		ls.visibleInViewport = light->is_viewport;
		ls.rendered          = light->is_rendered;
		out.lights.push_back(ls);
	}

	// Sorted by UID, because the pools are unordered_maps: downstream the light
	// index picks a descriptor slot and the mesh order is the draw order, so two
	// snapshots of one unchanged scene must not differ in order.
	std::sort(out.meshes.begin(), out.meshes.end(),
	          [](const MeshInstanceSnapshot& l, const MeshInstanceSnapshot& r)
	          { return l.objectId < r.objectId; });
	std::sort(out.lights.begin(), out.lights.end(),
	          [](const LightSnapshot& l, const LightSnapshot& r)
	          { return l.objectId < r.objectId; });

	// One environment lights the frame. The scene pool is unordered and the
	// renderer reads whichever it finds first, so the lowest UID is chosen here
	// to make "first" mean the same thing on every frame.
	for (const auto& [id, env] : scene->env_list)
	{
		if (!env) continue;
		const int envId = env->GetObjectID();
		if (!out.hasEnvironment || envId < out.environmentId)
		{
			out.hasEnvironment = true;
			out.environmentId  = envId;
		}
	}

	// The selection travels as an id, and 0 means none - the same value the
	// outline pass pushes when nothing is selected.
	if (const ObjectID* active = scene->selections.GetActiveObject())
		out.activeObjectId = active->GetObjectID();
}

RenderFrameSnapshot Editor::BuildSnapshot() const
{
	RenderFrameSnapshot snap;
	BuildSnapshot(snap);
	return snap;
}

void Editor::UpdateScriptContext(ScriptContext& ctx)
{
	// Borrowed pointers only. The pool
	// is handed over as its read-only interface so a script can resolve names
	// and ids without reaching the Editor's mutable ResourceManager. Content
	// creation is not exposed here: a script asks for it through typed events.
	ctx.scene = ed_scene.get();
	ctx.config = &ed_renderManager->Config();
	ctx.configProvider = [this]() { return &GetRenderConfig(); };
	ctx.resources = ed_resources.get();
	ctx.graphDiagnostics = [this]() {
		std::vector<CPUGraphDiagnostic> problems;
		ed_eventBus.Emit(editor::event::GraphFlushRequested{&problems});
		return problems.empty() ? ed_renderManager->Diagnostics() : problems;
	};
	ctx.graphProvider = [this]() {
		ed_eventBus.Emit(editor::event::GraphFlushRequested{});
		const auto& authored = ed_renderManager->GraphData();
		ScriptGraphView view{ &ed_renderManager->Graph(), std::nullopt, ed_projectEpoch };
		if (authored)
		{
			const int id = authored->GetObjectID();
			if (id >= 0) view.uid = id;
		}
		return view;
	};
}

// =========================================================================
// Scene lifecycle
// =========================================================================

void Editor::NewScene()
{
	++ed_projectEpoch;
	try
	{
		// The outgoing scene's GPU resources go with it (this drains the device
		// first). Nothing is uploaded in return: the new scene is empty.
		ed_operations.Clear(); // Finish any pending edits against the outgoing resources.
		ed_eventBus.Emit(editor::event::ShaderEditingCancelRequested{});
		ed_shaderCreateError.reset();
		DropSceneGpuResources();

		ed_scene = std::make_unique<Scene>();
		ed_resources->Clear();
		ed_renderManager->ResetConfig();

		// The pool just lost the old viewport camera; a new document gets a new one
		// at the default framing, already adopting the live viewport extent. This is
		// what keeps an empty scene renderable: the viewport camera is the view, not
		// scene content.
		ed_viewport.ForgetCamera();
		ed_viewport.EnsureCamera(*ed_resources);
		PublishActiveCamera();

		// An empty document is its own saved baseline, not an unsaved edit.
		ed_dirty = false;

		// New scene => the old flattened overlay is stale, and so is the handle: it
		// is anchored on the outgoing document's selection, and the builder only
		// clears its list inside a dirty Rebuild().
		ed_viewport.MarkOverlaysDirty();

		ed_renderManager->ResetGraph();

		NEURUS_LOG("[Editor] Created new scene.");
	}
	catch (const std::exception& e)
	{
		NEURUS_ERR("Failed to create new scene: " << e.what());
	}
}

void Editor::CreateDefaultScene(const std::string& objPath)
{
	// The starter scene ships a scene camera as demo content, deliberately left
	// DEACTIVATED: the viewport looks through its own camera until the user
	// activates one. A deactivated camera adopts the extent only when activated.
	auto camera = ed_resources->Load<Camera>();
	camera->SetPosition(glm::vec3(0.0f, -5.0f, 2.0f));
	camera->SetTarPos(glm::vec3(0.0f, 0.0f, 0.0f));
	ed_scene->UseCamera(camera);

	auto meshData = ed_resources->Load<MeshData>(objPath);
	auto mesh = ed_resources->Load<Mesh>(meshData);
	mesh->SetScale(glm::vec3(kStarterMeshScale)); // see kStarterMeshScale
	ed_scene->UseMesh(mesh);

	auto light = ed_resources->Load<Light>(POINTLIGHT, 10.0f, glm::vec3(1.0f));
	light->SetPosition(glm::vec3(3.0f, 3.0f, 3.0f));
	light->SetRadius(0.01f);
	ed_scene->UseLight(light);

	// Paths are relative ("res/...") so project files stay portable; the resource
	// layer resolves them against the asset dir at load time.
	auto imageData = ed_resources->Load<ImageData>("res/tex/hdr/room.hdr");
	auto env = ed_resources->Load<Environment>(imageData);
	ed_scene->UseEnvironment(env);

	AddDefaultDebugObjects(meshData);

	// This mutated a scene, so it is dirty by the same rule as any other edit; a
	// caller for which this content IS the baseline rebases with ClearDirty().
	ed_dirty = true;
	ed_viewport.MarkOverlaysDirty();  // the flattened overlay predates these objects
}

/**
 * @brief Populates the default scene with one debug object of each kind.
 *
 * Demo content, like the .obj and .hdr loaded above: it gives the overlay
 * something to draw out of the box, exercising depth occlusion, x-ray, stipple,
 * screen-space sprites and the CUBE decomposition on a fresh launch.
 */
void Editor::AddDefaultDebugObjects(const std::shared_ptr<MeshData>& meshData)
{
	// The axis spans, reused by the depth-tested and x-ray lines below so the two
	// overlap exactly and differ only in depth mode.
	const std::vector<glm::vec3> axisSpans = {
		{-4.0f, 0.0f, 0.0f}, {4.0f, 0.0f, 0.0f},
		{0.0f, -4.0f, 0.0f}, {0.0f, 4.0f, 0.0f},
		{0.0f, 0.0f, -4.0f}, {0.0f, 0.0f, 4.0f},
	};

	// Debug primitives are pooled objects like the starter content above, so
	// Load already registered their names: the Outliner and Python see unique
	// labels.
	//
	// World axes, thick and solid: the depth-tested reference. They pass through
	// the demo mesh, so the hidden halves are the depth-occlusion proof.
	auto axes = ed_resources->Load<DebugLine>();
	axes->SetWidth(3.0f);
	axes->SetColor(glm::vec4(0.95f, 0.75f, 0.15f, 1.0f));
	axes->PushDebugLines(axisSpans);
	ed_scene->UseDebugLine(axes);

	// The same spans as a thin dashed x-ray line: visible on top of the mesh
	// exactly where the solid one is occluded, showing both modes at once.
	auto xrayAxes = ed_resources->Load<DebugLine>();
	xrayAxes->SetWidth(1.0f);
	xrayAxes->SetStipple(true);
	xrayAxes->SetXRay(true);
	xrayAxes->SetColor(glm::vec4(0.2f, 0.9f, 1.0f, 0.8f));
	xrayAxes->PushDebugLines(axisSpans);
	ed_scene->UseDebugLine(xrayAxes);

	// Circular sprites at the axis tips, screen-space sized so they stay legible
	// at any zoom - the default projection mode, exercised here on purpose.
	auto tips = ed_resources->Load<DebugPoints>();
	tips->SetPointType(DebugPoints::PointType::CIR);
	tips->SetScale(10.0f);
	tips->SetColor(glm::vec4(1.0f, 0.35f, 0.35f, 1.0f));
	tips->PushDebugPoints({
		{4.0f, 0.0f, 0.0f}, {0.0f, 4.0f, 0.0f}, {0.0f, 0.0f, 4.0f},
	});
	ed_scene->UseDebugPoints(tips);

	// A wireframe cube around the light, via the CUBE point type: this is the
	// path that decomposes one point into 12 segments.
	auto lightBox = ed_resources->Load<DebugPoints>();
	lightBox->SetPointType(DebugPoints::PointType::CUBE);
	lightBox->SetProjectionMode(1);  // world units - a cube has real extent
	lightBox->SetScale(0.4f);
	lightBox->SetColor(glm::vec4(1.0f, 1.0f, 0.6f, 1.0f));
	lightBox->PushDebugPoint({3.0f, 3.0f, 3.0f});
	ed_scene->UseDebugPoints(lightBox);

	// A wireframe copy of the demo mesh, scaled slightly up and offset so it
	// reads as a shell rather than z-fighting with the shaded original. This is
	// the third primitive kind (PolygonMode::eLine over a real MeshGPU), so the
	// default scene exercises all of lines, points and wire meshes.
	if (meshData)
	{
		auto wire = ed_resources->Load<DebugMesh>(meshData);
		wire->SetPosition(glm::vec3(2.5f, 0.0f, 0.0f));
		// Same normalisation as the shaded copy (kStarterMeshScale), 2% larger so
		// it reads as a shell. At 2.5 units out the two spheres (radius ~1) stay
		// clear of each other, so this is a sibling object, not a z-fighting skin.
		wire->SetScale(glm::vec3(kStarterMeshScale * 1.02f));
		wire->SetColor(glm::vec4(0.4f, 1.0f, 0.5f, 1.0f));
		wire->SetOpacity(0.9f);
		ed_scene->UseDebugMesh(wire);
	}
}

void Editor::BeginLoad()
{
	++ed_projectEpoch;
	// The outgoing scene's GPU resources go with it (this drains the device
	// first); the project's own objects are uploaded by FinishLoad().
	ed_operations.Clear(); // Finish any pending edits against the outgoing resources.
	ed_eventBus.Emit(editor::event::ShaderEditingCancelRequested{});
	ed_shaderCreateError.reset();
	DropSceneGpuResources();

	ed_scene = std::make_unique<Scene>();
	ed_resources->Clear(); // Pool is restored from the project file next.
	ed_renderManager->ResetConfig();
	ed_renderManager->ResetGraph(false);
	// The Clear() above dropped the viewport camera. It is NOT re-created here: the
	// project file may name its own, and creating one now would leak an orphan into
	// the pool. FinishLoad() resolves or creates it once the file has been read.
	ed_viewport.ForgetCamera();
	// The caller restores the scene and optional render data before FinishLoad().
}

void Editor::FinishLoad()
{
	// Pool restore happens during the project load: pooled resources are
	// deserialized and wired, and the scene then resolves its ID references.
	ed_dirty = false;
	// Resolve the viewport camera the project named, or create one for a project
	// written before it existed. Both paths re-adopt the live extent rather than
	// trusting the archived aspect.
	ed_viewport.EnsureCamera(*ed_resources);
	PublishActiveCamera();
	// Debug objects came back from the project file, and the restored selection
	// anchors a new handle.
	ed_viewport.MarkOverlaysDirty();
	UploadSceneResources(); // meshes, lights, debug meshes, IBL, light SSBO

	// Publish once the project components have restored the graph and its shaders.
	ed_renderManager->Publish();

	// A loaded document is the saved baseline, not an unsaved edit.
	ed_dirty = false;
}

void Editor::SetRenderGraph(std::unique_ptr<RenderGraphData> graph)
{
	if (ed_renderManager->SetGraph(std::move(graph)))
		MarkDirty();
}

void Editor::OnMeshImport(const std::string& path)
{
	std::string error;
	const int uid = ImportMeshObject(path, {}, error);
	if (uid == 0)
		NEURUS_ERR("Failed to import mesh: " << error);
}

void Editor::OnImportMesh(const editor::intent::ImportMesh& e)
{
	ObjectCreateResult local;
	ObjectCreateResult& result = e.result != nullptr ? *e.result : local;
	result.uid = ImportMeshObject(e.path, e.name, result.error);
	if (result.uid == 0 && e.result == nullptr)
		NEURUS_ERR("Failed to import mesh: " << result.error);
}

int Editor::ImportMeshObject(const std::string& path, const std::string& name,
                             std::string& error)
{
	try {
		// A missing file is not an empty mesh. Check before the load: the caller
		// (command / GUI / script) reports the message verbatim, and nothing may
		// enter the pool for a file we could not even open. ResolveAssetPath
		// returns the path as given when nothing matches, so this still tests
		// what the caller named.
		std::error_code fsError;
		if (!std::filesystem::is_regular_file(ResolveAssetPath(path), fsError))
		{
			error = "Mesh file not found: " + path;
			return 0;
		}

		// Import = load the resource into the pool; the Add operation and the
		// MeshGPU upload happen on demand when the add is processed - no inline
		// upload here. A portable relative "res/..." path is stored when the file
		// lives under the res dir; paths outside it are stored as-is (warned).
		const std::string storedPath = MakePortableAssetPath(path);
		if (storedPath.rfind("res/", 0) != 0)
		{
			NEURUS_ERR("[Editor] Mesh import outside asset dir is stored as-is (non-portable): " << path);
		}

		auto meshData = ed_resources->Load<MeshData>(storedPath);
		if (!meshData || meshData->GetVertexCount() == 0 || meshData->GetIndexCount() == 0)
		{
			// Project save serializes the whole pool, so a geometry-less MeshData
			// would be written out and re-parsed on every later open. Load always
			// creates a fresh UID, so removing this one cannot evict an earlier
			// successful load from the same path.
			if (meshData)
				ed_resources->Remove(meshData->GetObjectID());
			error = "Mesh file contains no geometry: " + storedPath;
			return 0;
		}
		auto mesh = ed_resources->Load<Mesh>(meshData);

		if (!name.empty())
		{
			const std::string unique = ed_resources->SetName(mesh->GetObjectID(), name);
			mesh->o_name = unique.empty() ? name : unique;
		}

		ed_eventBus.Emit(editor::event::SceneObjectAddRequested{mesh->GetObjectID()});
		NEURUS_LOG("[Editor] Imported mesh: " << storedPath << " as " << mesh->o_name);
		return mesh->GetObjectID();
	}
	catch (const std::exception& e) {
		error = e.what();
		return 0;
	}
}

void Editor::OnShaderCreate(const editor::intent::CreateMeshShader& e)
{
	ShaderRequestResult local;
	ShaderRequestResult& result = e.result != nullptr ? *e.result : local;

	auto fail = [&](std::string message) {
		result.error = std::move(message);
		if (e.result == nullptr) NEURUS_ERR("[Editor] Shader create failed: " << result.error);
		neurus::notify::Repaint(ed_eventBus);
	};

	auto mesh = ed_resources->Get<Mesh>(e.objectUid);
	if (!mesh)
	{
		fail("shader target is not a mesh");
		return;
	}

	// Stage resolution/parsing lives in ShaderLibrary (via ShaderData for a
	// pooled source); the pool write stays here, where the Editor owns it.
	std::string error;
	auto vert = ResolveShaderStage(*ed_resources, e.vertexSourceUid, e.vertexPath,
	                               ShaderType::VERTEX, kDefaultVertexPath, error);
	if (!vert)
	{
		fail(error);
		return;
	}
	auto frag = ResolveShaderStage(*ed_resources, e.fragmentSourceUid, e.fragmentPath,
	                               ShaderType::FRAGMENT, kDefaultFragmentPath, error);
	if (!frag)
	{
		fail(error);
		return;
	}

	// Both stages are resolved first, so a shader is only pooled once it has
	// compiled: a failure leaves no half-made entry and nothing to undo.
	const std::string shaderName = "MeshShader_" + std::to_string(mesh->GetObjectID());
	auto shader = std::make_shared<RenderShader>(shaderName, std::move(*vert), std::move(*frag));

	std::string compileError;
	if (!shader->CompileToSpv(&compileError))
	{
		fail(compileError.empty() ? "shader compile failed" : compileError);
		return;
	}

	const int shaderUid = PoolShader(*ed_resources, shader, shaderName);
	result.shaderUid = shaderUid;

	ed_eventBus.Emit(editor::event::ObjectShaderAddRequested{ e.objectUid, shaderUid });
	ed_eventBus.Emit(editor::event::ShaderCompiled{ shaderUid });
	neurus::notify::Mutated(ed_eventBus);
}

void Editor::OnCreateDefaultMeshShader(const editor::intent::CreateDefaultMeshShader& e)
{
	editor::intent::CreateMeshShader request;
	request.objectUid = e.objectUid;
	OnShaderCreate(request);
}

void Editor::OnImportShader(const editor::intent::ImportShader& e)
{
	ShaderRequestResult local;
	ShaderRequestResult& result = e.result != nullptr ? *e.result : local;

	auto fail = [&](std::string message) {
		result.error = std::move(message);
		if (e.result == nullptr) NEURUS_ERR("[Editor] Shader load failed: " << result.error);
		neurus::notify::Repaint(ed_eventBus);
	};

	const auto stage = ShaderTypeFromPath(e.path);
	if (!stage || *stage == ShaderType::GEOMETRY)
	{
		fail(!stage ? "unsupported shader extension: " + e.path
		            : "geometry shaders are not supported: " + e.path);
		return;
	}

	const std::string shaderName = e.name.empty() ? e.path : e.name;
	try
	{
		// Parsed off-pool, then registered: a parse failure pools nothing, so
		// there is no entry to roll back and no half-made resource in a save.
		std::shared_ptr<ShaderData> shader;

		if (*stage == ShaderType::COMPUTE)
		{
			auto compute = std::make_shared<ComputeShader>(shaderName, e.path);
			shader = compute->ParseAndGenerate() ? compute : nullptr;
		}
		else
		{
			const std::string vertPath =
				*stage == ShaderType::VERTEX ? e.path : kDefaultVertexPath;
			const std::string fragPath =
				*stage == ShaderType::FRAGMENT ? e.path : kDefaultFragmentPath;
			auto render = std::make_shared<RenderShader>(shaderName, vertPath, fragPath);
			shader = render->ParseAndGenerate() ? render : nullptr;
		}

		if (!shader)
		{
			fail("failed to parse shader: " + e.path);
			return;
		}

		result.shaderUid = PoolShader(*ed_resources, shader, shaderName);
	}
	catch (const std::exception& ex)
	{
		fail(ex.what());
		return;
	}

	neurus::notify::Mutated(ed_eventBus);
}

void Editor::OnCameraAdd()
{
	std::string error;
	if (AddCameraObject({}, error) == 0)
		NEURUS_ERR("Failed to add camera: " << error);
}

void Editor::OnAddCamera(const editor::intent::AddCamera& e)
{
	ObjectCreateResult local;
	ObjectCreateResult& result = e.result != nullptr ? *e.result : local;
	result.uid = AddCameraObject(e.name, result.error);
	if (result.uid == 0 && e.result == nullptr)
		NEURUS_ERR("Failed to add camera: " << result.error);
}

int Editor::AddCameraObject(const std::string& name, std::string& error)
{
	try {
		auto camera = ed_resources->Load<Camera>();
		camera->SetPosition(glm::vec3(0.0f, -5.0f, 2.0f));
		// SetTarPos, not a raw cam_tar write: the view matrix is cached eagerly, so
		// assigning the field would leave the cache looking at the old target.
		camera->SetTarPos(glm::vec3(0.0f, 0.0f, 0.0f));
		if (!name.empty())
		{
			const std::string unique = ed_resources->SetName(camera->GetObjectID(), name);
			camera->o_name = unique.empty() ? name : unique;
		}
		ed_eventBus.Emit(editor::event::SceneObjectAddRequested{camera->GetObjectID()});
		NEURUS_LOG("[Editor] Added camera at (0, -5, 2) as " << camera->o_name);
		return camera->GetObjectID();
	}
	catch (const std::exception& e) {
		error = e.what();
		return 0;
	}
}

int Editor::DuplicateObject(int sourceUid, const std::string& name, std::string& error)
{
	try {
		auto source = ed_resources->Get<ObjectID>(sourceUid);
		if (!source)
		{
			error = "No pooled object with uid " + std::to_string(sourceUid) + ".";
			return 0;
		}
		int copyUid = 0;
		if (auto* camera = dynamic_cast<Camera*>(source.get()))
		{
			auto copy = ed_resources->Load<Camera>(
				camera->cam_w, camera->cam_h, camera->cam_pers, camera->cam_near, camera->cam_far);
			copy->SetPosition(camera->GetPosition());
			copy->SetRotation(camera->GetRotation());
			copy->SetScale(camera->GetScale());
			copy->SetTarPos(camera->cam_tar);
			copyUid = copy->GetObjectID();
		}
		else if (auto* light = dynamic_cast<Light*>(source.get()))
		{
			auto copy = ed_resources->Load<Light>(light->light_type, light->light_power, light->light_color);
			copy->SetPosition(light->GetPosition());
			copy->SetRotation(light->GetRotation());
			copy->SetScale(light->GetScale());
			copy->SetShadow(light->use_shadow);
			copy->SetRadius(light->light_radius);
			copy->SetCutoff(light->spot_cutoff);
			copy->SetOuterCutoff(light->spot_outer_cutoff);
			copy->SetRatio(light->area_ratio);
			copyUid = copy->GetObjectID();
		}
		else if (auto* mesh = dynamic_cast<Mesh*>(source.get()))
		{
			auto copy = ed_resources->Load<Mesh>();
			copy->o_mesh = mesh->o_mesh;
			copy->SetPosition(mesh->GetPosition());
			copy->SetRotation(mesh->GetRotation());
			copy->SetScale(mesh->GetScale());
			copy->using_shadow = mesh->using_shadow;
			copy->using_material = mesh->using_material;
			copy->using_sdf = mesh->using_sdf;
			copy->is_closure = mesh->is_closure;
			copy->o_material = mesh->o_material;
			copy->o_shader = mesh->o_shader;
			copyUid = copy->GetObjectID();
		}
		else
		{
			error = "Duplicating this object type is not supported.";
			return 0;
		}

		auto pooled = ed_resources->Get<ObjectID>(copyUid);
		if (!pooled)
		{
			error = "The duplicate resource is missing.";
			return 0;
		}
		const std::string resolvedName = name.empty() ? source->o_name + " Copy" : name;
		pooled->is_viewport = source->is_viewport;
		pooled->is_rendered = source->is_rendered;
		const std::string unique = ed_resources->SetName(copyUid, resolvedName);
		pooled->o_name = unique.empty() ? resolvedName : unique;

		ed_eventBus.Emit(editor::event::SceneObjectAddRequested{copyUid});
		return copyUid;
	}
	catch (const std::exception& e) {
		error = e.what();
		return 0;
	}
}

void Editor::OnDuplicateObject(const editor::intent::DuplicateObject& e)
{
	ObjectCreateResult local;
	ObjectCreateResult& result = e.result != nullptr ? *e.result : local;
	result.uid = DuplicateObject(e.sourceUid, e.name, result.error);
	if (result.uid == 0 && e.result == nullptr)
		NEURUS_ERR("Failed to duplicate object: " << result.error);
}

void Editor::OnLightAdd()
{
	try {
		auto light = ed_resources->Load<Light>(
			neurus::POINTLIGHT, 10.0f, glm::vec3(1.0f));
		light->SetPosition(glm::vec3(3.0f, 3.0f, 3.0f));
		light->SetRadius(0.01f);
		// The shadow-map upload happens on demand when the add is processed; the
		// light SSBO rebuild happens via editor::event::LightingInvalidated after the controller
		// registers the light in the scene.
		ed_eventBus.Emit(editor::event::SceneObjectAddRequested{light->GetObjectID()});
		NEURUS_LOG("[Editor] Added point light at (3, 3, 3)");
	}
	catch (const std::exception& e) {
		NEURUS_ERR("Failed to add light: " << e.what());
	}
}

void Editor::OnSunLightAdd()
{
	try {
		auto light = ed_resources->Load<Light>(
			neurus::SUNLIGHT, 5.0f, glm::vec3(1.0f, 0.95f, 0.8f));
		light->SetPosition(glm::vec3(0.0f, 0.0f, 10.0f));
		light->SetRotation(glm::vec3(-90.0f, 0.0f, 0.0f));
		light->use_shadow = true;
		// The shadow-map upload happens on demand when the add is processed; the
		// SSBO rebuild via editor::event::LightingInvalidated.
		ed_eventBus.Emit(editor::event::SceneObjectAddRequested{light->GetObjectID()});
		NEURUS_LOG("[Editor] Added sun light at (0, 0, 10)");
	}
	catch (const std::exception& e) {
		NEURUS_ERR("Failed to add sun light: " << e.what());
	}
}

void Editor::OnAreaLightAdd()
{
	auto light = ed_resources->Load<Light>(neurus::AREALIGHT, 10.0f, glm::vec3(1.0f));
	light->SetPosition(glm::vec3(0.0f, 0.0f, 4.0f));
	light->SetRotation(glm::vec3(-90.0f, 0.0f, 0.0f));
	ed_eventBus.Emit(editor::event::SceneObjectAddRequested{light->GetObjectID()});
}

void Editor::OnSpotLightAdd()
{
	try {
		auto light = ed_resources->Load<Light>(
			neurus::SPOTLIGHT, 30.0f, glm::vec3(1.0f, 0.75f, 0.4f));
		light->SetPosition(glm::vec3(0.0f, 0.0f, 6.0f));
		light->SetRotation(glm::vec3(-90.0f, 0.0f, 0.0f));
		light->SetRadius(0.01f);
		light->SetCutoff(0.95f);        // ~18 deg inner cone half-angle
		light->SetOuterCutoff(0.85f);   // ~32 deg outer cone half-angle
		light->use_shadow = true;
		// The shadow-map upload happens on demand when the add is processed; the
		// SSBO rebuild via editor::event::LightingInvalidated.
		ed_eventBus.Emit(editor::event::SceneObjectAddRequested{light->GetObjectID()});
		NEURUS_LOG("[Editor] Added spot light at (0, 0, 6) pointing down");
	}
	catch (const std::exception& e) {
		NEURUS_ERR("Failed to add spot light: " << e.what());
	}
}

/**
 * @brief Uploads the GPU resources for an object entering the scene.
 *
 * GPU caches are scene-scoped, so objects re-added live or replayed from undo -
 * or a light whose shadow was just enabled - may lack cached resources. Upload
 * on demand through the shared helpers (skip if already cached); light SSBO
 * updates stay with editor::event::LightingInvalidated.
 */
void Editor::OnSceneObjectGpuUpload(int objectUid)
{
	if (!ed_renderer || objectUid == 0) return;

	if (auto mesh = ed_resources->Get<Mesh>(objectUid))
	{
		if (mesh->o_mesh) PostMeshUpload(*ed_renderer, mesh->GetObjectID(), mesh->o_mesh.shared());
	}
	else if (auto light = ed_resources->Get<Light>(objectUid))
	{
		PostLightUpload(*ed_renderer, *light);
	}
	else if (auto env = ed_resources->Get<Environment>(objectUid))
	{
		// regenerate=true: an environment entering the scene is a change, and its
		// cubemaps (if any cached under a reused id) are stale.
		PostEnvironmentUpload(*ed_renderer, *env, true);
	}
	else if (auto dMesh = ed_resources->Get<DebugMesh>(objectUid))
	{
		if (dMesh->HasGeometry()) PostMeshUpload(*ed_renderer, dMesh->GetObjectID(), dMesh->o_mesh.shared());
	}
}

void Editor::UploadEnvironmentIBL()
{
	Scene* scene = ed_scene.get();
	if (!scene)
	{
		NEURUS_ERR("[Editor] UploadEnvironmentIBL: no scene available");
		return;
	}
	if (!ed_renderer)
	{
		NEURUS_ERR("[Editor] UploadEnvironmentIBL: Renderer not available");
		return;
	}

	// IBL is only enabled when the project provides an environment.
	if (scene->env_list.empty())
	{
		NEURUS_LOG("[Editor] No environment in scene - IBL disabled (black background)");
		return;
	}

	auto env = scene->env_list.begin()->second;
	const int envId = env->GetObjectID();

	// Posted with regenerate=false: the renderer skips an environment already
	// resident, because regenerating cubemaps is by far the most expensive step
	// of a scene upload, and residency is a fact only the renderer can see now.
	// The skip stays sound across a scene replacement: this scene's load posted
	// render::DropSceneResourcesRequest first, and FIFO execution evicts the old cache
	// before this upload runs - so a UID restored from the project file never
	// finds the previous scene's entry stale under it.
	NEURUS_LOG("[Editor] Using environment (ID " << envId << ")");

	// If the pooled pixels are unavailable (missing source file), the upload path
	// falls back to the procedural gradient.
	if (!env->GetEquirectData() || !env->GetEquirectData()->IsValid())
	{
		NEURUS_LOG("[Editor] Environment has no valid equirect data, using procedural fallback");
	}

	PostEnvironmentUpload(*ed_renderer, *env, false);
}

void Editor::UploadSceneResources()
{
	if (!ed_renderer) return;

	// Scene-scoped upload: GPU resources mirror the SCENE, not the pool, so memory
	// stays proportional to the scene. Pooled objects not in the scene are skipped
	// and uploaded on demand when re-added.
	for (const auto& [id, mesh] : ed_scene->mesh_list)
	{
		if (!mesh || !mesh->o_mesh) continue;
		PostMeshUpload(*ed_renderer, mesh->GetObjectID(), mesh->o_mesh.shared());

		// Scene load compiles shaders inside cereal's hook, which cannot reach
		// the event bus, so no editor::event::ShaderCompiled fires. Warm each mesh's pipeline
		// once here instead.
		if (mesh->o_shader)
		{
			ed_renderer->Post(render::MakeUploadShaderRequest(*mesh->o_shader));
			ed_renderer->Post(render::MakeEnsurePipelineRequest(*mesh->o_shader));
		}
	}

	for (const auto& [uid, light] : ed_scene->light_list)
	{
		if (!light) continue;
		PostLightUpload(*ed_renderer, *light);
	}

	// DebugMesh wireframes need a MeshGPU too: the consumer skips any wire mesh
	// whose id resolves to no cached geometry.
	for (const auto& [uid, dMesh] : ed_scene->dMesh_list)
	{
		if (!dMesh || !dMesh->HasGeometry()) continue;
		PostMeshUpload(*ed_renderer, dMesh->GetObjectID(), dMesh->o_mesh.shared());
	}

	// The environment is scene content as well: without its cubemaps the scene
	// renders unlit.
	UploadEnvironmentIBL();

	// The light SSBO remains a scene projection.
	UploadLighting();

	NEURUS_LOG("[Editor] Uploaded scene resources to GPU");
}

/**
 * @brief Posts the request that releases the outgoing scene's GPU resources.
 *
 * The drain and the eviction happen renderer-side now. What the Editor still
 * guarantees is ORDER: this post precedes the new scene's upload posts, so FIFO
 * execution evicts the old scene before the new one uploads. That matters
 * because the cache is keyed by object UID and UIDs are restored from the
 * project file, so a reused id would otherwise shadow whatever comes back under
 * it. Both scene-replacing paths call this before clearing the pool.
 */
void Editor::DropSceneGpuResources()
{
	if (!ed_renderer) return;
	ed_renderer->Post(render::DropSceneResourcesRequest{});
}

void Editor::UploadLighting()
{
	if (!ed_renderer) return;
	// Publish owned scene values; GPU layout conversion stays in the renderer.
	ed_renderer->Post(render::MakeUpdateLightingRequest(ed_scene->light_list));
}

// =========================================================================
// Edit() - drain the UI boundary's deferred events
// =========================================================================

void Editor::Edit()
{
	// Publish BEFORE the queue is drained, so anything that arrives this frame
	// (a click, a script write) mutates the camera the renderer is about to use.
	PublishActiveCamera();

	ed_eventBus.Process();

	// Publish AGAIN, because activation, deactivation, deletion and undo/redo all
	// land inside Process() and can change which camera the frame belongs to. The
	// overlay rebuild below must use the camera this frame ended up with.
	PublishActiveCamera();

	// After the queue is drained, so a scene change and its overlay consequences
	// land in the same frame. Which overlays are dirty and what they anchor on are
	// viewport questions - the Editor's part is only the timing.
	if (ed_scene && ed_viewport.RebuildOverlays(*ed_scene))
	{
		// The rebuilt payload only reaches the screen if the renderer draws again,
		// and once accumulation has converged it draws nothing on its own. Posted
		// here rather than in the handlers that dirty the overlays: the rebuild is
		// what proves the overlay content actually changed, so an idle tick posts
		// nothing. It is still inside Edit(), i.e. before this tick's snapshot is
		// published (RenderRequestSink.hpp) - posting after would cost one tick.
		if (ed_renderer)
			ed_renderer->Post(render::RedrawOverlaysRequest{});
	}
}

} // namespace neurus

