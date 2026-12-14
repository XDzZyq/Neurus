/**
 * @file test_project_roundtrip.cpp
 * @brief Roundtrip serialization tests for Project Save -> Load.
 *
 * Verifies that Project::Save() followed by Project::Load() preserves
 * all scene data (cameras, meshes, lights) with exact parameter matching.
 *
 * The project now stores the ResourceManager pool FIRST (real objects,
 * polymorphically), then the Scene's ID references, which SceneComponent
 * resolves against the pool after load. These tests drive the same
 * component ordering as Application::BuildProject.
 *
 * Tests create bare Scene+RenderConfig+ResourceManager objects, register
 * them with a Project serializer via ResourceComponent/SceneComponent/
 * ConfigComponent, then Save/Load through the Project.
 *
 * TDD: RED (test written first) -> GREEN (implementation verified).
 * All tests are pure CPU -- no GPU required.
 */

#include <gtest/gtest.h>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>

#include "asset/Project.hpp"
#include "asset/AssetStore.hpp"
#include "app/ApplicationCore.hpp"
#include "asset/data/ImageData.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "core/Log.hpp"
#include "editor/Editor.hpp"
#include "editor/RenderManager.hpp"
#include "editor/events/ExportEvents.hpp"
#include "editor/events/GraphEvents.hpp"
#include "render_api/RenderRequestSink.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/RenderShader.hpp"
#include "asset/components/SceneComponent.hpp"
#include "asset/components/ResourceComponent.hpp"
#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "asset/components/ConfigComponent.hpp"
#include "asset/data/MeshData.hpp"
#include "asset/ResourceManager.hpp"
#include "core/RenderConfig.hpp"
#include "scene/Camera.hpp"
#include "scene/Light.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"

using namespace neurus;

// -----------------------------------------------------------------------
// RAII project output directory
// -----------------------------------------------------------------------

namespace
{
// Keep document arguments relative and sibling saves in the same directory.
// Only a successful exclusive create grants ownership of the whole tree.
class ProjectOutputs
{
public:
	ProjectOutputs()
	{
		const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
		for (int attempt = 0; attempt < 100; ++attempt)
		{
			root = std::filesystem::current_path() /
				("project-roundtrip-" + std::to_string(stamp) + "-" + std::to_string(attempt));
			if (std::filesystem::create_directory(root)) return;
		}
		throw std::runtime_error("Could not reserve a project roundtrip directory");
	}
	ProjectOutputs(const ProjectOutputs&) = delete;
	ProjectOutputs& operator=(const ProjectOutputs&) = delete;
	~ProjectOutputs()
	{
		std::error_code error;
		std::filesystem::remove_all(root, error);
	}
	std::string File(const char* name) const { return (root.filename() / name).generic_string(); }

private:
	std::filesystem::path root;
};
} // namespace

// -----------------------------------------------------------------------
// Helpers
// -----------------------------------------------------------------------

/**
 * @brief Creates a Project serializer with ResourceComponent + SceneComponent
 *        + ConfigComponent bound (mirrors Application::BuildProject ordering).
 *
 * @param scene     Scene object to serialize.
 * @param config    RenderConfig object to serialize.
 * @param resources ResourceManager pool (registered first).
 * @return Initialised project::Project ready for Save/Load.
 */
static project::Project MakeProject(Scene& scene, std::shared_ptr<RenderConfig>& config, ResourceManager& resources)
{
	project::Project p;
	p.Register<project::ResourceComponent>(resources);
	p.Register<project::SceneComponent>(scene, resources);
	p.Register<project::ConfigComponent>(config);
	return p;
}

// -----------------------------------------------------------------------
// Roundtrip: Empty Scene
// -----------------------------------------------------------------------

/**
 * @test Save an empty project, load it back -- it stays empty. Nothing is
 *       injected to make it renderable: a camera-less scene is legal, because
 *       the viewport looks through the viewport's own camera unless the scene
 *       names an activated one.
 */
TEST(ProjectRoundtrip, EmptyScene)
{
	const ProjectOutputs outputs;
	const auto path = outputs.File("test_rt_empty.neurus.json");
	{
		Scene scene;
		auto config = std::make_shared<RenderConfig>();
		ResourceManager resources;
		auto p = MakeProject(scene, config, resources);
		p.Save(path);
	}
	Scene loadedScene;
	auto loadedConfig = std::make_shared<RenderConfig>();
	ResourceManager loadedResources;
	{
		auto p = MakeProject(loadedScene, loadedConfig, loadedResources);
		p.Load(path);
	}
	EXPECT_TRUE(loadedScene.cam_list.empty());
	EXPECT_EQ(loadedScene.GetActiveCamera(), nullptr);
	EXPECT_EQ(loadedScene.ActiveCameraID(), 0);
	EXPECT_TRUE(loadedScene.mesh_list.empty());
	EXPECT_TRUE(loadedScene.light_list.empty());
	EXPECT_TRUE(loadedScene.sprite_list.empty());
	EXPECT_TRUE(loadedScene.dLine_list.empty());
	EXPECT_TRUE(loadedScene.dPoints_list.empty());
}

// -----------------------------------------------------------------------
// Roundtrip: Full Scene (camera + mesh + light)
// -----------------------------------------------------------------------

/**
 * @test Create a full scene with camera, mesh, and light. Save, load --
 *       all three objects present with correct parameters.
 */
TEST(ProjectRoundtrip, FullScene)
{
	const ProjectOutputs outputs;
	const auto path = outputs.File("test_rt_full.neurus.json");
	int meshDataId = 0;
	{
		Scene scene;
		auto config = std::make_shared<RenderConfig>();
		ResourceManager resources;

		// Camera
		auto camera = resources.Load<Camera>();
		camera->SetPosition(glm::vec3(0.0f, 10.0f, 3.0f));
		camera->cam_tar = glm::vec3(0.0f, 0.0f, 1.0f);
		camera->cam_pers = 45.0f;
		camera->cam_near = 0.1f;
		camera->cam_far = 100.0f;
		scene.UseCamera(camera);
		scene.ActivateCamera(camera->GetObjectID());

		// Mesh
		auto meshData = resources.Load<MeshData>("res/obj/sphere.obj");
		meshDataId = meshData->GetObjectID();
		auto mesh = resources.Load<Mesh>(meshData);
		mesh->using_shadow = false;
		mesh->using_sdf = false;
		mesh->o_name = "TestSphere";
		mesh->SetPosition(glm::vec3(1.0f, 0.0f, 0.0f));
		scene.UseMesh(mesh);

		// Light
		auto light = resources.Load<Light>(POINTLIGHT, 20.0f, glm::vec3(0.2f, 0.5f, 1.0f));
		light->SetPosition(glm::vec3(-2.0f, 0.0f, 5.0f));
		light->SetRadius(0.1f);
		scene.UseLight(light);

		auto p = MakeProject(scene, config, resources);
		p.Save(path);
	}
	Scene loadedScene;
	auto loadedConfig = std::make_shared<RenderConfig>();
	ResourceManager loadedResources;
	{
		auto p = MakeProject(loadedScene, loadedConfig, loadedResources);
		p.Load(path);
	}

	// Pool sizes
	ASSERT_EQ(loadedScene.cam_list.size(), 1u);
	ASSERT_EQ(loadedScene.mesh_list.size(), 1u);
	ASSERT_EQ(loadedScene.light_list.size(), 1u);

	// --- Camera validation ---
	auto* loadedCam = loadedScene.cam_list.begin()->second.get();
	ASSERT_NE(loadedCam, nullptr);
	EXPECT_EQ(loadedCam->GetPosition(), glm::vec3(0.0f, 10.0f, 3.0f));
	EXPECT_EQ(loadedCam->cam_tar, glm::vec3(0.0f, 0.0f, 1.0f));
	EXPECT_FLOAT_EQ(loadedCam->cam_pers, 45.0f);
	EXPECT_FLOAT_EQ(loadedCam->cam_near, 0.1f);
	EXPECT_FLOAT_EQ(loadedCam->cam_far, 100.0f);
	EXPECT_EQ(loadedCam->o_type, ObjectID::GOType::GO_CAM);

	// --- Mesh validation ---
	auto* loadedMesh = loadedScene.mesh_list.begin()->second.get();
	ASSERT_NE(loadedMesh, nullptr);
	EXPECT_EQ(loadedMesh->o_mesh.id(), meshDataId);
	EXPECT_NE(meshDataId, 0);
	EXPECT_FALSE(loadedMesh->using_shadow);
	EXPECT_FALSE(loadedMesh->using_sdf);
	EXPECT_EQ(loadedMesh->o_name, "TestSphere");
	ASSERT_NE(loadedMesh->o_mesh.shared(), nullptr);
	EXPECT_EQ(loadedMesh->o_mesh->GetObjectID(), meshDataId);
	EXPECT_GT(loadedMesh->o_mesh->GetVertexCount(), 0u);
	EXPECT_EQ(loadedMesh->GetPosition(), glm::vec3(1.0f, 0.0f, 0.0f));
	EXPECT_EQ(loadedMesh->o_type, ObjectID::GOType::GO_MESH);

	// --- Light validation ---
	auto* loadedLight = loadedScene.light_list.begin()->second.get();
	ASSERT_NE(loadedLight, nullptr);
	EXPECT_EQ(loadedLight->light_type, POINTLIGHT);
	EXPECT_FLOAT_EQ(loadedLight->light_power, 20.0f);
	EXPECT_EQ(loadedLight->light_color, glm::vec3(0.2f, 0.5f, 1.0f));
	EXPECT_FLOAT_EQ(loadedLight->light_radius, 0.1f);
	EXPECT_EQ(loadedLight->GetPosition(), glm::vec3(-2.0f, 0.0f, 5.0f));
	EXPECT_EQ(loadedLight->o_type, ObjectID::GOType::GO_LIGHT);

	EXPECT_EQ(loadedScene.selections.GetSelectionCount(), 0u);
	EXPECT_EQ(loadedScene.selections.GetActiveObject(), nullptr);
}

// -----------------------------------------------------------------------
// Roundtrip: Selection state
// -----------------------------------------------------------------------

/**
 * @test Selection (stored as pointers, persisted as UIDs) survives a
 *       save/load roundtrip: selected set and active object are restored
 *       against the reloaded objects by UID.
 */
TEST(ProjectRoundtrip, SelectionState)
{
	const ProjectOutputs outputs;
	const auto path = outputs.File("test_rt_selection.neurus.json");
	int meshUid = 0;
	int lightUid = 0;
	{
		Scene scene;
		auto config = std::make_shared<RenderConfig>();
		ResourceManager resources;

		auto meshData = resources.Load<MeshData>("res/obj/sphere.obj");
		auto mesh = resources.Load<Mesh>(meshData);
		scene.UseMesh(mesh);
		meshUid = mesh->GetObjectID();

		auto light = resources.Load<Light>(POINTLIGHT, 5.0f, glm::vec3(1.0f));
		scene.UseLight(light);
		lightUid = light->GetObjectID();

		// Select mesh (replace), then add light — light becomes active.
		scene.selections.Select(mesh.get(), false);
		scene.selections.Select(light.get(), true);

		auto p = MakeProject(scene, config, resources);
		p.Save(path);
	}
	Scene loadedScene;
	auto loadedConfig = std::make_shared<RenderConfig>();
	ResourceManager loadedResources;
	{
		auto p = MakeProject(loadedScene, loadedConfig, loadedResources);
		p.Load(path);
	}

	// Both objects selected, light is active.
	EXPECT_EQ(loadedScene.selections.GetSelectionCount(), 2u);

	const ObjectID* loadedMesh = loadedScene.GetObjectID(meshUid);
	const ObjectID* loadedLight = loadedScene.GetObjectID(lightUid);
	ASSERT_NE(loadedMesh, nullptr);
	ASSERT_NE(loadedLight, nullptr);
	EXPECT_TRUE(loadedScene.selections.IsSelected(loadedMesh));
	EXPECT_TRUE(loadedScene.selections.IsSelected(loadedLight));

	const ObjectID* active = loadedScene.selections.GetActiveObject();
	ASSERT_NE(active, nullptr);
	EXPECT_EQ(active->GetObjectID(), lightUid);
}

namespace {

class ProjectOpenSink final : public render::RenderRequestSink
{
public:
	void Post(render::RenderRequest&& request) override
	{
		if (auto* compile = std::get_if<render::CompileRenderGraphRequest>(&request))
			publishedGraph = compile->graph;
	}

	std::shared_ptr<const RenderGraphData> publishedGraph;
};

// The Debug log records successful reads/decodes and individual shaderc calls.
// Distinct paths and a unique shader name identify the fixture's resources even
// if the editor loads additional resources of its own.
#if defined(_DEBUG) || !defined(NDEBUG)
void ExpectContentLoads(uint64_t since, const char* phase, const std::array<int, 4>& expected)
{
	struct Probe { const char* property; const char* prefix; const char* resource; };
	const std::array<Probe, 4> probes{{
		{"shared_obj", "[MeshData] loaded '", "sphere.obj"},
		{"unused_obj", "[MeshData] loaded '", "monkey.obj"},
		{"unused_image", "[ImageData] Loaded LDR: ", "rough.png"},
		{"inactive_shader", "[ShaderCompiler] Compiling ", "BaselineInactiveCompose"},
	}};
	std::array<int, 4> counts{};
	const auto& log = LogBuffer::instance();
	const auto end = log.HeadSeq();
	for (auto seq = since + 1; seq <= end; ++seq)
	{
		LogEntry entry;
		ASSERT_TRUE(log.BySeq(seq, entry)) << "Missing log entry during " << phase;
		for (size_t i = 0; i < probes.size(); ++i)
		{
			if (entry.message.starts_with(probes[i].prefix)
			    && entry.message.find(probes[i].resource) != std::string::npos)
				++counts[i];
		}
	}
	for (size_t i = 0; i < counts.size(); ++i)
	{
		const auto property = std::string(phase) + "_" + probes[i].property;
		testing::Test::RecordProperty(property, counts[i]);
		EXPECT_EQ(counts[i], expected[i]) << property;
	}
}
#endif

} // namespace

TEST(ProjectRoundtrip, IndexRestoresPlainUidAlongsideNamedDerivedTypes)
{
	ResourceManager source;
	auto plain = source.Load<UID>();
	auto camera = source.Load<Camera>();
	std::ostringstream serialized;
	{
		cereal::JSONOutputArchive archive(serialized);
		project::ResourceComponent(source).Save(archive);
	}

	ResourceManager restored;
	project::ResourceComponent(restored).LoadJson(serialized.str());
	ASSERT_EQ(restored.Size(), 2u);
	const auto base = restored.Get(plain->GetObjectID());
	ASSERT_TRUE(base);
	const UID& object = *base;
	EXPECT_TRUE(typeid(object) == typeid(UID));
	const auto named = restored.GetByName<Camera>(camera->o_name);
	ASSERT_TRUE(named);
	EXPECT_EQ(named->GetObjectID(), camera->GetObjectID());
	EXPECT_EQ(restored.NextId(), source.NextId());

}

TEST(ProjectRoundtrip, ApplicationCorePersistsEditorExportsAndTheirHistory)
{
	const ProjectOutputs outputs;
	const auto exportedFile = outputs.File("exported.neurus.json");
	const auto absentFile = outputs.File("without_exports.neurus.json");
	ApplicationCore app;
	std::string layout, error;
	Editor writer(nullptr, app.RenderDefaults());
	writer.Initialize();
	writer.NewScene();
	auto& events = writer.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	const auto& graph = writer.GetRenderGraph();
	const int composeUid = graph.NodeUid(*graph.FindNode("compose"));
	const int fxaaUid = graph.NodeUid(*graph.FindNode("fxaa"));
	events.Emit(editor::intent::MarkExport{composeUid, "public_compose", &error});
	ASSERT_TRUE(error.empty()) << error;
	events.Emit(editor::intent::RetargetExport{"public_compose", fxaaUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	writer.GetOperations().Undo(); // Save an export with a pending retarget redo.
	ASSERT_EQ(writer.GetExportState().entries.size(), 1u);
	EXPECT_EQ(writer.GetExportState().entries.front().uid, composeUid);
	ASSERT_TRUE(app.SaveProject(exportedFile, writer, layout, error)) << error;
	{
		std::ifstream input(exportedFile);
		const std::string contents((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
		EXPECT_NE(contents.find("proj_exports"), std::string::npos);
	}

	Editor reader(nullptr, app.RenderDefaults());
	reader.Initialize();
	ASSERT_TRUE(app.LoadProject(exportedFile, reader, layout, error)) << error;
	ASSERT_EQ(reader.GetExportState().entries.size(), 1u);
	EXPECT_EQ(reader.GetExportState().entries.front().id, "public_compose");
	EXPECT_EQ(reader.GetExportState().entries.front().uid, composeUid);
	EXPECT_EQ(reader.GetExportState().entries.front().type,
	          reader.GetResourceManager().RegisteredTypeName(composeUid));
	ASSERT_TRUE(reader.GetOperations().CanRedo());
	reader.GetOperations().Redo();
	ASSERT_EQ(reader.GetExportState().entries.size(), 1u);
	EXPECT_EQ(reader.GetExportState().entries.front().uid, fxaaUid);
	reader.GetOperations().Undo();
	ASSERT_EQ(reader.GetExportState().entries.size(), 1u);
	EXPECT_EQ(reader.GetExportState().entries.front().uid, composeUid);
	reader.GetOperations().Undo(); // The public mark survives project history persistence too.
	EXPECT_TRUE(reader.GetExportState().entries.empty());
	reader.GetOperations().Redo();
	ASSERT_EQ(reader.GetExportState().entries.size(), 1u);
	EXPECT_EQ(reader.GetExportState().entries.front().uid, composeUid);

	reader.NewScene();
	EXPECT_TRUE(reader.GetExportState().entries.empty());
	ASSERT_TRUE(app.LoadProject(exportedFile, reader, layout, error)) << error;
	ASSERT_EQ(reader.GetExportState().entries.size(), 1u);
	EXPECT_EQ(reader.GetExportState().entries.front().uid, composeUid);
	Editor noExports(nullptr, app.RenderDefaults());
	noExports.Initialize();
	noExports.NewScene();
	ASSERT_TRUE(app.SaveProject(absentFile, noExports, layout, error)) << error;
	{
		std::ifstream input(absentFile);
		const std::string contents((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
		EXPECT_EQ(contents.find("proj_exports"), std::string::npos);
	}
	ASSERT_TRUE(app.LoadProject(absentFile, reader, layout, error)) << error;
	EXPECT_TRUE(reader.GetExportState().entries.empty());
}

TEST(ProjectRoundtrip, NestedDocumentUsesSameAssetForApplicationAndLibraryOpen)
{
	namespace fs = std::filesystem;
	const auto package = AssetStore::CreateTransient();
	const auto directory = package.Root() / "documents";
	ASSERT_TRUE(fs::create_directory(directory));
	const auto document = directory / "scene.json";
	const std::string triangle = "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
	std::ofstream(directory / "model.obj") << triangle;
	std::ofstream(package.Root() / "model.obj") << triangle << "v 1 1 0\nf 2 4 3\n";
	ApplicationCore app;
	std::string layout, error;
	int id;
	{
		Editor writer(nullptr, app.RenderDefaults());
		writer.NewScene();
		auto& pool = writer.GetResourceManager();
		const auto model = pool.Load<MeshData>(AssetStore::Open(directory).Bind("model.obj"));
		id = model->GetObjectID();
		ASSERT_TRUE(app.SaveProject(document, writer, layout, error)) << error;
	}
	const auto check = [id](const ResourceManager& pool)
	{
		const auto model = pool.Get<MeshData>(id);
		ASSERT_TRUE(model);
		EXPECT_EQ(model->GetPath(), "model.obj");
		EXPECT_EQ(model->GetVertexCount(), 3u);
	};
	// File Open and session commands converge at ApplicationCore::LoadProject.
	Editor reader(nullptr, app.RenderDefaults());
	ASSERT_TRUE(app.LoadProject(document, reader, layout, error)) << error;
	check(reader.GetResourceManager());
	const auto utf8 = document.generic_u8string();
	for (const AssetPath path : {AssetPath(std::string(utf8.begin(), utf8.end())),
	                             package.Bind("documents/scene.json")})
	{
		ResourceManager resources;
		project::Project project;
		project.Register<project::ResourceComponent>(resources);
		project.Load(path);
		check(resources);
	}
}

TEST(ProjectRoundtrip, MixedPoolContentLoads)
{
	const ProjectOutputs outputs;
	const auto projectFile = outputs.File("test_mixed_pool.neurus.json");
	const auto savedCopy = outputs.File("test_mixed_pool_saved.neurus.json");
	ApplicationCore app;
	Editor writer(nullptr, app.RenderDefaults());
	writer.NewScene();
	auto& source = writer.GetResourceManager();
	auto& scene = writer.GetScene();
	const auto camera = source.Load<Camera>();
	scene.UseCamera(camera);
	scene.ActivateCamera(camera->GetObjectID());
	const auto geometry = source.Load<MeshData>("res/obj/sphere.obj");
	const auto first = source.Load<Mesh>(geometry);
	const auto second = source.Load<Mesh>(geometry);
	scene.UseMesh(first);
	scene.UseMesh(second);
	scene.selections.Select(second.get(), false);
	const auto unusedMesh = source.Load<MeshData>("res/obj/cornellbox/monkey.obj");
	const auto unusedImage = source.Load<ImageData>("res/tex/rough.png");
	const auto unusedShaderMesh = source.Load<Mesh>(unusedMesh);
	const auto renderShader = source.Load<RenderShader>("UnusedMeshShader",
		ShaderData::ResolveSourcePath("res/shaders/render/gbuffer.vert.glsl"),
		ShaderData::ResolveSourcePath("res/shaders/render/gbuffer.frag.glsl"));
	ASSERT_TRUE(renderShader->ParseAndGenerate());
	ASSERT_TRUE(renderShader->CompileToSpv());
	unusedShaderMesh->SetObjShader(renderShader);
	ASSERT_GT(unusedMesh->GetVertexCount(), 0u);
	ASSERT_TRUE(unusedImage->IsValid());

	const auto& ports = app.RenderDefaults()->Ports();
	const auto activeGraph = source.Load<RenderGraphData>(ports);
	writer.GetRenderManager().GraphData() = activeGraph;
	const auto inactiveGraph = source.Load<RenderGraphData>(ports);
	const auto shader = source.Load<ComputeShader>("BaselineInactiveCompose",
		ShaderData::ResolveSourcePath("res/shaders/compute/compose.comp.glsl"));
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	ASSERT_EQ(inactiveGraph->nodes.at(5)->name, "compose");
	inactiveGraph->nodes.at(5)->data.Pass()->shader = shader;
	inactiveGraph->SyncMember(*inactiveGraph->nodes.at(5));
	const int inactiveComposeUid = inactiveGraph->NodeUid(*inactiveGraph->nodes.at(5));
	const auto inactiveComposeDefinition = source.Get<RenderGraphNodeData>(inactiveComposeUid);
	ASSERT_TRUE(inactiveComposeDefinition);
	ASSERT_TRUE(inactiveComposeDefinition->Pass());
	ASSERT_TRUE(inactiveComposeDefinition->Pass()->shader);
	EXPECT_EQ(inactiveComposeDefinition->Pass()->shader.id(), shader->GetObjectID());
	std::string error, layout;
	ASSERT_TRUE(app.SaveProject(projectFile, writer, layout, error)) << error;

	ProjectOpenSink sink;
	Editor reader(&sink, app.RenderDefaults());
	const auto& log = LogBuffer::instance();
	[[maybe_unused]] auto since = log.HeadSeq();
	const auto start = std::chrono::steady_clock::now();
	ASSERT_TRUE(app.LoadProject(projectFile, reader, layout, error)) << error;
	const auto elapsed = std::chrono::steady_clock::now() - start;
	RecordProperty("open_us", std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()));
#if defined(_DEBUG) || !defined(NDEBUG)
	ExpectContentLoads(since, "open", {1, 0, 0, 0});
#endif
	const auto& restored = reader.GetScene();
	ASSERT_EQ(restored.mesh_list.size(), 2u);
	const auto& firstGeometry = restored.mesh_list.at(first->GetObjectID())->o_mesh;
	ASSERT_TRUE(firstGeometry);
	EXPECT_GT(firstGeometry->GetVertexCount(), 0u);
	EXPECT_EQ(firstGeometry.get(), restored.mesh_list.at(second->GetObjectID())->o_mesh.get());
	EXPECT_EQ(restored.ActiveCameraID(), camera->GetObjectID());
	EXPECT_EQ(restored.selections.GetActiveObject(), restored.mesh_list.at(second->GetObjectID()).get());
	ASSERT_TRUE(sink.publishedGraph);
	EXPECT_EQ(project::ToRecord(*activeGraph), project::ToRecord(*sink.publishedGraph));
	ASSERT_TRUE(reader.GetRenderManager().GraphData());
	EXPECT_EQ(reader.GetRenderManager().GraphData()->GetObjectID(), activeGraph->GetObjectID());

	since = log.HeadSeq();
	ASSERT_TRUE(app.SaveProject(savedCopy, reader, layout, error)) << error;
#if defined(_DEBUG) || !defined(NDEBUG)
	ExpectContentLoads(since, "save", {0, 0, 0, 0});
	for (auto seq = since + 1; seq <= log.HeadSeq(); ++seq)
	{
		LogEntry entry;
		ASSERT_TRUE(log.BySeq(seq, entry));
		EXPECT_EQ(entry.message.find("Object has no resource pool membership"), std::string::npos);
	}
#endif
	ResourceManager copiedPool;
	project::Project copiedProject;
	copiedProject.Register<project::ResourceComponent>(copiedPool);
	copiedProject.Load(savedCopy);
	const auto copiedGraph = copiedPool.Get<RenderGraphData>(inactiveGraph->GetObjectID());
	ASSERT_TRUE(copiedGraph);
	ASSERT_TRUE(copiedGraph->nodes.at(5)->data.Pass()->shader);
	EXPECT_EQ(copiedGraph->nodes.at(5)->data.Pass()->shader->GetObjectID(), shader->GetObjectID());
	const auto copiedMesh = copiedPool.Get<Mesh>(unusedShaderMesh->GetObjectID());
	ASSERT_TRUE(copiedMesh);
	ASSERT_TRUE(copiedMesh->o_shader);
	EXPECT_EQ(copiedMesh->o_shader->GetObjectID(), renderShader->GetObjectID());
	since = log.HeadSeq();
	const auto& pool = reader.GetResourceManager();
	const auto mesh = pool.Get<MeshData>(unusedMesh->GetObjectID());
	ASSERT_TRUE(mesh);
	EXPECT_GT(mesh->GetVertexCount(), 0u);
	EXPECT_EQ(mesh, pool.Get<MeshData>(unusedMesh->GetObjectID()));
	const auto image = pool.Get<ImageData>(unusedImage->GetObjectID());
	ASSERT_TRUE(image);
	EXPECT_TRUE(image->IsValid());
	const auto graph = pool.Get<RenderGraphData>(inactiveGraph->GetObjectID());
	ASSERT_TRUE(graph);
	const auto loadedShader = pool.Get<ComputeShader>(shader->GetObjectID());
	ASSERT_TRUE(loadedShader);
	EXPECT_FALSE(loadedShader->GetStage(ShaderType::COMPUTE).spv.empty());
	EXPECT_EQ(graph->nodes.at(5)->data.Pass()->shader.get(), loadedShader.get());
#if defined(_DEBUG) || !defined(NDEBUG)
	ExpectContentLoads(since, "lookup", {0, 1, 1, 1});
#endif
}

TEST(ProjectRoundtrip, UnreadablePoolFailsLoadProjectAndLeavesFileUntouched)
{
	const ProjectOutputs outputs;
	const auto projectFile = outputs.File("test_unreadable_pool.neurus.json");
	ApplicationCore app;
	Editor writer(nullptr, app.RenderDefaults());
	writer.NewScene();
	auto& source = writer.GetResourceManager();
	auto& scene = writer.GetScene();
	const auto camera = source.Load<Camera>();
	scene.UseCamera(camera);
	scene.ActivateCamera(camera->GetObjectID());
	const auto geometry = source.Load<MeshData>("res/obj/sphere.obj");
	const auto mesh = source.Load<Mesh>(geometry);
	scene.UseMesh(mesh);

	std::string error, layout;
	ASSERT_TRUE(app.SaveProject(projectFile, writer, layout, error)) << error;

	// Corrupt one record's type so the pool cannot be indexed.
	{
		nlohmann::ordered_json document;
		{ std::ifstream file(projectFile); file >> document; }
		auto& entries = document.at("project").at("m_resources").at("resources_");
		ASSERT_FALSE(entries.empty());
		entries.front().at("type") = "neurus::NoSuchType";
		std::ofstream file(projectFile);
		file << document;
	}
	const auto readBytes = [](const std::filesystem::path& path)
	{
		std::ifstream file(path);
		return std::string((std::istreambuf_iterator<char>(file)),
		                   std::istreambuf_iterator<char>());
	};
	const std::string beforeBytes = readBytes(projectFile);
	const std::string beforePath = app.ProjectPath();

	Editor reader(nullptr, app.RenderDefaults());
	EXPECT_FALSE(app.LoadProject(projectFile, reader, layout, error));
	EXPECT_NE(error.find("Unreadable resource record"), std::string::npos) << error;
	EXPECT_EQ(app.ProjectPath(), beforePath);
	EXPECT_EQ(readBytes(projectFile), beforeBytes);
}

TEST(ProjectRoundtrip, DuplicateCameraNamesAreClaimedInUidOrder)
{
	ResourceManager source;
	const auto older = source.Load<Camera>();
	const auto newer = source.Load<Camera>();
	older->o_name = "Camera";
	newer->o_name = "Camera";

	std::ostringstream stream;
	{
		cereal::JSONOutputArchive archive(stream);
		project::ResourceComponent(source).Save(archive);
	}
	ResourceManager restored;
	project::ResourceComponent(restored).LoadJson(stream.str());
	const auto first = restored.GetByName<Camera>("Camera");
	const auto second = restored.GetByName<Camera>("Camera.001");
	ASSERT_TRUE(first);
	ASSERT_TRUE(second);
	EXPECT_EQ(first->GetObjectID(), older->GetObjectID());
	EXPECT_EQ(second->GetObjectID(), newer->GetObjectID());
	EXPECT_EQ(first->o_name, "Camera");
	EXPECT_EQ(second->o_name, "Camera.001");
}
