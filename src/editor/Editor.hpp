#pragma once

#include <memory>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "controllers/Controllers.hpp"
#include "editor/contexts/RenderGraphView.hpp"
#include "editor/contexts/ShaderEditorView.hpp"
#include "editor/viewport/EditorViewport.hpp"
#include "editor/events/EventBus.hpp"
#include "editor/events/ExportEvents.hpp"
#include "editor/operations/HistoryView.hpp"
#include "editor/operations/OperationManager.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/components/ExportComponent.hpp"
#include "core/RenderConfig.hpp"
#include "plugin/PluginCatalog.hpp"

// The one render header Editor.hpp needs: BuildSnapshot() returns a
// RenderFrameSnapshot by value, so the complete type is required here. It is
// Vulkan-free and header-only for this use, so including it adds no GPU
// dependency to the Editor library.
#include "render_api/RenderFrameSnapshot.hpp"

// Forward declarations (no render headers!)
namespace neurus {

class Camera;
class Mesh;
class MeshData;
class RenderGraphData;
class RenderManager;
class BuiltInRenderData;
class PinnedResourceSession;
namespace plugin { class PluginManager; }
namespace render { class RenderRequestSink; }
class Scene;
namespace editor::intent { struct CreateMeshShader; }
namespace editor::intent { struct CreateDefaultMeshShader; }
namespace editor::intent { struct ImportShader; }
namespace editor::intent { struct ImportMesh; }
namespace editor::intent { struct AddGraphDocumentTemplate; }
namespace editor::intent { struct ApplyGraphDocumentTemplate; }
namespace editor::intent { struct AddCamera; }
namespace editor::intent { struct DuplicateObject; }
struct ScriptContext;   // script/ScriptContext.hpp - Vulkan/Qt-free script view
}

namespace neurus {

/**
 * @brief Editor orchestrator - owns scene and render state, scene lifecycle,
 *        scene mutations, and UI signal wiring.
 *
 * Owns Scene, RenderConfig, the resource pool, the viewport and the controllers.
 * Scene persistence is driven from outside through BeginLoad()/FinishLoad() and
 * NewScene(); GPU work is posted through a non-owning render::RenderRequestSink pointer.
 */
class Editor
{
public:	/**
	 * @brief Builds the editor around the renderer's request sink.
	 *
	 * @param renderer  The sink every GPU request is posted to (DeferredRenderer
	 *                  or RenderThread), or null for a headless editor. Borrowed.
	 *                  The Editor can only Post: every Post of a tick must happen
	 *                  before that tick's BuildSnapshot/publish, so FIFO order on
	 *                  the sink matches the frame the snapshot describes (see
	 *                  RenderRequestSink.hpp).
	 * @param renderDefaults Shared CPU defaults. Standalone editors may use a local provider.
	 * @param plugins Borrowed catalog owner, kept alive for every template event dispatch.
	 */
	explicit Editor(render::RenderRequestSink* renderer, std::shared_ptr<const BuiltInRenderData> renderDefaults = {},
	                plugin::PluginManager* plugins = nullptr);
	~Editor();

	Editor(const Editor&) = delete;
	Editor& operator=(const Editor&) = delete;

	void Initialize();

	// --- Scene lifecycle ---

	/**
	 * @brief Resets to a brand-new, EMPTY document: no mesh, no light, no camera.
	 *
	 * Drains the GPU, drops the outgoing scene's resources, and clears the scene,
	 * the object pool, the undo history and the render config. It adds nothing:
	 * content is a separate step (CreateDefaultScene()). The viewport's own camera
	 * is re-minted here and is not scene content, so the viewport is never black.
	 *
	 * Uploads nothing; a caller that adds content calls UploadSceneResources().
	 */
	void NewScene();

	/**
	 * @brief Adds the default starter content to the CURRENT scene.
	 *
	 * Purely additive - a deactivated scene camera, the starter mesh, a point
	 * light, an IBL environment and one debug object of each kind. It resets
	 * nothing, so call NewScene() first for a fresh document. Uploads nothing.
	 *
	 * @param objPath Relative path of the starter mesh, e.g. "res/obj/sphere.obj".
	 */
	void CreateDefaultScene(const std::string& objPath);

	void BeginLoad();
	void FinishLoad();

	// --- Accessors ---
	Scene& GetScene();
	const RenderConfig& GetRenderConfig();
	RenderConfig& EditRenderConfig();
	std::shared_ptr<RenderConfig>& GetRenderConfigData();
	const std::shared_ptr<RenderConfig>& GetRenderConfigData() const;
	const RenderConfig& GetRenderConfig() const;

	/// @brief The scene render graph document.
	const RenderGraphData& GetRenderGraph() const;

	/// Borrows the project graph and its pass catalog for this main-thread refresh.
	RenderGraphView GetRenderGraphView() const;
	ShaderEditorView GetActiveShaderView();
	/// The catalog revision available to this document, or the live catalog before binding.
	plugin::CatalogSnapshot DocumentPluginCatalog() const;

	/// @brief The Editor's render state service (document, shaders, config).
	RenderManager& GetRenderManager();
	const RenderManager& GetRenderManager() const;

	/**
	 * @brief Replaces the document and asks the renderer to compile it.
	 *
	 * Marks the document dirty; the renderer keeps drawing its previous graph
	 * when the new one fails to compile and reports the diagnostics.
	 *
	 * @param graph New document to validate and adopt, or null to select the built-in graph.
	 */
	void SetRenderGraph(std::unique_ptr<RenderGraphData> graph);

	bool IsDirty() const { return ed_dirty; }
	void MarkDirty() { ed_dirty = true; }
	void ClearDirty() { ed_dirty = false; }

	/**
	 * @brief Returns the app-scoped ResourceManager (UID object pool).
	 *
	 * The pool is serialized first and the Scene resolves its ID references
	 * against it on load.
	 */
	ResourceManager& GetResourceManager() { return *ed_resources; }
	project::ExportState& GetExportState() { return ed_exports; }
	const project::ExportState& GetExportState() const { return ed_exports; }

	/**
	 * @brief Returns the editor's viewport: its camera, screen space and overlays.
	 *
	 * The Editor exposes no camera API of its own; all of that is a viewport
	 * question, and the viewport is the one object that answers it.
	 */
	EditorViewport& GetViewport() { return ed_viewport; }
	const EditorViewport& GetViewport() const { return ed_viewport; }

	/**
	 * @brief Copies this frame out of the Scene: the view the renderer reads.
	 *
	 * Reads the Scene, the config, the viewport's camera and both overlay
	 * payloads by value, resolving every scene object to the stable UID the
	 * renderer's caches are keyed by. A reader may therefore keep the result
	 * while the Editor edits on, which a borrowed pointer into the Scene does
	 * not allow. This is the one producer of the renderer-facing frame.
	 *
	 * Call it once per frame, after Edit() has settled the scene: it is a
	 * snapshot, and a snapshot of a half-updated scene is a wrong frame.
	 *
	 * @return The frame, with no reference into the Scene left in it.
	 */
	RenderFrameSnapshot BuildSnapshot() const;

	/**
	 * @brief Builds this frame into caller-owned storage, reusing its capacity.
	 *
	 * Same frame as the returning overload, which delegates here. Refilling one
	 * snapshot is what `RenderFrameSnapshot::Clear()` exists for: the draw lists
	 * keep their capacity instead of reallocating per frame. @p out is cleared
	 * first, so a stale field cannot survive into the new frame.
	 *
	 * @param out Snapshot to overwrite; its list capacity is retained.
	 */
	void BuildSnapshot(RenderFrameSnapshot& out) const;

	/**
	 * @brief Builds this frame from loose sources, with no Editor to read from.
	 *
	 * The one producer of the frame, factored out so it can run without an
	 * Editor instance: both instance overloads above delegate here, and a test
	 * harness calls it with sources it assembles itself, so the snapshot a test
	 * validates a pass against is the very one production builds - not a second,
	 * divergent producer that could drift from this one.
	 *
	 * @p out is cleared first. A null @p scene is a complete, legal frame. The
	 * debug-draw gate lives in the caller: @p debugDraw is copied (and
	 * hasDebugDraw set) iff it is non-null, and a null @p gizmoDraw leaves
	 * out.gizmoDraw cleared.
	 *
	 * @param scene     The frame's scene, or null for a scene-less frame.
	 * @param config    The render settings to copy into the frame.
	 * @param camera    The viewing camera, or null.
	 * @param debugDraw The debug overlay to copy, or null when debug draw is off.
	 * @param gizmoDraw The gizmo overlay to copy, or null.
	 * @param out       Snapshot to overwrite; its list capacity is retained.
	 */
	static void BuildSnapshot(const Scene* scene,
	                          const RenderConfig& config,
	                          const Camera* camera,
	                          const DebugDrawList* debugDraw,
	                          const GizmoDrawList* gizmoDraw,
	                          RenderFrameSnapshot& out);

	/**
	 * @brief Fills the script-facing view: the borrowed scene, render config
	 *        and resource pool.
	 *
	 * Uses field assignments only. Content
	 * creation is not a borrowed surface here: a script asks for it through
	 * typed editor events, so this context stays read-only. The caller builds a
	 * ScriptContext for one script run and discards it afterwards.
	 */
	void UpdateScriptContext(ScriptContext& ctx);

	/**
	 * @brief Returns a read-only snapshot of the undo/redo history.
	 */
	HistoryView GetHistory() const { return ed_operations.GetHistoryView(); }

	/**
	 * @brief Returns the undo/redo manager (for project history persistence).
	 */
	OperationManager& GetOperations() { return ed_operations; }

	/**
	 * @brief Returns the editor's typed event dispatch.
	 *
	 * Exists for the script engine's dispatch: a scripted property write is
	 * emitted here and applied synchronously by the same controllers a panel
	 * edit reaches, so the script observes its own mutation on return.
	 */
	IEventQueue& GetEventQueue() { return ed_eventBus; }

	template<typename T>
	void RegisterController()
	{
		auto ctrl = std::make_unique<T>();
		ctrl->Init(ed_ctx);
		ed_controllers.push_back(std::move(ctrl));
	}

	void Edit();

	/**
	 * @brief Takes a viewport resize from the window and forwards it to the camera.
	 *
	 * The viewport caches the new extents and dirties the gizmo; the Editor then
	 * emits editor::event::CameraResizeRequested for the active camera. That keeps the controller
	 * the only camera writer and leaves the inactive camera untouched, whichever
	 * kind it is.
	 */
	void HandleViewportResize(glm::uvec2 logical, glm::uvec2 renderExtent);

	/**
	 * @brief The single deferred entry point: the UI boundary.
	 *
	 * Everything inside the editor dispatches synchronously, so a script or a
	 * controller observes its own mutation before the call returns. Only the
	 * Qt-facing UI hands events over here, and Edit() drains them once per frame.
	 */
	template<typename Event>
	void OnUIEvent(const Event& e)
	{
		ed_eventBus.Enqueue<Event>(e);
	}

	/**
	 * @brief Uploads the current scene's GPU resources: meshes, lights, debug
	 *        meshes, the environment's IBL cubemaps, and the light SSBO.
	 *
	 * The single "make this scene drawable" step. Every part of it skips work that
	 * is already cached, and keeping it in one piece is what stops a caller from
	 * uploading half a scene. Objects outside the scene are uploaded on demand
	 * when they re-enter.
	 */
	void UploadSceneResources();

	/**
	 * @brief Loads a mesh file, names the object and adds it to the scene.
	 *
	 * Reuses the same import path as File > Import: the pooled MeshData holds
	 * the source path, the Mesh references it, and editor::event::SceneObjectAddRequested
	 * performs the membership change and its undo entry.
	 *
	 * @param path Mesh file path, absolute or relative to the process.
	 * @param name Display name; empty keeps the generated one.
	 * @param error Receives a reason when the load fails.
	 * @return New object UID, or 0 on failure.
	 */
	int ImportMeshObject(const std::string& path, const std::string& name, std::string& error);

	/// @brief Duplicate a pooled mesh or camera into the scene.
	int DuplicateObject(int sourceUid, const std::string& name,
	                    std::string& error);

	/**
	 * @brief Creates a camera, names it and adds it to the scene.
	 *
	 * Uses the same default pose as the Add Camera action. The caller may apply
	 * further properties through the normal typed events.
	 *
	 * @param name Display name; empty keeps the generated one.
	 * @param error Receives a reason when creation fails.
	 * @return New object UID, or 0 on failure.
	 */
	int AddCameraObject(const std::string& name, std::string& error);

	void UploadLighting();

private:
	/**
	 * @brief Posts the request that releases the outgoing scene's GPU resources.
	 *
	 * The drain and the eviction happen renderer-side; what the Editor still
	 * guarantees is ORDER. This post precedes the new scene's upload posts, so
	 * FIFO execution evicts the old scene before the new one uploads. That
	 * matters because the cache is keyed by object UID and UIDs are restored from
	 * the project file, so a reused id would otherwise shadow whatever comes back
	 * under it. Called by the two paths that replace the scene, before the pool
	 * is cleared.
	 */
	void DropSceneGpuResources();

	/**
	 * @brief Uploads the scene environment's IBL cubemaps if not already cached.
	 */
	void UploadEnvironmentIBL();

	// --- Handlers called by EventQueue subscribers in Initialize() ---
	void OnMeshImport(const std::string& path);
	void OnCameraAdd();
	void OnLightAdd();
	void OnSunLightAdd();
	void OnSpotLightAdd();
	void OnAreaLightAdd();
	// --- Shader lifecycle ---
	void InitializeShaderEditing();
	bool MatchesShaderTarget(const ShaderEditorTarget& target) const;
	// The Editor owns the pool: it creates/imports shaders here and emits
	// editor::event::ObjectShaderAddRequested for SceneController to link. Stage resolution
	// and content edits live on the shader classes and ShaderController.
	void OnCreateDefaultMeshShader(const editor::intent::CreateDefaultMeshShader& e);   // UI: default pair
	void OnShaderCreate(const editor::intent::CreateMeshShader& e);    // script: compose + link
	void OnImportShader(const editor::intent::ImportShader& e); // pool only
	void OnAddGraphDocumentTemplate(const editor::intent::AddGraphDocumentTemplate& e);
	void OnApplyGraphDocumentTemplate(const editor::intent::ApplyGraphDocumentTemplate& e);
	void OnAppendShaderExport(const editor::intent::AppendShaderExport& e);
	void OnAppendAsset(const editor::intent::AppendAsset& e);
	void OnReferenceAsset(const editor::intent::ReferenceAsset& e);
	void OnMakeLocal(const editor::intent::MakeLocal& e);
	void BindPinnedResources();
	std::shared_ptr<ResourceManager> OpenPinnedExport(const std::string& qualifiedId,
		const std::string& expectedType, std::uint64_t catalogGeneration, int& sourceUid);
	void InitializeShaderExportMembership();
	void OnSceneObjectGpuUpload(int objectUid);

	/**
	 * @brief Script/command content-creation requests: create, then fill the reply.
	 *
	 * The reply slot is borrowed from the emitter and is valid only for the
	 * synchronous dispatch, so the outcome is written before the call returns.
	 * A null slot means the outcome is only logged.
	 */
	void OnImportMesh(const editor::intent::ImportMesh& e);
	void OnAddCamera(const editor::intent::AddCamera& e);
	void OnDuplicateObject(const editor::intent::DuplicateObject& e);

	/**
	 * @brief The camera the current frame renders through.
	 * @return The scene's activated camera, otherwise the viewport camera.
	 *
	 * Pure selection: the two cameras stay independent, and nothing is copied
	 * between them.
	 */
	const Camera* ActiveCamera() const;

	/**
	 * @brief Publishes the active camera to the viewport, framing it if it changed.
	 * @param extentChanged True after a viewport resize, when the same camera must
	 *                      be re-framed for the new extent.
	 *
	 * Pointer comparison only: no pose or aspect is copied between cameras. When
	 * the active camera changes (activation, deactivation, load, delete/undo) or
	 * the extent changed, the Editor emits editor::event::CameraResizeRequested for it so
	 * CameraController applies the viewport aspect to whichever camera is active.
	 */
	void PublishActiveCamera(bool extentChanged = false);

	/// @brief Config pointer for ControllerContext, defined out of line.
	RenderConfig* ConfigForControllers();

	/**
	 * @brief Adds the default scene's demo debug objects.
	 * @param meshData The demo mesh's geometry, reused for the DebugMesh wireframe
	 *                 so the wire-mesh path is exercised on a fresh launch. May be null.
	 */
	void AddDefaultDebugObjects(const std::shared_ptr<MeshData>& meshData);

	// --- Owned state ---
	std::unique_ptr<Scene> ed_scene;
	std::unique_ptr<ResourceManager> ed_resources;  ///< App-scoped UID object pool
	project::ExportState ed_exports; ///< Stable binding for project export persistence.

	/**
	 * @brief The Editor's render state: document, pass shaders and config.
	 *
	 * Created after the pool in the constructor; declared before the controller
	 * context so its config exists before any controller can ask for it.
	 */
	std::unique_ptr<RenderManager> ed_renderManager;
	plugin::PluginManager* ed_plugins = nullptr; ///< Borrowed during event dispatch; unused by destruction.
	std::shared_ptr<PinnedResourceSession> ed_pinnedResources;
	std::map<std::string, std::string> ed_pinnedExportTypes;
	std::optional<plugin::CatalogSnapshot> ed_pinnedCatalog;
	std::optional<std::pair<ShaderEditorTarget, std::string>> ed_shaderCreateError;

	bool                  ed_dirty = false;
	std::uint64_t         ed_projectEpoch = 0;

	/**
	 * @brief The viewport: its own camera, its screen space, and its overlays.
	 *
	 * The Editor's only involvement with any of that is lifecycle: it hands the
	 * viewport the pool on each scene swap (EnsureCamera/ForgetCamera), publishes
	 * the active camera once per frame (PublishActiveCamera), rebuilds overlays
	 * (RebuildOverlays), and nothing else.
	 */
	EditorViewport        ed_viewport;

	// --- Editor infrastructure ---
	EventQueue ed_eventBus;                        ///< Editor-owned event dispatch queue.
	OperationManager ed_operations;                ///< Undo/redo history over event-replay ops.

	/**
	 * @brief The controller-facing interfaces + editor singleton access.
	 *
	 * Declared AFTER the pieces it references and BEFORE the controller list, so
	 * it outlives the controllers' event subscriptions (handler lambdas capture it
	 * by value).
	 */
	ControllerContext ed_ctx{ ed_eventBus, *ed_resources, ed_operations,
	                         [this]() { return ed_scene.get(); },
	                         [this]() { return ConfigForControllers(); },
	                         [this]() { return &ed_viewport; },
	                         [this]() -> std::shared_ptr<RenderConfig>& { return GetRenderConfigData(); } };

	std::unique_ptr<class GraphEditController> ed_graphEdits;
	std::vector<std::unique_ptr<Controllers>> ed_controllers;

	// --- Non-owning references ---
	render::RenderRequestSink* ed_renderer = nullptr;
};

} // namespace neurus
