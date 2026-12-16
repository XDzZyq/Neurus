/**
 * @file test_editor_scene_lifecycle.cpp
 * @brief The scene-lifecycle invariant every render pass depends on: the camera
 *        the Editor publishes to the renderer is never null.
 *
 * GeometryPass, LightingPass, SSAOPass, ShadowDepthPass and ShadowIntensityPass
 * all build a view-projection from `RenderContext::camera`, so a null camera
 * either faults or makes the pass skip silently. That makes "the Editor always
 * has a view camera" a precondition of the render graph — and one only the
 * Editor can hold, since it owns every path that creates or empties a scene.
 *
 * The invariant is deliberately NOT "the scene owns a camera". A scene with zero
 * cameras is a legal document: EditorViewport::GetCamera() publishes the
 * *viewport camera* (pooled, but not scene content) unless the scene names an
 * activated one, so deleting every scene camera, or loading a project that has
 * none, is fine. What must survive every path is the viewport camera itself,
 * which EditorViewport::EnsureCamera() re-establishes after each
 * ResourceManager::Clear().
 *
 * The Editor owns none of that: it holds no camera and exposes no camera API, so
 * every assertion below reaches the camera through editor.GetViewport().
 *
 * File -> New is the path pinned here: it used to construct a bare `Scene`,
 * which sent a camera-less scene to DrawFrame on the very next timer tick and
 * segfaulted inside ShadowDepthPass. Note that File > New is NOT `NewScene()`
 * alone — it is a new *project*: `NewScene()` (an empty document) followed by
 * `CreateDefaultScene()` (the starter content), composed by
 * Application::OnProjectNew(). Both halves are pinned below, separately, because
 * the whole point of the split is that an empty scene is renderable on its own.
 *
 * No GPU and no Vulkan: `Editor(nullptr)` skips every upload path
 * (each one is guarded on ed_renderer), so this runs in CI.
 * The starter assets are CPU-side loads resolved against the CWD, which CTest
 * pins to the build dir (res/ is copied there by a POST_BUILD step).
 */

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "asset/data/MeshData.hpp"
#include "asset/Project.hpp"
#include "asset/components/ExportComponent.hpp"
#include "asset/components/ResourceComponent.hpp"
#include "editor/Editor.hpp"
#include "editor/events/ExportEvents.hpp"
#include "editor/events/SceneEvents.hpp"
#include "asset/ResourceType.hpp"
#include "editor/viewport/EditorViewport.hpp"
#include "plugin/PluginManager.hpp"
#include "render_api/RenderFrameSnapshot.hpp"
#include "scene/Camera.hpp"
#include "scene/DebugLine.hpp"
#include "scene/DebugPoints.hpp"
#include "scene/Environment.hpp"
#include "scene/Light.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "script/ScriptContext.hpp"

using namespace neurus;

TEST(EditorSceneReference, FailedCameraLocalizationRestoresIdentityNameAndPoseButRetainsUnrelatedEdit)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_camera_reference_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { fs::path path; ~RemoveRoot() { std::error_code error; fs::remove_all(path, error); } } cleanup{root};
	const auto package = root / "Neurus" / "versions" / "1.0" / std::string(64, 'a');
	fs::create_directories(package / "assets");
	const auto fixture = fs::path(__FILE__).parent_path().parent_path() / "asset/projects/with_editor.neurus.json";
	nlohmann::ordered_json document;
	{
		std::ifstream input(fixture);
		ASSERT_TRUE(input.is_open());
		input >> document;
	}
	auto camera = document["project"]["m_resources"]["resources_"][0];
	// The older project fixture's camera values are useful, but its cereal
	// base-class envelope is not readable by the current resource archive.
	// Serialize those values with the currently registered camera type.
	const auto& source = camera["data"];
	Camera authored;
	authored.o_name = source["value0"]["o_name"].get<std::string>();
	const auto& p = source["transform"]["m_position"];
	authored.SetPosition({p["x"].get<float>(), p["y"].get<float>(), p["z"].get<float>()});
	const auto& t = source["cam_tar"];
	authored.SetTarPos({t["x"].get<float>(), t["y"].get<float>(), t["z"].get<float>()});
	authored.ChangeCamPersp(source["cam_pers"].get<float>());
	const auto* type = ResourceTypeRegistration::Find("neurus::Camera");
	ASSERT_NE(type, nullptr);
	std::ostringstream payload;
	{
		cereal::JSONOutputArchive archive(payload);
		type->WriteBody(archive, authored);
	}
	camera["data"] = nlohmann::ordered_json::parse(payload.str())["data"];
	document = {{"project", {{"m_resources", {{"next_uid", 114},
		{"resources_", nlohmann::ordered_json::array({camera})}}}}}};
	document["project"]["proj_exports"] = {{"exports", nlohmann::ordered_json::array({
		{{"id", "public_camera"}, {"uid", 113}, {"type", "neurus::Camera"}}})}};
	std::ofstream(package / "assets/camera.neurus.json") << document.dump();
	const nlohmann::json manifest = {
		{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", "1.0"},
		{"display_name", "Neurus"}, {"manifest_digest", std::string(64, 'a')},
		{"python_root", "res/python"}, {"dependencies", nlohmann::json::array()},
		{"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "assets/camera.neurus.json"}}})},
		{"exports", nlohmann::json::array({{{"id", "Neurus:public_camera"}, {"uid", 113},
			{"type", "neurus::Camera"}, {"source", "assets/camera.neurus.json"}}})}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(root / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 5},
		{"plugins", {{"Neurus", {{"manifest", manifest}, {"generation", 5}, {"enabled", true}}}}}
	}.dump();
	plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	const auto catalog = plugins.Snapshot();
	ASSERT_EQ(catalog.plugins.size(), 1u);
	ASSERT_TRUE(catalog.plugins.front().activeEnabled) << catalog.plugins.front().diagnostic;
	Editor editor(nullptr, {}, &plugins);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	auto& resources = editor.GetResourceManager();
	auto& ops = editor.GetOperations();
	int uid = 0;
	std::string error;
	events.Emit(editor::intent::ReferenceAsset{"Neurus:public_camera", &uid, &error, "neurus::Camera"});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_GT(uid, 0);
	const auto referenced = resources.Get<Camera>(uid);
	ASSERT_TRUE(referenced);
	const auto name = referenced->o_name;
	const auto position = referenced->GetPosition();
	const auto target = referenced->cam_tar;
	const auto fov = referenced->cam_pers;
	const auto poolSize = resources.Size();
	const auto history = ops.GetUndoStack().size();
	const auto expectReadOnly = [&] {
		EXPECT_THROW(events.Emit(editor::intent::RenameObject{uid, "forbidden"}), std::invalid_argument);
		EXPECT_THROW(events.Emit(editor::intent::SetPosition{uid, 8.f, 3.f, 2.f}), std::invalid_argument);
		EXPECT_THROW(events.Emit(editor::intent::SetCameraPose{uid, 8.f, 3.f, 2.f, 0.f, 0.f, 0.f}), std::invalid_argument);
		EXPECT_THROW(events.Emit(editor::intent::SetCameraTarget{uid, 1.f, 2.f, 3.f}), std::invalid_argument);
		EXPECT_THROW(events.Emit(editor::intent::SetCameraFov{uid, 35.f}), std::invalid_argument);
		EXPECT_EQ(referenced->o_name, name);
		EXPECT_EQ(referenced->GetPosition(), position);
		EXPECT_EQ(referenced->cam_tar, target);
		EXPECT_FLOAT_EQ(referenced->cam_pers, fov);
		EXPECT_EQ(resources.ExternalId(uid), "Neurus:public_camera");
	};
		expectReadOnly();
	EXPECT_EQ(ops.GetUndoStack().size(), history);
	const auto unrelated = resources.Load<Camera>();
	ASSERT_TRUE(unrelated);
	const int unrelatedUid = unrelated->GetObjectID();
	const auto unrelatedName = unrelated->o_name;
	ops.BeginScriptScope("Failed camera localization");
	events.Emit(editor::intent::RenameObject{unrelatedUid, "Unrelated Camera Draft"});
	events.Emit(editor::intent::MakeLocal{uid, &error});
	ASSERT_TRUE(error.empty()) << error;
	events.Emit(editor::intent::RenameObject{uid, "Local Camera Draft"});
	events.Emit(editor::intent::SetPosition{uid, 4.f, 5.f, 6.f});
	EXPECT_NE(referenced->o_name, name);
	EXPECT_NE(referenced->GetPosition(), position);
	const auto failure = ops.EndScriptScope(false);
	EXPECT_TRUE(failure.empty()) << failure;
	EXPECT_EQ(resources.Size(), poolSize + 1);
	EXPECT_EQ(ops.GetUndoStack().size(), history + 1) << "Only unrelated local draft should remain";
	expectReadOnly();
	EXPECT_EQ(unrelated->o_name, "Unrelated Camera Draft");
	ops.Undo();
	EXPECT_EQ(unrelated->o_name, unrelatedName);
	expectReadOnly();
}

TEST(EditorSceneReference, ReferencedDebugLineRejectsPropertiesAndPositions)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_debug_line_reference_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { fs::path path; ~RemoveRoot() { std::error_code error; fs::remove_all(path, error); } } cleanup{root};
	const auto package = root / "Neurus" / "versions" / "1.0" / std::string(64, 'a');
	fs::create_directories(package / "assets");
	ResourceManager source;
	const auto line = source.Load<DebugLine>();
	ASSERT_TRUE(line);
	line->o_name = "Provider DebugLine";
	line->SetWidth(2.f);
	line->SetColor({0.2f, 0.4f, 0.6f, 1.f});
	line->SetVertices({{0.f, 1.f, 2.f}, {3.f, 4.f, 5.f}});
	const int sourceUid = line->GetObjectID();
	const auto library = package / "assets/debug_line.neurus.json";
	{
		project::Project saved;
		saved.Register<project::ResourceComponent>(source);
		saved.Register<project::ExportComponent>(source).Mark(sourceUid, "public_line");
		saved.Save(library.string());
	}
	const nlohmann::json manifest = {
		{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", "1.0"},
		{"display_name", "Neurus"}, {"manifest_digest", std::string(64, 'a')},
		{"python_root", "res/python"}, {"dependencies", nlohmann::json::array()},
		{"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "assets/debug_line.neurus.json"}}})},
		{"exports", nlohmann::json::array({{{"id", "Neurus:public_line"}, {"uid", sourceUid},
			{"type", "neurus::DebugLine"}, {"source", "assets/debug_line.neurus.json"}}})}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(root / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 5},
		{"plugins", {{"Neurus", {{"manifest", manifest}, {"generation", 5}, {"enabled", true}}}}}
	}.dump();
	plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	ASSERT_EQ(plugins.Snapshot().plugins.size(), 1u);
	ASSERT_TRUE(plugins.Snapshot().plugins.front().activeEnabled)
		<< plugins.Snapshot().plugins.front().diagnostic;
	Editor editor(nullptr, {}, &plugins);
	editor.Initialize();
	editor.NewScene();
	int uid = 0;
	std::string error;
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::ReferenceAsset{"Neurus:public_line", &uid, &error, "neurus::DebugLine"});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_GT(uid, 0);
	const auto referenced = editor.GetResourceManager().Get<DebugLine>(uid);
	ASSERT_TRUE(referenced);
	const auto beforeWidth = referenced->GetWidth();
	const auto beforeColor = referenced->GetColor();
	const auto beforeVertices = referenced->GetVertices();
	const auto beforeHistory = editor.GetOperations().GetUndoStack().size();
	const auto beforePool = editor.GetResourceManager().Size();
	EXPECT_THROW(events.Emit(editor::intent::SetDebugLineWidth{uid, beforeWidth + 3.f}), std::invalid_argument);
	EXPECT_THROW(events.Emit(editor::intent::SetDebugColor{uid, 1.f, 0.f, 0.f, 1.f}), std::invalid_argument);
	EXPECT_THROW(events.Emit(editor::intent::SetDebugPositions{uid, {9.f, 8.f, 7.f, 6.f, 5.f, 4.f}}),
		std::invalid_argument);
	EXPECT_FLOAT_EQ(referenced->GetWidth(), beforeWidth);
	EXPECT_TRUE(glm::all(glm::equal(referenced->GetColor(), beforeColor)));
	ASSERT_EQ(referenced->GetVertices().size(), beforeVertices.size());
	for (std::size_t i = 0; i < beforeVertices.size(); ++i)
		EXPECT_TRUE(glm::all(glm::equal(referenced->GetVertices()[i], beforeVertices[i])));
	EXPECT_EQ(editor.GetResourceManager().ExternalId(uid), "Neurus:public_line");
	EXPECT_TRUE(editor.GetResourceManager().IsReadOnly(uid));
	EXPECT_EQ(editor.GetResourceManager().Size(), beforePool);
	EXPECT_EQ(editor.GetOperations().GetUndoStack().size(), beforeHistory);
}

namespace
{
/// Same starter mesh Application passes to CreateDefaultScene().
constexpr const char* kObj = "res/obj/sphere.obj";

/**
 * @brief The two steps "File > New" means, in the Application's order.
 *
 * Mirrors Application::OnProjectNew() minus the upload and the dirty rebase:
 * a new scene, then the default content put into it.
 */
void NewProject(Editor& editor)
{
	editor.NewScene();
	editor.CreateDefaultScene(kObj);
}
} // namespace

// ---------------------------------------------------------------------------
// 2. NewScene() means EMPTY: no mesh, no light, no camera, nothing
// ---------------------------------------------------------------------------

TEST(EditorSceneLifecycleTest, MissingMeshFileKeepsTheObjectWithoutDrawableGeometry)
{
	Editor editor(nullptr);
	editor.NewScene();
	auto& resources = editor.GetResourceManager();
	const auto data = resources.Load<MeshData>("res/test_scene_nonexistent_geometry.obj");
	const auto mesh = resources.Load<Mesh>(data);
	editor.GetScene().UseMesh(mesh);

	RenderFrameSnapshot frame;
	editor.BuildSnapshot(frame);
	ASSERT_EQ(frame.meshes.size(), 1u);
	EXPECT_EQ(frame.meshes.front().objectId, mesh->GetObjectID());
	EXPECT_FALSE(frame.meshes.front().hasGeometry);
	EXPECT_EQ(mesh->o_mesh.shared(), resources.Get<MeshData>(data->GetObjectID()));
}

TEST(EditorSceneLifecycleTest, NewScene_LeavesTheSceneEmpty)
{
	Editor editor(nullptr);
	NewProject(editor);           // a populated document first,
	editor.NewScene();            // ... which this must wipe entirely.

	const Scene& scene = editor.GetScene();
	EXPECT_TRUE(scene.obj_list.empty()) << "every pool feeds obj_list";
	EXPECT_TRUE(scene.cam_list.empty());
	EXPECT_TRUE(scene.mesh_list.empty());
	EXPECT_TRUE(scene.light_list.empty());
	EXPECT_TRUE(scene.env_list.empty());
	EXPECT_TRUE(scene.dLine_list.empty());
	EXPECT_TRUE(scene.dPoints_list.empty());
	EXPECT_TRUE(scene.dMesh_list.empty());

	// An empty document is its own saved baseline, not an unsaved edit.
	EXPECT_FALSE(editor.IsDirty());
	const Camera* cam = editor.GetViewport().GetCamera();
	ASSERT_NE(cam, nullptr)
		<< "A null view camera faults or silently blanks every pass that builds "
		   "a view-projection (ShadowDepthPass in the default graph).";

	// The view camera is the VIEWPORT camera, which is pooled but is not scene
	// content — that is what makes an empty scene a renderable document.
	EXPECT_EQ(cam->GetObjectID(), editor.GetViewport().CameraID());
	EXPECT_TRUE(editor.GetScene().cam_list.empty())
		<< "NewScene() seeds no scene camera; CreateDefaultScene() does.";
	EXPECT_EQ(editor.GetScene().GetActiveCamera(), nullptr);
	EXPECT_EQ(editor.GetScene().ActiveCameraID(), 0);
	EXPECT_NE(cam->GetPosition(), cam->cam_tar);
	EXPECT_GT(cam->cam_w, 0.0f);
	EXPECT_GT(cam->cam_h, 0.0f);
}

// ---------------------------------------------------------------------------
// 3. The invariant survives repeated New — the pool is cleared each time
// ---------------------------------------------------------------------------

TEST(EditorSceneLifecycleTest, RepeatedNewScene_KeepsExactlyOneViewCamera)
{
	Editor editor(nullptr);

	for (int i = 0; i < 3; ++i)
	{
		editor.NewScene();
		// ResourceManager::Clear() drops the viewport camera too; EnsureCamera()
		// has to re-establish it on every New or the viewport goes black.
		ASSERT_NE(editor.GetViewport().GetCamera(), nullptr) << "iteration " << i;
		// A stale camera from the previous scene would show up here as an entry.
		EXPECT_TRUE(editor.GetScene().cam_list.empty()) << "iteration " << i;
	}

	// Same across the composed path, where there IS a scene camera: exactly one,
	// never an accumulation of the previous documents'.
	for (int i = 0; i < 3; ++i)
	{
		NewProject(editor);
		ASSERT_NE(editor.GetViewport().GetCamera(), nullptr) << "iteration " << i;
		EXPECT_EQ(editor.GetScene().cam_list.size(), 1u) << "iteration " << i;
	}
}

// ---------------------------------------------------------------------------
// 4. The camera the default content seeds is usable, not just present
// ---------------------------------------------------------------------------

TEST(EditorSceneLifecycleTest, NewProject_SeededCameraIsRegisteredAndUsable)
{
	Editor editor(nullptr);
	NewProject(editor);

	Scene& scene = editor.GetScene();
	ASSERT_EQ(scene.cam_list.size(), 1u);
	const Camera* cam = scene.cam_list.begin()->second.get();
	ASSERT_NE(cam, nullptr);

	// The seeded scene camera is demo content, left DEACTIVATED: the view comes
	// from the viewport camera until the user activates a scene camera.
	EXPECT_EQ(scene.GetActiveCamera(), nullptr);
	EXPECT_EQ(scene.ActiveCameraID(), 0);
	EXPECT_NE(cam->GetObjectID(), editor.GetViewport().CameraID());
	EXPECT_EQ(editor.GetViewport().GetCamera()->GetObjectID(), editor.GetViewport().CameraID());

	// Registered in obj_list under its own type, so the Outliner and every
	// UID-keyed lookup (selection, delete, serialization) can find it.
	const ObjectID* obj = scene.GetObjectID(cam->GetObjectID());
	ASSERT_NE(obj, nullptr) << "seeded camera missing from obj_list";
	EXPECT_EQ(obj->o_type, ObjectID::GOType::GO_CAM);

	// The passes do not merely read the pointer, they build matrices from it:
	// a degenerate camera (eye == target) yields a non-finite view matrix.
	EXPECT_NE(cam->GetPosition(), cam->cam_tar);
	const glm::mat4 view = cam->GetViewMatrix();
	for (int c = 0; c < 4; ++c)
		for (int r = 0; r < 4; ++r)
			EXPECT_TRUE(std::isfinite(view[c][r])) << "view[" << c << "][" << r << "]";

	// Same for the camera actually in use.
	const glm::mat4 viewView = editor.GetViewport().GetCamera()->GetViewMatrix();
	for (int c = 0; c < 4; ++c)
		for (int r = 0; r < 4; ++r)
			EXPECT_TRUE(std::isfinite(viewView[c][r]));
}

// ---------------------------------------------------------------------------
// 5. New is a fresh DOCUMENT, not an empty one — because the Application
//    composes the two halves, not because NewScene() seeds anything
// ---------------------------------------------------------------------------

TEST(EditorSceneLifecycleTest, NewProject_SeedsVisibleStarterContent)
{
	Editor editor(nullptr);
	NewProject(editor);

	Scene& scene = editor.GetScene();
	// A camera alone renders solid black with an empty outliner, which reads as
	// a crash. File > New builds the same starter content as a first launch.
	EXPECT_FALSE(scene.mesh_list.empty()) << "no mesh: nothing to shade";
	EXPECT_FALSE(scene.light_list.empty()) << "no light: the mesh renders unlit";
	EXPECT_FALSE(scene.env_list.empty()) << "no environment: black background, IBL disabled";
	EXPECT_FALSE(scene.dLine_list.empty()) << "no debug line: the overlay has nothing to draw";
	EXPECT_FALSE(scene.dPoints_list.empty());
	EXPECT_FALSE(scene.dMesh_list.empty());

	// Dirty, because this mutated a scene like any other edit. Whoever means it
	// as a document baseline rebases explicitly (Application::OnProjectNew ->
	// ClearDirty()), so the decision lives with the caller rather than here.
	EXPECT_TRUE(editor.IsDirty());
}

// ---------------------------------------------------------------------------
// 5c. CreateDefaultScene registers one name per seeded kind
// ---------------------------------------------------------------------------

TEST(EditorSceneLifecycleTest, NewProject_SeededContentIsRegisteredByName)
{
	Editor editor(nullptr);
	NewProject(editor);

	const ResourceManager& resources = editor.GetResourceManager();
	const Scene& scene = editor.GetScene();

	ASSERT_EQ(scene.cam_list.size(), 1u);
	EXPECT_EQ(resources.GetByName<Camera>("Camera").get(), scene.cam_list.begin()->second.get())
		<< "the seeded scene camera must answer to \"Camera\"";
	EXPECT_NE(resources.GetByName<Mesh>("Mesh"), nullptr);
	EXPECT_NE(resources.GetByName<Light>("Point Light"), nullptr)
		<< "the starter point light is named by its light type";
	EXPECT_NE(resources.GetByName<Environment>("Environment"), nullptr);

	// The viewport camera owns a different, reserved name - it must not shadow
	// the document camera's "Camera" on a later save/reopen.
	ASSERT_NE(editor.GetViewport().ViewportCamera(), nullptr);
	EXPECT_EQ(resources.GetByName<Camera>("ViewportCamera").get(),
	          editor.GetViewport().ViewportCamera());
	EXPECT_NE(editor.GetViewport().ViewportCamera()->GetObjectID(),
	          scene.cam_list.begin()->first);
	auto line = resources.GetByName<DebugLine>("DebugLine");
	auto line001 = resources.GetByName<DebugLine>("DebugLine.001");
	ASSERT_NE(line, nullptr) << "the solid axis line was not registered";
	ASSERT_NE(line001, nullptr) << "the x-ray axis line reused the bare name";
	EXPECT_NE(line->GetObjectID(), line001->GetObjectID());

	auto points = resources.GetByName<DebugPoints>("DebugPoints");
	auto points001 = resources.GetByName<DebugPoints>("DebugPoints.001");
	ASSERT_NE(points, nullptr) << "the axis-tip points were not registered";
	ASSERT_NE(points001, nullptr) << "the light-cube points reused the bare name";
	EXPECT_NE(points->GetObjectID(), points001->GetObjectID());

	// The Outliner reads o_name, so the unique registry result has to be
	// mirrored back into it - otherwise both rows still say "DebugLine".
	EXPECT_EQ(line->o_name, "DebugLine");
	EXPECT_EQ(line001->o_name, "DebugLine.001");
	EXPECT_EQ(points->o_name, "DebugPoints");
	EXPECT_EQ(points001->o_name, "DebugPoints.001");

	// The Outliner walks the scene pools, so the same strings must be there.
	ASSERT_EQ(scene.dLine_list.size(), 2u);
	ASSERT_EQ(scene.dPoints_list.size(), 2u);
	EXPECT_EQ(scene.dLine_list.at(line->GetObjectID())->o_name, "DebugLine");
	EXPECT_EQ(scene.dLine_list.at(line001->GetObjectID())->o_name, "DebugLine.001");
	EXPECT_EQ(scene.dPoints_list.at(points->GetObjectID())->o_name, "DebugPoints");
	EXPECT_EQ(scene.dPoints_list.at(points001->GetObjectID())->o_name, "DebugPoints.001");
}

// ---------------------------------------------------------------------------
// 5d. The script context carries the live resource lookup
// ---------------------------------------------------------------------------

TEST(EditorSceneLifecycleTest, UpdateScriptContextPublishesTheResourceLookup)
{
	Editor editor(nullptr);
	NewProject(editor);

	ScriptContext ctx;
	editor.UpdateScriptContext(ctx);

	// Without this pointer every name/UID lookup in a script run resolves
	// against nothing, so the pools read as empty.
	EXPECT_EQ(ctx.resources, &editor.GetResourceManager());
	EXPECT_EQ(ctx.scene, &editor.GetScene());
}

// ---------------------------------------------------------------------------
// 6. CreateDefaultScene() is purely additive — it resets nothing
// ---------------------------------------------------------------------------

TEST(EditorSceneLifecycleTest, CreateDefaultScene_AddsToTheCurrentSceneWithoutResetting)
{
	Editor editor(nullptr);
	NewProject(editor);

	const Scene& scene = editor.GetScene();
	const size_t meshes = scene.mesh_list.size();
	const size_t lights = scene.light_list.size();
	const size_t objects = scene.obj_list.size();
	const int    viewportCam = editor.GetViewport().CameraID();
	ASSERT_GT(meshes, 0u);

	// A second call layers a second copy on top. This is the contract that makes
	// the Application's two-step New correct: the reset is NewScene()'s job and
	// nobody else's, so this must not quietly wipe what is already there.
	editor.CreateDefaultScene(kObj);

	EXPECT_EQ(scene.mesh_list.size(), meshes * 2);
	EXPECT_EQ(scene.light_list.size(), lights * 2);
	EXPECT_EQ(scene.obj_list.size(), objects * 2);
	// And the viewport camera is untouched: only NewScene() re-mints it.
	EXPECT_EQ(editor.GetViewport().CameraID(), viewportCam);
}

// ---------------------------------------------------------------------------
// 8. The camera New seeds is framed for the viewport, not for 1x1
// ---------------------------------------------------------------------------

TEST(EditorSceneLifecycleTest, NewProject_SeededCameraAdoptsTheViewportExtent)
{
	// EditorViewport::HandleResize is the only place the viewport extent enters the
	// application at all, and it arrives long before File > New. A freshly created
	// Camera defaults to cam_w = cam_h = 1, i.e. a square 1:1 projection, so a New
	// on a 16:9 window used to render the scene horizontally squashed until the
	// next resize happened to poke the camera. HandleResize caches the extent
	// unconditionally, and EnsureCamera frames the viewport camera with it as soon
	// as that camera exists.
	constexpr uint32_t kW = 1280;
	constexpr uint32_t kH = 720;

	Editor editor(nullptr);
	editor.GetViewport().HandleResize({kW, kH}, {kW, kH});  // window shown / resized
	NewProject(editor);                       // ... then File > New

	const Camera* cam = editor.GetViewport().GetCamera();
	ASSERT_NE(cam, nullptr);
	EXPECT_FLOAT_EQ(cam->cam_w, static_cast<float>(kW));
	EXPECT_FLOAT_EQ(cam->cam_h, static_cast<float>(kH));

	// The DEACTIVATED scene camera is deliberately left at its own defaults: only
	// the camera the frame renders through is framed. A scene camera picks the
	// extent up when it becomes active, through the editor::event::CameraResizeRequested the Editor
	// publishes for the newly active camera.
	ASSERT_EQ(editor.GetScene().cam_list.size(), 1u);
	EXPECT_EQ(editor.GetScene().GetActiveCamera(), nullptr);

	// The same holds for a bare new scene, where the viewport camera is the only one.
	editor.NewScene();
	ASSERT_NE(editor.GetViewport().GetCamera(), nullptr);
	EXPECT_FLOAT_EQ(editor.GetViewport().GetCamera()->cam_w, static_cast<float>(kW));
	EXPECT_FLOAT_EQ(editor.GetViewport().GetCamera()->cam_h, static_cast<float>(kH));
}
