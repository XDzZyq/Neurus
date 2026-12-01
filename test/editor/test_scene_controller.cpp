/**
 * @file test_scene_controller.cpp
 * @brief Scene document: selection and membership through SceneController.
 *
 * Object property writes are covered by test_object_controller.cpp - they
 * resolve through the resource pool, not the scene.
 */

#include <gtest/gtest.h>

#include <memory>
#include <string>

#include "editor/controllers/SceneController.hpp"
#include "editor/Editor.hpp"
#include "editor/RenderManager.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/EventBus.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/events/EditorEvents.hpp"
#include "editor/operations/OperationManager.hpp"
#include "editor/Input.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/data/ImageData.hpp"
#include "asset/data/MeshData.hpp"
#include "scene/Camera.hpp"
#include "scene/Environment.hpp"
#include "scene/Light.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "scene/ObjectID.hpp"
#include "core/RenderConfig.hpp"

using namespace neurus;

class SceneControllerTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		m_controller.Init(m_ctx);

		// Pooled, like every object the app creates: membership events resolve the
		// UID through ctx.resources, so a non-pooled object would be invisible to
		// the add/delete flow.
		m_camera = m_resources.Load<Camera>();
		m_mesh   = m_resources.Load<Mesh>();
		m_light  = m_resources.Load<Light>(POINTLIGHT, 10.0f, glm::vec3(1.0f));
		m_scene.UseCamera(m_camera);
		m_scene.ActivateCamera(m_camera->GetObjectID());
		m_scene.UseMesh(m_mesh);
		m_scene.UseLight(m_light);
	}

	void Process() { m_eventBus.Process(); }

	EventQueue m_eventBus;
	Scene m_scene;
	OperationManager m_operations{ m_eventBus };
	ResourceManager m_resources;
	RenderConfig m_config;
	ControllerContext m_ctx{ m_eventBus, m_resources, m_operations,
	                         [this]() { return &m_scene; },
	                         [this]() { return &m_config; } };
	SceneController m_controller;
	std::shared_ptr<Camera> m_camera;
	std::shared_ptr<Mesh> m_mesh;
	std::shared_ptr<Light> m_light;
};

// --- Selection -------------------------------------------------------------

TEST_F(SceneControllerTest, ObjectDeselected_RemovesFromSelection)
{
	m_scene.selections.Select(m_mesh.get(), false);
	m_eventBus.Enqueue(editor::intent::DeselectObject{m_mesh->GetObjectID()});
	Process();
	EXPECT_FALSE(m_scene.selections.IsSelected(m_mesh.get()));
}

// --- Dirty / reset semantics ----------------------------------------------

TEST_F(SceneControllerTest, Selection_DoesNotEmitSceneModified)
{
	int modified = 0;
	m_eventBus.Subscribe<editor::event::SceneModified>([&](const editor::event::SceneModified&) { modified++; });
	m_eventBus.Enqueue(editor::intent::SelectObject{m_mesh->GetObjectID(), 0});
	Process();
	EXPECT_EQ(modified, 0);
	m_eventBus.Enqueue(editor::intent::SelectObject{0, 0});
	Process();
	EXPECT_EQ(m_scene.selections.GetSelectionCount(), 0u);
	EXPECT_EQ(modified, 0);
}

// --- Scene membership (Add / Delete) --------------------------------------

/** @brief Loads a mesh into the pool and returns its UID. */
int LoadPooledMesh(ResourceManager& resources)
{
	auto meshData = resources.Load<MeshData>();
	auto mesh = resources.Load<Mesh>(meshData);
	return mesh->GetObjectID();
}

TEST_F(SceneControllerTest, SceneObjectAdd_RegistersSelectsAndRecordsOp)
{
	const int uid = LoadPooledMesh(m_resources);

	m_eventBus.Enqueue(editor::event::SceneObjectAddRequested{uid});
	Process();

	EXPECT_EQ(m_scene.mesh_list.count(uid), 1u);
	EXPECT_NE(m_scene.GetObjectID(uid), nullptr);
	EXPECT_TRUE(m_scene.selections.IsSelected(m_scene.GetObjectID(uid)));
	EXPECT_EQ(m_scene.selections.GetActiveObject(), m_scene.GetObjectID(uid));
	EXPECT_TRUE(m_operations.CanUndo());

	const auto mesh = m_resources.Get<Mesh>(uid);
	ASSERT_TRUE(mesh);
	const auto name = mesh->o_name;
	ASSERT_FALSE(name.empty());
	EXPECT_EQ(m_resources.GetByName<Mesh>(name), mesh);

	// Undo: object removed, selection restored to the pre-add (empty) set.
	m_operations.Undo();
	EXPECT_EQ(m_resources.Get<Mesh>(uid), mesh);
	EXPECT_EQ(mesh->GetObjectID(), uid);
	EXPECT_EQ(m_scene.mesh_list.count(uid), 0u);
	EXPECT_EQ(m_scene.selections.GetSelectionCount(), 0u);

	// Redo: object re-registered (from the pool - no reload) + re-selected.
	m_operations.Redo();
	EXPECT_EQ(m_scene.mesh_list.count(uid), 1u);
	EXPECT_TRUE(m_scene.selections.IsSelected(m_scene.GetObjectID(uid)));
	EXPECT_EQ(mesh->o_name, name);
	EXPECT_EQ(m_resources.GetByName<Mesh>(name), mesh);
	m_eventBus.Enqueue(editor::event::SceneObjectAddRequested{uid});
	Process();
	EXPECT_EQ(m_scene.mesh_list.count(uid), 1u);
}

TEST_F(SceneControllerTest, SceneObjectAdd_StaleUid_NoOp)
{
	const int uid = LoadPooledMesh(m_resources);
	m_resources.Remove(uid); // resource no longer pooled

	m_eventBus.Enqueue(editor::event::SceneObjectAddRequested{uid});
	Process();
	EXPECT_EQ(m_scene.mesh_list.count(uid), 0u);
	EXPECT_FALSE(m_operations.CanUndo());
}

TEST_F(SceneControllerTest, DeleteObjects_MultiSelection_RemovesAllAndRestores)
{
	const int uidA = LoadPooledMesh(m_resources);
	const int uidB = LoadPooledMesh(m_resources);
	m_eventBus.Enqueue(editor::event::SceneObjectAddRequested{uidA});
	m_eventBus.Enqueue(editor::event::SceneObjectAddRequested{uidB});
	Process(); // both added; B selected last

	// Multi-select both (shift-add semantics).
	m_scene.selections.Select(m_scene.GetObjectID(uidA), true);

	m_eventBus.Enqueue(editor::intent::DeleteObjects{{uidA, uidB}});
	Process();

	EXPECT_EQ(m_scene.mesh_list.count(uidA), 0u);
	EXPECT_EQ(m_scene.mesh_list.count(uidB), 0u);
	EXPECT_EQ(m_scene.selections.GetSelectionCount(), 0u);

	m_operations.Undo();
	EXPECT_EQ(m_scene.mesh_list.count(uidA), 1u);
	EXPECT_EQ(m_scene.mesh_list.count(uidB), 1u);
	EXPECT_EQ(m_scene.selections.GetSelectionCount(), 2u);

	m_operations.Redo();
	// Only the fixture mesh (registered in SetUp) remains.
	EXPECT_EQ(m_scene.mesh_list.size(), 1u);
	EXPECT_EQ(m_scene.mesh_list.count(uidA), 0u);
	EXPECT_EQ(m_scene.mesh_list.count(uidB), 0u);
	EXPECT_EQ(m_scene.selections.GetSelectionCount(), 0u);
}

/**
 * @test Deleting the scene's only camera is allowed. There is no last-camera
 *       guard: a camera-less scene is a legal document, because the viewport
 *       looks through the viewport's own camera unless a scene camera is
 *       activated. The deletion is one undoable entry like any other, and the
 *       stale activation resolves to nullptr rather than to a dangling camera.
 */
TEST_F(SceneControllerTest, DeleteObjects_LastCamera_Allowed)
{
	m_scene.selections.Select(m_camera.get(), false);
	m_eventBus.Enqueue(editor::intent::DeleteObjects{{m_camera->GetObjectID()}});
	Process();

	EXPECT_EQ(m_scene.cam_list.count(m_camera->GetObjectID()), 0u);
	EXPECT_TRUE(m_scene.cam_list.empty());
	EXPECT_EQ(m_scene.GetActiveCamera(), nullptr);
	EXPECT_TRUE(m_operations.CanUndo());

	// Undo re-adds the camera, which re-validates the untouched activation uid.
	m_operations.Undo();
	Process();
	EXPECT_EQ(m_scene.cam_list.count(m_camera->GetObjectID()), 1u);
	EXPECT_EQ(m_scene.GetActiveCamera(), m_camera.get());
}

TEST_F(SceneControllerTest, DeleteObjects_EmptyList_NoOp)
{
	m_eventBus.Enqueue(editor::intent::DeleteObjects{});
	Process();
	EXPECT_FALSE(m_operations.CanUndo());
}

TEST_F(SceneControllerTest, SceneObjectAdd_Light_EnqueuesLightingRebuild)
{
	bool rebuilt = false;
	m_eventBus.Subscribe<editor::event::LightingInvalidated>([&](const editor::event::LightingInvalidated&) { rebuilt = true; });

	auto light = m_resources.Load<Light>(POINTLIGHT, 10.0f, glm::vec3(1.0f));
	m_eventBus.Enqueue(editor::event::SceneObjectAddRequested{light->GetObjectID()});
	Process();
	EXPECT_TRUE(rebuilt);
	EXPECT_EQ(m_scene.light_list.count(light->GetObjectID()), 1u);
	rebuilt = false;
	m_eventBus.Enqueue(editor::intent::DeleteObjects{{light->GetObjectID()}});
	Process();
	EXPECT_TRUE(rebuilt);
	EXPECT_EQ(m_scene.light_list.count(light->GetObjectID()), 0u);
}

// --- Scene-scoped GPU upload on demand (editor::event::SceneObjectGpuUploadRequested) ------

TEST_F(SceneControllerTest, SceneAddRequestsUploadsOnlyForGpuBackedObjectTypes)
{
	int uploadedUid = 0;
	m_eventBus.Subscribe<editor::event::SceneObjectGpuUploadRequested>([&](const auto& event) { uploadedUid = event.objectUid; });

	const auto mesh = m_resources.Load<Mesh>(m_resources.Load<MeshData>());
	const auto light = m_resources.Load<Light>(POINTLIGHT, 10.0f, glm::vec3(1.0f));
	const auto env = m_resources.Load<Environment>(m_resources.Load<ImageData>(""));
	const auto camera = m_resources.Load<Camera>();
	for (const int uid : { mesh->GetObjectID(), light->GetObjectID(), env->GetObjectID(), camera->GetObjectID() })
	{
		SCOPED_TRACE(uid);
		uploadedUid = 0;
		m_eventBus.Enqueue(editor::event::SceneObjectAddRequested{uid});
		Process();
		EXPECT_EQ(uploadedUid, uid == camera->GetObjectID() ? 0 : uid);
		EXPECT_NE(m_scene.GetObjectID(uid), nullptr);
	}
}

TEST_F(SceneControllerTest, GraphAndObjectSelectionSwitchAtomicallyAndPreserveGraphRevision)
{
	Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto mesh = editor.GetResourceManager().Load<Mesh>();
	editor.GetScene().UseMesh(mesh);
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	auto& graph = *editor.GetRenderManager().GraphData();
	events.Emit(editor::intent::SelectObject{mesh->GetObjectID(), 0});
	const auto revision = editor.GetRenderGraphView().revision;
	const auto hash = graph.Hash();
	const auto view = editor.GetRenderGraphView();
	editor.OnUIEvent(editor::intent::SelectGraphDocumentNode{{view.projectEpoch, graph.GetObjectID(), view.revision}, "fxaa"});
	editor.Edit();
	EXPECT_EQ(graph.selections.GetActiveObject(), "fxaa");
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
	EXPECT_EQ(editor.GetRenderGraphView().revision, revision);
	EXPECT_EQ(graph.Hash(), hash);
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetScene().selections.GetActiveObject(), mesh.get());
	EXPECT_EQ(graph.selections.GetSelectionCount(), 0u);
	editor.GetOperations().Redo();
	EXPECT_EQ(graph.selections.GetActiveObject(), "fxaa");
	events.Emit(editor::intent::SelectObject{mesh->GetObjectID(), 0});
	EXPECT_EQ(graph.selections.GetSelectionCount(), 0u);
	editor.GetOperations().Undo();
	EXPECT_EQ(graph.selections.GetActiveObject(), "fxaa");
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
}

TEST_F(SceneControllerTest, GraphSelectionFollowsRealRenameAndRemovalUndo)
{
	Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	auto& graph = *editor.GetRenderManager().GraphData();
	events.Emit(editor::event::GraphNodeSelectionRequested{graph.GetObjectID(), "fxaa"});
	events.Emit(editor::intent::RenameRenderGraphNode{"fxaa", "antialias"});
	EXPECT_EQ(graph.selections.GetActiveObject(), "antialias");
	editor.GetOperations().Undo();
	EXPECT_EQ(graph.selections.GetActiveObject(), "fxaa");
	events.Emit(editor::intent::ConnectRenderGraph{{"compose", "outputComposed"}, {"", "color"}});
	events.Emit(editor::intent::RemoveRenderGraphNode{"fxaa"});
	EXPECT_EQ(graph.selections.GetSelectionCount(), 0u);
	editor.GetOperations().Undo();
	EXPECT_EQ(graph.selections.GetActiveObject(), "fxaa");
}

TEST_F(SceneControllerTest, UndoDeletingAnUnselectedMeshRestoresTheGraphSelection)
{
	Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto mesh = editor.GetResourceManager().Load<Mesh>();
	editor.GetScene().UseMesh(mesh);
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	auto& graph = *editor.GetRenderManager().GraphData();
	events.Emit(editor::event::GraphNodeSelectionRequested{graph.GetObjectID(), "compose"});
	ASSERT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
	events.Emit(editor::intent::DeleteObjects{{mesh->GetObjectID()}});
	EXPECT_EQ(editor.GetScene().GetObjectID(mesh->GetObjectID()), nullptr);
	EXPECT_EQ(graph.selections.GetActiveObject(), "compose");
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetScene().GetObjectID(mesh->GetObjectID()), mesh.get());
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
	EXPECT_EQ(graph.selections.GetActiveObject(), "compose");
	editor.GetOperations().Redo();
	EXPECT_EQ(editor.GetScene().GetObjectID(mesh->GetObjectID()), nullptr);
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
	EXPECT_EQ(graph.selections.GetActiveObject(), "compose");
}
