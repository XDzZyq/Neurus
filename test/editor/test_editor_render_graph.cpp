/**
 * @file test_editor_render_graph.cpp
 * @brief Nullable project render state stays separate from cached CPU defaults.
 */

#include <gtest/gtest.h>

#include <cereal/archives/json.hpp>
#include <nlohmann/json.hpp>

#include "editor/Editor.hpp"
#include "editor/contexts/RenderGraphView.hpp"
#include "editor/RenderManager.hpp"
#include "editor/components/HistoryComponent.hpp"
#include "editor/commands/EditorCommandAdapter.hpp"
#include "editor/events/ConfigEvents.hpp"
#include "editor/events/ExportEvents.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/events/ScriptEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/Project.hpp"
#include "asset/detail/ProjectSaveIO.hpp"
#include "asset/components/ConfigComponent.hpp"
#include "asset/components/ExportComponent.hpp"
#include "asset/components/GraphComponent.hpp"
#include "asset/components/ResourceComponent.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "render_api/RenderRequestSink.hpp"
#include "render_api/RenderRequests.hpp"
#include "plugin/PluginManager.hpp"
#include "scene/Scene.hpp"
#include "scene/Mesh.hpp"
#include "script/ScriptContext.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/RenderShader.hpp"
#include "shader/ShaderLibrary.hpp"
#include "shader/registrations/ShaderRegistration.hpp"
#include "command/Commands.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <set>
#include <tuple>
#include <variant>
#include <utility>
#include <vector>

namespace {

std::string SaveOptionalRenderState(neurus::Editor& editor);
void LoadOptionalRenderState(neurus::Editor& editor, const std::string& text);

class RecordingSink : public neurus::render::RenderRequestSink
{
public:
	void Post(neurus::render::RenderRequest&& request) override
	{
		posted.push_back(std::move(request));
	}

	const neurus::render::CompileRenderGraphRequest* LastGraphRequest() const
	{
		if (posted.empty())
			return nullptr;
		return std::get_if<neurus::render::CompileRenderGraphRequest>(&posted.back());
	}

	std::vector<neurus::render::RenderRequest> posted;
};

neurus::RenderConfig NonDefaultConfig()
{
	neurus::RenderConfig config;
	config.r_pipeline = neurus::RenderPipeLine::Forward;
	config.r_aa = neurus::AAAlg::FXAA;
	config.r_ao = neurus::AOAlg::None;
	config.r_shadow = neurus::ShadowAlg::VSSM;
	config.r_ssr = neurus::SSRAlg::RayMarching;
	config.r_gamma = 1.7f;
	config.r_shadow_bias = 0.002f;
	config.r_sampling_mode = 1;
	config.r_ao_ksize = 24;
	config.r_ao_radius = 0.75f;
	config.r_sample_pf = 17;
	config.r_sampling_count = 23;
	config.r_transparent = true;
	config.r_debug_draw = false;
	config.r_fxaa_subpix = 0.5f;
	config.r_fxaa_edge_threshold = 0.2f;
	config.r_fxaa_edge_threshold_min = 0.04f;
	return config;
}

void InstallReviewTwoProvider(const std::filesystem::path& root)
{
	const auto fixture = std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/plugin_templates";
	const std::string digest(64, 'a');
	const auto package = root / "Neurus" / "versions" / "1.0" / digest;
	for (const auto* path : {"render_graphs/preview.neurus.json", "passes/tint.neurus.json",
		"res/shaders/common.glsl", "res/shaders/tint.comp.glsl"})
	{
		std::filesystem::create_directories((package / path).parent_path());
		std::filesystem::copy_file(fixture / path, package / path);
	}
	nlohmann::ordered_json source;
	{
		std::ifstream input(package / "render_graphs/preview.neurus.json");
		input >> source;
	}
	source["project"]["proj_exports"]["exports"].push_back(
		{{"id", "tint_node"}, {"uid", 9}, {"type", "neurus::RenderGraphNodeData"}});
	std::ofstream(package / "render_graphs/preview.neurus.json") << source.dump();
	const nlohmann::json manifest = {
		{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", "1.0"},
		{"display_name", "Neurus"}, {"manifest_digest", digest}, {"python_root", "res/python"},
		{"dependencies", nlohmann::json::array()}, {"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "render_graphs/preview.neurus.json"}}})},
		{"exports", nlohmann::json::array({
			{{"id", "Neurus:tint_node"}, {"uid", 9}, {"type", "neurus::RenderGraphNodeData"},
				{"source", "render_graphs/preview.neurus.json"}},
			{{"id", "Neurus:preview"}, {"uid", 2}, {"type", "neurus::RenderGraphData"},
				{"source", "render_graphs/preview.neurus.json"}}})}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(root / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 5},
		{"plugins", {{"Neurus", {{"manifest", manifest}, {"generation", 5}, {"enabled", true}}}}}
	}.dump();
}

} // anonymous namespace

TEST(EditorProjectExports, PublicEditsUndoRedoAndRejectedScope)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto& graph = editor.GetRenderGraph();
	const int originalUid = graph.NodeUid(*graph.FindNode("compose"));
	const int alternateUid = graph.NodeUid(*graph.FindNode("fxaa"));
	const auto& entries = editor.GetExportState().entries;
	const auto history = editor.GetHistory().undo.size();
	std::string error;

	events.Emit(neurus::editor::intent::MarkExport{originalUid, "public_compose", &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_EQ(entries.size(), 1u);
	EXPECT_EQ(entries[0].id, "public_compose");
	EXPECT_EQ(entries[0].uid, originalUid);
	EXPECT_EQ(entries[0].type, editor.GetResourceManager().RegisteredTypeName(originalUid));
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	editor.GetOperations().Undo();
	EXPECT_TRUE(entries.empty());
	editor.GetOperations().Redo();
	ASSERT_EQ(entries.size(), 1u);
	EXPECT_EQ(entries[0].uid, originalUid);

	events.Emit(neurus::editor::intent::RetargetExport{"public_compose", alternateUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_EQ(entries.size(), 1u);
	EXPECT_EQ(entries[0].uid, alternateUid);
	EXPECT_EQ(entries[0].type, editor.GetResourceManager().RegisteredTypeName(alternateUid));
	editor.GetOperations().Undo();
	ASSERT_EQ(entries.size(), 1u);
	EXPECT_EQ(entries[0].uid, originalUid);
	editor.GetOperations().Redo();
	ASSERT_EQ(entries.size(), 1u);
	EXPECT_EQ(entries[0].uid, alternateUid);

	events.Emit(neurus::editor::intent::UnmarkExport{"public_compose", &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_TRUE(entries.empty());
	editor.GetOperations().Undo();
	ASSERT_EQ(entries.size(), 1u);
	EXPECT_EQ(entries[0].uid, alternateUid);
	editor.GetOperations().Redo();
	EXPECT_TRUE(entries.empty());

	const auto beforeScope = editor.GetHistory().undo.size();
	editor.GetOperations().BeginScriptScope("Rejected export edits");
	events.Emit(neurus::editor::intent::MarkExport{originalUid, "rollback_compose", &error});
	ASSERT_TRUE(error.empty()) << error;
	events.Emit(neurus::editor::intent::RetargetExport{"rollback_compose", alternateUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_EQ(entries.size(), 1u);
	EXPECT_EQ(entries[0].uid, alternateUid);
	editor.GetOperations().EndScriptScope(false);
	EXPECT_TRUE(entries.empty());
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeScope);
}

TEST(EditorProjectExports, ProtectedDefinitionsAndProjectRoundtrip)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto& graph = editor.GetRenderGraph();
	std::string created, error;
	events.Emit(neurus::editor::intent::AddRenderGraphNode{
		"ComposePass", "exported", &created, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_NE(graph.FindNode(created), nullptr);
	const int uid = graph.NodeUid(*graph.FindNode(created));
	events.Emit(neurus::editor::intent::MarkExport{uid, "public_exported", &error});
	ASSERT_TRUE(error.empty()) << error;
	const auto expected = editor.GetExportState().entries;
	ASSERT_EQ(expected.size(), 1u);
	events.Emit(neurus::editor::intent::RemoveRenderGraphNode{created, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(graph.FindNode(created), nullptr); // Graph membership is not resource deletion.
	EXPECT_TRUE(editor.GetResourceManager().Contains(uid));
	EXPECT_EQ(editor.GetExportState().entries, expected);

	std::ostringstream saved;
	{
		cereal::JSONOutputArchive archive(saved);
		neurus::project::ResourceComponent(editor.GetResourceManager()).Save(archive);
		neurus::project::GraphComponent(editor.GetRenderManager().GraphData(),
			editor.GetResourceManager(), editor.GetRenderManager().Problems()).Save(archive);
		neurus::project::ExportComponent(editor.GetResourceManager(), editor.GetExportState()).Save(archive);
	}
	EXPECT_NE(saved.str().find("proj_exports"), std::string::npos);
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	reopened.BeginLoad();
	neurus::project::ResourceComponent(reopened.GetResourceManager()).LoadJson(saved.str());
	neurus::project::GraphComponent(reopened.GetRenderManager().GraphData(),
		reopened.GetResourceManager(), reopened.GetRenderManager().Problems()).LoadJson(saved.str());
	neurus::project::ExportComponent(reopened.GetResourceManager(), reopened.GetExportState()).LoadJson(saved.str());
	reopened.FinishLoad();
	EXPECT_EQ(reopened.GetExportState().entries, expected);
	EXPECT_EQ(reopened.GetRenderGraph().FindNode(created), nullptr);
	EXPECT_TRUE(reopened.GetResourceManager().Contains(uid));
	error.clear();
	reopened.GetRenderManager().DiscardCreation(uid);
	EXPECT_TRUE(reopened.GetResourceManager().Contains(uid)); // Export protects even unmounted definitions.
}

TEST(EditorRenderGraph, SavedCameraHistoryReplaysAsDataWithoutAddingConnections)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	std::string error;
	events.Emit(neurus::editor::intent::AddRenderGraphNode{
		"Camera", "unused_camera", nullptr, &error, std::pair{17.f, 29.f}});
	ASSERT_TRUE(error.empty()) << error;
	const auto& graph = editor.GetRenderGraph();
	const auto* camera = graph.FindNode("unused_camera");
	ASSERT_NE(camera, nullptr);
	const auto expected = neurus::project::ToRecord(*camera);
	const auto edges = graph.Connections().size();
	events.Emit(neurus::editor::event::GraphNodeSelectionRequested{graph.GetObjectID(), "unused_camera"});
	editor.GetOperations().Clear();
	events.Emit(neurus::editor::intent::RemoveRenderGraphNode{"unused_camera", &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_EQ(graph.FindNode("unused_camera"), nullptr);

	std::ostringstream saved;
	{
		cereal::JSONOutputArchive archive(saved);
		neurus::project::HistoryComponent(editor.GetOperations()).Save(archive);
	}

	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	LoadOptionalRenderState(reopened, SaveOptionalRenderState(editor));
	neurus::project::HistoryComponent(reopened.GetOperations()).LoadJson(saved.str());
	ASSERT_TRUE(reopened.GetOperations().CanUndo());
	reopened.GetOperations().Undo();
	const auto& restoredGraph = reopened.GetRenderGraph();
	const auto* restored = restoredGraph.FindNode("unused_camera");
	ASSERT_NE(restored, nullptr);
	ASSERT_NE(restored->data.Data(), nullptr);
	EXPECT_EQ(restored->data.Pass(), nullptr);
	EXPECT_EQ(neurus::project::ToRecord(*restored), expected);
	EXPECT_EQ(restoredGraph.Connections().size(), edges);
	EXPECT_EQ(restoredGraph.selections.GetActiveObject(), "unused_camera");
	EXPECT_TRUE(neurus::ValidateCPUGraph(restoredGraph, reopened.GetRenderManager().Defaults()).empty());
	reopened.GetOperations().Redo();
	EXPECT_EQ(restoredGraph.FindNode("unused_camera"), nullptr);
	EXPECT_EQ(restoredGraph.Connections().size(), edges);
	EXPECT_TRUE(neurus::ValidateCPUGraph(restoredGraph, reopened.GetRenderManager().Defaults()).empty());
}

TEST(EditorRenderGraph, NewScenePublishesNullWithoutPoolingDefaults)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.EditRenderConfig() = NonDefaultConfig();
	editor.NewScene();
	EXPECT_EQ(editor.GetRenderConfig(), neurus::RenderConfig{});
	EXPECT_FALSE(editor.GetRenderConfigData());
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	ASSERT_EQ(editor.GetRenderGraph().nodes.size(), 8u);

	editor.GetResourceManager().ForEachUID([](const std::shared_ptr<neurus::UID>& resource)
	{
		EXPECT_EQ(std::dynamic_pointer_cast<neurus::ShaderData>(resource), nullptr);
	});
	EXPECT_TRUE(editor.GetRenderManager().Problems().empty());
	EXPECT_FALSE(editor.IsDirty());
	const auto* request = sink.LastGraphRequest();
	ASSERT_NE(request, nullptr);
	EXPECT_FALSE(request->graph);
}

TEST(EditorRenderGraph, PluginPassTemplateImportsIndependentEditableShadersAndIncludes)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_plugin_pass_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	const auto fixture = std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/plugin_templates";
	const std::string digest(64, 'a');
	const auto package = root / "Neurus" / "versions" / "1.0" / digest;
	for (const auto& path : {"passes/tint.neurus.json", "render_graphs/preview.neurus.json",
	                         "res/shaders/common.glsl", "res/shaders/tint.comp.glsl"})
	{
		std::filesystem::create_directories((package / path).parent_path());
		std::filesystem::copy_file(fixture / path, package / path);
	}
	const nlohmann::json manifest = {
		{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", "1.0"},
		{"display_name", "Neurus"}, {"manifest_digest", digest}, {"python_root", "res/python"},
		{"dependencies", nlohmann::json::array()}, {"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "passes/tint.neurus.json"}},
		                                  {{"source", "render_graphs/preview.neurus.json"}}})},
		{"exports", nlohmann::json::array({
			{{"id", "Neurus:tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"}, {"source", "passes/tint.neurus.json"}},
			{{"id", "Neurus:tint"}, {"uid", 9}, {"type", "neurus::RenderGraphNodeData"}, {"source", "passes/tint.neurus.json"}},
			{{"id", "Neurus:preview"}, {"uid", 2}, {"type", "neurus::RenderGraphData"}, {"source", "render_graphs/preview.neurus.json"}}
		})}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(root / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 5},
		{"plugins", {{"Neurus", {{"manifest", manifest}, {"generation", 5}, {"enabled", true}}}}}
	}.dump();
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	const auto catalog = plugins.Snapshot();
	ASSERT_EQ(catalog.plugins.size(), 1u);
	ASSERT_TRUE(catalog.plugins.front().activeEnabled) << catalog.plugins.front().diagnostic;
	neurus::Editor editor(nullptr, {}, &plugins);
	editor.Initialize();
	editor.NewScene();
	editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraph{});
	for (int insertion = 0; insertion < 2; ++insertion)
	{
		const auto view = editor.GetRenderGraphView();
		std::string error;
		editor.GetEventQueue().Emit(neurus::editor::intent::AddGraphDocumentTemplate{
			{view.projectEpoch, view.graph ? view.graph->GetObjectID() : 0, view.revision},
			"Neurus:tint", {}, catalog.generation, float(insertion * 20), 0, nullptr, &error});
		ASSERT_TRUE(error.empty()) << error;
	}
	const auto& graph = editor.GetRenderGraph();
	const auto* first = graph.FindNode("tint");
	const auto* second = graph.FindNode("tint_2");
	ASSERT_NE(first, nullptr);
	ASSERT_NE(second, nullptr);
	ASSERT_TRUE(first->data.Pass()->shader);
	ASSERT_TRUE(second->data.Pass()->shader);
	EXPECT_NE(first->data.Pass()->shader.id(), second->data.Pass()->shader.id());
	const auto& unit = first->data.Pass()->shader->GetStage(neurus::ShaderType::COMPUTE);
	EXPECT_TRUE(unit.path.IsBound());
	EXPECT_NE(unit.code.find("ApplyTint"), std::string::npos);
	EXPECT_TRUE(std::filesystem::is_regular_file(unit.path.Resolve()));
	std::filesystem::remove_all(root);
	EXPECT_TRUE(std::filesystem::is_regular_file(unit.path.Resolve()))
		<< "Append must own the included shader after provider removal";
	editor.GetOperations().Undo();
	EXPECT_NE(editor.GetRenderGraph().FindNode("tint"), nullptr);
	EXPECT_EQ(editor.GetRenderGraph().FindNode("tint_2"), nullptr);
	editor.GetOperations().Redo();
	EXPECT_NE(editor.GetRenderGraph().FindNode("tint_2"), nullptr);
	const auto saved = SaveOptionalRenderState(editor);
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	LoadOptionalRenderState(reopened, saved); // The plugin files were removed above.
	const auto* restored = reopened.GetRenderGraph().FindNode("tint");
	ASSERT_NE(restored, nullptr);
	ASSERT_TRUE(restored->data.Pass()->shader);
	EXPECT_NE(restored->data.Pass()->shader->GetStage(neurus::ShaderType::COMPUTE).code.find("ApplyTint"),
	          std::string::npos);
	EXPECT_TRUE(std::filesystem::is_regular_file(
		restored->data.Pass()->shader->GetStage(neurus::ShaderType::COMPUTE).path.Resolve()));
}

TEST(EditorRenderGraph, AppendExternalShaderNodeOwnsClosureAndRejectsMissingNestedProvider)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_external_node_append_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	const auto fixture = std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/plugin_templates";
	const std::string digest(64, 'a');
	const auto shaderPackage = root / "ShaderProvider" / "versions" / "1.0" / digest;
	const auto nodePackage = root / "NodeProvider" / "versions" / "1.0" / digest;
	for (const auto& path : {"passes/tint.neurus.json", "res/shaders/tint.comp.glsl", "res/shaders/common.glsl"})
	{
		std::filesystem::create_directories((shaderPackage / path).parent_path());
		std::filesystem::copy_file(fixture / path, shaderPackage / path);
	}
	std::filesystem::create_directories(nodePackage / "passes");
	nlohmann::ordered_json shaderDocument;
	{
		std::ifstream input(shaderPackage / "passes/tint.neurus.json");
		input >> shaderDocument;
	}
	// Each document has its own UID 1. The node document holds only an external
	// reference, never a copy of the other provider's shader body.
	auto nodeDocument = shaderDocument;
	auto& records = nodeDocument["project"]["m_resources"]["resources_"];
	for (auto& record : records)
		if (record["key"] == 1)
		{
			record.erase("data");
			record["external"] = "ShaderProvider:tint_shader";
		}
	shaderDocument["project"]["proj_exports"]["exports"].erase(1);
	nodeDocument["project"]["proj_exports"]["exports"].erase(0);
	std::ofstream(shaderPackage / "passes/tint.neurus.json") << shaderDocument.dump();
	std::ofstream(nodePackage / "passes/node.neurus.json") << nodeDocument.dump();
	auto missingDocument = nodeDocument;
	for (auto& record : missingDocument["project"]["m_resources"]["resources_"])
		if (record["key"] == 1) record["external"] = "MissingProvider:tint_shader";
	missingDocument["project"]["proj_exports"]["exports"][0]["id"] = "missing";
	std::ofstream(nodePackage / "passes/missing.neurus.json") << missingDocument.dump();
	const nlohmann::json shaderManifest = {
		{"name", "ShaderProvider"}, {"namespace", "ShaderProvider"}, {"version", "1.0"},
		{"display_name", "ShaderProvider"}, {"manifest_digest", digest}, {"python_root", "res/python"},
		{"dependencies", nlohmann::json::array()}, {"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "passes/tint.neurus.json"}}})},
		{"exports", nlohmann::json::array({{{"id", "ShaderProvider:tint_shader"}, {"uid", 1},
			{"type", "neurus::ComputeShader"}, {"source", "passes/tint.neurus.json"}}})}
	};
	const nlohmann::json nodeManifest = {
		{"name", "NodeProvider"}, {"namespace", "NodeProvider"}, {"version", "1.0"},
		{"display_name", "NodeProvider"}, {"manifest_digest", digest}, {"python_root", "res/python"},
		{"dependencies", nlohmann::json::array()}, {"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "passes/node.neurus.json"}},
			{{"source", "passes/missing.neurus.json"}}})},
		{"exports", nlohmann::json::array({
			{{"id", "NodeProvider:tint"}, {"uid", 9}, {"type", "neurus::RenderGraphNodeData"},
				{"source", "passes/node.neurus.json"}},
			{{"id", "NodeProvider:missing"}, {"uid", 9}, {"type", "neurus::RenderGraphNodeData"},
				{"source", "passes/missing.neurus.json"}}})}
	};
	std::ofstream(shaderPackage / "manifest.json") << shaderManifest.dump();
	std::ofstream(nodePackage / "manifest.json") << nodeManifest.dump();
	std::ofstream(root / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 5},
		{"plugins", {
			{"ShaderProvider", {{"manifest", shaderManifest}, {"generation", 5}, {"enabled", true}}},
			{"NodeProvider", {{"manifest", nodeManifest}, {"generation", 5}, {"enabled", true}}}
		}}
	}.dump();
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	const auto catalog = plugins.Snapshot();
	ASSERT_EQ(catalog.plugins.size(), 2u);
	for (const auto& provider : catalog.plugins)
		ASSERT_TRUE(provider.activeEnabled) << provider.nameSpace << ": " << provider.diagnostic;
	const auto projectPath = root / "appended.neurus.json";
	int graphUid = 0, firstNodeUid = 0, secondNodeUid = 0, firstShaderUid = 0, secondShaderUid = 0;
	{
		neurus::Editor editor(nullptr, {}, &plugins);
		editor.Initialize();
		editor.NewScene();
		editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraph{});
		graphUid = editor.GetRenderGraph().GetObjectID();
		// UID 1 already belongs to the target's graph, and UID 1 in the
		// node provider is not UID 1 in the shader provider.
		ASSERT_TRUE(editor.GetResourceManager().Contains(1));
		const auto add = [&](const std::string& exportId, std::string* error) {
			const auto view = editor.GetRenderGraphView();
			editor.GetEventQueue().Emit(neurus::editor::intent::AddGraphDocumentTemplate{
				{view.projectEpoch, graphUid, view.revision}, exportId, {}, catalog.generation,
				0, 0, nullptr, error});
		};
		std::string error;
		add("NodeProvider:tint", &error);
		ASSERT_TRUE(error.empty()) << error;
		add("NodeProvider:tint", &error);
		ASSERT_TRUE(error.empty()) << error;
		const auto& graph = editor.GetRenderGraph();
		const auto* first = graph.FindNode("tint");
		const auto* second = graph.FindNode("tint_2");
		ASSERT_NE(first, nullptr);
		ASSERT_NE(second, nullptr);
		firstNodeUid = graph.NodeUid(*first);
		secondNodeUid = graph.NodeUid(*second);
		ASSERT_TRUE(first->data.Pass() && first->data.Pass()->shader);
		ASSERT_TRUE(second->data.Pass() && second->data.Pass()->shader);
		firstShaderUid = first->data.Pass()->shader.id();
		secondShaderUid = second->data.Pass()->shader.id();
		EXPECT_NE(firstNodeUid, secondNodeUid);
		EXPECT_NE(firstShaderUid, secondShaderUid);
		EXPECT_NE(firstShaderUid, 1);
		EXPECT_NE(secondShaderUid, 1);
		for (const auto* node : {first, second})
		{
			const auto& stage = node->data.Pass()->shader->GetStage(neurus::ShaderType::COMPUTE);
			EXPECT_NE(stage.code.find("ApplyTint"), std::string::npos);
			ASSERT_TRUE(stage.path.IsBound());
			EXPECT_TRUE(std::filesystem::is_regular_file(stage.path.Resolve()));
			EXPECT_TRUE(std::filesystem::is_regular_file(stage.path.Resolve().parent_path() / "common.glsl"));
		}
		const auto beforeRecord = neurus::project::ToRecord(graph);
		const auto beforeUndo = editor.GetHistory().undo.size();
		const auto beforeRedo = editor.GetHistory().redo.size();
		std::set<int> beforePool;
		editor.GetResourceManager().ForEachUID([&](const std::shared_ptr<neurus::UID>& resource) {
			beforePool.insert(resource->GetObjectID());
		});
		editor.GetOperations().BeginScriptScope("Missing nested shader");
		add("NodeProvider:missing", &error);
		EXPECT_NE(error.find("NodeProvider:missing"), std::string::npos) << error;
		EXPECT_NE(error.find("MissingProvider:tint_shader"), std::string::npos) << error;
		editor.GetOperations().EndScriptScope(false);
		std::set<int> afterPool;
		editor.GetResourceManager().ForEachUID([&](const std::shared_ptr<neurus::UID>& resource) {
			afterPool.insert(resource->GetObjectID());
		});
		EXPECT_EQ(afterPool, beforePool);
		EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), beforeRecord);
		EXPECT_EQ(editor.GetHistory().undo.size(), beforeUndo);
		EXPECT_EQ(editor.GetHistory().redo.size(), beforeRedo);
		neurus::project::Project saved;
		saved.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
		saved.Register<neurus::project::GraphComponent>(editor.GetRenderManager().GraphData(),
			editor.GetResourceManager(), editor.GetRenderManager().Problems());
		saved.Save(projectPath.string());
	}
	std::filesystem::remove_all(shaderPackage);
	std::filesystem::remove_all(nodePackage);
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	reopened.BeginLoad();
	neurus::project::Project loaded;
	loaded.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
	loaded.Register<neurus::project::GraphComponent>(reopened.GetRenderManager().GraphData(),
		reopened.GetResourceManager(), reopened.GetRenderManager().Problems());
	loaded.Load(projectPath.string());
	reopened.FinishLoad();
	EXPECT_EQ(reopened.GetRenderGraph().GetObjectID(), graphUid);
	for (const auto& [name, nodeUid, shaderUid] : {
		std::tuple{"tint", firstNodeUid, firstShaderUid},
		std::tuple{"tint_2", secondNodeUid, secondShaderUid}})
	{
		const auto* node = reopened.GetRenderGraph().FindNode(name);
		ASSERT_NE(node, nullptr);
		EXPECT_EQ(reopened.GetRenderGraph().NodeUid(*node), nodeUid);
		ASSERT_TRUE(node->data.Pass() && node->data.Pass()->shader);
		EXPECT_EQ(node->data.Pass()->shader.id(), shaderUid);
		const auto& stage = node->data.Pass()->shader->GetStage(neurus::ShaderType::COMPUTE);
		ASSERT_TRUE(stage.path.IsBound());
		EXPECT_TRUE(std::filesystem::is_regular_file(stage.path.Resolve()));
		EXPECT_TRUE(std::filesystem::is_regular_file(stage.path.Resolve().parent_path() / "common.glsl"));
	}
	std::ifstream input(projectPath);
	ASSERT_TRUE(input.is_open());
	const std::string savedText(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>{});
	EXPECT_EQ(savedText.find("ShaderProvider:tint_shader"), std::string::npos);
}

TEST(EditorRenderGraph, PluginShaderExportAppendsIndependentEditableResources)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_shader_export_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	const auto fixture = std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/plugin_templates";
	const std::string digest(64, 'a');
	const auto package = root / "Neurus" / "versions" / "1.0" / digest;
	for (const auto& path : {"passes/tint.neurus.json", "res/shaders/common.glsl", "res/shaders/tint.comp.glsl"})
	{
		std::filesystem::create_directories((package / path).parent_path());
		std::filesystem::copy_file(fixture / path, package / path);
	}
	const nlohmann::json manifest = {
		{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", "1.0"},
		{"display_name", "Neurus"}, {"manifest_digest", digest}, {"python_root", "res/python"},
		{"dependencies", nlohmann::json::array()}, {"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "passes/tint.neurus.json"}}})},
		{"exports", nlohmann::json::array({
			{{"id", "Neurus:tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"}, {"source", "passes/tint.neurus.json"}},
			{{"id", "Neurus:tint"}, {"uid", 9}, {"type", "neurus::RenderGraphNodeData"}, {"source", "passes/tint.neurus.json"}}
		})}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(root / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 5},
		{"plugins", {{"Neurus", {{"manifest", manifest}, {"generation", 5}, {"enabled", true}}}}}
	}.dump();
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	const auto catalog = plugins.Snapshot();
	ASSERT_EQ(catalog.plugins.size(), 1u);
	ASSERT_TRUE(catalog.plugins.front().activeEnabled) << catalog.plugins.front().diagnostic;
	int firstUid = 0, secondUid = 0;
	const auto document = root / "shader_append.neurus.json";
	{
		neurus::Editor editor(nullptr, {}, &plugins);
		editor.Initialize();
		editor.NewScene();
		auto& events = editor.GetEventQueue();
		const auto before = editor.GetResourceManager().Size();
		const auto history = editor.GetHistory().undo.size();
		std::string error;
		events.Emit(neurus::editor::intent::AppendShaderExport{
			"Neurus:tint_shader", catalog.generation, &firstUid, &error});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_GT(firstUid, 0);
		events.Emit(neurus::editor::intent::AppendShaderExport{
			"Neurus:tint_shader", catalog.generation, &secondUid, &error});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_GT(secondUid, 0);
		EXPECT_NE(firstUid, secondUid);
		EXPECT_EQ(editor.GetResourceManager().Size(), before + 2);
		{
			const auto first = editor.GetResourceManager().Get<neurus::ComputeShader>(firstUid);
			const auto second = editor.GetResourceManager().Get<neurus::ComputeShader>(secondUid);
			ASSERT_TRUE(first && second);
			const auto& firstUnit = first->GetStage(neurus::ShaderType::COMPUTE);
			const auto& secondUnit = second->GetStage(neurus::ShaderType::COMPUTE);
			EXPECT_NE(firstUnit.code.find("ApplyTint"), std::string::npos);
			EXPECT_EQ(firstUnit.code.find("#include"), std::string::npos);
			EXPECT_EQ(firstUnit.code, secondUnit.code);
			EXPECT_NE(firstUnit.path.Resolve(), secondUnit.path.Resolve());
		}
		EXPECT_EQ(editor.GetHistory().undo.size(), history + 2);
		editor.GetOperations().Undo();
		EXPECT_TRUE(editor.GetResourceManager().Contains(firstUid));
		EXPECT_FALSE(editor.GetResourceManager().Contains(secondUid));
		editor.GetOperations().Redo();
		EXPECT_TRUE(editor.GetResourceManager().Contains(secondUid));
		const auto beforeRejection = editor.GetResourceManager().Size();
		const auto undoBeforeRejection = editor.GetHistory().undo.size();
		editor.GetOperations().BeginScriptScope("Reject shader append");
		int rejectedUid = 0;
		events.Emit(neurus::editor::intent::AppendShaderExport{
			"Neurus:tint_shader", catalog.generation, &rejectedUid, &error});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_GT(rejectedUid, 0);
		editor.GetOperations().EndScriptScope(false);
		EXPECT_FALSE(editor.GetResourceManager().Contains(rejectedUid));
		EXPECT_EQ(editor.GetResourceManager().Size(), beforeRejection);
		EXPECT_EQ(editor.GetHistory().undo.size(), undoBeforeRejection);
		editor.GetOperations().Undo();
		ASSERT_FALSE(editor.GetResourceManager().Contains(secondUid));
		ASSERT_EQ(editor.GetHistory().redo.size(), 1u);
		neurus::project::Project saved;
		saved.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
		saved.Register<neurus::project::HistoryComponent>(editor.GetOperations());
		saved.Save(document.string());
	}
	std::filesystem::remove_all(package);
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	reopened.BeginLoad();
	neurus::project::Project loaded;
	loaded.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
	loaded.Register<neurus::project::HistoryComponent>(reopened.GetOperations());
	loaded.Load(document.string());
	reopened.FinishLoad();
	ASSERT_FALSE(reopened.GetResourceManager().Contains(secondUid));
	ASSERT_EQ(reopened.GetHistory().redo.size(), 1u);
	reopened.GetOperations().Redo();
	const auto restoredFirst = reopened.GetResourceManager().Get<neurus::ComputeShader>(firstUid);
	const auto restoredSecond = reopened.GetResourceManager().Get<neurus::ComputeShader>(secondUid);
	ASSERT_TRUE(restoredFirst && restoredSecond);
	EXPECT_NE(restoredFirst.get(), restoredSecond.get());
	EXPECT_EQ(restoredSecond->GetObjectID(), secondUid);
	for (const auto& shader : {restoredFirst, restoredSecond})
	{
		const auto& path = shader->GetStage(neurus::ShaderType::COMPUTE).path;
		EXPECT_TRUE(path.IsBound());
		EXPECT_TRUE(std::filesystem::is_regular_file(path.Resolve()));
		EXPECT_TRUE(std::filesystem::is_regular_file(path.Resolve().parent_path() / "common.glsl"));
		std::ifstream source(path.Resolve()), include(path.Resolve().parent_path() / "common.glsl");
		ASSERT_TRUE(source.is_open() && include.is_open());
		EXPECT_NE(std::string(std::istreambuf_iterator<char>(source), std::istreambuf_iterator<char>{}).find("#include"), std::string::npos);
		EXPECT_FALSE(std::string(std::istreambuf_iterator<char>(include), std::istreambuf_iterator<char>{}).empty());
	}
	const auto originalCode = restoredFirst->GetStage(neurus::ShaderType::COMPUTE).code;
	EXPECT_EQ(restoredSecond->GetStage(neurus::ShaderType::COMPUTE).code, originalCode);
	const auto editedCode = originalCode + "\n// independently edited after replay\n";
	std::string error;
	reopened.GetEventQueue().Emit(neurus::editor::intent::SetShaderUnitCode{
		secondUid, static_cast<int>(neurus::ShaderType::COMPUTE), editedCode, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(restoredSecond->GetStage(neurus::ShaderType::COMPUTE).code, editedCode);
	EXPECT_EQ(restoredFirst->GetStage(neurus::ShaderType::COMPUTE).code, originalCode);
	const auto savedAgain = root / "shader_append_again.neurus.json";
	neurus::project::Project resaved;
	resaved.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
	resaved.Register<neurus::project::HistoryComponent>(reopened.GetOperations());
	resaved.Save(savedAgain.string());
	neurus::Editor finalEditor(nullptr);
	finalEditor.Initialize();
	finalEditor.BeginLoad();
	neurus::project::Project finalDocument;
	finalDocument.Register<neurus::project::ResourceComponent>(finalEditor.GetResourceManager());
	finalDocument.Register<neurus::project::HistoryComponent>(finalEditor.GetOperations());
	finalDocument.Load(savedAgain.string());
	finalEditor.FinishLoad();
	const auto finalFirst = finalEditor.GetResourceManager().Get<neurus::ComputeShader>(firstUid);
	const auto finalSecond = finalEditor.GetResourceManager().Get<neurus::ComputeShader>(secondUid);
	ASSERT_TRUE(finalFirst && finalSecond);
	EXPECT_EQ(finalFirst->GetStage(neurus::ShaderType::COMPUTE).code, originalCode);
	EXPECT_EQ(finalSecond->GetStage(neurus::ShaderType::COMPUTE).code, editedCode);
	for (const auto& shader : {finalFirst, finalSecond})
	{
		const auto& path = shader->GetStage(neurus::ShaderType::COMPUTE).path;
		EXPECT_TRUE(path.IsBound());
		EXPECT_TRUE(std::filesystem::is_regular_file(path.Resolve()));
		EXPECT_TRUE(std::filesystem::is_regular_file(path.Resolve().parent_path() / "common.glsl"));
		std::ifstream source(path.Resolve()), include(path.Resolve().parent_path() / "common.glsl");
		ASSERT_TRUE(source.is_open() && include.is_open());
		EXPECT_NE(std::string(std::istreambuf_iterator<char>(source), std::istreambuf_iterator<char>{}).find("#include"), std::string::npos);
		EXPECT_FALSE(std::string(std::istreambuf_iterator<char>(include), std::istreambuf_iterator<char>{}).empty());
	}
}

TEST(EditorRenderGraph, GenericAppendReplayDoesNotGrowSameDocumentManagedAssets)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_append_replay_files_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { fs::path path; ~RemoveRoot() { std::error_code ignored; fs::remove_all(path, ignored); } } cleanup{root};
	InstallReviewTwoProvider(root);
	const auto package = root / "Neurus" / "versions" / "1.0" / std::string(64, 'a');
	const auto libraryPath = package / "render_graphs/preview.neurus.json";
	{
		std::ifstream input(libraryPath);
		auto library = nlohmann::ordered_json::parse(input);
		library["project"]["proj_exports"]["exports"].push_back(
			{{"id", "tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"}});
		std::ofstream(libraryPath) << library.dump();
	}
	std::ifstream registryInput(root / "registry.json");
	auto registry = nlohmann::ordered_json::parse(registryInput);
	registryInput.close();
	registry["plugins"]["Neurus"]["manifest"]["exports"].push_back(
		{{"id", "Neurus:tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"},
			{"source", "render_graphs/preview.neurus.json"}});
	std::ofstream(package / "manifest.json") << registry["plugins"]["Neurus"]["manifest"].dump();
	std::ofstream(root / "registry.json") << registry.dump();
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	ASSERT_TRUE(plugins.Info("Neurus"));
	ASSERT_TRUE(plugins.Info("Neurus")->activeEnabled) << plugins.Info("Neurus")->diagnostic;
	const auto document = root / "destination.neurus.json";
	const auto managed = fs::path(document.string() + ".assets");
	const auto savedAs = root / "saved_as.neurus.json";
	const auto savedAsManaged = fs::path(savedAs.string() + ".assets");
	const auto files = [](const fs::path& bundle) {
		std::map<fs::path, std::string> result;
		if (!fs::exists(bundle)) return result;
		for (const auto& entry : fs::recursive_directory_iterator(bundle))
			if (entry.is_regular_file())
			{
				std::ifstream input(entry.path(), std::ios::binary);
				result.emplace(entry.path().lexically_relative(bundle),
					std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>{}));
			}
		return result;
	};
	const auto bytes = [](const fs::path& path) {
		std::ifstream input(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>{});
	};
	int firstUid = 0, secondUid = 0, unrelatedUid = 0;
	{
		neurus::Editor editor(nullptr, {}, &plugins);
		editor.Initialize();
		editor.NewScene();
		std::string error, type;
		const auto paths = [&]() {
			std::array<fs::path, 2> result;
			for (const auto [index, uid] : {std::pair{0, firstUid}, std::pair{1, secondUid}})
			{
				const auto shader = editor.GetResourceManager().Get<neurus::ComputeShader>(uid);
				EXPECT_TRUE(shader);
				if (shader) result[index] = shader->GetStage(neurus::ShaderType::COMPUTE).path.Resolve();
			}
			return result;
		};
		for (auto* uid : {&firstUid, &secondUid})
		{
			editor.GetEventQueue().Emit(neurus::editor::intent::AppendAsset{
				"Neurus:tint_shader", plugins.Snapshot().generation, uid, &error, &type});
			ASSERT_TRUE(error.empty()) << error;
			ASSERT_GT(*uid, 0);
			EXPECT_EQ(type, "neurus::ComputeShader");
		}
		ASSERT_NE(firstUid, secondUid);
		unrelatedUid = editor.GetResourceManager().NextId();
		editor.GetResourceManager().RegisterExternal(unrelatedUid,
			typeid(neurus::RenderGraphNodeData), "Other:unrelated_node");
		const auto first = editor.GetResourceManager().Get<neurus::ComputeShader>(firstUid);
		const auto second = editor.GetResourceManager().Get<neurus::ComputeShader>(secondUid);
		ASSERT_TRUE(first && second);
		EXPECT_NE(first->GetStage(neurus::ShaderType::COMPUTE).path.Resolve(),
			second->GetStage(neurus::ShaderType::COMPUTE).path.Resolve());
		neurus::project::Project project;
		project.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
		project.Register<neurus::project::HistoryComponent>(editor.GetOperations());
		project.Save(document.string());
		const auto initialPaths = paths();
		const auto initial = files(managed);
		ASSERT_EQ(initial.size(), 4u) << "Two independent shader/include groups";
		ASSERT_NE(initialPaths[0], initialPaths[1]);
		for (const auto& path : initialPaths)
		{
			ASSERT_TRUE(fs::is_regular_file(path));
			ASSERT_TRUE(fs::is_regular_file(path.parent_path() / "common.glsl"));
		}
		EXPECT_EQ(bytes(initialPaths[0]), bytes(initialPaths[1]));
		EXPECT_EQ(bytes(initialPaths[0].parent_path() / "common.glsl"),
			bytes(initialPaths[1].parent_path() / "common.glsl"));
		for (int cycle = 0; cycle < 3; ++cycle)
		{
			editor.GetOperations().Undo();
			ASSERT_FALSE(editor.GetResourceManager().Contains(secondUid));
			editor.GetOperations().Redo();
			project.Save(document.string()); // Replay and save without reopening.
			ASSERT_EQ(paths(), initialPaths) << "Publication changed a UID's owned source path";
			EXPECT_EQ(files(managed), initial) << "Same-document replay grew managed assets";
		}
		project.Save(savedAs.string());
		const auto moved = files(savedAsManaged);
		ASSERT_EQ(moved.size(), initial.size());
		const auto movedPaths = paths();
		ASSERT_NE(movedPaths[0], movedPaths[1]);
		for (const auto& path : movedPaths)
		{
			ASSERT_TRUE(fs::is_regular_file(path));
			ASSERT_TRUE(fs::is_regular_file(path.parent_path() / "common.glsl"));
		}
		EXPECT_EQ(bytes(movedPaths[0]), bytes(movedPaths[1]));
		EXPECT_EQ(bytes(movedPaths[0].parent_path() / "common.glsl"),
			bytes(movedPaths[1].parent_path() / "common.glsl"));
		for (int cycle = 0; cycle < 3; ++cycle)
		{
			editor.GetOperations().Undo();
			editor.GetOperations().Redo();
			project.Save(savedAs.string());
			ASSERT_EQ(paths(), movedPaths) << "Save As replay changed a UID's source path";
			EXPECT_EQ(files(savedAsManaged), moved) << "Save As replay grew managed assets";
		}
		EXPECT_EQ(editor.GetResourceManager().ExternalId(unrelatedUid), "Other:unrelated_node");
		EXPECT_FALSE(editor.GetResourceManager().GetLive(unrelatedUid));
	}
	const auto before = files(savedAsManaged);
	ASSERT_FALSE(before.empty());
	fs::remove_all(package);
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	reopened.BeginLoad();
	neurus::project::Project project;
	project.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
	project.Register<neurus::project::HistoryComponent>(reopened.GetOperations());
	project.Load(savedAs.string());
	reopened.FinishLoad();
	const auto priorArchive = nlohmann::json::parse(bytes(savedAs));
	const auto& priorRecords = priorArchive["project"]["m_resources"]["resources_"];
	const auto priorUnrelated = std::ranges::find_if(priorRecords, [unrelatedUid](const auto& record) {
		return record.at("key") == unrelatedUid;
	});
	ASSERT_NE(priorUnrelated, priorRecords.end());
	ASSERT_EQ(priorUnrelated->at("external"), "Other:unrelated_node");
	ASSERT_FALSE(priorUnrelated->contains("data"));
	EXPECT_EQ(reopened.GetResourceManager().ExternalId(unrelatedUid), "Other:unrelated_node");
	EXPECT_FALSE(reopened.GetResourceManager().GetLive(unrelatedUid));
	ASSERT_EQ(reopened.GetHistory().undo.size(), 2u);
	ASSERT_TRUE(reopened.GetResourceManager().Get<neurus::ComputeShader>(firstUid));
	ASSERT_TRUE(reopened.GetResourceManager().Get<neurus::ComputeShader>(secondUid));
	const auto reopenedPaths = std::array{
		reopened.GetResourceManager().Get<neurus::ComputeShader>(firstUid)->GetStage(neurus::ShaderType::COMPUTE).path.Resolve(),
		reopened.GetResourceManager().Get<neurus::ComputeShader>(secondUid)->GetStage(neurus::ShaderType::COMPUTE).path.Resolve()};
	ASSERT_NE(reopenedPaths[0], reopenedPaths[1]);
	for (const auto& path : reopenedPaths)
	{
		const auto relative = fs::relative(path, savedAsManaged);
		ASSERT_FALSE(relative.empty());
		EXPECT_FALSE(relative.is_absolute());
		EXPECT_NE(*relative.begin(), "..");
	}
	reopened.GetOperations().Undo();
	ASSERT_FALSE(reopened.GetResourceManager().Contains(secondUid));
	reopened.GetOperations().Redo();
	ASSERT_TRUE(reopened.GetResourceManager().Get<neurus::ComputeShader>(firstUid));
	ASSERT_TRUE(reopened.GetResourceManager().Get<neurus::ComputeShader>(secondUid));
	ASSERT_EQ(reopened.GetHistory().undo.size(), 2u);
	project.Save(savedAs.string()); // Replay restores transient files until publication.
	EXPECT_EQ(reopened.GetResourceManager().Get<neurus::ComputeShader>(firstUid)->GetStage(neurus::ShaderType::COMPUTE).path.Resolve(), reopenedPaths[0]);
	EXPECT_EQ(reopened.GetResourceManager().Get<neurus::ComputeShader>(secondUid)->GetStage(neurus::ShaderType::COMPUTE).path.Resolve(), reopenedPaths[1]);
	const auto after = files(savedAsManaged);
	EXPECT_EQ(after.size(), before.size()) << "History replay must not add source-N copies of existing managed files";
	EXPECT_EQ(after, before) << "Independent shader sources and nested includes should retain their managed paths";
	const auto finalArchive = nlohmann::json::parse(bytes(savedAs));
	const auto& finalRecords = finalArchive["project"]["m_resources"]["resources_"];
	const auto finalUnrelated = std::ranges::find_if(finalRecords, [unrelatedUid](const auto& record) {
		return record.at("key") == unrelatedUid;
	});
	ASSERT_NE(finalUnrelated, finalRecords.end());
	EXPECT_EQ(*finalUnrelated, *priorUnrelated) << "Deferred unrelated record changed on provider-free save";
	EXPECT_FALSE(reopened.GetResourceManager().GetLive(unrelatedUid));

	// Undo leaves the managed group behind. If another writer changes an include,
	// redo must not overwrite it or silently adopt its bytes as the replay source.
	// A missing include must likewise be republished from the operation archive.
	const auto expectedSource = bytes(reopenedPaths[1]);
	const auto expectedInclude = bytes(reopenedPaths[1].parent_path() / "common.glsl");
	ASSERT_FALSE(expectedSource.empty());
	ASSERT_FALSE(expectedInclude.empty());
	fs::path previousSource = reopenedPaths[1];
	for (const bool missing : {false, true})
	{
		SCOPED_TRACE(missing ? "missing managed include" : "changed managed include");
		reopened.GetOperations().Undo();
		ASSERT_FALSE(reopened.GetResourceManager().Contains(secondUid));
		const auto oldInclude = previousSource.parent_path() / "common.glsl";
		if (missing)
		{
			ASSERT_TRUE(fs::remove(oldInclude));
		}
		else
		{
			std::ofstream(oldInclude, std::ios::binary | std::ios::trunc) << "// independently modified include\n";
			ASSERT_EQ(bytes(oldInclude), "// independently modified include\n");
		}
		const auto oldIncludeBytes = missing ? std::string{} : bytes(oldInclude);
		const auto documentBefore = bytes(savedAs);
		reopened.GetOperations().Redo();
		ASSERT_TRUE(reopened.GetResourceManager().Contains(secondUid));
		if (missing)
		{
			// Inject a late failure only when replay needs a fresh private group.
			// The staged JSON and newly created files must roll back together.
			class RefuseReplace final : public neurus::project::detail::ProjectSaveIO
			{
			public:
				bool reached = false;
				void Replace(const fs::path& staged, const fs::path& target) override
				{
					EXPECT_TRUE(fs::is_regular_file(staged));
					EXPECT_TRUE(fs::is_regular_file(target));
					reached = true;
					throw fs::filesystem_error("replace refused", staged, target,
						std::make_error_code(std::errc::permission_denied));
				}
			} failure;
			const auto beforeFailure = files(savedAsManaged);
			const auto groupsBefore = [&]() {
				std::set<fs::path> groups;
				for (const auto& entry : fs::directory_iterator(savedAsManaged))
					groups.insert(entry.path().filename());
				return groups;
			}();
			EXPECT_THROW(neurus::project::detail::SaveProjectFile(project, savedAs.string(), failure),
				fs::filesystem_error);
			ASSERT_TRUE(failure.reached);
			EXPECT_EQ(bytes(savedAs), documentBefore);
			EXPECT_EQ(files(savedAsManaged), beforeFailure) << "Failed replacement leaked a private group";
			std::set<fs::path> groupsAfter;
			for (const auto& entry : fs::directory_iterator(savedAsManaged))
				groupsAfter.insert(entry.path().filename());
			EXPECT_EQ(groupsAfter, groupsBefore) << "Failed replacement left an empty source group";
			EXPECT_FALSE(fs::exists(oldInclude));
		}
		project.Save(savedAs.string());
		const auto current = reopened.GetResourceManager().Get<neurus::ComputeShader>(secondUid);
		ASSERT_TRUE(current);
		const auto privateSource = current->GetStage(neurus::ShaderType::COMPUTE).path.Resolve();
		ASSERT_NE(privateSource, previousSource) << "Replay adopted a changed/missing managed include";
		ASSERT_NE(privateSource.parent_path(), reopenedPaths[0].parent_path());
		ASSERT_TRUE(fs::is_regular_file(privateSource));
		ASSERT_TRUE(fs::is_regular_file(privateSource.parent_path() / "common.glsl"));
		EXPECT_EQ(bytes(privateSource), expectedSource);
		EXPECT_EQ(bytes(privateSource.parent_path() / "common.glsl"), expectedInclude);
		EXPECT_EQ(fs::exists(oldInclude), !missing);
		if (!missing) EXPECT_EQ(bytes(oldInclude), oldIncludeBytes);
		const auto archive = nlohmann::json::parse(bytes(savedAs));
		const auto& records = archive["project"]["m_resources"]["resources_"];
		const auto record = std::ranges::find_if(records, [secondUid](const auto& entry) {
			return entry.at("key") == secondUid;
		});
		ASSERT_NE(record, records.end());
		ASSERT_TRUE(record->contains("data"));
		const auto recorded = record->at("data").at("stages").at(0).at("value").at("path").get<std::string>();
		EXPECT_EQ(fs::weakly_canonical(savedAs.parent_path() / recorded), privateSource);
		const auto& unrelatedRecords = archive["project"]["m_resources"]["resources_"];
		const auto stillUnrelated = std::ranges::find_if(unrelatedRecords, [unrelatedUid](const auto& entry) {
			return entry.at("key") == unrelatedUid;
		});
		ASSERT_NE(stillUnrelated, unrelatedRecords.end());
		EXPECT_EQ(*stillUnrelated, *priorUnrelated);
		EXPECT_FALSE(reopened.GetResourceManager().GetLive(unrelatedUid));
		previousSource = privateSource;
	}
}

TEST(EditorRenderGraph, GenericAppendReplayKeepsDistinctConcreteAndStageSourcesWithoutProvider)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_append_distinct_sources_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { fs::path path; ~RemoveRoot() { std::error_code ignored; fs::remove_all(path, ignored); } } cleanup{root};
	InstallReviewTwoProvider(root);
	const auto package = root / "Neurus" / "versions" / "1.0" / std::string(64, 'a');
	const auto libraryPath = package / "render_graphs/preview.neurus.json";
	const auto originalStage = package / "res/shaders/tint.comp.glsl";
	const auto originalConcrete = package / "res/shaders/alternate.comp.glsl";
	fs::copy_file(originalStage, originalConcrete);
	{
		std::ifstream input(libraryPath);
		auto library = nlohmann::ordered_json::parse(input);
		auto& records = library["project"]["m_resources"]["resources_"];
		const auto shader = std::ranges::find_if(records, [](const auto& record) {
			return record.at("key") == 1;
		});
		ASSERT_NE(shader, records.end());
		shader->at("data")["m_compPath"] = "../res/shaders/alternate.comp.glsl";
		ASSERT_NE(shader->at("data").at("m_compPath"),
			shader->at("data").at("stages").at(0).at("value").at("path"));
		library["project"]["proj_exports"]["exports"].push_back(
			{{"id", "tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"}});
		std::ofstream(libraryPath) << library.dump();
	}
	std::ifstream registryInput(root / "registry.json");
	auto registry = nlohmann::ordered_json::parse(registryInput);
	registryInput.close();
	registry["plugins"]["Neurus"]["manifest"]["exports"].push_back(
		{{"id", "Neurus:tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"},
			{"source", "render_graphs/preview.neurus.json"}});
	std::ofstream(package / "manifest.json") << registry["plugins"]["Neurus"]["manifest"].dump();
	std::ofstream(root / "registry.json") << registry.dump();
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	ASSERT_TRUE(plugins.Info("Neurus"));
	ASSERT_TRUE(plugins.Info("Neurus")->activeEnabled) << plugins.Info("Neurus")->diagnostic;

	const auto document = root / "distinct_sources.neurus.json";
	const auto bundle = fs::path(document.string() + ".assets");
	const auto bytes = [](const fs::path& path) {
		std::ifstream input(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>{});
	};
	const auto files = [&]() {
		std::map<fs::path, std::string> result;
		if (fs::exists(bundle))
			for (const auto& entry : fs::recursive_directory_iterator(bundle))
				if (entry.is_regular_file()) result.emplace(entry.path().lexically_relative(bundle), bytes(entry.path()));
		return result;
	};
	const auto recordedPaths = [&](int uid) {
		const auto archive = nlohmann::ordered_json::parse(bytes(document));
		const auto& records = archive.at("project").at("m_resources").at("resources_");
		const auto record = std::ranges::find_if(records, [uid](const auto& entry) {
			return entry.at("key") == uid;
		});
		EXPECT_NE(record, records.end());
		if (record == records.end()) return std::array<fs::path, 2>{};
		const auto& data = record->at("data");
		return std::array{
			fs::weakly_canonical(root / data.at("m_compPath").get<std::string>()),
			fs::weakly_canonical(root / data.at("stages").at(0).at("value").at("path").get<std::string>())};
	};
	int firstUid = 0, secondUid = 0;
	{
		neurus::Editor editor(nullptr, {}, &plugins);
		editor.Initialize();
		editor.NewScene();
		std::string error, type;
		for (auto* uid : {&firstUid, &secondUid})
		{
			editor.GetEventQueue().Emit(neurus::editor::intent::AppendAsset{
				"Neurus:tint_shader", plugins.Snapshot().generation, uid, &error, &type});
			ASSERT_TRUE(error.empty()) << error;
			ASSERT_GT(*uid, 0);
			ASSERT_EQ(type, "neurus::ComputeShader");
		}
		ASSERT_NE(firstUid, secondUid);
		neurus::project::Project project;
		project.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
		project.Register<neurus::project::HistoryComponent>(editor.GetOperations());
		project.Save(document.string());
	}
	const auto before = files();
	ASSERT_EQ(before.size(), 6u) << "Each append owns its concrete source, stage source and include";
	const auto firstPaths = recordedPaths(firstUid);
	const auto secondPaths = recordedPaths(secondUid);
	for (const auto& paths : {firstPaths, secondPaths})
	{
		ASSERT_NE(paths[0], paths[1]);
		for (const auto& path : paths)
		{
			ASSERT_TRUE(fs::is_regular_file(path)) << path;
			EXPECT_FALSE(bytes(path).empty());
		}
	}
	EXPECT_NE(firstPaths[0], secondPaths[0]);
	EXPECT_NE(firstPaths[1], secondPaths[1]);
	EXPECT_EQ(bytes(firstPaths[0]), bytes(secondPaths[0]));
	EXPECT_EQ(bytes(firstPaths[1]), bytes(secondPaths[1]));

	fs::remove_all(package);
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	reopened.BeginLoad();
	neurus::project::Project project;
	project.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
	project.Register<neurus::project::HistoryComponent>(reopened.GetOperations());
	project.Load(document.string());
	reopened.FinishLoad();
	ASSERT_EQ(reopened.GetHistory().undo.size(), 2u);
	reopened.GetOperations().Undo();
	ASSERT_FALSE(reopened.GetResourceManager().Contains(secondUid));
	reopened.GetOperations().Redo();
	ASSERT_TRUE(reopened.GetResourceManager().Contains(secondUid));
	project.Save(document.string());
	EXPECT_EQ(files().size(), before.size()) << "Replay duplicated managed sources";
	EXPECT_EQ(files(), before) << "Replay changed managed paths or bytes";
	EXPECT_EQ(recordedPaths(firstUid), firstPaths);
	EXPECT_EQ(recordedPaths(secondUid), secondPaths)
		<< "Concrete and stage paths must each remain stable for the same UID";

	neurus::Editor finalEditor(nullptr);
	finalEditor.Initialize();
	finalEditor.BeginLoad();
	neurus::project::Project finalProject;
	finalProject.Register<neurus::project::ResourceComponent>(finalEditor.GetResourceManager());
	finalProject.Register<neurus::project::HistoryComponent>(finalEditor.GetOperations());
	finalProject.Load(document.string());
	finalEditor.FinishLoad();
	EXPECT_EQ(recordedPaths(firstUid), firstPaths);
	EXPECT_EQ(recordedPaths(secondUid), secondPaths);
	EXPECT_EQ(files(), before);
}

TEST(EditorRenderGraph, GenericAppendUndoIgnoresUnresolvedUnrelatedExternalNode)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_unresolved_append_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { fs::path path; ~RemoveRoot() { std::error_code ignored; fs::remove_all(path, ignored); } } cleanup{root};
	InstallReviewTwoProvider(root);
	const auto package = root / "Neurus" / "versions" / "1.0" / std::string(64, 'a');
	const auto libraryPath = package / "render_graphs/preview.neurus.json";
	{
		std::ifstream input(libraryPath);
		auto library = nlohmann::ordered_json::parse(input);
		library["project"]["proj_exports"]["exports"].push_back(
			{{"id", "tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"}});
		std::ofstream(libraryPath) << library.dump();
	}
	std::ifstream registryInput(root / "registry.json");
	auto registry = nlohmann::ordered_json::parse(registryInput);
	registryInput.close();
	registry["plugins"]["Neurus"]["manifest"]["exports"].push_back(
		{{"id", "Neurus:tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"},
			{"source", "render_graphs/preview.neurus.json"}});
	std::ofstream(package / "manifest.json") << registry["plugins"]["Neurus"]["manifest"].dump();
	std::ofstream(root / "registry.json") << registry.dump();
	const auto document = root / "unresolved.neurus.json";
	int externalUid = 0;
	{
		neurus::Editor source(nullptr);
		source.Initialize();
		source.NewScene();
		externalUid = source.GetResourceManager().NextId();
		source.GetResourceManager().RegisterExternal(externalUid,
			typeid(neurus::RenderGraphNodeData), "Other:unrelated_node");
		neurus::project::Project saved;
		saved.Register<neurus::project::ResourceComponent>(source.GetResourceManager());
		saved.Save(document.string());
	}
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	ASSERT_TRUE(plugins.Info("Neurus"));
	ASSERT_TRUE(plugins.Info("Neurus")->activeEnabled) << plugins.Info("Neurus")->diagnostic;
	neurus::Editor editor(nullptr, {}, &plugins);
	editor.Initialize();
	editor.BeginLoad();
	neurus::project::Project loaded;
	loaded.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
	loaded.Load(document.string());
	editor.FinishLoad();
	auto& resources = editor.GetResourceManager();
	ASSERT_TRUE(resources.Contains(externalUid));
	ASSERT_EQ(resources.ExternalId(externalUid), "Other:unrelated_node");
	ASSERT_FALSE(resources.GetLive(externalUid));
	ASSERT_FALSE(resources.ArchivedRecord(externalUid));
	std::string error, type;
	int appended = 0;
	auto& events = editor.GetEventQueue();
	const auto history = editor.GetHistory().undo.size();
	events.Emit(neurus::editor::intent::AppendAsset{
		"Neurus:tint_shader", plugins.Snapshot().generation, &appended, &error, &type});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_GT(appended, 0);
	EXPECT_EQ(type, "neurus::ComputeShader");
	ASSERT_TRUE(resources.Get<neurus::ComputeShader>(appended));
	ASSERT_EQ(editor.GetHistory().undo.size(), history + 1);
	editor.GetOperations().Undo();
	EXPECT_FALSE(resources.Contains(appended));
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_EQ(resources.ExternalId(externalUid), "Other:unrelated_node");
	EXPECT_FALSE(resources.GetLive(externalUid));
	EXPECT_FALSE(resources.ArchivedRecord(externalUid));
	const auto beforeScope = resources.Size();
	const auto beforeUndo = editor.GetHistory().undo.size();
	const auto beforeRedo = editor.GetHistory().redo.size();
	editor.GetOperations().BeginScriptScope("Reject unrelated append");
	int rejected = 0;
	error.clear();
	events.Emit(neurus::editor::intent::AppendAsset{
		"Neurus:tint_shader", plugins.Snapshot().generation, &rejected, &error, &type});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_GT(rejected, 0);
	editor.GetOperations().EndScriptScope(false);
	EXPECT_FALSE(resources.Contains(rejected));
	EXPECT_EQ(resources.Size(), beforeScope);
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeUndo);
	EXPECT_EQ(editor.GetHistory().redo.size(), beforeRedo);
	EXPECT_EQ(resources.ExternalId(externalUid), "Other:unrelated_node");
	EXPECT_FALSE(resources.GetLive(externalUid));
	EXPECT_FALSE(resources.ArchivedRecord(externalUid));
}

TEST(EditorRenderGraph, AppendRollbackAndMakeLocalReplay)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_reference_make_local_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	const auto fixture = std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/plugin_templates";
	const std::string digest(64, 'a');
	const auto package = root / "Neurus" / "versions" / "1.0" / digest;
	for (const auto& path : {"passes/tint.neurus.json", "res/shaders/common.glsl", "res/shaders/tint.comp.glsl"})
	{
		std::filesystem::create_directories((package / path).parent_path());
		std::filesystem::copy_file(fixture / path, package / path);
	}
	const nlohmann::json manifest = {
		{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", "1.0"},
		{"display_name", "Neurus"}, {"manifest_digest", digest}, {"python_root", "res/python"},
		{"dependencies", nlohmann::json::array()}, {"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "passes/tint.neurus.json"}}})},
		{"exports", nlohmann::json::array({
			{{"id", "Neurus:tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"},
				{"source", "passes/tint.neurus.json"}},
			{{"id", "Neurus:tint"}, {"uid", 9}, {"type", "neurus::RenderGraphNodeData"},
				{"source", "passes/tint.neurus.json"}}})}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(root / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 5},
		{"plugins", {{"Neurus", {{"manifest", manifest}, {"generation", 5}, {"enabled", true}}}}}
	}.dump();
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	const auto catalog = plugins.Snapshot();
	ASSERT_EQ(catalog.plugins.size(), 1u);
	ASSERT_TRUE(catalog.plugins.front().activeEnabled) << catalog.plugins.front().diagnostic;
	const auto document = root / "localized.neurus.json";
	const auto referenceDocument = root / "reference.neurus.json";
	int uid = 0, graphUid = 0;
	{
		neurus::Editor editor(nullptr, {}, &plugins);
		editor.Initialize();
		editor.NewScene();
		auto& events = editor.GetEventQueue();
		std::string error;
		events.Emit(neurus::editor::intent::CreateRenderGraph{});
		graphUid = editor.GetRenderGraph().GetObjectID();
		const auto before = editor.GetHistory().undo.size();
		events.Emit(neurus::editor::intent::ReferenceAsset{"Neurus:tint_shader", &uid, &error});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_GT(uid, 0);
		EXPECT_EQ(editor.GetResourceManager().ExternalId(uid), "Neurus:tint_shader");
		EXPECT_EQ(editor.GetHistory().undo.size(), before + 1);
		const auto shader = editor.GetResourceManager().Get<neurus::ComputeShader>(uid);
		ASSERT_TRUE(shader);
		const auto original = shader->GetStage(neurus::ShaderType::COMPUTE).code;
		ASSERT_NE(original.find("ApplyTint"), std::string::npos);
		const auto editHistory = editor.GetHistory().undo.size();
		events.Emit(neurus::editor::intent::SetShaderUnitCode{
			uid, static_cast<int>(neurus::ShaderType::COMPUTE), original + "\n// forbidden\n", &error});
		EXPECT_FALSE(error.empty()) << "External definitions are read-only";
		EXPECT_EQ(shader->GetStage(neurus::ShaderType::COMPUTE).code, original);
		EXPECT_EQ(editor.GetHistory().undo.size(), editHistory);
		error.clear(); // The rejected edit's diagnostic must not taint later successful intents.
		std::string name;
		events.Emit(neurus::editor::intent::AddRenderGraphNode{
			"CustomComputePass", "referencing", &name, &error});
		ASSERT_TRUE(error.empty()) << error;
		events.Emit(neurus::editor::intent::SetRenderGraphShader{name, uid, &error});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_EQ(editor.GetRenderGraph().FindNode(name)->data.Pass()->shader.id(), uid);
		{
			neurus::project::Project reference;
			reference.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
			reference.Register<neurus::project::GraphComponent>(editor.GetRenderManager().GraphData(),
				editor.GetResourceManager(), editor.GetRenderManager().Problems());
			reference.Save(referenceDocument.string());
			nlohmann::json persisted;
			std::ifstream input(referenceDocument);
			ASSERT_TRUE(input.is_open());
			input >> persisted;
			const auto& resources = persisted.at("project").at("m_resources").at("resources_");
			const auto record = std::ranges::find_if(resources, [uid](const auto& item) {
				return item.at("key") == uid;
			});
			ASSERT_NE(record, resources.end());
			EXPECT_EQ(record->at("external"), "Neurus:tint_shader");
			EXPECT_FALSE(record->contains("data"));
		}
		{
			neurus::Editor inspected(nullptr, {}, &plugins);
			inspected.Initialize();
			inspected.BeginLoad();
			neurus::project::Project reference;
			reference.Register<neurus::project::ResourceComponent>(inspected.GetResourceManager());
			reference.Register<neurus::project::GraphComponent>(inspected.GetRenderManager().GraphData(),
				inspected.GetResourceManager(), inspected.GetRenderManager().Problems());
			reference.Load(referenceDocument.string());
			inspected.FinishLoad();
			EXPECT_EQ(inspected.GetResourceManager().ExternalId(uid), "Neurus:tint_shader");
			EXPECT_EQ(inspected.GetRenderGraph().FindNode("referencing")->data.Pass()->shader.id(), uid);
		}
		const auto beforeScope = editor.GetHistory().undo.size();
		const auto beforePool = editor.GetResourceManager().Size();
		const auto beforeGraph = neurus::project::ToRecord(editor.GetRenderGraph());
		editor.GetOperations().BeginScriptScope("Reject localization");
		events.Emit(neurus::editor::intent::MakeLocal{uid, &error});
		ASSERT_TRUE(error.empty()) << error;
		EXPECT_TRUE(editor.GetResourceManager().ExternalId(uid).empty());
		editor.GetOperations().EndScriptScope(false);
		EXPECT_EQ(editor.GetResourceManager().ExternalId(uid), "Neurus:tint_shader");
		EXPECT_EQ(editor.GetResourceManager().Size(), beforePool);
		EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), beforeGraph);
		EXPECT_EQ(editor.GetHistory().undo.size(), beforeScope);
		EXPECT_EQ(editor.GetRenderGraph().FindNode(name)->data.Pass()->shader.id(), uid);
		events.Emit(neurus::editor::intent::MakeLocal{uid, &error});
		ASSERT_TRUE(error.empty()) << error;
		EXPECT_TRUE(editor.GetResourceManager().ExternalId(uid).empty());
		EXPECT_EQ(editor.GetRenderGraph().FindNode(name)->data.Pass()->shader.id(), uid);
		EXPECT_NE(editor.GetRenderGraph().FindNode(name)->data.Pass()->shader->GetStage(
			neurus::ShaderType::COMPUTE).code.find("ApplyTint"), std::string::npos);
		editor.GetOperations().Undo();
		EXPECT_EQ(editor.GetResourceManager().ExternalId(uid), "Neurus:tint_shader");
		EXPECT_EQ(editor.GetRenderGraph().FindNode(name)->data.Pass()->shader.id(), uid);
		editor.GetOperations().Redo();
		EXPECT_TRUE(editor.GetResourceManager().ExternalId(uid).empty());
		EXPECT_EQ(editor.GetRenderGraph().FindNode(name)->data.Pass()->shader.id(), uid);
		neurus::project::Project saved;
		saved.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
		saved.Register<neurus::project::GraphComponent>(editor.GetRenderManager().GraphData(),
			editor.GetResourceManager(), editor.GetRenderManager().Problems());
		saved.Register<neurus::project::HistoryComponent>(editor.GetOperations());
		saved.Save(document.string());
	}
	std::filesystem::remove_all(package);
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	reopened.BeginLoad();
	neurus::project::Project loaded;
	loaded.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
	loaded.Register<neurus::project::GraphComponent>(reopened.GetRenderManager().GraphData(),
		reopened.GetResourceManager(), reopened.GetRenderManager().Problems());
	loaded.Register<neurus::project::HistoryComponent>(reopened.GetOperations());
	loaded.Load(document.string());
	reopened.FinishLoad();
	EXPECT_EQ(reopened.GetRenderGraph().GetObjectID(), graphUid);
	EXPECT_TRUE(reopened.GetResourceManager().ExternalId(uid).empty());
	const auto* node = reopened.GetRenderGraph().FindNode("referencing");
	ASSERT_NE(node, nullptr);
	ASSERT_TRUE(node->data.Pass() && node->data.Pass()->shader);
	EXPECT_EQ(node->data.Pass()->shader.id(), uid);
	const auto& path = node->data.Pass()->shader->GetStage(neurus::ShaderType::COMPUTE).path;
	ASSERT_TRUE(path.IsBound());
	EXPECT_TRUE(std::filesystem::is_regular_file(path.Resolve()));
	EXPECT_TRUE(std::filesystem::is_regular_file(path.Resolve().parent_path() / "common.glsl"));
	std::ifstream input(document);
	ASSERT_TRUE(input.is_open());
	const std::string savedText(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>{});
	EXPECT_EQ(savedText.find("\"external\": \"Neurus:tint_shader\""), std::string::npos);
	reopened.GetOperations().Undo(); // Make Local, after reopening without the provider.
	EXPECT_EQ(reopened.GetResourceManager().ExternalId(uid), "Neurus:tint_shader");
	EXPECT_TRUE(reopened.GetResourceManager().IsReadOnly(uid));
	ASSERT_NE(reopened.GetRenderGraph().FindNode("referencing"), nullptr);
	EXPECT_EQ(reopened.GetRenderGraph().FindNode("referencing")->data.Pass()->shader.id(), uid);
	reopened.GetOperations().Undo(); // Graph-local shader assignment.
	reopened.GetOperations().Undo(); // Local graph node creation.
	reopened.GetOperations().Undo(); // Original Reference.
	EXPECT_FALSE(reopened.GetResourceManager().Contains(uid));
	reopened.GetOperations().Redo(); // Restore Reference from saved history, no provider.
	EXPECT_EQ(reopened.GetResourceManager().ExternalId(uid), "Neurus:tint_shader");
	EXPECT_TRUE(reopened.GetResourceManager().IsReadOnly(uid));
	reopened.GetOperations().Redo();
	reopened.GetOperations().Redo();
	reopened.GetOperations().Redo(); // Make Local again.
	EXPECT_TRUE(reopened.GetResourceManager().ExternalId(uid).empty());
	const auto* replayed = reopened.GetRenderGraph().FindNode("referencing");
	ASSERT_NE(replayed, nullptr);
	ASSERT_TRUE(replayed->data.Pass() && replayed->data.Pass()->shader);
	EXPECT_EQ(replayed->data.Pass()->shader.id(), uid);
	EXPECT_NE(replayed->data.Pass()->shader->GetStage(neurus::ShaderType::COMPUTE).code.find("ApplyTint"),
		std::string::npos);
}

TEST(EditorRenderGraph, ReferenceSessionDoesNotMixProviderGenerationsAcrossRefresh)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_reference_pinning_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	const auto fixture = std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/plugin_templates";
	const auto install = [&](const std::string& version, char digestChar, const std::string& shaderName) {
		const std::string digest(64, digestChar);
		const auto package = root / "Neurus" / "versions" / version / digest;
		for (const auto* path : {"passes/tint.neurus.json", "res/shaders/common.glsl", "res/shaders/tint.comp.glsl"})
		{
			std::filesystem::create_directories((package / path).parent_path());
			std::filesystem::copy_file(fixture / path, package / path);
		}
		nlohmann::ordered_json source;
		{
			std::ifstream input(package / "passes/tint.neurus.json");
			input >> source;
		}
		source.at("project").at("m_resources").at("resources_").at(0).at("data").at("value0").at("m_name") = shaderName;
		std::ofstream(package / "passes/tint.neurus.json") << source.dump();
		const auto manifest = nlohmann::json{
			{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", version},
			{"display_name", "Neurus"}, {"manifest_digest", digest}, {"python_root", "res/python"},
			{"dependencies", nlohmann::json::array()}, {"contributions", nlohmann::json::array()},
			{"libraries", nlohmann::json::array({{{"source", "passes/tint.neurus.json"}}})},
			{"exports", nlohmann::json::array({
				{{"id", "Neurus:tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"},
					{"source", "passes/tint.neurus.json"}},
				{{"id", "Neurus:tint"}, {"uid", 9}, {"type", "neurus::RenderGraphNodeData"},
					{"source", "passes/tint.neurus.json"}}})}
		};
		std::ofstream(package / "manifest.json") << manifest.dump();
		return manifest;
	};
	const auto publish = [&](const nlohmann::json& manifest, int generation) {
		std::ofstream(root / "registry.json") << nlohmann::json{
			{"schema_version", 1}, {"generation", generation},
			{"plugins", {{"Neurus", {{"manifest", manifest}, {"generation", generation}, {"enabled", true}}}}}
		}.dump();
	};
	const auto firstManifest = install("1.0", 'a', "PinnedGenerationOne");
	publish(firstManifest, 5);
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	ASSERT_TRUE(plugins.Snapshot().plugins.front().activeEnabled)
		<< plugins.Snapshot().plugins.front().diagnostic;
	neurus::Editor pinned(nullptr, {}, &plugins);
	pinned.Initialize();
	pinned.NewScene();
	std::string error;
	int firstUid = 0;
	pinned.GetEventQueue().Emit(neurus::editor::intent::ReferenceAsset{
		"Neurus:tint_shader", &firstUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_GT(firstUid, 0);
	const auto first = pinned.GetResourceManager().Get<neurus::ComputeShader>(firstUid);
	ASSERT_TRUE(first);
	EXPECT_EQ(first->GetName(), "PinnedGenerationOne");
	const auto secondManifest = install("1.1", 'b', "FreshGenerationTwo");
	publish(secondManifest, 6);
	plugins.Refresh();
	ASSERT_EQ(plugins.Snapshot().generation, 6u);
	ASSERT_TRUE(plugins.Snapshot().plugins.front().activeEnabled)
		<< plugins.Snapshot().plugins.front().diagnostic;
	const auto beforeSecond = pinned.GetResourceManager().Size();
	int secondUid = 0;
	pinned.GetEventQueue().Emit(neurus::editor::intent::ReferenceAsset{
		"Neurus:tint_shader", &secondUid, &error});
	if (error.empty())
	{
		ASSERT_GT(secondUid, 0);
		EXPECT_NE(secondUid, firstUid);
		const auto second = pinned.GetResourceManager().Get<neurus::ComputeShader>(secondUid);
		ASSERT_TRUE(second);
		EXPECT_EQ(second->GetName(), "PinnedGenerationOne.001")
			<< "An open project's references must not silently adopt a later provider revision";
		EXPECT_EQ(pinned.GetResourceManager().ExternalId(secondUid), "Neurus:tint_shader");
		EXPECT_EQ(pinned.GetResourceManager().Size(), beforeSecond + 1);
	}
	else
	{
		EXPECT_EQ(secondUid, 0);
		EXPECT_EQ(pinned.GetResourceManager().Size(), beforeSecond);
	}
	EXPECT_EQ(first->GetName(), "PinnedGenerationOne");
	EXPECT_EQ(pinned.GetResourceManager().ExternalId(firstUid), "Neurus:tint_shader");
	int appendedUid = 0;
	std::string appendError;
	pinned.GetEventQueue().Emit(neurus::editor::intent::AppendShaderExport{
		"Neurus:tint_shader", 0, &appendedUid, &appendError});
	if (appendError.empty())
	{
		ASSERT_GT(appendedUid, 0);
		const auto appended = pinned.GetResourceManager().Get<neurus::ComputeShader>(appendedUid);
		ASSERT_TRUE(appended);
		EXPECT_EQ(appended->GetName(), secondUid ? "PinnedGenerationOne.002" : "PinnedGenerationOne.001")
			<< "Append into the open project must not silently mix provider revisions";
		EXPECT_NE(appendedUid, firstUid);
		if (secondUid) EXPECT_NE(appendedUid, secondUid);
		EXPECT_TRUE(pinned.GetResourceManager().ExternalId(appendedUid).empty());
	}
	else
	{
		EXPECT_EQ(appendedUid, 0);
		EXPECT_EQ(pinned.GetResourceManager().Size(), beforeSecond + (secondUid ? 1u : 0u));
	}
	EXPECT_EQ(first->GetName(), "PinnedGenerationOne");
	EXPECT_EQ(pinned.GetResourceManager().ExternalId(firstUid), "Neurus:tint_shader");
	neurus::Editor fresh(nullptr, {}, &plugins);
	fresh.Initialize();
	fresh.NewScene();
	int freshUid = 0;
	std::string freshError;
	fresh.GetEventQueue().Emit(neurus::editor::intent::ReferenceAsset{
		"Neurus:tint_shader", &freshUid, &freshError});
	ASSERT_TRUE(freshError.empty()) << freshError;
	ASSERT_GT(freshUid, 0);
	const auto updated = fresh.GetResourceManager().Get<neurus::ComputeShader>(freshUid);
	ASSERT_TRUE(updated);
	EXPECT_EQ(updated->GetName(), "FreshGenerationTwo");
}

TEST(EditorRenderGraph, PinnedExportGenerationSurvivesUnrelatedCatalogRefresh)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_pinned_unrelated_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	InstallReviewTwoProvider(root);
	// The graph fixture contains shader UID 1, but exports only graph/node.
	// Publish it as a shader export in both the library and manifest.
	const auto package = root / "Neurus" / "versions" / "1.0" / std::string(64, 'a');
	const auto libraryPath = package / "render_graphs/preview.neurus.json";
	{
		std::ifstream input(libraryPath);
		auto library = nlohmann::ordered_json::parse(input);
		library["project"]["proj_exports"]["exports"].push_back(
			{{"id", "tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"}});
		std::ofstream(libraryPath) << library.dump();
	}
	std::ifstream registryInput(root / "registry.json");
	auto registry = nlohmann::ordered_json::parse(registryInput);
	registryInput.close();
	auto& manifest = registry["plugins"]["Neurus"]["manifest"];
	manifest["exports"].push_back({{"id", "Neurus:tint_shader"}, {"uid", 1},
		{"type", "neurus::ComputeShader"}, {"source", "render_graphs/preview.neurus.json"}});
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(root / "registry.json") << registry.dump();
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	const auto pinnedGeneration = plugins.Snapshot().generation;
	ASSERT_EQ(pinnedGeneration, 5u);
	ASSERT_TRUE(plugins.Info("Neurus"));
	ASSERT_TRUE(plugins.Info("Neurus")->activeEnabled) << plugins.Info("Neurus")->diagnostic;
	neurus::Editor editor(nullptr, {}, &plugins);
	editor.Initialize();
	editor.NewScene();
	const auto initialCatalog = editor.DocumentPluginCatalog();
	ASSERT_EQ(initialCatalog.generation, pinnedGeneration);
	ASSERT_EQ(initialCatalog.plugins.size(), 1u);
	ASSERT_EQ(initialCatalog.plugins.front().exports.size(), 3u);
	EXPECT_EQ(initialCatalog.plugins.front().exports.back().id, "Neurus:tint_shader");
	std::string error;
	int original = 0;
	editor.GetEventQueue().Emit(neurus::editor::intent::ReferenceAsset{
		"Neurus:tint_node", &original, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_GT(original, 0);
	const auto pinnedManifest = registry["plugins"]["Neurus"]["manifest"];
	const auto unrelatedRoot = root / "Unrelated" / "versions" / "1.0" / std::string(64, 'b');
	std::filesystem::create_directories(unrelatedRoot);
	const nlohmann::ordered_json unrelated = {
		{"name", "Unrelated"}, {"namespace", "Unrelated"}, {"version", "1.0"},
		{"display_name", "Unrelated"}, {"manifest_digest", std::string(64, 'b')},
		{"python_root", "res/python"}, {"dependencies", nlohmann::ordered_json::array()},
		{"contributions", nlohmann::ordered_json::array()}, {"libraries", nlohmann::ordered_json::array()},
		{"exports", nlohmann::ordered_json::array()}};
	std::ofstream(unrelatedRoot / "manifest.json") << unrelated.dump();
	registry["generation"] = 6;
	registry["plugins"]["Neurus"]["generation"] = 6;
	registry["plugins"]["Unrelated"] = {{"manifest", unrelated}, {"generation", 6}, {"enabled", true}};
	std::ofstream(root / "registry.json") << registry.dump();
	plugins.Refresh();
	ASSERT_EQ(plugins.Snapshot().generation, 6u);
	const auto documentCatalog = editor.DocumentPluginCatalog();
	EXPECT_EQ(documentCatalog.generation, pinnedGeneration);
	ASSERT_EQ(documentCatalog.plugins.size(), 1u);
	EXPECT_EQ(documentCatalog.plugins.front().manifestDigest,
		pinnedManifest.at("manifest_digest").get<std::string>());
	ASSERT_EQ(documentCatalog.plugins.front().exports.size(), 3u);
	EXPECT_EQ(documentCatalog.plugins.front().exports.back().id, "Neurus:tint_shader");
	ASSERT_TRUE(plugins.Info("Neurus"));
	ASSERT_EQ(plugins.Info("Neurus")->manifestDigest, pinnedManifest.at("manifest_digest").get<std::string>());
	int appended = 0;
	const auto before = editor.GetResourceManager().Size();
	editor.GetEventQueue().Emit(neurus::editor::intent::AppendShaderExport{
		"Neurus:tint_shader", pinnedGeneration, &appended, &error});
	EXPECT_TRUE(error.empty()) << error;
	EXPECT_GT(appended, 0);
	EXPECT_EQ(editor.GetResourceManager().Size(), before + 1);
	const auto appendedShader = editor.GetResourceManager().Get<neurus::ComputeShader>(appended);
	ASSERT_TRUE(appendedShader);
	EXPECT_TRUE(editor.GetResourceManager().ExternalId(appended).empty());
	int conflict = 0;
	error.clear();
	editor.GetEventQueue().Emit(neurus::editor::intent::AppendShaderExport{
		"Neurus:tint_shader", plugins.Snapshot().generation, &conflict, &error});
	EXPECT_EQ(conflict, 0);
	EXPECT_FALSE(error.empty()) << "The live generation must not replace the document's pinned selection";
	EXPECT_EQ(editor.GetResourceManager().Size(), before + 1);
	editor.NewScene();
	const auto replacementCatalog = editor.DocumentPluginCatalog();
	EXPECT_EQ(replacementCatalog.generation, plugins.Snapshot().generation);
	ASSERT_EQ(replacementCatalog.plugins.size(), 2u);
	const auto replacementSize = editor.GetResourceManager().Size();
	error.clear();
	int replacement = 0;
	editor.GetEventQueue().Emit(neurus::editor::intent::AppendShaderExport{
		"Neurus:tint_shader", pinnedGeneration, &replacement, &error});
	EXPECT_EQ(replacement, 0);
	EXPECT_FALSE(error.empty()) << "A replacement document must not inherit the old selection";
	EXPECT_EQ(editor.GetResourceManager().Size(), replacementSize);
}

TEST(EditorRenderGraph, GenericAppendUndoKeepsShaderInUnmountedShallowCopy)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_local_shared_shader_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { fs::path path; ~RemoveRoot() { std::error_code ignored; fs::remove_all(path, ignored); } } cleanup{root};
	InstallReviewTwoProvider(root);
	const auto package = root / "Neurus" / "versions" / "1.0" / std::string(64, 'a');
	const auto libraryPath = package / "render_graphs/preview.neurus.json";
	{
		std::ifstream input(libraryPath);
		auto library = nlohmann::ordered_json::parse(input);
		library["project"]["proj_exports"]["exports"].push_back(
			{{"id", "tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"}});
		std::ofstream(libraryPath) << library.dump();
	}
	std::ifstream registryInput(root / "registry.json");
	auto registry = nlohmann::ordered_json::parse(registryInput);
	registryInput.close();
	registry["plugins"]["Neurus"]["manifest"]["exports"].push_back(
		{{"id", "Neurus:tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"},
			{"source", "render_graphs/preview.neurus.json"}});
	std::ofstream(package / "manifest.json") << registry["plugins"]["Neurus"]["manifest"].dump();
	std::ofstream(root / "registry.json") << registry.dump();
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	ASSERT_TRUE(plugins.Info("Neurus"));
	ASSERT_TRUE(plugins.Info("Neurus")->activeEnabled) << plugins.Info("Neurus")->diagnostic;
	const auto document = root / "local_shared_shader.neurus.json";
	int shaderUid = 0, copyUid = 0;
	{
		neurus::Editor editor(nullptr, {}, &plugins);
		editor.Initialize();
		editor.NewScene();
		auto& bus = editor.GetEventQueue();
		bus.Emit(neurus::editor::intent::CreateRenderGraph{});
		std::string error, node, copy, createdType;
		bus.Emit(neurus::editor::intent::AddRenderGraphNode{
			"CustomComputePass", "local_pass", &node, &error});
		ASSERT_TRUE(error.empty()) << error;
		const auto beforeMismatch = editor.GetHistory().undo.size();
		int mismatchUid = -1;
		bus.Emit(neurus::editor::intent::ReferenceAsset{
			"Neurus:tint_node", &mismatchUid, &error, "neurus::ComputeShader"});
		EXPECT_FALSE(error.empty()) << "Incompatible typed references must fail before import";
		EXPECT_EQ(mismatchUid, 0);
		EXPECT_EQ(editor.GetHistory().undo.size(), beforeMismatch);
		error.clear();
		bus.Emit(neurus::editor::intent::AppendAsset{
			"Neurus:tint_shader", plugins.Snapshot().generation, &shaderUid, &error, &createdType});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_GT(shaderUid, 0);
		EXPECT_EQ(createdType, "neurus::ComputeShader");
		ASSERT_TRUE(editor.GetResourceManager().Get<neurus::ComputeShader>(shaderUid));
		bus.Emit(neurus::editor::intent::SetRenderGraphShader{node, shaderUid, &error});
		ASSERT_TRUE(error.empty()) << error;
		bus.Emit(neurus::editor::intent::DuplicateRenderGraphNode{
			node, "local_copy", false, &copy, &error});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_NE(editor.GetRenderGraph().FindNode(copy), nullptr);
		copyUid = editor.GetRenderGraph().NodeUid(*editor.GetRenderGraph().FindNode(copy));
		const auto pooledCopy = editor.GetResourceManager().Get<neurus::RenderGraphNodeData>(copyUid);
		ASSERT_TRUE(pooledCopy && pooledCopy->Pass() && pooledCopy->Pass()->shader);
		const auto* shaderPointer = pooledCopy->Pass()->shader.get();
		EXPECT_EQ(shaderPointer, editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid).get());
		editor.GetOperations().Undo(); // Unmount the copy; its pooled definition still owns the shader.
		EXPECT_EQ(editor.GetRenderGraph().FindNode(copy), nullptr);
		ASSERT_TRUE(editor.GetResourceManager().Contains(copyUid));
		editor.GetOperations().Undo(); // Clear the original node's shader.
		ASSERT_TRUE(editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid));
		ASSERT_TRUE(pooledCopy->Pass()->shader);
		EXPECT_EQ(pooledCopy->Pass()->shader.get(), shaderPointer);
		const auto beforeUndo = editor.GetHistory().undo.size();
		const auto beforeRedo = editor.GetHistory().redo.size();
		editor.GetOperations().Undo(); // Must preserve the pooled copy's incoming reference or reject atomically.
		EXPECT_EQ(editor.GetHistory().undo.size(), beforeUndo);
		EXPECT_EQ(editor.GetHistory().redo.size(), beforeRedo);
		ASSERT_TRUE(editor.GetResourceManager().Contains(shaderUid));
		EXPECT_EQ(editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid).get(), shaderPointer);
		ASSERT_TRUE(pooledCopy->Pass()->shader);
		EXPECT_EQ(pooledCopy->Pass()->shader.get(), shaderPointer);
		neurus::project::Project saved;
		saved.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
		saved.Register<neurus::project::GraphComponent>(editor.GetRenderManager().GraphData(),
			editor.GetResourceManager(), editor.GetRenderManager().Problems());
		saved.Register<neurus::project::HistoryComponent>(editor.GetOperations());
		saved.Save(document.string());
		// An explicit external root must obey the same incoming-reference guard
		// as the local append above, even after its shallow copy is unmounted.
		error.clear();
		int externalUid = 0;
		bus.Emit(neurus::editor::intent::ReferenceAsset{
			"Neurus:tint_shader", &externalUid, &error, "neurus::ComputeShader"});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_GT(externalUid, 0);
		ASSERT_EQ(editor.GetResourceManager().ExternalId(externalUid), "Neurus:tint_shader");
		bus.Emit(neurus::editor::intent::SetRenderGraphShader{node, externalUid, &error});
		ASSERT_TRUE(error.empty()) << error;
		bus.Emit(neurus::editor::intent::DuplicateRenderGraphNode{
			node, "external_copy", false, &copy, &error});
		ASSERT_TRUE(error.empty()) << error;
		const auto* copied = editor.GetRenderGraph().FindNode(copy);
		ASSERT_NE(copied, nullptr);
		const int externalCopyUid = editor.GetRenderGraph().NodeUid(*copied);
		const auto retained = editor.GetResourceManager().Get<neurus::RenderGraphNodeData>(externalCopyUid);
		ASSERT_TRUE(retained && retained->Pass() && retained->Pass()->shader);
		editor.GetOperations().Undo(); // Unmount copy; keep its pooled definition.
		editor.GetOperations().Undo(); // Clear original node's reference.
		ASSERT_EQ(editor.GetRenderGraph().FindNode(copy), nullptr);
		ASSERT_EQ(editor.GetRenderGraph().FindNode(node)->data.Pass()->shader, nullptr);
		neurus::EditorCommandAdapter adapter(editor);
		const auto before = adapter.Execute({neurus::command::kHistoryGet, {}});
		ASSERT_TRUE(before.ok);
		const auto refused = adapter.Execute({neurus::command::kHistoryUndo, {}});
		EXPECT_FALSE(refused.ok) << "Refused reference removal must not report a successful undo";
		const auto after = adapter.Execute({neurus::command::kHistoryGet, {}});
		ASSERT_TRUE(after.ok);
		EXPECT_EQ(after.details, before.details) << "Refusal must not advance history/revision";
		EXPECT_EQ(editor.GetResourceManager().ExternalId(externalUid), "Neurus:tint_shader");
		EXPECT_EQ(retained->Pass()->shader.id(), externalUid);
		EXPECT_TRUE(editor.GetResourceManager().Contains(externalCopyUid));
	}
	fs::remove_all(package);
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	reopened.BeginLoad();
	neurus::project::Project loaded;
	loaded.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
	loaded.Register<neurus::project::GraphComponent>(reopened.GetRenderManager().GraphData(),
		reopened.GetResourceManager(), reopened.GetRenderManager().Problems());
	loaded.Register<neurus::project::HistoryComponent>(reopened.GetOperations());
	loaded.Load(document.string());
	reopened.FinishLoad();
	ASSERT_TRUE(reopened.GetResourceManager().ArchivedRecord(copyUid));
	EXPECT_FALSE(reopened.GetResourceManager().GetLive(copyUid));
	const auto beforeUndo = reopened.GetHistory().undo.size();
	const auto beforeRedo = reopened.GetHistory().redo.size();
	reopened.GetOperations().Undo(); // A deferred definition must also block deletion without being loaded.
	EXPECT_EQ(reopened.GetHistory().undo.size(), beforeUndo);
	EXPECT_EQ(reopened.GetHistory().redo.size(), beforeRedo);
	EXPECT_FALSE(reopened.GetResourceManager().GetLive(copyUid));
	const auto pooledCopy = reopened.GetResourceManager().Get<neurus::RenderGraphNodeData>(copyUid);
	ASSERT_TRUE(pooledCopy && pooledCopy->Pass() && pooledCopy->Pass()->shader);
	const auto* shaderPointer = pooledCopy->Pass()->shader.get();
	ASSERT_TRUE(reopened.GetResourceManager().Get<neurus::ShaderData>(shaderUid));
	EXPECT_EQ(reopened.GetResourceManager().Get<neurus::ShaderData>(shaderUid).get(), shaderPointer);
	reopened.GetOperations().Undo();
	EXPECT_EQ(reopened.GetHistory().undo.size(), beforeUndo);
	EXPECT_EQ(reopened.GetHistory().redo.size(), beforeRedo);
	EXPECT_EQ(reopened.GetResourceManager().Get<neurus::ShaderData>(shaderUid).get(), shaderPointer);
	EXPECT_EQ(pooledCopy->Pass()->shader.get(), shaderPointer);
	reopened.GetOperations().Redo(); // Re-apply the original shader assignment.
	ASSERT_NE(reopened.GetRenderGraph().FindNode("local_pass"), nullptr);
	EXPECT_EQ(reopened.GetRenderGraph().FindNode("local_pass")->data.Pass()->shader.get(), shaderPointer);
	reopened.GetOperations().Redo(); // Re-mount the shallow copy.
	ASSERT_NE(reopened.GetRenderGraph().FindNode("local_copy"), nullptr);
	EXPECT_EQ(reopened.GetRenderGraph().FindNode("local_copy")->data.Pass()->shader.get(), shaderPointer);
	reopened.GetOperations().Undo();
	EXPECT_EQ(reopened.GetRenderGraph().FindNode("local_copy"), nullptr);
	reopened.GetOperations().Undo();
	EXPECT_EQ(reopened.GetRenderGraph().FindNode("local_pass")->data.Pass()->shader.get(), nullptr);
	EXPECT_EQ(pooledCopy->Pass()->shader.get(),
		reopened.GetResourceManager().Get<neurus::ShaderData>(shaderUid).get());
}

TEST(EditorRenderGraph, ReferenceNodeMakeLocalKeepsDependencyIdentityAndHistory)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_node_reference_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	const auto fixture = std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/plugin_templates";
	const std::string digest(64, 'a');
	const auto package = root / "Neurus" / "versions" / "1.0" / digest;
	for (const auto* path : {"passes/tint.neurus.json", "res/shaders/common.glsl", "res/shaders/tint.comp.glsl"})
	{
		std::filesystem::create_directories((package / path).parent_path());
		std::filesystem::copy_file(fixture / path, package / path);
	}
	const nlohmann::json manifest = {
		{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", "1.0"},
		{"display_name", "Neurus"}, {"manifest_digest", digest}, {"python_root", "res/python"},
		{"dependencies", nlohmann::json::array()}, {"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "passes/tint.neurus.json"}}})},
		{"exports", nlohmann::json::array({
			{{"id", "Neurus:tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"},
				{"source", "passes/tint.neurus.json"}},
			{{"id", "Neurus:tint"}, {"uid", 9}, {"type", "neurus::RenderGraphNodeData"},
				{"source", "passes/tint.neurus.json"}}})}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(root / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 5},
		{"plugins", {{"Neurus", {{"manifest", manifest}, {"generation", 5}, {"enabled", true}}}}}
	}.dump();
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	const auto catalog = plugins.Snapshot();
	ASSERT_EQ(catalog.plugins.size(), 1u);
	ASSERT_TRUE(catalog.plugins.front().activeEnabled) << catalog.plugins.front().diagnostic;
	const auto document = root / "localized_node.neurus.json";
	const auto referenceDocument = root / "referenced_node.neurus.json";
	int nodeUid = 0, shaderUid = 0, graphUid = 0;
	{
		neurus::Editor editor(nullptr, {}, &plugins);
		editor.Initialize();
		editor.NewScene();
		auto& events = editor.GetEventQueue();
		events.Emit(neurus::editor::intent::CreateRenderGraph{});
		graphUid = editor.GetRenderGraph().GetObjectID();
		const auto beforePool = editor.GetResourceManager().Size();
		std::string error;
		events.Emit(neurus::editor::intent::ReferenceAsset{"Neurus:tint", &nodeUid, &error});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_GT(nodeUid, 0);
		EXPECT_NE(nodeUid, 9);
		EXPECT_EQ(editor.GetResourceManager().ExternalId(nodeUid), "Neurus:tint");
		const auto definition = editor.GetResourceManager().Get<neurus::RenderGraphNodeData>(nodeUid);
		ASSERT_TRUE(definition);
		ASSERT_TRUE(definition->Pass() && definition->Pass()->shader);
		shaderUid = definition->Pass()->shader.id();
		ASSERT_GT(shaderUid, 0);
		EXPECT_NE(shaderUid, 1);
		EXPECT_NE(shaderUid, nodeUid);
		EXPECT_EQ(editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid).get(),
			definition->Pass()->shader.get()) << "Nested shader must belong to the destination pool";
		EXPECT_EQ(editor.GetResourceManager().Size(), beforePool + 2);
		const auto originalName = definition->GetName();
		const auto originalKind = definition->Kind();
		const auto shaderCode = definition->Pass()->shader->GetStage(neurus::ShaderType::COMPUTE).code;
		ASSERT_NE(shaderCode.find("ApplyTint"), std::string::npos);
		const auto beforeRejectedEdit = editor.GetHistory().undo.size();
		events.Emit(neurus::editor::intent::SetShaderUnitCode{
			shaderUid, static_cast<int>(neurus::ShaderType::COMPUTE), shaderCode + "\n// forbidden definition edit", &error});
		EXPECT_FALSE(error.empty()) << "Referenced node definitions and their nested shader must be read-only";
		EXPECT_EQ(definition->Pass()->shader->GetStage(neurus::ShaderType::COMPUTE).code, shaderCode);
		EXPECT_EQ(definition->GetName(), originalName);
		EXPECT_EQ(definition->Kind(), originalKind);
		EXPECT_EQ(editor.GetHistory().undo.size(), beforeRejectedEdit);
		error.clear();
		neurus::project::RenderGraphNodeRecord placement;
		placement.uid = nodeUid;
		placement.name = "referenced_tint";
		placement.x = 16.f;
		placement.y = 24.f;
		events.Emit(neurus::editor::intent::AddRenderGraphNodeRecord{placement, false, false, &error});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_NE(editor.GetRenderGraph().FindNode(placement.name), nullptr);
		EXPECT_EQ(editor.GetRenderGraph().NodeUid(*editor.GetRenderGraph().FindNode(placement.name)), nodeUid);
		events.Emit(neurus::editor::intent::SetRenderGraphShader{placement.name, std::nullopt, &error});
		EXPECT_FALSE(error.empty()) << "Referenced node shader definition must be read-only";
		EXPECT_EQ(definition->Pass()->shader.id(), shaderUid);
		EXPECT_EQ(editor.GetHistory().undo.size(), beforeRejectedEdit + 1);
		error.clear();
		const auto originalOutput = std::ranges::find(definition->outputs, "outputImage", &neurus::CPUPort::name);
		ASSERT_NE(originalOutput, definition->outputs.end());
		const auto originalTag = originalOutput->tag;
		const neurus::GraphOutputTag forbiddenTag{neurus::GraphFormat::None,
			neurus::GraphUsage::Logical, neurus::GraphExtent::Shadow};
		events.Emit(neurus::editor::intent::SetRenderGraphTag{
			{placement.name, "outputImage"}, forbiddenTag, &error});
		EXPECT_FALSE(error.empty()) << "Referenced node output definition must be read-only";
		const auto unchangedOutput = std::ranges::find(definition->outputs, "outputImage", &neurus::CPUPort::name);
		ASSERT_NE(unchangedOutput, definition->outputs.end());
		EXPECT_EQ(unchangedOutput->tag, originalTag);
		EXPECT_EQ(editor.GetHistory().undo.size(), beforeRejectedEdit + 1);
		error.clear();
		std::string localPass;
		events.Emit(neurus::editor::intent::AddRenderGraphNode{
			"CustomComputePass", "local_consumer", &localPass, &error});
		ASSERT_TRUE(error.empty()) << error;
		const auto* consumer = editor.GetRenderGraph().FindNode(localPass);
		ASSERT_NE(consumer, nullptr);
		const int consumerUid = editor.GetRenderGraph().NodeUid(*consumer);
		const auto consumerShader = consumer->data.Pass()->shader;
		const auto beforeEscape = editor.GetHistory().undo.size();
		events.Emit(neurus::editor::intent::SetRenderGraphShader{localPass, shaderUid, &error});
		EXPECT_FALSE(error.empty()) << "Resolution-only shader must not escape into a local definition";
		const auto* unchangedConsumer = editor.GetRenderGraph().FindNode(localPass);
		ASSERT_NE(unchangedConsumer, nullptr);
		EXPECT_EQ(editor.GetRenderGraph().NodeUid(*unchangedConsumer), consumerUid);
		EXPECT_EQ(unchangedConsumer->data.Pass()->shader, consumerShader);
		EXPECT_EQ(editor.GetHistory().undo.size(), beforeEscape);
		error.clear();
		const auto view = editor.GetRenderGraphView();
		events.Emit(neurus::editor::intent::MoveGraphDocumentNode{
			{view.projectEpoch, graphUid, view.revision}, placement.name, 40.f, 48.f});
		ASSERT_TRUE(editor.GetRenderGraphView().editError.empty()) << editor.GetRenderGraphView().editError;
		const auto* moved = editor.GetRenderGraph().FindNode(placement.name);
		ASSERT_NE(moved, nullptr);
		EXPECT_EQ(neurus::project::ToRecord(*moved).x, 40.f);
		EXPECT_EQ(neurus::project::ToRecord(*moved).y, 48.f);
		EXPECT_EQ(editor.GetResourceManager().ExternalId(nodeUid), "Neurus:tint");
		EXPECT_EQ(definition->GetName(), originalName);
		{
			neurus::project::Project referenced;
			referenced.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
			referenced.Register<neurus::project::GraphComponent>(editor.GetRenderManager().GraphData(),
				editor.GetResourceManager(), editor.GetRenderManager().Problems());
			referenced.Save(referenceDocument.string());
			nlohmann::json persisted;
			std::ifstream input(referenceDocument);
			ASSERT_TRUE(input.is_open());
			input >> persisted;
			const auto& resources = persisted.at("project").at("m_resources").at("resources_");
			const auto rootRecord = std::ranges::find_if(resources, [nodeUid](const auto& item) {
				return item.at("key") == nodeUid;
			});
			ASSERT_NE(rootRecord, resources.end());
			EXPECT_EQ(rootRecord->at("external"), "Neurus:tint");
			EXPECT_FALSE(rootRecord->contains("data"));
			const auto dependency = std::ranges::find_if(resources, [shaderUid](const auto& item) {
				return item.at("key") == shaderUid;
			});
			EXPECT_EQ(dependency, resources.end()) << "Referenced dependency must not persist a local body";
		}
		const auto beforeLocal = editor.GetHistory().undo.size();
		events.Emit(neurus::editor::intent::MakeLocal{nodeUid, &error});
		ASSERT_TRUE(error.empty()) << error;
		EXPECT_EQ(editor.GetHistory().undo.size(), beforeLocal + 1);
		EXPECT_TRUE(editor.GetResourceManager().ExternalId(nodeUid).empty());
		EXPECT_EQ(editor.GetResourceManager().Get<neurus::RenderGraphNodeData>(nodeUid).get(), definition.get());
		EXPECT_EQ(definition->Pass()->shader.id(), shaderUid);
		EXPECT_EQ(editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid).get(),
			definition->Pass()->shader.get());
		editor.GetOperations().Undo();
		EXPECT_EQ(editor.GetResourceManager().ExternalId(nodeUid), "Neurus:tint");
		EXPECT_EQ(definition->Pass()->shader.id(), shaderUid);
		editor.GetOperations().Redo();
		EXPECT_TRUE(editor.GetResourceManager().ExternalId(nodeUid).empty());
		EXPECT_EQ(definition->Pass()->shader.id(), shaderUid);
		// A later graph-local history edit still addresses the original node UID.
		const auto laterView = editor.GetRenderGraphView();
		events.Emit(neurus::editor::intent::MoveGraphDocumentNode{
			{laterView.projectEpoch, graphUid, laterView.revision}, placement.name, 80.f, 96.f});
		ASSERT_TRUE(editor.GetRenderGraphView().editError.empty()) << editor.GetRenderGraphView().editError;
		EXPECT_EQ(editor.GetRenderGraph().NodeUid(*editor.GetRenderGraph().FindNode(placement.name)), nodeUid);
		editor.GetOperations().Undo();
		EXPECT_EQ(neurus::project::ToRecord(*editor.GetRenderGraph().FindNode(placement.name)).x, 40.f);
		editor.GetOperations().Redo();
		EXPECT_EQ(neurus::project::ToRecord(*editor.GetRenderGraph().FindNode(placement.name)).x, 80.f);
		EXPECT_EQ(definition->Pass()->shader.id(), shaderUid);
		neurus::project::Project saved;
		saved.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
		saved.Register<neurus::project::GraphComponent>(editor.GetRenderManager().GraphData(),
			editor.GetResourceManager(), editor.GetRenderManager().Problems());
		saved.Register<neurus::project::HistoryComponent>(editor.GetOperations());
		saved.Save(document.string());
	}
	std::filesystem::remove_all(package);
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	reopened.BeginLoad();
	neurus::project::Project loaded;
	loaded.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
	loaded.Register<neurus::project::GraphComponent>(reopened.GetRenderManager().GraphData(),
		reopened.GetResourceManager(), reopened.GetRenderManager().Problems());
	loaded.Register<neurus::project::HistoryComponent>(reopened.GetOperations());
	loaded.Load(document.string());
	reopened.FinishLoad();
	EXPECT_EQ(reopened.GetRenderGraph().GetObjectID(), graphUid);
	EXPECT_TRUE(reopened.GetResourceManager().ExternalId(nodeUid).empty());
	const auto* restored = reopened.GetRenderGraph().FindNode("referenced_tint");
	ASSERT_NE(restored, nullptr);
	EXPECT_EQ(reopened.GetRenderGraph().NodeUid(*restored), nodeUid);
	ASSERT_TRUE(restored->data.Pass() && restored->data.Pass()->shader);
	EXPECT_EQ(restored->data.Pass()->shader.id(), shaderUid);
	EXPECT_EQ(reopened.GetResourceManager().Get<neurus::ShaderData>(shaderUid).get(),
		restored->data.Pass()->shader.get());
	const auto& stage = restored->data.Pass()->shader->GetStage(neurus::ShaderType::COMPUTE);
	EXPECT_NE(stage.code.find("ApplyTint"), std::string::npos);
	ASSERT_TRUE(stage.path.IsBound());
	EXPECT_TRUE(std::filesystem::is_regular_file(stage.path.Resolve()));
	EXPECT_TRUE(std::filesystem::is_regular_file(stage.path.Resolve().parent_path() / "common.glsl"));
	reopened.GetOperations().Undo();
	const auto* undone = reopened.GetRenderGraph().FindNode("referenced_tint");
	ASSERT_NE(undone, nullptr);
	EXPECT_EQ(neurus::project::ToRecord(*undone).x, 40.f);
	EXPECT_EQ(undone->data.Pass()->shader.id(), shaderUid);
	reopened.GetOperations().Redo();
	const auto* redone = reopened.GetRenderGraph().FindNode("referenced_tint");
	ASSERT_NE(redone, nullptr);
	EXPECT_EQ(neurus::project::ToRecord(*redone).x, 80.f);
	EXPECT_EQ(redone->data.Pass()->shader.id(), shaderUid);
	reopened.GetOperations().Undo(); // Later graph-local move.
	reopened.GetOperations().Undo(); // Make Local, after actual provider-free reopen.
	EXPECT_EQ(reopened.GetResourceManager().ExternalId(nodeUid), "Neurus:tint");
	EXPECT_TRUE(reopened.GetResourceManager().IsReadOnly(nodeUid));
	EXPECT_TRUE(reopened.GetResourceManager().IsReadOnly(shaderUid));
	const auto* referencedAgain = reopened.GetRenderGraph().FindNode("referenced_tint");
	ASSERT_NE(referencedAgain, nullptr);
	ASSERT_TRUE(referencedAgain->data.Pass() && referencedAgain->data.Pass()->shader);
	EXPECT_EQ(referencedAgain->data.Pass()->shader.id(), shaderUid);
	const auto undoReferenceDocument = root / "undo_local_node.neurus.json";
	{
		neurus::project::Project referenceState;
		referenceState.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
		referenceState.Register<neurus::project::GraphComponent>(reopened.GetRenderManager().GraphData(),
			reopened.GetResourceManager(), reopened.GetRenderManager().Problems());
		referenceState.Save(undoReferenceDocument.string());
		nlohmann::json persisted;
		std::ifstream input(undoReferenceDocument);
		ASSERT_TRUE(input.is_open());
		input >> persisted;
		const auto& resources = persisted.at("project").at("m_resources").at("resources_");
		const auto rootRecord = std::ranges::find_if(resources, [nodeUid](const auto& item) {
			return item.at("key") == nodeUid;
		});
		ASSERT_NE(rootRecord, resources.end());
		EXPECT_EQ(rootRecord->at("external"), "Neurus:tint");
		EXPECT_FALSE(rootRecord->contains("data"));
		EXPECT_EQ(std::ranges::find_if(resources, [shaderUid](const auto& item) {
			return item.at("key") == shaderUid;
		}), resources.end()) << "Undo Make Local must not serialize a resolution-only shader body";
	}
		reopened.GetOperations().Undo(); // Initial graph-local move.
	reopened.GetOperations().Undo(); // Local consumer creation.
	reopened.GetOperations().Undo(); // Referenced node membership.
	reopened.GetOperations().Undo(); // Original Reference.
	EXPECT_FALSE(reopened.GetResourceManager().Contains(nodeUid));
	EXPECT_FALSE(reopened.GetResourceManager().Contains(shaderUid));
	reopened.GetOperations().Redo(); // Reference replay must be self-contained.
	EXPECT_EQ(reopened.GetResourceManager().ExternalId(nodeUid), "Neurus:tint");
	EXPECT_TRUE(reopened.GetResourceManager().IsReadOnly(shaderUid));
	const auto replayDefinition = reopened.GetResourceManager().Get<neurus::RenderGraphNodeData>(nodeUid);
	ASSERT_TRUE(replayDefinition);
	ASSERT_TRUE(replayDefinition->Pass() && replayDefinition->Pass()->shader);
	EXPECT_EQ(replayDefinition->Pass()->shader.id(), shaderUid);
	reopened.GetOperations().Redo();
	reopened.GetOperations().Redo();
	reopened.GetOperations().Redo();
	reopened.GetOperations().Redo(); // Make Local.
	EXPECT_TRUE(reopened.GetResourceManager().ExternalId(nodeUid).empty());
	EXPECT_FALSE(reopened.GetResourceManager().IsReadOnly(shaderUid));
	reopened.GetOperations().Redo(); // Later move.
	const auto* replayed = reopened.GetRenderGraph().FindNode("referenced_tint");
	ASSERT_NE(replayed, nullptr);
	EXPECT_EQ(reopened.GetRenderGraph().NodeUid(*replayed), nodeUid);
	ASSERT_TRUE(replayed->data.Pass() && replayed->data.Pass()->shader);
	EXPECT_EQ(replayed->data.Pass()->shader.id(), shaderUid);
}

TEST(EditorRenderGraph, GenericGraphAndDataNodeReferenceReplayWithoutProvider)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_generic_reference_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	const auto fixture = std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/plugin_templates";
	const std::string digest(64, 'a');
	const auto package = root / "Neurus" / "versions" / "1.0" / digest;
	for (const auto* path : {"render_graphs/preview.neurus.json", "res/shaders/common.glsl", "res/shaders/tint.comp.glsl"})
	{
		std::filesystem::create_directories((package / path).parent_path());
		std::filesystem::copy_file(fixture / path, package / path);
	}
	const auto library = package / "render_graphs/preview.neurus.json";
	nlohmann::ordered_json source;
	{
		std::ifstream input(library);
		ASSERT_TRUE(input.is_open());
		input >> source;
	}
	source["project"]["proj_exports"]["exports"].push_back(
		{{"id", "camera_node"}, {"uid", 11}, {"type", "neurus::RenderGraphNodeData"}});
	std::ofstream(library) << source.dump();
	const nlohmann::json manifest = {
		{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", "1.0"},
		{"display_name", "Neurus"}, {"manifest_digest", digest}, {"python_root", "res/python"},
		{"dependencies", nlohmann::json::array()}, {"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "render_graphs/preview.neurus.json"}}})},
		{"exports", nlohmann::json::array({
			{{"id", "Neurus:preview"}, {"uid", 2}, {"type", "neurus::RenderGraphData"},
				{"source", "render_graphs/preview.neurus.json"}},
			{{"id", "Neurus:camera_node"}, {"uid", 11}, {"type", "neurus::RenderGraphNodeData"},
				{"source", "render_graphs/preview.neurus.json"}}})}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(root / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 5},
		{"plugins", {{"Neurus", {{"manifest", manifest}, {"generation", 5}, {"enabled", true}}}}}
	}.dump();
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	const auto catalog = plugins.Snapshot();
	ASSERT_EQ(catalog.plugins.size(), 1u);
	ASSERT_TRUE(catalog.plugins.front().activeEnabled) << catalog.plugins.front().diagnostic;
	for (const auto& [qualifiedId, graphRoot] : {
		std::pair{"Neurus:preview", true}, {"Neurus:camera_node", false}})
	{
		SCOPED_TRACE(qualifiedId);
		const auto name = graphRoot ? "graph" : "node";
		const auto localDocument = root / (std::string(name) + "_local.neurus.json");
		const auto externalDocument = root / (std::string(name) + "_reference.neurus.json");
		int rootUid = 0;
		std::vector<int> members;
		{
			neurus::Editor editor(nullptr, {}, &plugins);
			editor.Initialize();
			editor.NewScene();
			std::string error;
			editor.GetEventQueue().Emit(neurus::editor::intent::ReferenceAsset{qualifiedId, &rootUid, &error});
			ASSERT_TRUE(error.empty()) << error;
			ASSERT_GT(rootUid, 0);
			members = editor.GetResourceManager().ReferenceClosureUids(rootUid);
			ASSERT_FALSE(members.empty());
			EXPECT_EQ(members.front(), rootUid);
			if (graphRoot)
			{
				ASSERT_GT(members.size(), 2u) << "Preview graph must own its node and shader members";
				const auto graph = editor.GetResourceManager().Get<neurus::RenderGraphData>(rootUid);
				ASSERT_TRUE(graph);
				ASSERT_NE(graph->FindNode("tint"), nullptr);
				const int tintUid = graph->NodeUid(*graph->FindNode("tint"));
				EXPECT_NE(std::ranges::find(members, tintUid), members.end());
				ASSERT_TRUE(graph->FindNode("tint")->data.Pass()->shader);
				EXPECT_NE(std::ranges::find(members, graph->FindNode("tint")->data.Pass()->shader.id()),
					members.end());
			}
			else
			{
				ASSERT_EQ(members.size(), 1u);
				const auto node = editor.GetResourceManager().Get<neurus::RenderGraphNodeData>(rootUid);
				ASSERT_TRUE(node);
				EXPECT_EQ(node->Kind(), "Camera");
			}
			const auto save = [&](const std::filesystem::path& path, bool history) {
				neurus::project::Project project;
				project.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
				if (history) project.Register<neurus::project::HistoryComponent>(editor.GetOperations());
				project.Save(path.string());
			};
			save(externalDocument, false);
			nlohmann::json persisted;
			std::ifstream input(externalDocument);
			ASSERT_TRUE(input.is_open());
			input >> persisted;
			const auto& resources = persisted.at("project").at("m_resources").at("resources_");
			const auto external = std::ranges::find_if(resources, [rootUid](const auto& item) {
				return item.at("key") == rootUid;
			});
			ASSERT_NE(external, resources.end());
			EXPECT_EQ(external->at("external"), qualifiedId);
			EXPECT_FALSE(external->contains("data"));
			for (const int member : members)
				if (member != rootUid)
					EXPECT_EQ(std::ranges::find_if(resources, [member](const auto& item) {
						return item.at("key") == member;
					}), resources.end()) << "Referenced dependency must not persist locally: " << member;
			editor.GetEventQueue().Emit(neurus::editor::intent::MakeLocal{rootUid, &error});
			ASSERT_TRUE(error.empty()) << error;
			EXPECT_TRUE(editor.GetResourceManager().ExternalId(rootUid).empty());
			for (const int member : members) EXPECT_TRUE(editor.GetResourceManager().Contains(member));
			editor.GetOperations().Undo();
			EXPECT_EQ(editor.GetResourceManager().ExternalId(rootUid), qualifiedId);
			editor.GetOperations().Redo();
			EXPECT_TRUE(editor.GetResourceManager().ExternalId(rootUid).empty());
			save(localDocument, true);
		}
		// The saved local document must reopen and replay without its provider.
		std::filesystem::rename(package, root / (std::string(name) + "_removed_provider"));
		neurus::Editor reopened(nullptr);
		reopened.Initialize();
		reopened.BeginLoad();
		neurus::project::Project loaded;
		loaded.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
		loaded.Register<neurus::project::HistoryComponent>(reopened.GetOperations());
		loaded.Load(localDocument.string());
		reopened.FinishLoad();
		EXPECT_TRUE(reopened.GetResourceManager().ExternalId(rootUid).empty());
		for (const int member : members) EXPECT_TRUE(reopened.GetResourceManager().Contains(member));
		if (graphRoot)
		{
			const auto graph = reopened.GetResourceManager().Get<neurus::RenderGraphData>(rootUid);
			ASSERT_TRUE(graph);
			const auto* tint = graph->FindNode("tint");
			ASSERT_NE(tint, nullptr);
			EXPECT_NE(std::ranges::find(members, graph->NodeUid(*tint)), members.end());
			ASSERT_TRUE(tint->data.Pass() && tint->data.Pass()->shader);
			EXPECT_NE(std::ranges::find(members, tint->data.Pass()->shader.id()), members.end());
		}
		else
		{
			const auto node = reopened.GetResourceManager().Get<neurus::RenderGraphNodeData>(rootUid);
			ASSERT_TRUE(node);
			EXPECT_EQ(node->Kind(), "Camera");
		}
		reopened.GetOperations().Undo(); // Make Local.
		EXPECT_EQ(reopened.GetResourceManager().ExternalId(rootUid), qualifiedId);
		EXPECT_EQ(reopened.GetResourceManager().ReferenceClosureUids(rootUid), members);
		for (const int member : members) EXPECT_TRUE(reopened.GetResourceManager().IsReadOnly(member));
		reopened.GetOperations().Undo(); // Original Reference.
		for (const int member : members) EXPECT_FALSE(reopened.GetResourceManager().Contains(member));
		reopened.GetOperations().Redo(); // Reference without provider.
		EXPECT_EQ(reopened.GetResourceManager().ExternalId(rootUid), qualifiedId);
		EXPECT_EQ(reopened.GetResourceManager().ReferenceClosureUids(rootUid), members);
		reopened.GetOperations().Redo(); // Make Local without provider.
		EXPECT_TRUE(reopened.GetResourceManager().ExternalId(rootUid).empty());
		for (const int member : members) EXPECT_TRUE(reopened.GetResourceManager().Contains(member));
		std::filesystem::rename(root / (std::string(name) + "_removed_provider"), package);
	}
}

TEST(EditorRenderGraph, DeferredNodeMakeLocalRollbackAndPersistedRedoWithoutProvider)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_deferred_local_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	InstallReviewTwoProvider(root);
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	ASSERT_EQ(plugins.Snapshot().plugins.size(), 1u);
	ASSERT_TRUE(plugins.Snapshot().plugins.front().activeEnabled)
		<< plugins.Snapshot().plugins.front().diagnostic;
	constexpr int nodeUid = 91;
	const auto deferredDocument = root / "deferred.neurus.json";
	const auto localDocument = root / "localized.neurus.json";
	const auto externalDocument = root / "external_with_redo.neurus.json";
	{
		neurus::ResourceManager source;
		source.RegisterExternal(nodeUid, typeid(neurus::RenderGraphNodeData), "Neurus:tint_node");
		neurus::project::Project saved;
		saved.Register<neurus::project::ResourceComponent>(source);
		saved.Save(deferredDocument.string());
	}
	neurus::Editor editor(nullptr, {}, &plugins);
	editor.Initialize();
	editor.BeginLoad();
	neurus::project::Project deferred;
	deferred.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
	deferred.Load(deferredDocument.string());
	editor.FinishLoad();
	auto& resources = editor.GetResourceManager();
	ASSERT_TRUE(resources.Contains(nodeUid));
	EXPECT_FALSE(resources.GetLive(nodeUid)) << "This test must start with a genuinely deferred external root";
	EXPECT_TRUE(resources.ReferenceClosureUids(nodeUid).empty());
	const auto beforeRollback = resources.RegisteredIds();
	const auto beforeHistory = editor.GetHistory().undo.size();
	const auto beforeFiles = [&] {
		std::set<std::filesystem::path> paths;
		for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
			if (entry.is_regular_file()) paths.insert(std::filesystem::relative(entry.path(), root));
		return paths;
	}();
	std::string error;
	editor.GetOperations().BeginScriptScope("Reject deferred localization");
	editor.GetEventQueue().Emit(neurus::editor::intent::MakeLocal{nodeUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_TRUE(resources.GetLive(nodeUid));
	ASSERT_TRUE(resources.ExternalId(nodeUid).empty());
	std::filesystem::path failedShaderFile;
	const int failedShaderUid = [&] {
		const auto localized = resources.Get<neurus::RenderGraphNodeData>(nodeUid);
		if (!localized || !localized->Pass() || !localized->Pass()->shader) return 0;
		const auto& stage = localized->Pass()->shader->GetStage(neurus::ShaderType::COMPUTE);
		if (stage.path.IsBound()) failedShaderFile = stage.path.Resolve();
		return localized->Pass()->shader.id();
	}();
	ASSERT_GT(failedShaderUid, 0);
	ASSERT_TRUE(resources.Contains(failedShaderUid));
	ASSERT_FALSE(failedShaderFile.empty());
	ASSERT_TRUE(std::filesystem::is_regular_file(failedShaderFile));
	EXPECT_FALSE(failedShaderFile.string().starts_with(
		(root / "Neurus" / "versions").string())) << "Localization must own a copy of the shader source";
	editor.GetOperations().EndScriptScope(false);
	EXPECT_EQ(resources.ExternalId(nodeUid), "Neurus:tint_node");
	EXPECT_FALSE(resources.GetLive(nodeUid)) << "Failed first-demand localization must restore deferral";
	const auto afterRollback = resources.RegisteredIds();
	EXPECT_TRUE(std::ranges::is_permutation(afterRollback, beforeRollback));
	EXPECT_FALSE(resources.Contains(failedShaderUid));
	EXPECT_FALSE(std::filesystem::exists(failedShaderFile)) << "Failed localization must remove its owned shader source";
	EXPECT_TRUE(resources.ReferenceClosureUids(nodeUid).empty());
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeHistory);
	const auto afterFiles = [&] {
		std::set<std::filesystem::path> paths;
		for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
			if (entry.is_regular_file()) paths.insert(std::filesystem::relative(entry.path(), root));
		return paths;
	}();
	EXPECT_EQ(afterFiles, beforeFiles) << "Rejected first-demand localization must not strand copied files";
	error.clear();
	editor.GetEventQueue().Emit(neurus::editor::intent::MakeLocal{nodeUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_TRUE(resources.ExternalId(nodeUid).empty());
	const auto ownedUids = resources.ReferenceClosureUids(nodeUid);
	const auto localNode = resources.Get<neurus::RenderGraphNodeData>(nodeUid);
	ASSERT_TRUE(localNode);
	ASSERT_TRUE(localNode->Pass() && localNode->Pass()->shader);
	const int shaderUid = localNode->Pass()->shader.id();
	ASSERT_GT(shaderUid, 0);
	const auto authoredRootName = localNode->GetName();
	ASSERT_FALSE(authoredRootName.empty());
	EXPECT_EQ(resources.RegisteredName(nodeUid), authoredRootName);
	EXPECT_EQ(ownedUids, (std::vector<int>{nodeUid, shaderUid}));
	EXPECT_TRUE(resources.Contains(shaderUid));
	EXPECT_FALSE(resources.IsReadOnly(nodeUid));
	EXPECT_FALSE(resources.IsReadOnly(shaderUid));
	EXPECT_FALSE(resources.IsTransientDependency(shaderUid));
	const auto save = [&](const std::filesystem::path& path) {
		neurus::project::Project project;
		project.Register<neurus::project::ResourceComponent>(resources);
		project.Register<neurus::project::HistoryComponent>(editor.GetOperations());
		project.Save(path.string());
	};
	save(localDocument);
	// First reopen a local project with history; undo must restore external identity.
	{
		neurus::Editor reopened(nullptr, {}, &plugins);
		reopened.Initialize();
		reopened.BeginLoad();
		neurus::project::Project project;
		project.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
		project.Register<neurus::project::HistoryComponent>(reopened.GetOperations());
		project.Load(localDocument.string());
		reopened.FinishLoad();
		EXPECT_FALSE(reopened.GetResourceManager().GetLive(nodeUid));
		reopened.GetOperations().Undo();
		EXPECT_EQ(reopened.GetResourceManager().ExternalId(nodeUid), "Neurus:tint_node");
		const auto restoredClosure = reopened.GetResourceManager().ReferenceClosureUids(nodeUid);
		ASSERT_NE(std::ranges::find(restoredClosure, shaderUid), restoredClosure.end());
		EXPECT_TRUE(reopened.GetResourceManager().IsReadOnly(shaderUid));
		const auto referenced = reopened.GetResourceManager().Get<neurus::RenderGraphNodeData>(nodeUid);
		ASSERT_TRUE(referenced);
		ASSERT_TRUE(referenced->Pass() && referenced->Pass()->shader);
		EXPECT_EQ(referenced->Pass()->shader.id(), shaderUid);
		const auto* const rootAddress = referenced.get();
		reopened.GetOperations().Redo();
		EXPECT_TRUE(reopened.GetResourceManager().ExternalId(nodeUid).empty());
		const auto redone = reopened.GetResourceManager().Get<neurus::RenderGraphNodeData>(nodeUid);
		ASSERT_TRUE(redone);
		EXPECT_EQ(redone.get(), rootAddress) << "Redo after observing the external node must retain its pooled identity";
		EXPECT_EQ(redone->GetName(), authoredRootName);
		EXPECT_EQ(reopened.GetResourceManager().RegisteredName(nodeUid), authoredRootName);
		ASSERT_TRUE(redone->Pass() && redone->Pass()->shader);
		EXPECT_EQ(redone->Pass()->shader.id(), shaderUid);
	}
	editor.GetOperations().Undo();
	ASSERT_EQ(resources.ExternalId(nodeUid), "Neurus:tint_node");
	ASSERT_FALSE(editor.GetHistory().redo.empty());
	save(externalDocument);
	nlohmann::json persisted;
	{
		std::ifstream input(externalDocument);
		ASSERT_TRUE(input.is_open());
		input >> persisted;
	}
	const auto& records = persisted.at("project").at("m_resources").at("resources_");
	const auto external = std::ranges::find_if(records, [](const auto& record) {
		return record.at("key") == nodeUid;
	});
	ASSERT_NE(external, records.end());
	EXPECT_EQ(external->at("external"), "Neurus:tint_node");
	EXPECT_FALSE(external->contains("data"));
	EXPECT_EQ(std::ranges::find_if(records, [shaderUid](const auto& record) {
		return record.at("key") == shaderUid;
	}), records.end());
	// Unlike the local-save undo above, this starts from the saved external
	// record: demand the provider-backed node before replaying the redo stack.
	{
		neurus::Editor reopenedExternal(nullptr, {}, &plugins);
		reopenedExternal.Initialize();
		reopenedExternal.BeginLoad();
		neurus::project::Project loadedExternal;
		loadedExternal.Register<neurus::project::ResourceComponent>(reopenedExternal.GetResourceManager());
		loadedExternal.Register<neurus::project::HistoryComponent>(reopenedExternal.GetOperations());
		loadedExternal.Load(externalDocument.string());
		reopenedExternal.FinishLoad();
		auto& pool = reopenedExternal.GetResourceManager();
		ASSERT_FALSE(pool.GetLive(nodeUid));
		ASSERT_FALSE(reopenedExternal.GetHistory().redo.empty());
		ASSERT_EQ(pool.ExternalId(nodeUid), "Neurus:tint_node");
		const auto referenced = pool.Get<neurus::RenderGraphNodeData>(nodeUid);
		ASSERT_TRUE(referenced);
		ASSERT_TRUE(referenced->Pass() && referenced->Pass()->shader);
		EXPECT_TRUE(pool.IsReadOnly(nodeUid));
		const auto* const rootAddress = referenced.get();
		reopenedExternal.GetOperations().Redo();
		EXPECT_TRUE(pool.ExternalId(nodeUid).empty());
		const auto localized = pool.Get<neurus::RenderGraphNodeData>(nodeUid);
		ASSERT_TRUE(localized);
		EXPECT_EQ(localized.get(), rootAddress);
		EXPECT_EQ(localized->GetName(), authoredRootName);
		EXPECT_EQ(pool.RegisteredName(nodeUid), authoredRootName);
		ASSERT_TRUE(localized->Pass() && localized->Pass()->shader);
		EXPECT_EQ(localized->Pass()->shader.id(), shaderUid);
		EXPECT_TRUE(pool.Contains(shaderUid));
		EXPECT_FALSE(pool.IsReadOnly(nodeUid));
		EXPECT_FALSE(pool.IsReadOnly(shaderUid));
		EXPECT_FALSE(pool.IsTransientDependency(shaderUid));
	}
	std::filesystem::remove_all(root / "Neurus");
	neurus::Editor providerFree(nullptr);
	providerFree.Initialize();
	providerFree.BeginLoad();
	neurus::project::Project project;
	project.Register<neurus::project::ResourceComponent>(providerFree.GetResourceManager());
	project.Register<neurus::project::HistoryComponent>(providerFree.GetOperations());
	project.Load(externalDocument.string());
	providerFree.FinishLoad();
	EXPECT_FALSE(providerFree.GetResourceManager().GetLive(nodeUid));
	ASSERT_FALSE(providerFree.GetHistory().redo.empty());
	providerFree.GetOperations().Redo();
	EXPECT_TRUE(providerFree.GetResourceManager().ExternalId(nodeUid).empty());
	const auto restored = providerFree.GetResourceManager().Get<neurus::RenderGraphNodeData>(nodeUid);
	ASSERT_TRUE(restored);
	EXPECT_EQ(restored->GetName(), authoredRootName);
	EXPECT_EQ(providerFree.GetResourceManager().RegisteredName(nodeUid), authoredRootName);
	ASSERT_TRUE(restored->Pass() && restored->Pass()->shader);
	EXPECT_EQ(restored->Pass()->shader.id(), shaderUid);
	EXPECT_TRUE(providerFree.GetResourceManager().Contains(shaderUid));
}

TEST(EditorRenderGraph, SecondIndependentReferenceRedoAfterExternalReopenAndOutOfOrderDemand)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_independent_reference_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	InstallReviewTwoProvider(root);
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	ASSERT_EQ(plugins.Snapshot().plugins.size(), 1u);
	ASSERT_TRUE(plugins.Snapshot().plugins.front().activeEnabled)
		<< plugins.Snapshot().plugins.front().diagnostic;
	const auto document = root / "two_references_with_local_redo.neurus.json";
	int firstUid = 0, secondUid = 0, secondShaderUid = 0;
	std::string firstName, secondName, secondShaderName;
	{
		neurus::Editor editor(nullptr, {}, &plugins);
		editor.Initialize();
		editor.NewScene();
		auto& events = editor.GetEventQueue();
		auto& resources = editor.GetResourceManager();
		std::string error;
		events.Emit(neurus::editor::intent::ReferenceAsset{"Neurus:tint_node", &firstUid, &error});
		ASSERT_TRUE(error.empty()) << error;
		events.Emit(neurus::editor::intent::ReferenceAsset{"Neurus:tint_node", &secondUid, &error});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_GT(firstUid, 0);
		ASSERT_GT(secondUid, 0);
		ASSERT_NE(firstUid, secondUid);
		const auto first = resources.Get<neurus::RenderGraphNodeData>(firstUid);
		const auto second = resources.Get<neurus::RenderGraphNodeData>(secondUid);
		ASSERT_TRUE(first && second);
		ASSERT_TRUE(first->Pass() && first->Pass()->shader);
		ASSERT_TRUE(second->Pass() && second->Pass()->shader);
		const int firstShaderUid = first->Pass()->shader.id();
		secondShaderUid = second->Pass()->shader.id();
		ASSERT_NE(firstShaderUid, secondShaderUid);
		firstName = first->GetName();
		secondName = second->GetName();
		const auto firstShaderName = first->Pass()->shader->GetName();
		secondShaderName = second->Pass()->shader->GetName();
		EXPECT_NE(firstName, secondName);
		EXPECT_NE(firstShaderName, secondShaderName);
		EXPECT_EQ(resources.ReferenceClosureUids(firstUid), (std::vector<int>{firstUid, firstShaderUid}));
		EXPECT_EQ(resources.ReferenceClosureUids(secondUid), (std::vector<int>{secondUid, secondShaderUid}));
		events.Emit(neurus::editor::intent::MakeLocal{secondUid, &error});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_TRUE(resources.ExternalId(secondUid).empty());
		EXPECT_EQ(resources.ExternalId(firstUid), "Neurus:tint_node");
		editor.GetOperations().Undo();
		ASSERT_EQ(resources.ExternalId(secondUid), "Neurus:tint_node");
		ASSERT_FALSE(editor.GetHistory().redo.empty());
		neurus::project::Project saved;
		saved.Register<neurus::project::ResourceComponent>(resources);
		saved.Register<neurus::project::HistoryComponent>(editor.GetOperations());
		saved.Save(document.string());
	}
	neurus::Editor reopened(nullptr, {}, &plugins);
	reopened.Initialize();
	reopened.BeginLoad();
	neurus::project::Project loaded;
	loaded.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
	loaded.Register<neurus::project::HistoryComponent>(reopened.GetOperations());
	loaded.Load(document.string());
	reopened.FinishLoad();
	auto& resources = reopened.GetResourceManager();
	ASSERT_FALSE(resources.GetLive(firstUid));
	ASSERT_FALSE(resources.GetLive(secondUid));
	ASSERT_FALSE(reopened.GetHistory().redo.empty());
	// Demand the second before the first to catch collisions in deferred naming
	// and provider-backed closure allocation; only the second is localized.
	const auto second = resources.Get<neurus::RenderGraphNodeData>(secondUid);
	ASSERT_TRUE(second);
	ASSERT_TRUE(second->Pass() && second->Pass()->shader);
	const auto* const secondAddress = second.get();
	EXPECT_NE(second->GetName(), secondName);
	EXPECT_NE(second->Pass()->shader->GetName(), secondShaderName)
		<< "Demanding the second reference first must expose its newly allocated shader label";
	EXPECT_EQ(resources.ExternalId(secondUid), "Neurus:tint_node");
	EXPECT_TRUE(resources.IsReadOnly(secondUid));
	reopened.GetOperations().Redo();
	const auto localized = resources.Get<neurus::RenderGraphNodeData>(secondUid);
	ASSERT_TRUE(localized);
	ASSERT_TRUE(localized->Pass() && localized->Pass()->shader);
	EXPECT_EQ(localized.get(), secondAddress);
	EXPECT_EQ(localized->GetName(), secondName);
	EXPECT_EQ(localized->Pass()->shader.id(), secondShaderUid);
	EXPECT_EQ(localized->Pass()->shader->GetName(), secondShaderName);
	EXPECT_EQ(resources.Get<neurus::ShaderData>(secondShaderUid).get(), localized->Pass()->shader.get());
	EXPECT_TRUE(resources.ExternalId(secondUid).empty());
	EXPECT_FALSE(resources.IsReadOnly(secondUid));
	EXPECT_FALSE(resources.IsReadOnly(secondShaderUid));
	EXPECT_FALSE(resources.IsTransientDependency(secondShaderUid));
	EXPECT_EQ(resources.ReferenceClosureUids(secondUid), (std::vector<int>{secondUid, secondShaderUid}));
	EXPECT_EQ(resources.ExternalId(firstUid), "Neurus:tint_node");
	EXPECT_FALSE(resources.GetLive(firstUid)) << "Redo of second reference must not demand the first";
	const auto first = resources.Get<neurus::RenderGraphNodeData>(firstUid);
	ASSERT_TRUE(first);
	ASSERT_TRUE(first->Pass() && first->Pass()->shader);
	const int reopenedFirstShaderUid = first->Pass()->shader.id();
	EXPECT_EQ(first->GetName(), firstName);
	EXPECT_NE(first->Pass()->shader->GetName(), localized->Pass()->shader->GetName());
	EXPECT_NE(reopenedFirstShaderUid, secondShaderUid);
	EXPECT_EQ(resources.Get<neurus::ShaderData>(reopenedFirstShaderUid).get(), first->Pass()->shader.get());
	EXPECT_EQ(resources.ExternalId(firstUid), "Neurus:tint_node");
	EXPECT_TRUE(resources.IsReadOnly(firstUid));
	EXPECT_TRUE(resources.IsReadOnly(reopenedFirstShaderUid));
	EXPECT_TRUE(resources.IsTransientDependency(reopenedFirstShaderUid));
	EXPECT_EQ(resources.ReferenceClosureUids(firstUid), (std::vector<int>{firstUid, reopenedFirstShaderUid}));
	EXPECT_EQ(resources.ReferenceClosureUids(secondUid), (std::vector<int>{secondUid, secondShaderUid}));
	EXPECT_EQ(resources.ExternalId(secondUid), "");
	EXPECT_FALSE(resources.IsReadOnly(secondShaderUid));
	// Reopen again: demand both references before replay, so the first owns a
	// transient shader when the historical second shader is restored by redo.
	{
		neurus::Editor bothDemanded(nullptr, {}, &plugins);
		bothDemanded.Initialize();
		bothDemanded.BeginLoad();
		neurus::project::Project loadedBoth;
		loadedBoth.Register<neurus::project::ResourceComponent>(bothDemanded.GetResourceManager());
		loadedBoth.Register<neurus::project::HistoryComponent>(bothDemanded.GetOperations());
		loadedBoth.Load(document.string());
		bothDemanded.FinishLoad();
		auto& pool = bothDemanded.GetResourceManager();
		ASSERT_FALSE(pool.GetLive(secondUid));
		ASSERT_FALSE(pool.GetLive(firstUid));
		ASSERT_FALSE(bothDemanded.GetHistory().redo.empty());
		const auto secondBefore = pool.Get<neurus::RenderGraphNodeData>(secondUid);
		ASSERT_TRUE(secondBefore);
		ASSERT_TRUE(secondBefore->Pass() && secondBefore->Pass()->shader);
		const auto* const secondAddress = secondBefore.get();
		const auto firstBefore = pool.Get<neurus::RenderGraphNodeData>(firstUid);
		ASSERT_TRUE(firstBefore);
		ASSERT_TRUE(firstBefore->Pass() && firstBefore->Pass()->shader);
		const auto* const firstAddress = firstBefore.get();
		const int firstTransientUid = firstBefore->Pass()->shader.id();
		ASSERT_NE(firstTransientUid, secondBefore->Pass()->shader.id());
		EXPECT_EQ(pool.ReferenceClosureUids(firstUid), (std::vector<int>{firstUid, firstTransientUid}));
		EXPECT_EQ(pool.ExternalId(firstUid), "Neurus:tint_node");
		EXPECT_TRUE(pool.IsReadOnly(firstUid));
		EXPECT_TRUE(pool.IsReadOnly(firstTransientUid));
		const auto beforeRedoHistory = bothDemanded.GetHistory().undo.size();
		bothDemanded.GetOperations().Redo();
		EXPECT_EQ(bothDemanded.GetHistory().undo.size(), beforeRedoHistory + 1);
		const auto secondLocal = pool.Get<neurus::RenderGraphNodeData>(secondUid);
		ASSERT_TRUE(secondLocal);
		ASSERT_TRUE(secondLocal->Pass() && secondLocal->Pass()->shader);
		EXPECT_EQ(secondLocal.get(), secondAddress);
		EXPECT_EQ(secondLocal->Pass()->shader.id(), secondShaderUid);
		EXPECT_EQ(secondLocal->Pass()->shader->GetName(), secondShaderName);
		EXPECT_EQ(pool.RegisteredName(secondShaderUid), secondShaderName);
		EXPECT_EQ(secondLocal->GetName(), secondName);
		EXPECT_EQ(pool.RegisteredName(secondUid), secondName);
		EXPECT_EQ(pool.Get<neurus::ShaderData>(secondShaderUid).get(), secondLocal->Pass()->shader.get());
		EXPECT_EQ(pool.ReferenceClosureUids(secondUid), (std::vector<int>{secondUid, secondShaderUid}));
		EXPECT_TRUE(pool.ExternalId(secondUid).empty());
		EXPECT_FALSE(pool.IsReadOnly(secondUid));
		EXPECT_FALSE(pool.IsReadOnly(secondShaderUid));
		EXPECT_FALSE(pool.IsTransientDependency(secondShaderUid));
		const auto firstAfter = pool.Get<neurus::RenderGraphNodeData>(firstUid);
		ASSERT_TRUE(firstAfter);
		ASSERT_TRUE(firstAfter->Pass() && firstAfter->Pass()->shader);
		EXPECT_EQ(firstAfter.get(), firstAddress);
		EXPECT_EQ(firstAfter->Pass()->shader.id(), firstTransientUid);
		EXPECT_EQ(pool.Get<neurus::ShaderData>(firstTransientUid).get(), firstAfter->Pass()->shader.get());
		EXPECT_EQ(pool.ExternalId(firstUid), "Neurus:tint_node");
		EXPECT_EQ(pool.ReferenceClosureUids(firstUid), (std::vector<int>{firstUid, firstTransientUid}));
		EXPECT_TRUE(pool.IsReadOnly(firstUid));
		EXPECT_TRUE(pool.IsReadOnly(firstTransientUid));
		EXPECT_TRUE(pool.IsTransientDependency(firstTransientUid));
		EXPECT_NE(firstTransientUid, secondShaderUid);
		EXPECT_NE(firstAfter->GetName(), secondLocal->GetName());
		EXPECT_NE(firstAfter->Pass()->shader->GetName(), secondLocal->Pass()->shader->GetName());
		EXPECT_EQ(pool.RegisteredName(firstUid), firstAfter->GetName());
		EXPECT_EQ(pool.RegisteredName(firstTransientUid), firstAfter->Pass()->shader->GetName());
	}
}

TEST(EditorRenderGraph, FailedPassAppendThenShaderEditRemovesOwnedClosure)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_failed_pass_edit_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	InstallReviewTwoProvider(root);
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	const auto catalog = plugins.Snapshot();
	ASSERT_EQ(catalog.plugins.size(), 1u);
	ASSERT_TRUE(catalog.plugins.front().activeEnabled) << catalog.plugins.front().diagnostic;
	neurus::Editor editor(nullptr, {}, &plugins);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto beforeGraph = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto beforeUids = editor.GetResourceManager().RegisteredIds();
	const auto beforeUndo = editor.GetHistory().undo.size();
	const auto beforeRedo = editor.GetHistory().redo.size();
	const auto view = editor.GetRenderGraphView();
	std::string error, added;
	editor.GetOperations().BeginScriptScope("Rejected pass append and shader edit");
	events.Emit(neurus::editor::intent::AddGraphDocumentTemplate{
		{view.projectEpoch, view.graph->GetObjectID(), view.revision}, "Neurus:tint_node", {},
		catalog.generation, 20.f, 30.f, &added, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_FALSE(added.empty());
	const auto* pass = editor.GetRenderGraph().FindNode(added);
	ASSERT_NE(pass, nullptr);
	ASSERT_TRUE(pass->data.Pass() && pass->data.Pass()->shader);
	const int nodeUid = editor.GetRenderGraph().NodeUid(*pass);
	const int shaderUid = pass->data.Pass()->shader.id();
	std::filesystem::path shaderFile;
	std::string updatedCode;
	{
		const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid);
		ASSERT_TRUE(shader);
		const auto& stage = shader->GetStage(neurus::ShaderType::COMPUTE);
		ASSERT_TRUE(stage.path.IsBound());
		shaderFile = stage.path.Resolve();
		ASSERT_TRUE(std::filesystem::is_regular_file(shaderFile));
		updatedCode = stage.code + "\n// discarded pass edit\n";
	}
	events.Emit(neurus::editor::intent::SetShaderUnitCode{
		shaderUid, static_cast<int>(neurus::ShaderType::COMPUTE), updatedCode, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid)
		->GetStage(neurus::ShaderType::COMPUTE).code, updatedCode);
	const auto rollbackError = editor.GetOperations().EndScriptScope(false);
	EXPECT_TRUE(rollbackError.empty()) << rollbackError;
	EXPECT_FALSE(editor.GetResourceManager().Contains(nodeUid));
	EXPECT_FALSE(editor.GetResourceManager().Contains(shaderUid));
	EXPECT_FALSE(std::filesystem::exists(shaderFile)) << "Rejected append must remove its owned shader source";
	EXPECT_EQ(editor.GetRenderGraph().FindNode(added), nullptr);
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), beforeGraph);
	EXPECT_TRUE(std::ranges::is_permutation(editor.GetResourceManager().RegisteredIds(), beforeUids));
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeUndo);
	EXPECT_EQ(editor.GetHistory().redo.size(), beforeRedo);
}

TEST(EditorRenderGraph, ShallowDuplicateCannotEscapeReferencedNodeShader)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_shallow_reference_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	InstallReviewTwoProvider(root);
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	ASSERT_TRUE(plugins.Snapshot().plugins.front().activeEnabled)
		<< plugins.Snapshot().plugins.front().diagnostic;
	neurus::Editor editor(nullptr, {}, &plugins);
	editor.Initialize();
	editor.NewScene();
	auto& bus = editor.GetEventQueue();
	bus.Emit(neurus::editor::intent::CreateRenderGraph{});
	std::string error;
	int rootUid = 0;
	bus.Emit(neurus::editor::intent::ReferenceAsset{"Neurus:tint_node", &rootUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	const auto referenced = editor.GetResourceManager().Get<neurus::RenderGraphNodeData>(rootUid);
	ASSERT_TRUE(referenced);
	ASSERT_TRUE(referenced->Pass() && referenced->Pass()->shader);
	const int shaderUid = referenced->Pass()->shader.id();
	neurus::project::RenderGraphNodeRecord placement;
	placement.uid = rootUid;
	placement.name = "referenced_tint";
	bus.Emit(neurus::editor::intent::AddRenderGraphNodeRecord{placement, false, false, &error});
	ASSERT_TRUE(error.empty()) << error;
	const auto localView = editor.GetRenderGraphView();
	bus.Emit(neurus::editor::intent::MoveGraphDocumentNode{
		{localView.projectEpoch, editor.GetRenderGraph().GetObjectID(), localView.revision},
		placement.name, 31.f, 42.f});
	const auto* moved = editor.GetRenderGraph().FindNode(placement.name);
	ASSERT_NE(moved, nullptr);
	EXPECT_FLOAT_EQ(moved->data.x, 31.f);
	EXPECT_FLOAT_EQ(moved->data.y, 42.f);
	const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto beforePool = editor.GetResourceManager().RegisteredIds();
	const auto beforeHistory = editor.GetHistory().undo.size();
	std::string duplicate;
	bus.Emit(neurus::editor::intent::DuplicateRenderGraphNode{
		placement.name, "escaped_tint", false, &duplicate, &error});
	EXPECT_FALSE(error.empty()) << "Shallow duplication cannot place a transient shader in a local definition";
	EXPECT_TRUE(duplicate.empty());
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	EXPECT_EQ(editor.GetResourceManager().RegisteredIds(), beforePool);
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeHistory);
	EXPECT_EQ(editor.GetResourceManager().ExternalId(rootUid), "Neurus:tint_node");
	EXPECT_TRUE(editor.GetResourceManager().IsTransientDependency(shaderUid));
}

TEST(EditorRenderGraph, ActiveExternalGraphRejectsTopologyEdits)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_active_reference_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	InstallReviewTwoProvider(root);
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	ASSERT_TRUE(plugins.Snapshot().plugins.front().activeEnabled)
		<< plugins.Snapshot().plugins.front().diagnostic;
	neurus::Editor editor(nullptr, {}, &plugins);
	editor.Initialize();
	editor.NewScene();
	int graphUid = 0;
	std::string error;
	auto& bus = editor.GetEventQueue();
	bus.Emit(neurus::editor::intent::ReferenceAsset{"Neurus:preview", &graphUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_TRUE(editor.GetResourceManager().Get<neurus::RenderGraphData>(graphUid));
	neurus::project::GraphComponent(editor.GetRenderManager().GraphData(),
		editor.GetResourceManager(), editor.GetRenderManager().Problems())
		.LoadJson("{\"proj_render_graph\":{\"uid\":" + std::to_string(graphUid) + "}}");
	ASSERT_EQ(editor.GetRenderGraph().GetObjectID(), graphUid);
	const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto beforePool = editor.GetResourceManager().RegisteredIds();
	const auto beforeHistory = editor.GetHistory().undo.size();
	std::string created;
	bus.Emit(neurus::editor::intent::AddRenderGraphNode{
		"CustomComputePass", "forbidden", &created, &error});
	EXPECT_FALSE(error.empty()) << "Active external graph topology is read-only";
	EXPECT_TRUE(created.empty());
	error.clear();
	bus.Emit(neurus::editor::intent::RemoveRenderGraphNode{"tint", &error});
	EXPECT_FALSE(error.empty()) << "External graph removal must be rejected";
	error.clear();
	bus.Emit(neurus::editor::intent::DuplicateRenderGraphNode{
		"tint", "forbidden_copy", false, &created, &error});
	EXPECT_FALSE(error.empty()) << "External graph duplication must be rejected";
	EXPECT_TRUE(created.empty());
	// Document intents address layout and presentation directly, bypassing the
	// topology intents above. They must also preserve an external graph.
	const auto view = editor.GetRenderGraphView();
	const neurus::GraphDocumentTarget target{view.projectEpoch, graphUid, view.revision};
	bus.Emit(neurus::editor::intent::MoveGraphDocumentNode{target, "tint", 71.f, 82.f});
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeHistory);
	bus.Emit(neurus::editor::intent::ResizeGraphDocumentNode{target, "tint", 265.f, 71.f});
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeHistory);
	bus.Emit(neurus::editor::intent::SetGraphDocumentAlias{
		target, {"tint", {}, {}}, "forbidden alias"});
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeHistory);
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	EXPECT_EQ(editor.GetResourceManager().RegisteredIds(), beforePool);
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeHistory);
	EXPECT_EQ(editor.GetResourceManager().ExternalId(graphUid), "Neurus:preview");
}

TEST(EditorRenderGraph, PluginRenderShaderExportRedoOwnsBothSourceStagesAfterProviderRemoval)
{
	const auto root = std::filesystem::temp_directory_path() /
		("neurus_render_shader_export_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveRoot { std::filesystem::path path; ~RemoveRoot() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{root};
	const std::string digest(64, 'b');
	const auto package = root / "Neurus" / "versions" / "1.0" / digest;
	std::filesystem::create_directories(package / "passes");
	std::filesystem::create_directories(package / "res/shaders");
	std::ofstream(package / "res/shaders/common.glsl") << "const float TINT = 0.75;\n";
	std::ofstream(package / "res/shaders/tint.vert.glsl") <<
		"#version 450\n#include \"common.glsl\"\nvoid main() { gl_Position = vec4(TINT); }\n";
	std::ofstream(package / "res/shaders/tint.frag.glsl") <<
		"#version 450\n#include \"common.glsl\"\nlayout(location=0) out vec4 color;\n"
		"void main() { color = vec4(TINT); }\n";
	{
		neurus::ResourceManager resources;
		const auto shader = resources.Load<neurus::RenderShader>("RenderTint");
		resources.SetName(shader->GetObjectID(), "RenderTint");
		neurus::project::ExportComponent exports(resources);
		exports.Mark(shader->GetObjectID(), "render_tint");
		neurus::project::Project source;
		source.Register<neurus::project::ResourceComponent>(resources);
		source.Register<neurus::project::ExportComponent>(exports);
		source.Save((package / "passes/render.neurus.json").string());
	}
	// Author package-relative source paths; the plugin loader must bind both stages.
	const auto sourceDocument = package / "passes/render.neurus.json";
	nlohmann::ordered_json sourceRecord;
	{
		std::ifstream input(sourceDocument);
		input >> sourceRecord;
	}
	auto& shaderRecord = sourceRecord["project"]["m_resources"]["resources_"][0]["data"];
	shaderRecord["m_vertPath"] = "../res/shaders/tint.vert.glsl";
	shaderRecord["m_fragPath"] = "../res/shaders/tint.frag.glsl";
	for (auto& stage : shaderRecord["stages"])
	{
		stage["value"]["path"] = stage["key"] == static_cast<int>(neurus::ShaderType::VERTEX)
			? "../res/shaders/tint.vert.glsl" : "../res/shaders/tint.frag.glsl";
		stage["value"]["code"] = stage["key"] == static_cast<int>(neurus::ShaderType::VERTEX)
			? "#version 450\n#include \"common.glsl\"\nvoid main() { gl_Position = vec4(TINT); }\n"
			: "#version 450\n#include \"common.glsl\"\nlayout(location=0) out vec4 color;\n"
			  "void main() { color = vec4(TINT); }\n";
	}
	std::ofstream(sourceDocument) << sourceRecord.dump();
	const nlohmann::json manifest = {
		{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", "1.0"},
		{"display_name", "Neurus"}, {"manifest_digest", digest}, {"python_root", "res/python"},
		{"dependencies", nlohmann::json::array()}, {"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "passes/render.neurus.json"}}})},
		{"exports", nlohmann::json::array({{
			{"id", "Neurus:render_tint"}, {"uid", 1}, {"type", "neurus::RenderShader"},
			{"source", "passes/render.neurus.json"}}})}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(root / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 5},
		{"plugins", {{"Neurus", {{"manifest", manifest}, {"generation", 5}, {"enabled", true}}}}}
	}.dump();
	neurus::plugin::PluginManager plugins({root, {}, {}, root / "environment", {}});
	const auto catalog = plugins.Snapshot();
	ASSERT_EQ(catalog.plugins.size(), 1u);
	ASSERT_TRUE(catalog.plugins.front().activeEnabled) << catalog.plugins.front().diagnostic;
	int shaderUid = 0;
	const auto document = root / "render_append.neurus.json";
	{
		neurus::Editor editor(nullptr, {}, &plugins);
		editor.Initialize();
		editor.NewScene();
		std::string error;
		editor.GetEventQueue().Emit(neurus::editor::intent::AppendShaderExport{
			"Neurus:render_tint", catalog.generation, &shaderUid, &error});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_GT(shaderUid, 0);
		{
			const auto shader = editor.GetResourceManager().Get<neurus::RenderShader>(shaderUid);
			ASSERT_TRUE(shader);
			for (const auto stage : {neurus::ShaderType::VERTEX, neurus::ShaderType::FRAGMENT})
			{
				const auto& unit = shader->GetStage(stage);
				EXPECT_NE(unit.code.find("TINT"), std::string::npos);
				EXPECT_TRUE(unit.path.IsBound());
			}
		}
		editor.GetOperations().Undo();
		ASSERT_FALSE(editor.GetResourceManager().Contains(shaderUid));
		ASSERT_EQ(editor.GetHistory().redo.size(), 1u);
		neurus::project::Project saved;
		saved.Register<neurus::project::ResourceComponent>(editor.GetResourceManager());
		saved.Register<neurus::project::HistoryComponent>(editor.GetOperations());
		saved.Save(document.string());
	}
	std::filesystem::remove_all(package);
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	reopened.BeginLoad();
	neurus::project::Project loaded;
	loaded.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
	loaded.Register<neurus::project::HistoryComponent>(reopened.GetOperations());
	loaded.Load(document.string());
	reopened.FinishLoad();
	ASSERT_FALSE(reopened.GetResourceManager().Contains(shaderUid));
	ASSERT_EQ(reopened.GetHistory().redo.size(), 1u);
	reopened.GetOperations().Redo();
	const auto restored = reopened.GetResourceManager().Get<neurus::RenderShader>(shaderUid);
	ASSERT_TRUE(restored);
	EXPECT_EQ(restored->GetObjectID(), shaderUid);
	for (const auto stage : {neurus::ShaderType::VERTEX, neurus::ShaderType::FRAGMENT})
	{
		const auto& path = restored->GetStage(stage).path;
		EXPECT_TRUE(path.IsBound());
		EXPECT_TRUE(std::filesystem::is_regular_file(path.Resolve()));
		EXPECT_TRUE(std::filesystem::is_regular_file(path.Resolve().parent_path() / "common.glsl"));
		std::ifstream source(path.Resolve()), include(path.Resolve().parent_path() / "common.glsl");
		ASSERT_TRUE(source.is_open() && include.is_open());
		EXPECT_NE(std::string(std::istreambuf_iterator<char>(source), std::istreambuf_iterator<char>{}).find("#include"), std::string::npos);
		EXPECT_NE(std::string(std::istreambuf_iterator<char>(include), std::istreambuf_iterator<char>{}).find("TINT"), std::string::npos);
	}
	const auto savedAgain = root / "render_append_again.neurus.json";
	neurus::project::Project resaved;
	resaved.Register<neurus::project::ResourceComponent>(reopened.GetResourceManager());
	resaved.Register<neurus::project::HistoryComponent>(reopened.GetOperations());
	resaved.Save(savedAgain.string());
	neurus::Editor finalEditor(nullptr);
	finalEditor.Initialize();
	finalEditor.BeginLoad();
	neurus::project::Project finalDocument;
	finalDocument.Register<neurus::project::ResourceComponent>(finalEditor.GetResourceManager());
	finalDocument.Register<neurus::project::HistoryComponent>(finalEditor.GetOperations());
	finalDocument.Load(savedAgain.string());
	finalEditor.FinishLoad();
	const auto finalShader = finalEditor.GetResourceManager().Get<neurus::RenderShader>(shaderUid);
	ASSERT_TRUE(finalShader);
	for (const auto stage : {neurus::ShaderType::VERTEX, neurus::ShaderType::FRAGMENT})
	{
		const auto& path = finalShader->GetStage(stage).path;
		EXPECT_TRUE(path.IsBound());
		EXPECT_TRUE(std::filesystem::is_regular_file(path.Resolve()));
		EXPECT_TRUE(std::filesystem::is_regular_file(path.Resolve().parent_path() / "common.glsl"));
		std::ifstream source(path.Resolve()), include(path.Resolve().parent_path() / "common.glsl");
		ASSERT_TRUE(source.is_open() && include.is_open());
		EXPECT_NE(std::string(std::istreambuf_iterator<char>(source), std::istreambuf_iterator<char>{}).find("#include"), std::string::npos);
		EXPECT_NE(std::string(std::istreambuf_iterator<char>(include), std::istreambuf_iterator<char>{}).find("TINT"), std::string::npos);
	}
}

TEST(EditorRenderGraph, StaleTemplateDocumentLeavesGraphAndHistoryUntouched)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	const auto view = editor.GetRenderGraphView();
	const auto history = editor.GetHistory().undo.size();
	std::string error;
	// Public requests reject stale document targets before consulting the catalog.
	editor.GetEventQueue().Emit(neurus::editor::intent::AddGraphDocumentTemplate{
		{view.projectEpoch, 0, view.revision + 1}, "Neurus:tint", {}, 0, 0, 0, nullptr, &error});
	EXPECT_NE(error.find("changed"), std::string::npos);
	const auto previousError = editor.GetRenderGraphView().editError;
	editor.GetEventQueue().Emit(neurus::editor::intent::AddGraphDocumentTemplate{
		{view.projectEpoch + 1, 0, view.revision}, "Neurus:tint"});
	editor.GetEventQueue().Emit(neurus::editor::intent::ApplyGraphDocumentTemplate{
		{view.projectEpoch, 1, view.revision}, "Neurus:preview"});
	EXPECT_EQ(editor.GetRenderGraphView().editError, previousError);
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
}

TEST(EditorRenderGraph, PluginGraphTemplateReplacesAndRestoresAuthoredGraph)
{
	const auto root = std::filesystem::path(__FILE__).parent_path().parent_path() /
	                  "fixtures/plugin_templates";
	ASSERT_TRUE(std::filesystem::is_regular_file(root / "render_graphs/preview.neurus.json"));
	const auto store = std::filesystem::temp_directory_path() /
		("neurus_template_catalog_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct RemoveStore { std::filesystem::path path; ~RemoveStore() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{store};
	const std::string digest(64, 'a');
	const auto package = store / "Neurus" / "versions" / "1.0" / digest;
	for (const auto& path : {"passes/tint.neurus.json", "render_graphs/preview.neurus.json",
	                         "res/shaders/common.glsl", "res/shaders/tint.comp.glsl"})
	{
		std::filesystem::create_directories((package / path).parent_path());
		std::filesystem::copy_file(root / path, package / path);
	}
	// A second, inactive node references the same source shader. Importing the
	// graph must copy that shader once for both definitions, not once per node.
	const auto graphPath = package / "render_graphs/preview.neurus.json";
	// Preserve cereal's field order when editing the staged shader archive.
	nlohmann::ordered_json graphFixture;
	{
		std::ifstream input(graphPath);
		input >> graphFixture;
	}
	auto& pool = graphFixture["project"]["m_resources"];
	auto& entries = pool["resources_"];
	auto graphEntry = std::ranges::find_if(entries, [](const auto& entry) { return entry["key"] == 2; });
	auto tintEntry = std::ranges::find_if(entries, [](const auto& entry) { return entry["key"] == 9; });
	ASSERT_NE(graphEntry, entries.end());
	ASSERT_NE(tintEntry, entries.end());
	auto second = *tintEntry;
	second["key"] = 12;
	second["data"]["name"] = "tint_shared";
	auto secondLayout = (*graphEntry)["data"]["topology"]["nodes"][6];
	secondLayout["uid"] = 12;
	secondLayout["name"] = "tint_shared";
	auto& layouts = (*graphEntry)["data"]["topology"]["nodes"];
	layouts.insert(layouts.end() - 1, secondLayout);
	// This order differs from membership order, and the active node is not last.
	(*graphEntry)["data"]["topology"]["selectedNodes"] = {12, 9, 3};
	(*graphEntry)["data"]["topology"]["activeNode"] = 12;
	entries.push_back(std::move(second));
	pool["next_uid"] = 13;
	std::ofstream(graphPath) << graphFixture.dump();
	// A distinct export in the original pinned catalog exercises zero-active
	// selection replay without selecting a later provider generation.
	const auto noActivePath = package / "render_graphs/preview_no_active.neurus.json";
	auto noActiveFixture = graphFixture;
	for (auto& entry : noActiveFixture["project"]["m_resources"]["resources_"])
		if (entry["key"] == 2) entry["data"]["topology"]["activeNode"] = 0;
	noActiveFixture["project"]["proj_exports"]["exports"][0]["id"] = "preview_no_active";
	std::ofstream(noActivePath) << noActiveFixture.dump();
	const nlohmann::json manifest = {
		{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", "1.0"},
		{"display_name", "Neurus"}, {"manifest_digest", digest}, {"python_root", "res/python"},
		{"dependencies", nlohmann::json::array()},
		{"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "passes/tint.neurus.json"}},
		                                  {{"source", "render_graphs/preview.neurus.json"}},
		                                  {{"source", "render_graphs/preview_no_active.neurus.json"}}})},
		{"exports", nlohmann::json::array({
			{{"id", "Neurus:tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"}, {"source", "passes/tint.neurus.json"}},
			{{"id", "Neurus:tint"}, {"uid", 9}, {"type", "neurus::RenderGraphNodeData"}, {"source", "passes/tint.neurus.json"}},
			{{"id", "Neurus:preview"}, {"uid", 2}, {"type", "neurus::RenderGraphData"}, {"source", "render_graphs/preview.neurus.json"}},
			{{"id", "Neurus:preview_no_active"}, {"uid", 2}, {"type", "neurus::RenderGraphData"}, {"source", "render_graphs/preview_no_active.neurus.json"}}
		})}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::filesystem::create_directories(store);
	std::ofstream(store / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 5},
		{"plugins", {{"Neurus", {{"manifest", manifest}, {"generation", 5}, {"enabled", true}}}}}
	}.dump();
	neurus::plugin::PluginManager plugins({store, {}, {}, store / "environment", {}});
	const auto catalog = plugins.Snapshot();
	ASSERT_EQ(catalog.plugins.size(), 1u);
	ASSERT_TRUE(catalog.plugins.front().activeEnabled) << catalog.plugins.front().diagnostic;
	ASSERT_EQ(catalog.plugins.front().libraries.size(), 3u);
	ASSERT_EQ(catalog.plugins.front().exports.size(), 4u);
	neurus::Editor passEditor(nullptr, {}, &plugins);
	passEditor.Initialize();
	passEditor.NewScene();
	const auto passView = passEditor.GetRenderGraphView();
	std::string staleError;
	passEditor.GetEventQueue().Emit(neurus::editor::intent::AddGraphDocumentTemplate{
		{passView.projectEpoch, 0, passView.revision}, "Neurus:tint", {}, 4, 0, 0, nullptr, &staleError});
	EXPECT_NE(staleError.find("stale"), std::string::npos);
	EXPECT_FALSE(passEditor.GetRenderManager().GraphData());
	std::string passError;
	passEditor.GetEventQueue().Emit(neurus::editor::intent::AddGraphDocumentTemplate{
		{passView.projectEpoch, 0, passView.revision}, "Neurus:tint", {}, catalog.generation, 0, 0, nullptr, &passError});
	ASSERT_TRUE(passError.empty()) << passError;
	ASSERT_NE(passEditor.GetRenderGraph().FindNode("tint"), nullptr);
	const auto& passGraph = passEditor.GetRenderGraph();
	const int selectedUid = passGraph.NodeUid(*passGraph.FindNode("tint"));
	passEditor.GetEventQueue().Emit(neurus::editor::event::SelectionRestoreRequested{
		{}, 0, passGraph.GetObjectID(), {selectedUid}, selectedUid});
	ASSERT_EQ(passGraph.selections.GetActiveObject(), "tint");
	std::string renamed;
	passEditor.GetEventQueue().Emit(neurus::editor::intent::AddRenderGraphNode{
		"Camera", "redo_candidate", &renamed, &passError, std::pair{0.0f, 0.0f}});
	ASSERT_TRUE(passError.empty()) << passError;
	passEditor.GetOperations().Undo();
	ASSERT_FALSE(passEditor.GetHistory().redo.empty());
	passEditor.GetEventQueue().Emit(neurus::editor::event::SelectionRestoreRequested{
		{}, 0, passGraph.GetObjectID(), {selectedUid}, selectedUid});
	ASSERT_EQ(passGraph.selections.GetSelectedList(), (std::vector<std::string>{"tint"}));
	ASSERT_EQ(passGraph.selections.GetActiveObject(), "tint");
	const auto beforeRejectedRecord = neurus::project::ToRecord(passGraph);
	const auto beforeRejectedUndo = passEditor.GetHistory().undo.size();
	const auto beforeRejectedRedo = passEditor.GetHistory().redo.size();
	std::set<int> beforeRejectedPool;
	passEditor.GetResourceManager().ForEachUID([&](const std::shared_ptr<neurus::UID>& resource) {
		beforeRejectedPool.insert(resource->GetObjectID());
	});
	const auto passScopeView = passEditor.GetRenderGraphView();
	passEditor.GetOperations().BeginScriptScope("Rejected pass import");
	passEditor.GetEventQueue().Emit(neurus::editor::intent::AddGraphDocumentTemplate{
		{passScopeView.projectEpoch, passScopeView.graph->GetObjectID(), passScopeView.revision},
		"Neurus:tint", {}, catalog.generation, 20, 0, nullptr, &passError});
	ASSERT_TRUE(passError.empty()) << passError;
	const auto* secondPass = passEditor.GetRenderGraph().FindNode("tint_2");
	ASSERT_NE(secondPass, nullptr);
	ASSERT_TRUE(secondPass->data.Pass()->shader);
	const int rejectedPassShaderUid = secondPass->data.Pass()->shader.id();
	const int rejectedPassNodeUid = passGraph.NodeUid(*secondPass);
	passEditor.GetOperations().EndScriptScope(false);
	EXPECT_EQ(passEditor.GetRenderGraph().FindNode("tint_2"), nullptr);
	EXPECT_FALSE(passEditor.GetResourceManager().Contains(rejectedPassShaderUid));
	EXPECT_FALSE(passEditor.GetResourceManager().Contains(rejectedPassNodeUid));
	EXPECT_EQ(neurus::project::ToRecord(passGraph), beforeRejectedRecord);
	EXPECT_EQ(passGraph.selections.GetSelectedList(), (std::vector<std::string>{"tint"}));
	EXPECT_EQ(passGraph.selections.GetActiveObject(), "tint");
	EXPECT_EQ(passGraph.NodeUid(*passGraph.FindNode("tint")), selectedUid);
	EXPECT_EQ(passEditor.GetHistory().undo.size(), beforeRejectedUndo);
	EXPECT_EQ(passEditor.GetHistory().redo.size(), beforeRejectedRedo);
	std::set<int> afterRejectedPool;
	passEditor.GetResourceManager().ForEachUID([&](const std::shared_ptr<neurus::UID>& resource) {
		afterRejectedPool.insert(resource->GetObjectID());
	});
	EXPECT_EQ(afterRejectedPool, beforeRejectedPool);
	neurus::Editor editor(nullptr, {}, &plugins);
	editor.Initialize();
	editor.NewScene();
	auto sceneMesh = editor.GetResourceManager().Load<neurus::Mesh>();
	editor.GetScene().UseMesh(sceneMesh);
	editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraph{});
	editor.GetEventQueue().Emit(neurus::editor::intent::SelectObject{sceneMesh->GetObjectID(), 0});
	ASSERT_EQ(editor.GetScene().selections.GetActiveObject(), sceneMesh.get());
	const auto beforeFirstImport = editor.GetHistory().undo.size();
	const auto view = editor.GetRenderGraphView();
	std::string error;
	editor.GetEventQueue().Emit(neurus::editor::intent::ApplyGraphDocumentTemplate{
		{view.projectEpoch, view.graph->GetObjectID(), view.revision}, "Neurus:preview", catalog.generation, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_EQ(editor.GetRenderGraph().nodes.size(), 10u);
	const std::vector<std::string> importedSelection{"tint_shared", "tint", "geometry"};
	EXPECT_EQ(editor.GetRenderGraph().selections.GetSelectedList(), importedSelection);
	EXPECT_EQ(editor.GetRenderGraph().selections.GetActiveObject(), "tint_shared");
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, "fxaa");
	const auto firstRecord = neurus::project::ToRecord(editor.GetRenderGraph());
	ASSERT_EQ(firstRecord.nodes.size(), 10u);
	EXPECT_EQ(firstRecord.version, 4u);
	const auto uidOf = [&](const std::string& name) {
		const auto* node = editor.GetRenderGraph().FindNode(name);
		return node ? editor.GetRenderGraph().NodeUid(*node) : 0;
	};
	EXPECT_EQ(firstRecord.selectedNodes,
	          (std::vector<int>{uidOf("tint_shared"), uidOf("tint"), uidOf("geometry")}));
	EXPECT_EQ(firstRecord.activeNode, uidOf("tint_shared"));
	EXPECT_EQ(firstRecord.nodes[0].alias, "Geometry");
	EXPECT_EQ(editor.GetResourceManager().Get<neurus::RenderGraphNodeData>(firstRecord.nodes.back().uid)->Kind(), "Camera");
	const auto geometryDefinition = editor.GetResourceManager().Get<neurus::RenderGraphNodeData>(firstRecord.nodes[0].uid);
	ASSERT_TRUE(geometryDefinition);
	ASSERT_EQ(geometryDefinition->inputs.size(), 1u);
	EXPECT_EQ(geometryDefinition->inputs[0].type, "CameraUBO");
	EXPECT_EQ(firstRecord.nodes[6].x, 1500.0f);
	const auto tintDefinition = editor.GetResourceManager().Get<neurus::RenderGraphNodeData>(firstRecord.nodes[6].uid);
	ASSERT_TRUE(tintDefinition);
	ASSERT_EQ(tintDefinition->inputs.size(), 1u);
	EXPECT_EQ(tintDefinition->inputs[0].name, "inputImage");
	ASSERT_EQ(tintDefinition->outputs.size(), 1u);
	EXPECT_EQ(tintDefinition->outputs[0].name, "outputImage");
	const auto* firstTint = editor.GetRenderGraph().FindNode("tint");
	ASSERT_NE(firstTint, nullptr);
	ASSERT_TRUE(firstTint->data.Pass()->shader);
	const int firstShaderUid = firstTint->data.Pass()->shader.id();
	const auto* firstShared = editor.GetRenderGraph().FindNode("tint_shared");
	ASSERT_NE(firstShared, nullptr);
	ASSERT_TRUE(firstShared->data.Pass()->shader);
	EXPECT_EQ(firstShared->data.Pass()->shader.id(), firstShaderUid);
	EXPECT_EQ(editor.GetRenderGraph().Definition(editor.GetRenderGraph().NodeUid(*firstShared))->Pass()->shader.id(), firstShaderUid);
	const auto& firstSource = firstTint->data.Pass()->shader->GetStage(neurus::ShaderType::COMPUTE).code;
	EXPECT_NE(firstSource.find("ApplyTint"), std::string::npos);
	EXPECT_EQ(firstSource.find("#include"), std::string::npos);
	ASSERT_EQ(editor.GetHistory().undo.size(), beforeFirstImport + 1);
	const int graphUid = editor.GetRenderGraph().GetObjectID();
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 8u);
	EXPECT_EQ(editor.GetRenderGraph().GetObjectID(), graphUid);
	EXPECT_EQ(editor.GetScene().selections.GetActiveObject(), sceneMesh.get());
	EXPECT_TRUE(editor.GetRenderGraph().selections.GetSelectedList().empty());
	editor.GetOperations().Redo();
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 10u);
	EXPECT_EQ(editor.GetRenderGraph().GetObjectID(), graphUid);
	EXPECT_EQ(editor.GetRenderGraph().selections.GetSelectedList(), importedSelection);
	EXPECT_EQ(editor.GetRenderGraph().selections.GetActiveObject(), "tint_shared");
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
	// Publish a new provider revision: explicit selection of its generation is
	// incompatible with this project's pinned snapshot.
	auto revisedManifest = manifest;
	const auto revisedDigest = std::string(64, 'b');
	const auto revisedPackage = store / "Neurus" / "versions" / "1.1" / revisedDigest;
	for (const auto& path : {"passes/tint.neurus.json", "render_graphs/preview.neurus.json",
	                         "render_graphs/preview_no_active.neurus.json",
	                         "res/shaders/common.glsl", "res/shaders/tint.comp.glsl"})
	{
		std::filesystem::create_directories((revisedPackage / path).parent_path());
		std::filesystem::copy_file(package / path, revisedPackage / path);
	}
	const auto revisedGraphPath = revisedPackage / "render_graphs/preview.neurus.json";
	auto revisedGraphFixture = graphFixture;
	for (auto& entry : revisedGraphFixture["project"]["m_resources"]["resources_"])
		if (entry["key"] == 2) entry["data"]["topology"]["activeNode"] = 0;
	std::ofstream(revisedGraphPath) << revisedGraphFixture.dump();
	revisedManifest["version"] = "1.1";
	revisedManifest["manifest_digest"] = revisedDigest;
	std::ofstream(revisedPackage / "manifest.json") << revisedManifest.dump();
	std::ofstream(store / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 6},
		{"plugins", {{"Neurus", {{"manifest", revisedManifest}, {"generation", 6}, {"enabled", true}}}}}
	}.dump();
	plugins.Refresh();
	const auto revisedCatalog = plugins.Snapshot();
	ASSERT_NE(revisedCatalog.generation, catalog.generation);
	ASSERT_EQ(revisedCatalog.plugins.size(), 1u);
	ASSERT_TRUE(revisedCatalog.plugins.front().activeEnabled) << revisedCatalog.plugins.front().diagnostic;
	const auto beforeSecondImport = editor.GetHistory().undo.size();
	const auto secondView = editor.GetRenderGraphView();
	const auto beforeStaleRecord = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto beforeStalePool = editor.GetResourceManager().Size();
	editor.GetEventQueue().Emit(neurus::editor::intent::ApplyGraphDocumentTemplate{
		{secondView.projectEpoch, graphUid, secondView.revision}, "Neurus:preview", revisedCatalog.generation, &error});
	EXPECT_NE(error.find("stale"), std::string::npos);
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), beforeStaleRecord);
	EXPECT_EQ(editor.GetResourceManager().Size(), beforeStalePool);
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeSecondImport);
	error.clear();
	editor.GetEventQueue().Emit(neurus::editor::intent::ApplyGraphDocumentTemplate{
		{secondView.projectEpoch, graphUid, secondView.revision}, "Neurus:preview_no_active", 0, &error});
	ASSERT_TRUE(error.empty()) << error;
	const auto* secondTint = editor.GetRenderGraph().FindNode("tint");
	ASSERT_NE(secondTint, nullptr);
	ASSERT_TRUE(secondTint->data.Pass()->shader);
	const int secondShaderUid = secondTint->data.Pass()->shader.id();
	EXPECT_NE(secondShaderUid, firstShaderUid);
	EXPECT_EQ(editor.GetRenderGraph().FindNode("tint_shared")->data.Pass()->shader.id(), secondShaderUid);
	const auto secondRecord = neurus::project::ToRecord(editor.GetRenderGraph());
	std::vector<int> secondDefinitionUids;
	for (const auto& node : secondRecord.nodes) secondDefinitionUids.push_back(node.uid);
	EXPECT_EQ(secondRecord.selectedNodes,
	          (std::vector<int>{uidOf("tint_shared"), uidOf("tint"), uidOf("geometry")}));
	EXPECT_EQ(secondRecord.activeNode, 0);
	EXPECT_EQ(editor.GetRenderGraph().selections.GetSelectedList(), importedSelection);
	EXPECT_TRUE(editor.GetRenderGraph().selections.GetActiveObject().empty());
	EXPECT_EQ(editor.GetRenderGraph().GetObjectID(), graphUid);
	ASSERT_EQ(editor.GetHistory().undo.size(), beforeSecondImport + 1);
	// Ordinary scene-selection history must also restore an ordered graph
	// selection whose active node is explicitly absent (rather than the last).
	editor.GetEventQueue().Emit(neurus::editor::intent::SelectObject{sceneMesh->GetObjectID(), 0});
	EXPECT_EQ(editor.GetScene().selections.GetActiveObject(), sceneMesh.get());
	EXPECT_TRUE(editor.GetRenderGraph().selections.GetSelectedList().empty());
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
	EXPECT_EQ(editor.GetRenderGraph().selections.GetSelectedList(), importedSelection);
	EXPECT_TRUE(editor.GetRenderGraph().selections.GetActiveObject().empty());
	editor.GetOperations().Redo();
	EXPECT_EQ(editor.GetScene().selections.GetActiveObject(), sceneMesh.get());
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetRenderGraph().selections.GetSelectedList(), importedSelection);
	EXPECT_TRUE(editor.GetRenderGraph().selections.GetActiveObject().empty());
	editor.GetOperations().Undo();
	const auto* restoredTint = editor.GetRenderGraph().FindNode("tint");
	ASSERT_NE(restoredTint, nullptr);
	ASSERT_TRUE(restoredTint->data.Pass()->shader);
	EXPECT_EQ(restoredTint->data.Pass()->shader.id(), firstShaderUid);
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()).nodes[0].alias, "Geometry");
	EXPECT_EQ(editor.GetRenderGraph().selections.GetSelectedList(), importedSelection);
	EXPECT_EQ(editor.GetRenderGraph().selections.GetActiveObject(), "tint_shared");
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
	editor.GetOperations().Redo();
	EXPECT_EQ(editor.GetRenderGraph().FindNode("tint")->data.Pass()->shader.id(), secondShaderUid);
	EXPECT_EQ(editor.GetRenderGraph().selections.GetSelectedList(), importedSelection);
	EXPECT_TRUE(editor.GetRenderGraph().selections.GetActiveObject().empty());
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
	const auto beforeRejectedImport = editor.GetHistory().undo.size();
	const auto poolUids = [&] {
		std::set<int> ids;
		editor.GetResourceManager().ForEachUID([&](const std::shared_ptr<neurus::UID>& resource) {
			ids.insert(resource->GetObjectID());
		});
		return ids;
	};
	const auto poolBeforeRejectedImport = poolUids();
	const auto scopeView = editor.GetRenderGraphView();
	editor.GetOperations().BeginScriptScope("Rejected graph import");
	editor.GetEventQueue().Emit(neurus::editor::intent::ApplyGraphDocumentTemplate{
		{scopeView.projectEpoch, graphUid, scopeView.revision}, "Neurus:preview_no_active", 0, &error});
	ASSERT_TRUE(error.empty()) << error;
	const auto* rejectedTint = editor.GetRenderGraph().FindNode("tint");
	ASSERT_NE(rejectedTint, nullptr);
	ASSERT_TRUE(rejectedTint->data.Pass()->shader);
	const int rejectedGraphShaderUid = rejectedTint->data.Pass()->shader.id();
	EXPECT_NE(rejectedGraphShaderUid, secondShaderUid);
	EXPECT_EQ(editor.GetRenderGraph().FindNode("tint_shared")->data.Pass()->shader.id(), rejectedGraphShaderUid);
	EXPECT_EQ(editor.GetRenderGraph().selections.GetSelectedList(), importedSelection);
	EXPECT_TRUE(editor.GetRenderGraph().selections.GetActiveObject().empty());
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
	const auto poolDuringRejectedImport = poolUids();
	EXPECT_TRUE(std::ranges::includes(poolDuringRejectedImport, poolBeforeRejectedImport));
	EXPECT_GT(poolDuringRejectedImport.size(), poolBeforeRejectedImport.size());
	editor.GetOperations().EndScriptScope(false);
	EXPECT_EQ(editor.GetRenderGraph().FindNode("tint")->data.Pass()->shader.id(), secondShaderUid);
	EXPECT_FALSE(editor.GetResourceManager().Contains(rejectedGraphShaderUid));
	EXPECT_EQ(poolUids(), poolBeforeRejectedImport);
	EXPECT_EQ(editor.GetRenderGraph().FindNode("tint_shared")->data.Pass()->shader.id(), secondShaderUid);
	EXPECT_EQ(editor.GetRenderGraph().selections.GetSelectedList(), importedSelection);
	EXPECT_TRUE(editor.GetRenderGraph().selections.GetActiveObject().empty());
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeRejectedImport);
	// Branch from the first import: dropping redo must not serialize its temporary
	// graph root or remove the still-referenced first shared shader/definitions.
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetRenderGraph().FindNode("tint")->data.Pass()->shader.id(), firstShaderUid);
	for (const int uid : secondDefinitionUids)
	{
		EXPECT_TRUE(editor.GetResourceManager().Contains(uid));
		EXPECT_EQ(editor.GetRenderGraph().FindNodeUid(uid), nullptr);
	}
	EXPECT_TRUE(editor.GetResourceManager().Contains(secondShaderUid));
	EXPECT_EQ(editor.GetRenderGraph().selections.GetSelectedList(), importedSelection);
	EXPECT_EQ(editor.GetRenderGraph().selections.GetActiveObject(), "tint_shared");
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
	const int firstTintUid = editor.GetRenderGraph().NodeUid(*editor.GetRenderGraph().FindNode("tint"));
	const int firstSharedUid = editor.GetRenderGraph().NodeUid(*editor.GetRenderGraph().FindNode("tint_shared"));
	editor.GetEventQueue().Emit(neurus::editor::intent::RenameRenderGraphNode{"fxaa", "fxaa_branch", &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_TRUE(editor.GetHistory().redo.empty());
	EXPECT_EQ(editor.GetRenderGraph().selections.GetSelectedList(), importedSelection);
	EXPECT_EQ(editor.GetRenderGraph().selections.GetActiveObject(), "tint_shared");
	EXPECT_TRUE(editor.GetResourceManager().Contains(firstShaderUid));
	EXPECT_TRUE(editor.GetResourceManager().Contains(firstTintUid));
	EXPECT_TRUE(editor.GetResourceManager().Contains(firstSharedUid));
	for (const int uid : secondDefinitionUids)
	{
		EXPECT_TRUE(editor.GetResourceManager().Contains(uid));
		EXPECT_EQ(editor.GetRenderGraph().FindNodeUid(uid), nullptr);
	}
	EXPECT_TRUE(editor.GetResourceManager().Contains(secondShaderUid));
	int graphRoots = 0;
	editor.GetResourceManager().ForEachUID([&](const std::shared_ptr<neurus::UID>& resource) {
		if (const auto root = std::dynamic_pointer_cast<neurus::RenderGraphData>(resource))
		{
			++graphRoots;
			EXPECT_EQ(root->GetObjectID(), graphUid);
		}
	});
	EXPECT_EQ(graphRoots, 1);
	const auto saved = SaveOptionalRenderState(editor);
	std::filesystem::remove_all(package);
	std::filesystem::remove_all(revisedPackage);
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	LoadOptionalRenderState(reopened, saved);
	EXPECT_EQ(reopened.GetRenderGraph().nodes.size(), 10u);
	EXPECT_EQ(reopened.GetRenderGraph().GetObjectID(), graphUid);
	EXPECT_NE(reopened.GetRenderGraph().FindNode("fxaa_branch"), nullptr);
	EXPECT_EQ(reopened.GetRenderGraph().selections.GetSelectedList(), importedSelection);
	EXPECT_EQ(reopened.GetRenderGraph().selections.GetActiveObject(), "tint_shared");
	EXPECT_TRUE(reopened.GetResourceManager().Contains(firstShaderUid));
	EXPECT_TRUE(reopened.GetResourceManager().Contains(firstTintUid));
	EXPECT_TRUE(reopened.GetResourceManager().Contains(firstSharedUid));
	for (std::size_t index = 0; index < secondDefinitionUids.size(); ++index)
	{
		const int uid = secondDefinitionUids[index];
		const auto standalone = reopened.GetResourceManager().Get<neurus::RenderGraphNodeData>(uid);
		ASSERT_TRUE(standalone) << "Discarding redo must retain independent node definitions";
		EXPECT_EQ(reopened.GetRenderGraph().FindNodeUid(uid), nullptr);
		if (secondRecord.nodes[index].name == "tint" || secondRecord.nodes[index].name == "tint_shared")
		{
			ASSERT_TRUE(standalone->Pass());
			ASSERT_TRUE(standalone->Pass()->shader);
			EXPECT_EQ(standalone->Pass()->shader.id(), secondShaderUid);
		}
	}
	EXPECT_TRUE(reopened.GetResourceManager().Contains(secondShaderUid));
	int reopenedRoots = 0;
	reopened.GetResourceManager().ForEachUID([&](const std::shared_ptr<neurus::UID>& resource) {
		if (const auto root = std::dynamic_pointer_cast<neurus::RenderGraphData>(resource))
		{
			++reopenedRoots;
			EXPECT_EQ(root->GetObjectID(), graphUid);
		}
	});
	EXPECT_EQ(reopenedRoots, 1);
	EXPECT_NE(reopened.GetRenderGraph().FindNode("tint"), nullptr);
	EXPECT_EQ(reopened.GetRenderGraph().FindNode("tint_shared")->data.Pass()->shader.id(),
	          reopened.GetRenderGraph().FindNode("tint")->data.Pass()->shader.id());
}

TEST(EditorRenderGraph, GraphLocalNameDoesNotRenameIndependentResourceLabel)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	auto& graph = *editor.GetRenderManager().GraphData();
	const int graphUid = graph.GetObjectID();
	const auto* compose = graph.FindNode("compose");
	ASSERT_NE(compose, nullptr);
	const int nodeUid = graph.NodeUid(*compose);
	const auto definition = editor.GetResourceManager().Get<neurus::RenderGraphNodeData>(nodeUid);
	ASSERT_TRUE(definition);
	// The pool's resource label is not a graph-local membership identifier.
	const std::string label = editor.GetResourceManager().SetName(nodeUid, "Shared composition resource");
	ASSERT_EQ(editor.GetResourceManager().RegisteredName(nodeUid), label);
	definition->name = label;
	EXPECT_EQ(graph.FindNode("compose")->name, "compose");
	const auto* output = graph.FindNode("compose")->FindOutput("outputComposed");
	ASSERT_NE(output, nullptr);
	ASSERT_FALSE(output->targets.empty());
	const auto originalTarget = output->targets.front()->owner->name;
	std::string error;
	events.Emit(neurus::editor::intent::RenameRenderGraphNode{"compose", "local_composition", &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_NE(graph.FindNode("local_composition"), nullptr);
	EXPECT_EQ(graph.NodeUid(*graph.FindNode("local_composition")), nodeUid);
	EXPECT_EQ(definition->name, label);
	EXPECT_EQ(editor.GetResourceManager().RegisteredName(nodeUid), label);
	ASSERT_FALSE(graph.FindNode("local_composition")->FindOutput("outputComposed")->targets.empty());
	EXPECT_EQ(graph.FindNode("local_composition")->FindOutput("outputComposed")->targets.front()->owner->name,
	          originalTarget);
	// Bypass the middle node so removal leaves the required FXAA input valid.
	events.Emit(neurus::editor::intent::ConnectRenderGraph{
		{"lighting", "outputImage"}, {"fxaa", "gInput"}, &error});
	ASSERT_TRUE(error.empty()) << error;
	const auto beforeRemoval = neurus::project::ToRecord(graph);
	events.Emit(neurus::editor::intent::RemoveRenderGraphNode{"local_composition", &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(graph.FindNode("local_composition"), nullptr);
	editor.GetOperations().Undo();
	ASSERT_NE(graph.FindNode("local_composition"), nullptr);
	EXPECT_EQ(neurus::project::ToRecord(graph), beforeRemoval);
	EXPECT_EQ(graph.NodeUid(*graph.FindNode("local_composition")), nodeUid);
	EXPECT_EQ(graph.GetObjectID(), graphUid);
	EXPECT_EQ(definition->name, label);
	EXPECT_EQ(editor.GetResourceManager().RegisteredName(nodeUid), label);
	const auto saved = SaveOptionalRenderState(editor);
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	LoadOptionalRenderState(reopened, saved);
	EXPECT_EQ(neurus::project::ToRecord(reopened.GetRenderGraph()), beforeRemoval);
	EXPECT_EQ(reopened.GetResourceManager().RegisteredName(nodeUid), label);
	const auto restoredDefinition = reopened.GetResourceManager().Get<neurus::RenderGraphNodeData>(nodeUid);
	ASSERT_TRUE(restoredDefinition);
	EXPECT_EQ(restoredDefinition->name, label);
}

TEST(EditorRenderGraph, GraphViewTracksAuthoringUndoAndProjectReplacement)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	sink.posted.clear();

	const auto builtin = editor.GetRenderGraphView();
	EXPECT_EQ(builtin.graph, nullptr);
	EXPECT_EQ(editor.GetRenderGraphView().revision, builtin.revision);
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	EXPECT_FALSE(editor.IsDirty());
	EXPECT_TRUE(sink.posted.empty());

	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto authored = editor.GetRenderGraphView();
	ASSERT_EQ(authored.graph, &editor.GetRenderGraph());
	EXPECT_EQ(authored.catalog, &editor.GetRenderManager().Defaults());
	EXPECT_EQ(editor.GetRenderGraphView().revision, authored.revision);
	EXPECT_TRUE(authored.graph->ActiveNodes().contains("fxaa"));
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"compose", "outputComposed"}, {"", "color"}});
	const auto bypass = editor.GetRenderGraphView();
	ASSERT_EQ(bypass.graph, &editor.GetRenderGraph());
	EXPECT_NE(bypass.revision, authored.revision);
	EXPECT_FALSE(bypass.graph->ActiveNodes().contains("fxaa"));
	EXPECT_EQ(bypass.graph->sceneOutputs.at("color").node, "compose");

	editor.GetOperations().Undo();
	const auto undone = editor.GetRenderGraphView();
	ASSERT_EQ(undone.graph, &editor.GetRenderGraph());
	EXPECT_NE(undone.revision, bypass.revision);
	EXPECT_EQ(undone.graph->sceneOutputs.at("color").node, "fxaa");
	editor.GetOperations().Redo();
	const auto redone = editor.GetRenderGraphView();
	ASSERT_EQ(redone.graph, &editor.GetRenderGraph());
	EXPECT_NE(redone.revision, undone.revision);
	EXPECT_EQ(redone.graph->sceneOutputs.at("color").node, "compose");
	editor.NewScene();
	const auto next = editor.GetRenderGraphView();
	EXPECT_EQ(next.graph, nullptr);
	EXPECT_NE(next.projectEpoch, builtin.projectEpoch);
}

TEST(EditorRenderGraph, LayoutGestureIsOneUndoableDocumentChangeWithoutGraphCompilation)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto& graph = editor.GetRenderGraph();
	const auto before = neurus::project::ToRecord(graph);
	const auto view = editor.GetRenderGraphView();
	const neurus::GraphDocumentTarget target{view.projectEpoch, graph.GetObjectID(), view.revision};
	const auto history = editor.GetHistory().undo.size();
	const auto hash = graph.Hash();
	sink.posted.clear();
	editor.ClearDirty();

	const auto fxaa = std::ranges::find(before.nodes, "fxaa", &neurus::project::RenderGraphNodeRecord::name);
	ASSERT_NE(fxaa, before.nodes.end());
	const auto index = static_cast<size_t>(fxaa - before.nodes.begin());
	ASSERT_TRUE(fxaa->x != 0.f || fxaa->y != 0.f);
	const neurus::editor::intent::MoveGraphDocumentNode move{target, "fxaa", 0.f, 0.f};
	editor.OnUIEvent(move);
	editor.Edit();
	const auto after = neurus::project::ToRecord(graph);
	ASSERT_EQ(after.nodes.size(), before.nodes.size());
	ASSERT_EQ(after.nodes[index].name, "fxaa");
	for (size_t i = 0; i < after.nodes.size(); ++i)
		if (i != index) EXPECT_EQ(after.nodes[i], before.nodes[i]);
	EXPECT_EQ(after.nodes[index].x, 0.f);
	EXPECT_EQ(after.nodes[index].y, 0.f);
	EXPECT_TRUE(editor.IsDirty());
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	EXPECT_NE(editor.GetRenderGraphView().revision, view.revision);
	EXPECT_EQ(graph.Hash(), hash);

	editor.GetOperations().Undo();
	EXPECT_EQ(neurus::project::ToRecord(graph), before);
	editor.GetOperations().Redo();
	EXPECT_EQ(neurus::project::ToRecord(graph), after);
	EXPECT_TRUE(std::ranges::none_of(sink.posted, [](const auto& request) {
		return std::holds_alternative<neurus::render::CompileRenderGraphRequest>(request);
	}));

	// A delayed drop from the old canvas must not overwrite newer coordinates.
	editor.OnUIEvent(neurus::editor::intent::MoveGraphDocumentNode{target, "fxaa", 999.f, 999.f});
	editor.Edit();
	EXPECT_EQ(neurus::project::ToRecord(graph), after);
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);

	std::ostringstream savedHistory;
	{
		cereal::JSONOutputArchive archive(savedHistory);
		neurus::project::HistoryComponent(editor.GetOperations()).Save(archive);
	}
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	LoadOptionalRenderState(reopened, SaveOptionalRenderState(editor));
	neurus::project::HistoryComponent(reopened.GetOperations()).LoadJson(savedHistory.str());
	EXPECT_EQ(neurus::project::ToRecord(reopened.GetRenderGraph()), after);
	reopened.GetOperations().Undo();
	EXPECT_EQ(neurus::project::ToRecord(reopened.GetRenderGraph()), before);
	reopened.GetOperations().Redo();
	EXPECT_EQ(neurus::project::ToRecord(reopened.GetRenderGraph()), after);
}

TEST(EditorRenderGraph, DisplayAliasesPersistAndUndoWithoutChangingBindingsOrCompiling)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto& graph = editor.GetRenderGraph();
	const auto before = neurus::project::ToRecord(graph);
	const auto hash = graph.Hash();
	const auto history = editor.GetHistory().undo.size();
	sink.posted.clear();
	editor.ClearDirty();
	auto rename = [&](neurus::GraphAliasTarget item, std::string alias) {
		const auto view = editor.GetRenderGraphView();
		editor.OnUIEvent(neurus::editor::intent::SetGraphDocumentAlias{
			{view.projectEpoch, graph.GetObjectID(), view.revision}, item, alias});
		editor.Edit();
	};
	ASSERT_NE(graph.FindNode("fxaa"), nullptr);
	const auto& fxaa = *graph.FindNode("fxaa");
	const auto input = fxaa.inputs.front()->name;
	const auto output = fxaa.outputs.front()->name;
	rename({"fxaa", {}, {}}, "Final antialiasing");
	rename({"fxaa", neurus::PortDirection::Input, input}, "Scene color");
	rename({"fxaa", neurus::PortDirection::Output, output}, "Scene color");
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 3);
	EXPECT_TRUE(editor.IsDirty());
	EXPECT_EQ(fxaa.name, "fxaa");
	EXPECT_EQ(fxaa.data.alias, "Final antialiasing");
	EXPECT_EQ(fxaa.data.inputAliases.at(input), "Scene color");
	EXPECT_EQ(fxaa.data.outputAliases.at(output), "Scene color");
	EXPECT_EQ(fxaa.inputs.front()->name, input);
	EXPECT_EQ(fxaa.outputs.front()->name, output);
	const auto after = neurus::project::ToRecord(graph);
	EXPECT_EQ(after.edges, before.edges);
	EXPECT_EQ(after.outputs, before.outputs);
	EXPECT_EQ(graph.Hash(), hash);
	EXPECT_EQ(neurus::project::ToRecord(*graph.Clone()), after);
	rename({"fxaa", neurus::PortDirection::Output, output}, "Scene color");
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 3); // Same label is a no-op.
	rename({"fxaa", neurus::PortDirection::Output, output}, "");
	EXPECT_TRUE(fxaa.data.outputAliases.empty());
	editor.GetOperations().Undo();
	EXPECT_EQ(neurus::project::ToRecord(graph), after);
	std::ostringstream savedHistory;
	{
		cereal::JSONOutputArchive archive(savedHistory);
		neurus::project::HistoryComponent(editor.GetOperations()).Save(archive);
	}
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	LoadOptionalRenderState(reopened, SaveOptionalRenderState(editor));
	neurus::project::HistoryComponent(reopened.GetOperations()).LoadJson(savedHistory.str());
	EXPECT_EQ(neurus::project::ToRecord(reopened.GetRenderGraph()), after);
	for (int i = 0; i < 3; ++i)
	{
		editor.GetOperations().Undo();
		reopened.GetOperations().Undo();
	}
	EXPECT_EQ(neurus::project::ToRecord(graph), before);
	EXPECT_EQ(neurus::project::ToRecord(reopened.GetRenderGraph()), before);
	for (int i = 0; i < 3; ++i)
	{
		editor.GetOperations().Redo();
		reopened.GetOperations().Redo();
	}
	EXPECT_EQ(neurus::project::ToRecord(graph), after);
	EXPECT_EQ(neurus::project::ToRecord(reopened.GetRenderGraph()), after);
	EXPECT_TRUE(std::ranges::none_of(sink.posted, [](const auto& request) {
		return std::holds_alternative<neurus::render::CompileRenderGraphRequest>(request)
		    || std::holds_alternative<neurus::render::UploadShaderRequest>(request);
	}));
}

TEST(EditorRenderGraph, DisplayAliasesRejectStaleDocumentsAndUnknownTargets)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto& graph = editor.GetRenderGraph();
	const auto before = neurus::project::ToRecord(graph);
	const auto history = editor.GetHistory().undo.size();
	editor.ClearDirty();
	auto target = [&] {
		const auto view = editor.GetRenderGraphView();
		return neurus::GraphDocumentTarget{view.projectEpoch, graph.GetObjectID(), view.revision};
	};
	auto reject = [&](neurus::GraphDocumentTarget document, neurus::GraphAliasTarget item) {
		editor.OnUIEvent(neurus::editor::intent::SetGraphDocumentAlias{document, item, "New label"});
		editor.Edit();
		EXPECT_EQ(neurus::project::ToRecord(graph), before);
		EXPECT_EQ(editor.GetHistory().undo.size(), history);
		EXPECT_FALSE(editor.IsDirty());
	};
	auto stale = target();
	++stale.revision;
	reject(stale, {"fxaa", {}, {}});
	stale = target();
	++stale.projectEpoch;
	reject(stale, {"fxaa", {}, {}});
	stale = target();
	++stale.graphUid;
	reject(stale, {"fxaa", {}, {}});
	reject(target(), {"missing", {}, {}});
	reject(target(), {"fxaa", neurus::PortDirection::Input, "missing"});
	reject(target(), {"fxaa", neurus::PortDirection::Output, "missing"});
}

TEST(EditorRenderGraph, NodeMoveRejectsStaleTargetsUnknownNamesAndNonfinitePositions)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto& graph = editor.GetRenderGraph();
	const auto original = neurus::project::ToRecord(graph);
	const auto history = editor.GetHistory().undo.size();
	editor.ClearDirty();

	auto currentTarget = [&] {
		const auto view = editor.GetRenderGraphView();
		return neurus::GraphDocumentTarget{view.projectEpoch, graph.GetObjectID(), view.revision};
	};
	auto expectRejected = [&](const neurus::editor::intent::MoveGraphDocumentNode& request) {
		editor.OnUIEvent(request);
		editor.Edit();
		EXPECT_EQ(neurus::project::ToRecord(graph), original);
		EXPECT_EQ(editor.GetHistory().undo.size(), history);
		EXPECT_FALSE(editor.IsDirty());
	};

	auto wrongProject = currentTarget();
	++wrongProject.projectEpoch;
	expectRejected({wrongProject, "fxaa", 10.f, 20.f});
	auto wrongGraph = currentTarget();
	++wrongGraph.graphUid;
	expectRejected({wrongGraph, "fxaa", 10.f, 20.f});
	auto wrongRevision = currentTarget();
	++wrongRevision.revision;
	expectRejected({wrongRevision, "fxaa", 10.f, 20.f});
	expectRejected({currentTarget(), "unknown-pass", 10.f, 20.f});
	expectRejected({currentTarget(), "fxaa", std::numeric_limits<float>::quiet_NaN(), 20.f});
	expectRejected({currentTarget(), "fxaa", 10.f, std::numeric_limits<float>::infinity()});
}

TEST(EditorRenderGraph, GraphComponentResolvesBeforeFinishLoadPublishes)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.NewScene();

	auto& render = editor.GetRenderManager();
	auto& resources = editor.GetResourceManager();
	auto graph = resources.Load<neurus::RenderGraphData>(render.Defaults().Ports());
	graph->RemoveNode(graph->FindNode("fxaa"));
	graph->sceneOutputs["color"] = {"compose", "outputComposed"};
	sink.posted.clear();
	neurus::project::GraphComponent(render.GraphData(), resources, render.Problems())
		.LoadJson("{\"proj_render_graph\":{\"uid\":" + std::to_string(graph->GetObjectID()) + "}}");
	ASSERT_TRUE(editor.GetRenderManager().GraphData());
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 7u);
	EXPECT_TRUE(sink.posted.empty());
	const neurus::RenderConfig expected = NonDefaultConfig();
	editor.EditRenderConfig() = expected;

	editor.FinishLoad();

	EXPECT_EQ(editor.GetRenderConfig(), expected);
	EXPECT_EQ(editor.BuildSnapshot().Settings(), expected);

	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 7u);
	EXPECT_EQ(editor.GetRenderGraph().nodes[5]->name, "compose");
	EXPECT_FALSE(editor.IsDirty());

	const neurus::render::CompileRenderGraphRequest* request = sink.LastGraphRequest();
	ASSERT_NE(request, nullptr);
	EXPECT_EQ(neurus::project::ToRecord(*request->graph), neurus::project::ToRecord(editor.GetRenderGraph()));
}

TEST(EditorRenderGraph, FinishLoadWithoutGraphPreservesDeserializedConfig)
{
	auto expectedData = std::make_shared<neurus::RenderConfig>(NonDefaultConfig());
	const neurus::RenderConfig expected = *expectedData;
	std::stringstream serialized;
	{
		cereal::JSONOutputArchive archive(serialized);
		neurus::project::ConfigComponent config(expectedData);
		config.Save(archive);
	}

	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.NewScene();
	editor.EditRenderConfig() = expected;
	editor.BeginLoad();
	ASSERT_EQ(editor.GetRenderConfig(), neurus::RenderConfig{});
	ASSERT_FALSE(editor.GetRenderConfigData());
	{
		cereal::JSONInputArchive archive(serialized);
		neurus::project::ConfigComponent config(editor.GetRenderConfigData());
		config.Load(archive);
		neurus::RenderManager& render = editor.GetRenderManager();
		neurus::project::GraphComponent graph(render.GraphData(), editor.GetResourceManager(), render.Problems());
		graph.Load(archive);
	}
	ASSERT_EQ(editor.GetRenderConfig(), expected);
	ASSERT_FALSE(editor.GetRenderManager().GraphData());

	editor.FinishLoad();

	EXPECT_EQ(editor.GetRenderConfig(), expected);
	EXPECT_EQ(editor.BuildSnapshot().Settings(), expected);
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 8u);
	EXPECT_NE(sink.LastGraphRequest(), nullptr);
	EXPECT_FALSE(editor.IsDirty());
}

TEST(EditorRenderGraph, ResetConfigPreservesGraphAndDoesNotPublish)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.NewScene();
	auto graph = editor.GetRenderGraph().Clone();
	graph->RemoveNode(graph->FindNode("fxaa"));
	graph->sceneOutputs["color"] = {"compose", "outputComposed"};
	editor.SetRenderGraph(std::move(graph));
	neurus::RenderManager& render = editor.GetRenderManager();
	render.EditConfig() = NonDefaultConfig();
	const auto expected = neurus::project::ToRecord(render.Graph());
	sink.posted.clear();

	render.ResetConfig();

	EXPECT_EQ(render.Config(), neurus::RenderConfig{});
	EXPECT_FALSE(render.ConfigData());
	EXPECT_TRUE(render.GraphData());
	EXPECT_EQ(neurus::project::ToRecord(render.Graph()), expected);
	EXPECT_TRUE(sink.posted.empty());
}

TEST(EditorRenderGraph, ResetGraphPreservesConfig)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.NewScene();
	auto graph = editor.GetRenderGraph().Clone();
	graph->RemoveNode(graph->FindNode("fxaa"));
	graph->sceneOutputs["color"] = {"compose", "outputComposed"};
	editor.SetRenderGraph(std::move(graph));
	const neurus::RenderConfig expected = NonDefaultConfig();
	editor.EditRenderConfig() = expected;
	sink.posted.clear();

	editor.GetRenderManager().ResetGraph();

	EXPECT_EQ(editor.GetRenderConfig(), expected);
	EXPECT_EQ(editor.BuildSnapshot().Settings(), expected);
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 8u);
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	EXPECT_TRUE(editor.GetRenderConfigData());
	const neurus::render::CompileRenderGraphRequest* request = sink.LastGraphRequest();
	ASSERT_NE(request, nullptr);
	EXPECT_FALSE(request->graph);
}

namespace {

std::string SaveOptionalRenderState(neurus::Editor& editor)
{
	std::ostringstream stream;
	{
		cereal::JSONOutputArchive archive(stream);
		// Keep the fixture a JSON object even when every optional component is absent.
		const bool fixture = true;
		archive(cereal::make_nvp("fixture", fixture));
		neurus::project::ConfigComponent config(editor.GetRenderConfigData());
		config.Save(archive);
		auto& render = editor.GetRenderManager();
		neurus::project::ResourceComponent resources(editor.GetResourceManager());
		resources.Save(archive);
		neurus::project::GraphComponent graph(render.GraphData(), editor.GetResourceManager(), render.Problems());
		graph.Save(archive);
	}
	return stream.str();
}

void LoadOptionalRenderState(neurus::Editor& editor, const std::string& text)
{
	editor.BeginLoad();
	std::istringstream stream(text);
	{
		cereal::JSONInputArchive archive(stream);
		neurus::project::ConfigComponent config(editor.GetRenderConfigData());
		config.Load(archive);
		auto& render = editor.GetRenderManager();
		neurus::project::ResourceComponent resources(editor.GetResourceManager());
		resources.LoadJson(text);
		neurus::project::GraphComponent graph(render.GraphData(), editor.GetResourceManager(), render.Problems());
		graph.LoadJson(text);
	}
	editor.FinishLoad();
}

} // anonymous namespace

TEST(EditorRenderGraph, DefaultReadsSnapshotsAndPublishDoNotMaterializeProjectData)
{
	RecordingSink sink;
	const auto defaults = std::make_shared<const neurus::BuiltInRenderData>();
	neurus::Editor editor(&sink, defaults);
	editor.NewScene();
	const auto* graph = defaults->Graph().get();
	EXPECT_EQ(&editor.GetRenderGraph(), graph);

	neurus::Editor sharingDefaults(nullptr, defaults);
	EXPECT_EQ(&sharingDefaults.GetRenderGraph(), graph);
	neurus::Editor standalone(nullptr);
	EXPECT_NE(&standalone.GetRenderGraph(), graph);
	EXPECT_EQ(standalone.GetRenderGraph().Hash(), graph->Hash());

	const auto shader = defaults->ShaderFor("GeometryPass");
	ASSERT_TRUE(shader);
	EXPECT_EQ(defaults->ShaderFor("GeometryPass"), shader);
	EXPECT_EQ(editor.BuildSnapshot().Settings(), neurus::RenderConfig{});
	editor.GetRenderManager().Publish();
	EXPECT_FALSE(editor.GetRenderConfigData());
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	editor.GetResourceManager().ForEachUID([](const std::shared_ptr<neurus::UID>& resource)
	{
		EXPECT_EQ(std::dynamic_pointer_cast<neurus::ShaderData>(resource), nullptr);
	});
	const std::string saved = SaveOptionalRenderState(editor);
	EXPECT_EQ(saved.find("proj_config"), std::string::npos);
	EXPECT_EQ(saved.find("proj_render_graph"), std::string::npos);
	LoadOptionalRenderState(editor, saved);
	EXPECT_FALSE(editor.GetRenderConfigData());
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	EXPECT_EQ(&editor.GetRenderGraph(), graph);
}

TEST(EditorRenderGraph, PresentPartialConfigAndAbsentGraphRoundTripIndependently)
{
	neurus::Editor editor(nullptr);
	LoadOptionalRenderState(editor,
		"{\"proj_config\": {\"r_gamma\": 1.5}, \"m_resources\": {\"next_uid\": 1, \"resources_\": []}}");
	ASSERT_TRUE(editor.GetRenderConfigData());
	EXPECT_FLOAT_EQ(editor.GetRenderConfig().r_gamma, 1.5f);
	EXPECT_FLOAT_EQ(editor.GetRenderConfig().r_shadow_bias, neurus::RenderConfig{}.r_shadow_bias);
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	const std::string saved = SaveOptionalRenderState(editor);
	EXPECT_NE(saved.find("proj_config"), std::string::npos);
	EXPECT_EQ(saved.find("proj_render_graph"), std::string::npos);
	LoadOptionalRenderState(editor, saved);
	EXPECT_TRUE(editor.GetRenderConfigData());
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	EXPECT_FLOAT_EQ(editor.GetRenderConfig().r_gamma, 1.5f);
}

TEST(EditorRenderGraph, MalformedGraphDoesNotDiscardPresentConfigOrSerializeDefaults)
{
	neurus::Editor editor(nullptr);
	LoadOptionalRenderState(editor,
		"{\"proj_config\": {\"r_shadow_bias\": 0.002}, \"proj_render_graph\": 42, "
		"\"m_resources\": {\"next_uid\": 1, \"resources_\": []}}");
	ASSERT_TRUE(editor.GetRenderConfigData());
	EXPECT_FLOAT_EQ(editor.GetRenderConfig().r_shadow_bias, 0.002f);
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	const std::string saved = SaveOptionalRenderState(editor);
	EXPECT_NE(saved.find("proj_config"), std::string::npos);
	EXPECT_EQ(saved.find("proj_render_graph"), std::string::npos);
}

TEST(EditorRenderGraph, ExplicitEmptyGraphRoundTripsWithoutBecomingDefault)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.NewScene();
	editor.SetRenderGraph(std::make_unique<neurus::RenderGraphData>());
	ASSERT_TRUE(editor.GetRenderManager().GraphData());
	const int graphUid = editor.GetRenderManager().GraphData()->GetObjectID();
	EXPECT_TRUE(editor.GetRenderGraph().nodes.empty());
	const auto* request = sink.LastGraphRequest();
	ASSERT_NE(request, nullptr);
	ASSERT_TRUE(request->graph);
	EXPECT_TRUE(request->graph->nodes.empty());
	const std::string saved = SaveOptionalRenderState(editor);
	EXPECT_NE(saved.find("proj_render_graph"), std::string::npos);
	EXPECT_EQ(saved.find("proj_config"), std::string::npos);
	LoadOptionalRenderState(editor, saved);
	ASSERT_TRUE(editor.GetRenderManager().GraphData());
	EXPECT_TRUE(editor.GetRenderGraph().nodes.empty());
	EXPECT_EQ(editor.GetRenderManager().GraphData()->GetObjectID(), graphUid);
	EXPECT_FALSE(editor.GetRenderConfigData());
}

TEST(EditorRenderGraph, EditsAndPublicationPreserveOnePooledGraphIdentity)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.NewScene();
	auto& render = editor.GetRenderManager();
	const auto resource = render.CreateGraph();
	const int uid = resource->GetObjectID();
	EXPECT_EQ(resource, editor.GetResourceManager().Get<neurus::RenderGraphData>(uid));
	EXPECT_EQ(resource, render.CreateGraph());

	auto topology = render.Graph().Clone();
	topology->RemoveNode(topology->FindNode("fxaa"));
	topology->sceneOutputs["color"] = {"compose", "outputComposed"};
	const auto previous = sink.LastGraphRequest()->graph;
	const auto poolSize = editor.GetResourceManager().Size();
	editor.ClearDirty();
	editor.SetRenderGraph(std::move(topology));
	EXPECT_TRUE(editor.IsDirty());
	EXPECT_EQ(resource, render.GraphData());
	EXPECT_EQ(sink.LastGraphRequest()->graph->nodes.size(), 7u);
	const auto published = sink.LastGraphRequest()->graph;
	EXPECT_EQ(neurus::project::ToRecord(*published), neurus::project::ToRecord(editor.GetRenderGraph()));
	EXPECT_EQ(published->GetObjectID(), -1);
	EXPECT_EQ(editor.GetResourceManager().Size(), poolSize);
	EXPECT_EQ(previous->nodes.size(), 8u);
	EXPECT_EQ(previous->sceneOutputs.at("color").node, "fxaa");
	EXPECT_EQ(published->sceneOutputs.at("color").node, "compose");
}

TEST(EditorRenderGraph, MissingActiveUidPreservesTheRestOfThePool)
{
	neurus::Editor editor(nullptr);
	editor.NewScene();
	auto resource = editor.GetResourceManager().Load<neurus::Mesh>();
	auto& render = editor.GetRenderManager();
	neurus::project::GraphComponent graph(render.GraphData(), editor.GetResourceManager(), render.Problems());
	graph.LoadJson("{\"proj_render_graph\":{\"uid\":" + std::to_string(resource->GetObjectID()) + "}}");
	EXPECT_FALSE(render.GraphData());
	EXPECT_FALSE(render.Problems().empty());
	EXPECT_EQ(editor.GetResourceManager().Get<neurus::Mesh>(resource->GetObjectID()), resource);
}

TEST(EditorRenderGraph, PublicationRetainsShaderIdentityAndUploadsBeforeMapping)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.NewScene();
	auto shader = editor.GetResourceManager().Load<neurus::ComputeShader>(
		"CustomCompose", "res/shaders/compute/compose.comp.glsl");
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	auto graph = editor.GetRenderGraph().Clone();
	graph->nodes[5]->data.Pass()->shader = shader;
	graph->SnapshotNode(*graph->nodes[5]);
	sink.posted.clear();
	editor.SetRenderGraph(std::move(graph));
	ASSERT_EQ(sink.posted.size(), 2u);
	const auto* firstUpload = std::get_if<neurus::render::UploadShaderRequest>(&sink.posted[0]);
	ASSERT_NE(firstUpload, nullptr);
	const auto firstBytes = firstUpload->stages.at(neurus::ShaderType::COMPUTE).spv;
	EXPECT_EQ(firstUpload->shaderId, shader->GetObjectID());
	EXPECT_EQ(firstUpload->primaryType, neurus::ShaderType::COMPUTE);
	const auto* firstRequest = sink.LastGraphRequest();
	ASSERT_NE(firstRequest, nullptr);
	ASSERT_TRUE(firstRequest->graph);
	const auto first = firstRequest->graph;
	// The render thread receives a plain identity, never a live CPU reference.
	EXPECT_FALSE(first->nodes[5]->data.Pass()->shader);
	EXPECT_EQ(firstRequest->shaders.at("compose").uid, shader->GetObjectID());
	EXPECT_EQ(firstRequest->shaders.at("compose").version, shader->GetVersion());
	EXPECT_NE(first.get(), editor.GetRenderManager().GraphData().get());
	const auto firstHash = firstRequest->hash;

	shader->GetStage(neurus::ShaderType::COMPUTE).spv.back() ^= 1;
	EXPECT_EQ(firstUpload->stages.at(neurus::ShaderType::COMPUTE).spv, firstBytes);
	EXPECT_EQ(editor.GetRenderGraph().Hash(), firstHash);
	editor.GetRenderManager().Publish();
	ASSERT_EQ(sink.posted.size(), 4u);
	const auto* secondUpload = std::get_if<neurus::render::UploadShaderRequest>(&sink.posted[2]);
	ASSERT_NE(secondUpload, nullptr);
	EXPECT_NE(secondUpload->stages.at(neurus::ShaderType::COMPUTE).spv, firstBytes);
	const auto* secondRequest = sink.LastGraphRequest();
	ASSERT_NE(secondRequest, nullptr);
	ASSERT_TRUE(secondRequest->graph);
	EXPECT_FALSE(secondRequest->graph->nodes[5]->data.Pass()->shader);
	EXPECT_EQ(secondRequest->shaders.at("compose").version, shader->GetVersion());

	// Publication carries no CPU reference: the project may drop the shader while
	// the published request keeps only the plain identity the renderer resolves.
	editor.GetRenderManager().ResetGraph();
	editor.GetResourceManager().Clear();
	const std::weak_ptr<const neurus::ShaderData> lifetime = shader;
	shader.reset();
	EXPECT_TRUE(lifetime.expired());
	EXPECT_FALSE(first->nodes[5]->data.Pass()->shader);
}

TEST(EditorRenderGraph, PublicationUploadsValidSelectionAndFallsBackOnPortMismatch)
{
	RecordingSink sink;
	neurus::ResourceManager resources;
	neurus::RenderManager render(resources, &sink, std::make_shared<const neurus::BuiltInRenderData>());
	auto shader = resources.Load<neurus::ComputeShader>(
		"Shared", "res/shaders/compute/compose.comp.glsl");
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	// Use direct stored data to exercise publication independently of controller validation.
	const auto graph = render.CreateGraph();
	graph->nodes[5]->data.Pass()->shader = shader;
	// The compose shader changes the FXAA port contract, so that node falls back.
	graph->nodes[6]->data.Pass()->shader = shader;
	sink.posted.clear();
	render.Publish();
	ASSERT_EQ(sink.posted.size(), 2u);
	EXPECT_TRUE(std::holds_alternative<neurus::render::UploadShaderRequest>(sink.posted[0]));
	const auto* compile = std::get_if<neurus::render::CompileRenderGraphRequest>(&sink.posted[1]);
	ASSERT_NE(compile, nullptr);
	ASSERT_EQ(compile->shaders.size(), 1u);
	EXPECT_EQ(compile->shaders.at(graph->nodes[5]->name).uid, shader->GetObjectID());
	EXPECT_FALSE(render.Problems().empty());
}

TEST(EditorRenderGraph, InvalidGraphPostsNoCompileRequest)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.NewScene();
	auto& render = editor.GetRenderManager();
	const auto graph = render.CreateGraph();
	ASSERT_TRUE(graph);
	// A graph without a color scene output keeps the previous graph drawing
	// rather than falling back to the built-in default.
	graph->sceneOutputs.erase("color");
	sink.posted.clear();

	render.Publish();

	EXPECT_TRUE(sink.posted.empty());
	EXPECT_FALSE(render.Problems().empty());
}

TEST(EditorRenderGraph, ReopenPreservesAuthoredSocketsAndPublishesBuiltInShaderFallback)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.NewScene();
	auto& render = editor.GetRenderManager();
	auto shader = editor.GetResourceManager().Load<neurus::ComputeShader>(
		"CustomCompose", "res/shaders/compute/fxaa.comp.glsl");
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	const int shaderId = shader->GetObjectID();

	const auto authored = render.CreateGraph(false);
	ASSERT_TRUE(authored);
	auto& compose = *authored->nodes.at(5);
	compose.data.Pass()->shader = shader;
	auto& input = *compose.inputs.at(0);
	auto& output = *compose.outputs.at(0);
	ASSERT_TRUE(input.IsConnected());
	const auto sourceNode = input.incoming.from->owner->name;
	input.name = input.data.name = "gInput";
	output.name = output.data.name = "outputFXAA";
	authored->SyncMembers();
	const auto saved = SaveOptionalRenderState(editor);

	sink.posted.clear();
	LoadOptionalRenderState(editor, saved);

	const auto& restored = render.GraphData();
	ASSERT_TRUE(restored);
	const auto& restoredCompose = *restored->nodes.at(5);
	ASSERT_TRUE(restoredCompose.data.Pass()->shader);
	EXPECT_EQ(restoredCompose.data.Pass()->shader.id(), shaderId);
	EXPECT_EQ(restoredCompose.inputs.at(0)->name, "gInput");
	EXPECT_EQ(restoredCompose.outputs.at(0)->name, "outputFXAA");

	const auto* request = sink.LastGraphRequest();
	ASSERT_NE(request, nullptr);
	ASSERT_TRUE(request->graph);
	const auto& published = *request->graph->nodes.at(5);
	EXPECT_FALSE(published.data.Pass()->shader);
	EXPECT_EQ(published.inputs.at(0)->name, "gHDRColor");
	EXPECT_EQ(published.outputs.at(0)->name, "outputComposed");
	ASSERT_TRUE(published.inputs.at(0)->IsConnected());
	EXPECT_EQ(published.inputs.at(0)->incoming.from->owner->name, sourceNode);
	EXPECT_FALSE(render.Problems().empty());
}

TEST(EditorRenderGraph, ComputeCompileNotificationRepublishesReferencedShaderWithoutMeshWarm)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto shader = editor.GetResourceManager().Load<neurus::ComputeShader>(
		"CustomCompose", "res/shaders/compute/compose.comp.glsl");
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	auto graph = editor.GetRenderGraph().Clone();
	graph->nodes[5]->data.Pass()->shader = shader;
	editor.SetRenderGraph(std::move(graph));
	sink.posted.clear();
	editor.GetEventQueue().Emit(neurus::editor::event::ShaderCompiled{shader->GetObjectID()});
	ASSERT_EQ(sink.posted.size(), 2u);
	ASSERT_TRUE(std::holds_alternative<neurus::render::UploadShaderRequest>(sink.posted.front()));
	ASSERT_TRUE(std::holds_alternative<neurus::render::CompileRenderGraphRequest>(sink.posted.back()));
	ASSERT_TRUE(sink.LastGraphRequest()->graph->nodes[5]->data.Pass()->shader == nullptr);
	ASSERT_TRUE(sink.LastGraphRequest()->shaders.contains("compose"));
}

TEST(EditorRenderGraph, GraphOnlyVertexShaderDoesNotWarmAMeshPipeline)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto shader = editor.GetResourceManager().Load<neurus::RenderShader>(
		"CustomGeometry", "res/shaders/render/gbuffer.vert.glsl", "res/shaders/render/gbuffer.frag.glsl");
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	auto graph = editor.GetRenderGraph().Clone();
	graph->nodes[0]->data.Pass()->shader = shader;
	editor.SetRenderGraph(std::move(graph));
	sink.posted.clear();
	editor.GetEventQueue().Emit(neurus::editor::event::ShaderCompiled{shader->GetObjectID()});
	ASSERT_EQ(sink.posted.size(), 2u);
	EXPECT_TRUE(std::holds_alternative<neurus::render::UploadShaderRequest>(sink.posted.front()));
	EXPECT_TRUE(std::holds_alternative<neurus::render::CompileRenderGraphRequest>(sink.posted.back()));
}

TEST(EditorRenderGraph, SharedMeshAndGraphShaderUploadsBeforeMappingAndPipelineWarm)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto shader = editor.GetResourceManager().Load<neurus::RenderShader>(
		"SharedGeometry", "res/shaders/render/gbuffer.vert.glsl", "res/shaders/render/gbuffer.frag.glsl");
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	auto mesh = editor.GetResourceManager().Load<neurus::Mesh>();
	mesh->o_shader = shader;
	auto graph = editor.GetRenderGraph().Clone();
	graph->nodes[0]->data.Pass()->shader = shader;
	editor.SetRenderGraph(std::move(graph));
	sink.posted.clear();
	editor.GetEventQueue().Emit(neurus::editor::event::ShaderCompiled{shader->GetObjectID()});
	ASSERT_EQ(sink.posted.size(), 3u);
	ASSERT_TRUE(std::holds_alternative<neurus::render::UploadShaderRequest>(sink.posted[0]));
	ASSERT_TRUE(std::holds_alternative<neurus::render::CompileRenderGraphRequest>(sink.posted[1]));
	const auto* ensure = std::get_if<neurus::render::EnsurePipelineRequest>(&sink.posted[2]);
	ASSERT_NE(ensure, nullptr);
	EXPECT_EQ(ensure->shaderId, shader->GetObjectID());
	EXPECT_EQ(ensure->version, shader->GetVersion());

	// A mesh-only shader follows the same upload path without remapping the graph.
	editor.GetRenderManager().ResetGraph();
	sink.posted.clear();
	editor.GetEventQueue().Emit(neurus::editor::event::ShaderCompiled{shader->GetObjectID()});
	ASSERT_EQ(sink.posted.size(), 2u);
	EXPECT_TRUE(std::holds_alternative<neurus::render::UploadShaderRequest>(sink.posted[0]));
	EXPECT_TRUE(std::holds_alternative<neurus::render::EnsurePipelineRequest>(sink.posted[1]));
}

TEST(EditorRenderGraph, ShaderCompiledDoesNotMaterializeDeferredMeshes)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();

	neurus::ResourceManager source;
	const auto shader = source.Load<neurus::RenderShader>("DeferredProbe",
		neurus::ShaderData::ResolveSourcePath("res/shaders/render/gbuffer.vert.glsl"),
		neurus::ShaderData::ResolveSourcePath("res/shaders/render/gbuffer.frag.glsl"));
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	const auto mesh = source.Load<neurus::Mesh>();
	mesh->o_shader = shader;
	const int shaderId = shader->GetObjectID();
	const int meshId = mesh->GetObjectID();

	std::ostringstream output;
	{
		cereal::JSONOutputArchive archive(output);
		neurus::project::ResourceComponent(source).Save(archive);
	}
	auto& resources = editor.GetResourceManager();
	neurus::project::ResourceComponent(resources).LoadJson(output.str());
	ASSERT_FALSE(resources.GetLive(shaderId));
	ASSERT_FALSE(resources.GetLive(meshId));

	// Only the shader is requested; the mesh record must stay deferred.
	ASSERT_TRUE(resources.Get<neurus::ShaderData>(shaderId));
	ASSERT_FALSE(resources.GetLive(meshId));

	sink.posted.clear();
	editor.GetEventQueue().Emit(neurus::editor::event::ShaderCompiled{shaderId});
	EXPECT_TRUE(sink.posted.empty());
	EXPECT_FALSE(resources.GetLive(meshId));
}

/**
 * @test The built-in graph is a private, name-keyed catalog: its nodes carry no
 *       project shader UID, so cloning it into the project pool cannot publish a
 *       built-in UID to the renderer.
 */
TEST(EditorRenderGraph, BuiltInGraphNodesHoldNoShader)
{
	neurus::BuiltInRenderData defaults;
	ASSERT_TRUE(defaults.Graph());
	for (const auto& node : defaults.Graph()->nodes)
		EXPECT_TRUE(!node->data.Pass() || !node->data.Pass()->shader) << node->name;
}

TEST(EditorRenderGraph, FailedScriptDiscardsGraphCreationAndPooledShader)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& bus = editor.GetEventQueue();
	const auto before = editor.GetResourceManager().Size();
	sink.posted.clear();
	bus.Emit(neurus::editor::event::ScriptRunStarted{"Create and fail"});
	bus.Emit(neurus::editor::intent::CreateRenderGraph{});
	int shader = -1;
	bus.Emit(neurus::editor::intent::CreateRenderGraphShader{"compose", &shader});
	ASSERT_TRUE(editor.GetResourceManager().Get<neurus::ShaderData>(shader));
	bus.Emit(neurus::editor::intent::DisconnectRenderGraph{{"", "color"}});
	std::string diagnostic;
	bus.Emit(neurus::editor::event::ScriptRunFinished{true, &diagnostic});
	EXPECT_FALSE(diagnostic.empty());
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	EXPECT_EQ(before, editor.GetResourceManager().Size());
	EXPECT_TRUE(editor.GetHistory().undo.empty());
	EXPECT_TRUE(sink.posted.empty());
	EXPECT_FALSE(editor.IsDirty());
}

TEST(EditorRenderGraph, RejectedGraphGroupKeepsIndependentConfigEditUndoable)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	auto& ops = editor.GetOperations();
	const auto original = editor.GetRenderConfig();
	auto changed = original;
	changed.r_gamma += 0.5f;

	ops.BeginCommandScope("Change gamma and graph");
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	events.Emit(neurus::editor::intent::SetRenderConfig{changed});
	events.Emit(neurus::editor::intent::DisconnectRenderGraph{{"", "color"}});
	EXPECT_FALSE(ops.EndCommandScope().empty());
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	EXPECT_EQ(editor.GetRenderConfig(), changed);
	ASSERT_EQ(ops.GetUndoStack().size(), 1u);

	ops.Undo();
	EXPECT_EQ(editor.GetRenderConfig(), original);
	ops.Redo();
	EXPECT_EQ(editor.GetRenderConfig(), changed);
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
}

TEST(EditorRenderGraph, BypassAndRenamePublishOnceAndUndoTogether)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& bus = editor.GetEventQueue();
	bus.Emit(neurus::editor::intent::CreateRenderGraph{});
	sink.posted.clear();
	bus.Emit(neurus::editor::event::ScriptRunStarted{"Edit output"});
	bus.Emit(neurus::editor::intent::DisconnectRenderGraph{{"", "color"}});
	bus.Emit(neurus::editor::intent::RenameRenderGraphNode{"compose", "finish"});
	bus.Emit(neurus::editor::intent::ConnectRenderGraph{{"finish", "outputComposed"}, {"", "color"}});
	EXPECT_TRUE(sink.posted.empty());
	std::string error;
	bus.Emit(neurus::editor::event::ScriptRunFinished{true, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 8u);
	const auto& selected = editor.GetRenderGraph().sceneOutputs.at("color");
	EXPECT_EQ(selected.node, "finish");
	auto count = std::count_if(sink.posted.begin(), sink.posted.end(), [](const auto& request) {
		return std::holds_alternative<neurus::render::CompileRenderGraphRequest>(request);
	});
	EXPECT_EQ(count, 1);
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, "fxaa");
	EXPECT_EQ(editor.GetRenderGraph().nodes[5]->name, "compose");
	editor.GetOperations().Redo();
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, "finish");
}

TEST(EditorRenderGraph, IndependentPassShadersCanBeSharedAndCleared)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& bus = editor.GetEventQueue();
	bus.Emit(neurus::editor::intent::CreateRenderGraph{});
	bus.Emit(neurus::editor::event::ScriptRunStarted{"Create two shaders"});
	std::string name;
	bus.Emit(neurus::editor::intent::AddRenderGraphNode{"ComposePass", "other", &name});
	bus.Emit(neurus::editor::intent::ConnectRenderGraph{{"lighting", "outputImage"}, {"other", "gHDRColor"}});
	int first = -1, second = -1, repeated = -1;
	bus.Emit(neurus::editor::intent::CreateRenderGraphShader{"compose", &first});
	bus.Emit(neurus::editor::intent::CreateRenderGraphShader{"other", &second});
	bus.Emit(neurus::editor::intent::CreateRenderGraphShader{"other", &repeated});
	EXPECT_NE(first, second);
	EXPECT_EQ(second, repeated);
	std::string diagnostic;
	bus.Emit(neurus::editor::event::ScriptRunFinished{true, &diagnostic});
	ASSERT_TRUE(diagnostic.empty()) << diagnostic;

	bus.Emit(neurus::editor::intent::SetRenderGraphShader{"other", first});
	EXPECT_EQ(editor.GetRenderGraph().nodes.back()->data.Pass()->shader, editor.GetRenderGraph().nodes[5]->data.Pass()->shader);
	bus.Emit(neurus::editor::intent::SetRenderGraphShader{"other", {}});
	EXPECT_FALSE(editor.GetRenderGraph().nodes.back()->data.Pass()->shader);
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetRenderGraph().nodes.back()->data.Pass()->shader, editor.GetRenderGraph().nodes[5]->data.Pass()->shader);
}

TEST(EditorRenderGraph, StageCodeDraftsWaitForExplicitCompile)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& bus = editor.GetEventQueue();
	bus.Emit(neurus::editor::intent::CreateRenderGraph{});
	int uid = -1;
	bus.Emit(neurus::editor::intent::CreateRenderGraphShader{"compose", &uid});
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(uid);
	ASSERT_TRUE(shader);
	const auto& unit = shader->GetStage(neurus::ShaderType::COMPUTE);
	const std::string original = unit.code;
	constexpr auto stage = neurus::ShaderType::COMPUTE;
	const int version = shader->GetVersion();
	const auto initialHistory = editor.GetHistory().undo.size();
	sink.posted.clear();
	editor.ClearDirty();

	// Interactive typing may be incomplete; neither write compiles the stage.
	bus.Emit(neurus::editor::event::ScriptRunStarted{"Draft"});
	bus.Emit(neurus::editor::event::ShaderCodeSetRequested{uid, stage, "broken intermediate edit"});
	bus.Emit(neurus::editor::event::ShaderCodeSetRequested{uid, stage, original});
	std::string error;
	bus.Emit(neurus::editor::event::ScriptRunFinished{true, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(shader->GetVersion(), version);
	EXPECT_GE(editor.GetHistory().undo.size(), initialHistory);
	EXPECT_TRUE(sink.posted.empty());
	EXPECT_TRUE(unit.compileDirty);

	bus.Emit(neurus::editor::event::ScriptRunStarted{"Invalid"});
	bus.Emit(neurus::editor::event::ShaderCodeSetRequested{uid, stage, "#version 450\ninvalid GLSL"});
	bus.Emit(neurus::editor::event::ScriptRunFinished{true, &error});
	EXPECT_TRUE(error.empty()) << error;
	EXPECT_EQ(unit.code, "#version 450\ninvalid GLSL");
	EXPECT_EQ(shader->GetVersion(), version);
	EXPECT_GT(editor.GetHistory().undo.size(), initialHistory);
	EXPECT_TRUE(sink.posted.empty());
	EXPECT_TRUE(editor.IsDirty());
	bus.Emit(neurus::editor::event::ShaderCompileRequested{uid, neurus::ShaderType::COMPUTE, false});
	EXPECT_FALSE(unit.compileError.empty());
	EXPECT_TRUE(unit.compileDirty);
	EXPECT_TRUE(sink.posted.empty());
}

TEST(EditorRenderGraph, SavedRedoRecreatesGraphAndEditedShaderWithOriginalIdentities)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& bus = editor.GetEventQueue();
	bus.Emit(neurus::editor::event::ScriptRunStarted{"Customize compose"});
	bus.Emit(neurus::editor::intent::CreateRenderGraph{});
	const int graphUid = editor.GetRenderManager().GraphData()->GetObjectID();
	int shaderUid = -1;
	bus.Emit(neurus::editor::intent::CreateRenderGraphShader{"compose", &shaderUid});
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid);
	ASSERT_TRUE(shader);
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto code = shader->GetStage(stage).code + "\n// project-owned edit\n";
	bus.Emit(neurus::editor::intent::SetShaderUnitCode{shaderUid, static_cast<int>(stage), code});
	std::string error;
	bus.Emit(neurus::editor::event::ScriptRunFinished{true, &error});
	ASSERT_TRUE(error.empty()) << error;
	editor.GetOperations().Undo();
	ASSERT_FALSE(editor.GetRenderManager().GraphData());
	ASSERT_EQ(editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid), shader);
	ASSERT_EQ(editor.GetHistory().redo.size(), 1u);

	std::stringstream savedHistory;
	{
		cereal::JSONOutputArchive archive(savedHistory);
		neurus::project::HistoryComponent(editor.GetOperations()).Save(archive);
	}
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	LoadOptionalRenderState(reopened, SaveOptionalRenderState(editor));
	{
		cereal::JSONInputArchive archive(savedHistory);
		neurus::project::HistoryComponent(reopened.GetOperations()).Load(archive);
	}
	reopened.GetOperations().Redo();
	const auto& graph = reopened.GetRenderManager().GraphData();
	ASSERT_TRUE(graph);
	EXPECT_EQ(graph->GetObjectID(), graphUid);
	const auto restoredShader = reopened.GetResourceManager().Get<neurus::ShaderData>(shaderUid);
	ASSERT_TRUE(restoredShader);
	EXPECT_EQ(graph->nodes[5]->data.Pass()->shader.get(), restoredShader.get());
	EXPECT_EQ(restoredShader->GetStage(stage).code, code);
	EXPECT_TRUE(restoredShader->IsValid());
}

TEST(EditorRenderGraph, ReplaysAShaderPortRenameBeforeConnectionsUsingTheNewName)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	int shaderUid = -1;
	events.Emit(neurus::editor::intent::CreateRenderGraphShader{"compose", &shaderUid});
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid);
	ASSERT_TRUE(shader);
	constexpr auto stage = neurus::ShaderType::COMPUTE;
	const auto& unit = shader->GetStage(stage);
	const auto originalCode = unit.code;
	const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto history = editor.GetHistory().undo.size();
	const std::string oldPort = "outputComposed", newPort = "tintedOutput";
	auto renamedCode = originalCode;
	for (size_t pos = renamedCode.find(oldPort); pos != std::string::npos;
	     pos = renamedCode.find(oldPort, pos + newPort.size()))
		renamedCode.replace(pos, oldPort.size(), newPort);
	ASSERT_NE(renamedCode, originalCode);

	std::string error;
	events.Emit(neurus::editor::event::ScriptRunStarted{"Rename and route compose output"});
	events.Emit(neurus::editor::intent::SetShaderUnitCode{shaderUid, static_cast<int>(stage), renamedCode, &error});
	EXPECT_TRUE(error.empty()) << error;
	neurus::ShaderCompileResult compiled;
	events.Emit(neurus::editor::intent::CompileShaderUnit{shaderUid, static_cast<int>(stage), 0, &compiled});
	ASSERT_TRUE(compiled.ok) << compiled.error;
	const neurus::GraphEndpoint renamed{"compose", newPort};
	events.Emit(neurus::editor::intent::ConnectRenderGraph{renamed, {"", "color"}, &error});
	EXPECT_TRUE(error.empty()) << error;
	events.Emit(neurus::editor::event::ScriptRunFinished{true, &error});
	ASSERT_TRUE(error.empty()) << error;
	const auto after = neurus::project::ToRecord(editor.GetRenderGraph());
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color"), renamed);
	const auto* composeNode = editor.GetRenderGraph().FindNode("compose");
	const auto* fxaaNode = editor.GetRenderGraph().FindNode("fxaa");
	ASSERT_NE(composeNode, nullptr);
	ASSERT_NE(fxaaNode, nullptr);
	EXPECT_TRUE(std::ranges::any_of(after.edges, [&](const auto& edge) {
		return edge.from == editor.GetRenderGraph().NodeUid(*composeNode) && edge.fromPort == newPort
		    && edge.to == editor.GetRenderGraph().NodeUid(*fxaaNode) && edge.toPort == "gInput";
	}));
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);

	const int committedVersion = unit.GetVersion();
	editor.GetOperations().Undo();
	EXPECT_GT(unit.GetVersion(), committedVersion);
	EXPECT_EQ(unit.code, originalCode);
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	const int undoneVersion = unit.GetVersion();
	editor.GetOperations().Redo();
	EXPECT_GT(unit.GetVersion(), undoneVersion);
	EXPECT_EQ(unit.code, renamedCode);
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), after);
}

TEST(EditorRenderGraph, BuiltInCameraExtensionRejectedWithoutChangingShaderWiringOrHistory)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	int uid = -1;
	events.Emit(neurus::editor::intent::CreateRenderGraphShader{"compose", &uid});
	const auto original = editor.GetResourceManager().Get<neurus::ShaderData>(uid);
	ASSERT_TRUE(original);
	constexpr auto stage = neurus::ShaderType::COMPUTE;
	const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto history = editor.GetHistory().undo.size();
	const auto code = original->GetStage(stage).code;
	auto replacement = editor.GetResourceManager().Load<neurus::ComputeShader>(
		"ExtendedCompose", "res/shaders/compute/compose.comp.glsl");
	ASSERT_TRUE(replacement->ParseAndGenerate());
	auto& candidate = replacement->GetStage(stage);
	candidate.code.insert(candidate.code.find("void main"),
		"layout(std140, binding=5) uniform CameraUBO { mat4 viewProj; mat4 view; } camera;\n");
	ASSERT_NO_THROW(neurus::ShaderLibrary::CompileEditedUnit(candidate, stage, "ExtendedCompose", false));
	ASSERT_TRUE(replacement->CompileToSpv());
	sink.posted.clear();
	const auto checkUnchanged = [&] {
		EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
		const auto* compose = editor.GetRenderGraph().FindNode("compose");
		ASSERT_NE(compose, nullptr);
		EXPECT_EQ(compose->data.Pass()->shader, original);
		EXPECT_EQ(compose->FindInput("camera"), nullptr);
		EXPECT_EQ(original->GetStage(stage).code, code);
		EXPECT_EQ(editor.GetHistory().undo.size(), history);
		EXPECT_TRUE(sink.posted.empty());
	};
	std::string error;
	events.Emit(neurus::editor::intent::SetRenderGraphShader{"compose", replacement->GetObjectID(), &error});
	EXPECT_FALSE(error.empty());
	checkUnchanged();
	error.clear();
	events.Emit(neurus::editor::intent::SetShaderUnitStruct{uid, static_cast<int>(stage), candidate.parsed, &error});
	EXPECT_FALSE(error.empty());
	checkUnchanged();
	error.clear();
	events.Emit(neurus::editor::intent::SetShaderUnitCode{uid, static_cast<int>(stage), candidate.code, &error});
	EXPECT_FALSE(error.empty());
	checkUnchanged();
	error.clear();
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"camera", "camera"}, {"compose", "camera"}, &error});
	EXPECT_FALSE(error.empty());
	checkUnchanged();
}

TEST(EditorRenderGraph, RejectsGraphReplacementWithIncompatiblePassShader)
{
	neurus::Editor editor(nullptr);
	editor.NewScene();
	auto& render = editor.GetRenderManager();
	const auto shader = editor.GetResourceManager().Load<neurus::ComputeShader>(
		"FXAA", "res/shaders/compute/fxaa.comp.glsl");
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	auto graph = render.Graph().Clone();
	graph->nodes[5]->data.Pass()->shader = shader;
	EXPECT_FALSE(render.SetGraph(std::move(graph)));
	EXPECT_FALSE(render.GraphData());
	EXPECT_FALSE(render.Problems().empty());
}

TEST(EditorRenderGraph, LoadingIncompatiblePooledShaderPreservesAuthoredReference)
{
	neurus::Editor editor(nullptr);
	editor.NewScene();
	auto& render = editor.GetRenderManager();
	const auto shader = editor.GetResourceManager().Load<neurus::ComputeShader>(
		"Incompatible", "res/shaders/compute/fxaa.comp.glsl");
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	const int shaderUid = shader->GetObjectID();
	auto graph = render.CreateGraph(false);
	graph->nodes[5]->data.Pass()->shader = shader;
	graph->SyncMembers();
	LoadOptionalRenderState(editor, SaveOptionalRenderState(editor));
	ASSERT_TRUE(render.GraphData());
	EXPECT_EQ(render.Graph().nodes.size(), 8u);
	const auto restoredShader = editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid);
	ASSERT_TRUE(restoredShader);
	EXPECT_EQ(render.Graph().nodes[5]->data.Pass()->shader.get(), restoredShader.get());
	EXPECT_FALSE(render.Diagnostics().empty());
}

TEST(EditorRenderGraph, ReplacingAnOccupiedSocketRecordsUnlinkThenLink)
{
	for (const auto& destination : {neurus::GraphEndpoint{"fxaa", "gInput"}, neurus::GraphEndpoint{"", "color"}})
	{
		SCOPED_TRACE(destination.port);
		neurus::Editor editor(nullptr);
		editor.Initialize();
		editor.NewScene();
		auto& bus = editor.GetEventQueue();
		auto& ops = editor.GetOperations();
		bus.Emit(neurus::editor::intent::CreateRenderGraph{});
		const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
		const auto initialCount = ops.GetUndoStack().size();

		int producerChanges = 0;
		bus.Subscribe<neurus::editor::event::GraphProducerSetRequested>([&](const auto&) { ++producerChanges; });
		const neurus::GraphEndpoint source{"lighting", "outputImage"};
		bus.Emit(neurus::editor::intent::ConnectRenderGraph{source, destination});
		EXPECT_EQ(producerChanges, 1); // A live request changes the occupied input atomically.
		const auto after = neurus::project::ToRecord(editor.GetRenderGraph());
		if (destination.node.empty())
			EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at(destination.port), source);
		else
		{
			const auto* sourceNode = editor.GetRenderGraph().FindNode(source.node);
			const auto* destinationNode = editor.GetRenderGraph().FindNode(destination.node);
			ASSERT_NE(sourceNode, nullptr);
			ASSERT_NE(destinationNode, nullptr);
			EXPECT_TRUE(std::ranges::any_of(after.edges, [&](const auto& edge) {
				return edge.from == editor.GetRenderGraph().NodeUid(*sourceNode) && edge.fromPort == source.port &&
				       edge.to == editor.GetRenderGraph().NodeUid(*destinationNode) && edge.toPort == destination.port;
			}));
		}

		ASSERT_EQ(ops.GetUndoStack().size(), initialCount + 1);
		const auto* rewire = dynamic_cast<const neurus::CompositeOp*>(ops.GetUndoStack().back().get());
		ASSERT_NE(rewire, nullptr);
		EXPECT_EQ(rewire->Label(), "Replace Graph Connection");
		ASSERT_EQ(rewire->Children().size(), 2u);
		EXPECT_EQ(rewire->Children()[0]->Label(), "Unlink Graph Socket");
		EXPECT_EQ(rewire->Children()[1]->Label(), "Link Graph Socket");

		bus.Emit(neurus::editor::intent::ConnectRenderGraph{source, destination});
		EXPECT_EQ(ops.GetUndoStack().size(), initialCount + 1);
		EXPECT_EQ(producerChanges, 1); // Repeating the request did no work.
		ops.Undo();
		EXPECT_EQ(producerChanges, 3); // History replays the two inverse children.
		EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
		ops.Redo();
		EXPECT_EQ(producerChanges, 5);
		EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), after);

		std::stringstream saved;
		{
			cereal::JSONOutputArchive archive(saved);
			neurus::project::HistoryComponent(ops).Save(archive);
		}
		// Rewire history stores only the endpoints, never unrelated pass records.
		EXPECT_EQ(saved.str().find("ShadowIntensityPass"), std::string::npos);
	}
}

TEST(EditorRenderGraph, RejectedStandaloneRewireKeepsTheProducerAndHistory)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& bus = editor.GetEventQueue();
	bus.Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto initialCount = editor.GetOperations().GetUndoStack().size();
	editor.ClearDirty();
	sink.posted.clear();

	// The first replacement introduces a cycle. The second fails output validation.
	for (auto request : {neurus::editor::intent::ConnectRenderGraph{{"fxaa", "outputFXAA"}, {"compose", "gHDRColor"}},
	                     neurus::editor::intent::ConnectRenderGraph{{"geometry", "gObjectID"}, {"", "color"}}})
	{
		std::string error;
		request.error = &error;
		bus.Emit(request);
		EXPECT_FALSE(error.empty());
		EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
		EXPECT_EQ(editor.GetOperations().GetUndoStack().size(), initialCount);
		EXPECT_TRUE(sink.posted.empty());
		EXPECT_FALSE(editor.IsDirty());
	}
}

TEST(EditorRenderGraph, WrongTypeLinkInGroupKeepsPreviousProducer)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& bus = editor.GetEventQueue();
	auto& ops = editor.GetOperations();
	bus.Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto history = ops.GetUndoStack().size();
	int changes = 0;
	bus.Subscribe<neurus::editor::event::GraphProducerSetRequested>([&](const auto&) { ++changes; });

	ops.BeginCommandScope("Reject wrong type");
	std::string error;
	bus.Emit(neurus::editor::intent::ConnectRenderGraph{{"camera", "camera"}, {"fxaa", "gInput"}, &error});
	EXPECT_FALSE(error.empty());
	EXPECT_EQ(changes, 0);
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	EXPECT_EQ(ops.GetUndoStack().size(), history);
	EXPECT_EQ(ops.EndCommandScope(), error);
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	EXPECT_EQ(ops.GetUndoStack().size(), history);
}

TEST(EditorRenderGraph, StandaloneTagRenameAndRemoveUndoIndependently)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& bus = editor.GetEventQueue();
	auto& ops = editor.GetOperations();
	bus.Emit(neurus::editor::intent::CreateRenderGraph{});
	// Bypass compose so its removal leaves a valid active graph.
	bus.Emit(neurus::editor::intent::ConnectRenderGraph{{"lighting", "outputImage"}, {"fxaa", "gInput"}});
	const auto original = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto initialCount = ops.GetUndoStack().size();

	const neurus::GraphOutputTag logical{neurus::GraphFormat::None, neurus::GraphUsage::Logical,
	                                     neurus::GraphExtent::Shadow};
	bus.Emit(neurus::editor::intent::SetRenderGraphTag{{"shadow_depth", "point_shadow"}, logical});
	const auto tagged = neurus::project::ToRecord(editor.GetRenderGraph());
	EXPECT_EQ(tagged, original); // Tag is authored in the pooled node definition, not graph layout.
	const int shadowUid = editor.GetRenderGraph().NodeUid(*editor.GetRenderGraph().FindNode("shadow_depth"));
	const auto shadow = editor.GetResourceManager().Get<neurus::RenderGraphNodeData>(shadowUid);
	ASSERT_TRUE(shadow);
	const auto tagOf = [&] {
		const auto port = std::ranges::find(shadow->outputs, "point_shadow", &neurus::CPUPort::name);
		return port == shadow->outputs.end() ? std::optional<neurus::GraphOutputTag>{} : port->tag;
	};
	EXPECT_EQ(tagOf(), logical);
	auto taggedSnapshot = editor.GetRenderGraph().Clone();
	const auto* taggedDefinition = taggedSnapshot->Definition(shadowUid);
	ASSERT_NE(taggedDefinition, nullptr);
	const auto taggedPort = std::ranges::find(taggedDefinition->outputs, "point_shadow", &neurus::CPUPort::name);
	ASSERT_NE(taggedPort, taggedDefinition->outputs.end());
	EXPECT_EQ(taggedPort->tag, logical);
	bus.Emit(neurus::editor::intent::RenameRenderGraphNode{"compose", "standby"});
	const auto renamed = neurus::project::ToRecord(editor.GetRenderGraph());
	EXPECT_NE(renamed, tagged);
	bus.Emit(neurus::editor::intent::RemoveRenderGraphNode{"standby"});
	const auto removed = neurus::project::ToRecord(editor.GetRenderGraph());
	EXPECT_EQ(removed.nodes.size() + 1, renamed.nodes.size());
	ASSERT_EQ(ops.GetUndoStack().size(), initialCount + 3);

	std::stringstream saved;
	{
		cereal::JSONOutputArchive archive(saved);
		neurus::project::HistoryComponent(ops).Save(archive);
	}
	{
		cereal::JSONInputArchive archive(saved);
		neurus::project::HistoryComponent(ops).Load(archive);
	}
	ASSERT_EQ(ops.GetUndoStack().size(), initialCount + 3);
	ops.Undo();
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), renamed);
	ops.Undo();
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), tagged);
	ops.Undo();
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), original);
	EXPECT_NE(tagOf(), logical);
	EXPECT_EQ(taggedSnapshot->Definition(shadowUid)->outputs[std::distance(taggedDefinition->outputs.begin(), taggedPort)].tag, logical);
	ops.Redo();
	EXPECT_EQ(tagOf(), logical);
	ops.Redo();
	ops.Redo();
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), removed);
}

TEST(EditorRenderGraph, CommandScopeCanStageAndRejectEditsWithoutAScript)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& ops = editor.GetOperations();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto history = ops.GetUndoStack().size();
	sink.posted.clear();

	ops.BeginCommandScope("Bypass FXAA");
	events.Emit(neurus::editor::intent::DisconnectRenderGraph{{"", "color"}});
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"compose", "outputComposed"}, {"", "color"}});
	EXPECT_TRUE(sink.posted.empty());
	ASSERT_EQ(ops.EndCommandScope(), "");
	EXPECT_EQ(ops.GetUndoStack().size(), history + 1);
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, "compose");

	ops.BeginCommandScope("Rejected rename");
	events.Emit(neurus::editor::intent::RenameRenderGraphNode{"compose", "finish"});
	std::string error;
	events.Emit(neurus::editor::intent::RenameRenderGraphNode{"finish", "geometry", &error});
	ASSERT_FALSE(error.empty());
	EXPECT_EQ(ops.EndCommandScope(), error);
	EXPECT_EQ(ops.GetUndoStack().size(), history + 1);
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, "compose");

	ops.Undo();
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, "fxaa");
}

TEST(EditorRenderGraph, QueuedCreateUsesDisplayedProjectAndRecordsOneUndoEntry)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	editor.OnUIEvent(neurus::editor::intent::CreateGraphDocument{editor.GetRenderGraphView().projectEpoch});
	editor.NewScene();
	editor.Edit();
	EXPECT_EQ(editor.GetRenderGraphView().graph, nullptr);
	EXPECT_TRUE(editor.GetOperations().GetUndoStack().empty());

	const auto builtin = editor.GetRenderGraphView();
	const neurus::editor::intent::CreateGraphDocument create{builtin.projectEpoch};
	editor.OnUIEvent(create);
	editor.OnUIEvent(create);
	editor.Edit();
	const auto authored = editor.GetRenderGraphView();
	ASSERT_EQ(authored.graph, &editor.GetRenderGraph());
	EXPECT_EQ(authored.graph->nodes.size(), 8u);
	ASSERT_EQ(editor.GetOperations().GetUndoStack().size(), 1u);
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetRenderGraphView().graph, nullptr);
}

TEST(EditorRenderGraph, AddCustomNodeMaterializesPositionsAndSelectsInOneUndoStep)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	const auto view = editor.GetRenderGraphView();
	editor.OnUIEvent(neurus::editor::intent::AddGraphDocumentNode{
		{view.projectEpoch, 0, view.revision}, 123.0f, -45.0f});
	editor.Edit();
	const auto& graph = editor.GetRenderGraph();
	ASSERT_EQ(graph.nodes.size(), 9u);
	const auto& node = *graph.nodes.back();
	EXPECT_EQ(node.name, "empty_pass");
	EXPECT_EQ(node.data.Kind(), "CustomComputePass");
	EXPECT_EQ(node.data.x, 123.0f);
	EXPECT_EQ(node.data.y, -45.0f);
	EXPECT_FALSE(node.data.Pass()->shader);
	ASSERT_EQ(node.inputs.size(), 1u);
	ASSERT_EQ(node.outputs.size(), 1u);
	EXPECT_EQ(node.inputs.front()->name, "inputImage");
	EXPECT_EQ(node.outputs.front()->name, "outputImage");
	EXPECT_EQ(graph.selections.GetActiveObject(), node.name);
	EXPECT_FALSE(graph.ActiveNodes().contains(node.name));
	EXPECT_EQ(graph.sceneOutputs.at("color").node, "fxaa");
	ASSERT_TRUE(neurus::ValidateCPUGraph(graph, editor.GetRenderManager().Defaults()).empty());
	ASSERT_EQ(editor.GetOperations().GetUndoStack().size(), 1u);
	const auto record = neurus::project::ToRecord(graph);
	editor.GetOperations().Undo();
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	editor.GetOperations().Redo();
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), record);
	EXPECT_EQ(editor.GetRenderGraph().selections.GetActiveObject(), "empty_pass");
	const auto shaderView = editor.GetActiveShaderView();
	EXPECT_TRUE(shaderView.canCreate);
	EXPECT_TRUE(shaderView.readOnly);
	EXPECT_TRUE(shaderView.stages.empty());

	editor.OnUIEvent(neurus::editor::intent::CreateEditorShader{shaderView.target});
	editor.Edit();
	EXPECT_GT(editor.GetActiveShaderView().target.shaderUid, 0);
	EXPECT_FALSE(editor.GetActiveShaderView().readOnly);
	ASSERT_EQ(editor.GetActiveShaderView().stages.size(), 1u);
	EXPECT_EQ(editor.GetActiveShaderView().stages.front().stage, neurus::ShaderType::COMPUTE);
	EXPECT_EQ(editor.GetOperations().GetUndoStack().size(), 2u);
	editor.GetOperations().Undo();
	EXPECT_TRUE(editor.GetActiveShaderView().canCreate);
}

TEST(EditorRenderGraph, AddCustomNodeRejectsStaleTargetsAndInvalidPositions)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	const auto first = editor.GetRenderGraphView();
	const neurus::editor::intent::AddGraphDocumentNode stale{{first.projectEpoch, 0, first.revision}, 1.0f, 2.0f};
	editor.OnUIEvent(stale);
	editor.NewScene();
	editor.Edit();
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	EXPECT_TRUE(editor.GetOperations().GetUndoStack().empty());
	const auto current = editor.GetRenderGraphView();
	const neurus::GraphDocumentTarget target{current.projectEpoch, 0, current.revision};
	editor.OnUIEvent(neurus::editor::intent::AddGraphDocumentNode{
		target, std::numeric_limits<float>::infinity(), 0.0f});
	editor.Edit();
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	EXPECT_TRUE(editor.GetOperations().GetUndoStack().empty());

	const auto updated = editor.GetRenderGraphView();
	const neurus::editor::intent::AddGraphDocumentNode add{{updated.projectEpoch, 0, updated.revision}, 1.0f, 2.0f};
	editor.OnUIEvent(add);
	editor.OnUIEvent(add);
	editor.Edit();
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 9u);
	EXPECT_EQ(editor.GetOperations().GetUndoStack().size(), 1u);
}

namespace {

int CreateCustomDraftPass(neurus::Editor& editor, bool extraInput)
{
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	std::string node;
	events.Emit(neurus::editor::intent::AddRenderGraphNode{"CustomComputePass", "custom", &node});
	int shaderUid = 0;
	events.Emit(neurus::editor::intent::CreateRenderGraphShader{node, &shaderUid});
	if (extraInput)
	{
		auto source = editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid)
			->GetStage(neurus::ShaderType::COMPUTE).code;
		source.insert(source.find("void main"), "layout(binding = 2) uniform sampler2D extraInput;\n\n");
		events.Emit(neurus::editor::intent::SetShaderUnitCode{shaderUid, static_cast<int>(neurus::ShaderType::COMPUTE), source});
		events.Emit(neurus::editor::event::ShaderCompileRequested{shaderUid, neurus::ShaderType::COMPUTE, false});
	}
	return shaderUid;
}

void AddUnsupportedCustomUniform(neurus::Editor& editor, int uid)
{
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(uid);
	const int index = static_cast<int>(shader->GetStage(stage).parsed.uniform_list.size());
	const neurus::S_Uniform unsupported{
		"unsupported", neurus::ShaderStruct::ParseType("samplerCube"), 1, 7, {}, "samplerCube", {}};
	editor.GetEventQueue().Emit(neurus::editor::event::ShaderElementSetRequested{
		uid, stage, neurus::ShaderSection::Uniforms, -1, index, unsupported, true});
}

} // namespace

TEST(EditorRenderGraph, ReadsDoNotPublishOrCompileTwice)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	const int uid = CreateCustomDraftPass(editor, false);
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"fxaa", "outputFXAA"}, {"custom", "inputImage"}});
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"custom", "outputImage"}, {{}, "color"}});
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(uid);
	ASSERT_TRUE(shader);
	constexpr auto stage = neurus::ShaderType::COMPUTE;
	const auto& unit = shader->GetStage(stage);
	const auto bytes = unit.spv;
	const int version = shader->GetVersion();
	const int stageVersion = unit.GetVersion();
	neurus::ScriptContext script;
	editor.UpdateScriptContext(script);
	const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto history = editor.GetHistory().undo.size();
	sink.posted.clear();
	auto& ops = editor.GetOperations();
	ops.BeginScriptScope("Wire new custom inputs");
	std::string error;
	for (const std::string name : {"firstInput", "secondInput"})
	{
		auto parsed = unit.parsed;
		const int binding = static_cast<int>(parsed.uniform_list.size());
		parsed.uniform_list.push_back({name, neurus::ShaderStruct::ParseType("sampler2D"), 1, binding, {}, "sampler2D", {}});
		events.Emit(neurus::editor::intent::SetShaderUnitStruct{uid, static_cast<int>(stage), parsed, &error});
		ASSERT_TRUE(error.empty()) << error;
		const auto draftVersion = unit.GetVersion();
		const auto view = script.graphProvider();
		ASSERT_TRUE(view.topology);
		const auto* node = view.topology->FindNode("custom");
		ASSERT_NE(node, nullptr);
		ASSERT_NE(node->FindInput(name), nullptr);
		EXPECT_FALSE(node->FindInput(name)->IsConnected());
		events.Emit(neurus::editor::intent::ConnectRenderGraph{{"compose", "outputComposed"}, {"custom", name}, &error});
		ASSERT_TRUE(error.empty()) << error;
		const auto* connected = script.graphProvider().topology->FindNode("custom")->FindInput(name);
		ASSERT_NE(connected, nullptr);
		EXPECT_TRUE(connected->IsConnected());
		EXPECT_EQ(unit.GetVersion(), draftVersion);
		EXPECT_EQ(unit.spv, bytes);
		EXPECT_EQ(shader->GetVersion(), version);
		EXPECT_TRUE(sink.posted.empty());
	}
	error = ops.EndScriptScope();
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(unit.GetVersion(), stageVersion + 1);
	EXPECT_EQ(shader->GetVersion(), version + 1);
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	ASSERT_EQ(sink.posted.size(), 3u);
	const auto* upload = std::get_if<neurus::render::UploadShaderRequest>(&sink.posted.front());
	ASSERT_NE(upload, nullptr);
	EXPECT_EQ(upload->shaderId, uid);
	EXPECT_EQ(upload->stages.at(stage).spv, unit.spv);
	const auto* published = std::get_if<neurus::render::CompileRenderGraphRequest>(&sink.posted[1]);
	ASSERT_NE(published, nullptr);
	EXPECT_TRUE(std::holds_alternative<neurus::render::ResetAccumulationRequest>(sink.posted[2]));
	ASSERT_TRUE(published->graph);
	EXPECT_EQ(published->shaders.at("custom").version, shader->GetVersion());
	const auto* custom = published->graph->FindNode("custom");
	ASSERT_NE(custom, nullptr);
	for (const auto* name : {"firstInput", "secondInput"})
	{
		ASSERT_NE(custom->FindInput(name), nullptr);
		EXPECT_TRUE(custom->FindInput(name)->IsConnected());
	}
	const auto after = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto compiled = unit.spv;
	ops.Undo();
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	EXPECT_EQ(unit.spv, bytes);
	ops.Redo();
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), after);
	EXPECT_EQ(unit.spv, compiled);
}

TEST(EditorRenderGraph, FailedCommitDoesNotPoisonNextScope)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	auto& ops = editor.GetOperations();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto history = editor.GetHistory().undo.size();
	sink.posted.clear();
	ops.BeginScriptScope("Fail after requesting publication");
	int discarded = -1;
	events.Emit(neurus::editor::intent::CreateRenderGraphShader{"compose", &discarded});
	ASSERT_TRUE(editor.GetResourceManager().Get<neurus::ShaderData>(discarded));
	std::vector<neurus::CPUGraphDiagnostic> diagnostics;
	events.Emit(neurus::editor::intent::PublishRenderGraph{&diagnostics});
	ASSERT_TRUE(diagnostics.empty());
	events.Emit(neurus::editor::intent::DisconnectRenderGraph{{{}, "color"}});
	EXPECT_FALSE(ops.EndScriptScope().empty());
	EXPECT_FALSE(editor.GetResourceManager().Get<neurus::ShaderData>(discarded));
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_TRUE(sink.posted.empty());

	ops.BeginScriptScope("No pending publication");
	EXPECT_TRUE(ops.EndScriptScope().empty());
	EXPECT_TRUE(sink.posted.empty());
	ops.BeginScriptScope("Route directly from compose");
	std::string error;
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"compose", "outputComposed"}, {{}, "color"}, &error});
	ASSERT_TRUE(error.empty()) << error;
	error = ops.EndScriptScope();
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_EQ(sink.posted.size(), 2u);
	const auto* request = std::get_if<neurus::render::CompileRenderGraphRequest>(&sink.posted.front());
	ASSERT_NE(request, nullptr);
	EXPECT_TRUE(std::holds_alternative<neurus::render::ResetAccumulationRequest>(sink.posted[1]));
	ASSERT_TRUE(request->graph);
	EXPECT_EQ(request->graph->sceneOutputs.at("color").node, "compose");
	EXPECT_TRUE(request->shaders.empty());
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	const auto after = neurus::project::ToRecord(editor.GetRenderGraph());
	ops.Undo();
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	ops.Redo();
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), after);
}

TEST(EditorRenderGraph, CustomStructureInputCanBeWiredBeforeExplicitCompilation)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	const int uid = CreateCustomDraftPass(editor, false);
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"fxaa", "outputFXAA"}, {"custom", "inputImage"}});
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"custom", "outputImage"}, {{}, "color"}});
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(uid);
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto bytes = shader->GetStage(stage).spv;
	const neurus::S_Uniform extra{"extraInput", neurus::ShaderStruct::ParseType("sampler2D"), 1, 2, {}, "sampler2D", {}};
	events.Emit(neurus::editor::event::ShaderElementSetRequested{
		uid, stage, neurus::ShaderSection::Uniforms, -1, 2, extra, true});
	const auto& node = *editor.GetRenderGraph().nodes.back();
	ASSERT_EQ(node.inputs.size(), 2u);
	EXPECT_FALSE(node.inputs.back()->IsConnected());
	std::string error;
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"compose", "outputComposed"}, {"custom", "extraInput"}, &error});
	EXPECT_TRUE(error.empty()) << error;
	ASSERT_TRUE(node.inputs.back()->IsConnected());
	EXPECT_EQ(shader->GetStage(stage).spv, bytes);
	events.Emit(neurus::editor::event::ShaderCompileRequested{uid, stage, true});
	EXPECT_TRUE(shader->GetStage(stage).compileError.empty()) << shader->GetStage(stage).compileError;
	EXPECT_TRUE(neurus::ValidateCPUGraph(editor.GetRenderGraph(), editor.GetRenderManager().Defaults()).empty());
}

TEST(EditorRenderGraph, ObsoleteCustomInputDisconnectRestoresSocketAndWireOnUndo)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	const int uid = CreateCustomDraftPass(editor, true);
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"fxaa", "outputFXAA"}, {"custom", "inputImage"}});
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"compose", "outputComposed"}, {"custom", "extraInput"}});
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"custom", "outputImage"}, {{}, "color"}});
	const auto& node = *editor.GetRenderGraph().nodes.back();
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(uid);
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto extra = shader->GetStage(stage).parsed.uniform_list.back();
	ASSERT_EQ(extra.name, "extraInput");
	events.Emit(neurus::editor::event::ShaderElementSetRequested{
		uid, stage, neurus::ShaderSection::Uniforms, -1, 2, extra, false});
	ASSERT_EQ(node.inputs.size(), 2u);
	ASSERT_TRUE(node.inputs.back()->IsConnected());
	const auto history = editor.GetHistory().undo.size();
	std::string error;
	editor.GetOperations().BeginScriptScope("Reject incomplete custom graph");
	events.Emit(neurus::editor::intent::DisconnectRenderGraph{{"custom", "extraInput"}, &error});
	EXPECT_TRUE(error.empty()) << error;
	error = editor.GetOperations().EndScriptScope();
	EXPECT_FALSE(error.empty());
	ASSERT_EQ(node.inputs.size(), 2u);
	EXPECT_TRUE(node.inputs.back()->IsConnected());
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	error.clear();
	events.Emit(neurus::editor::intent::DisconnectRenderGraph{{"custom", "extraInput"}, &error});
	EXPECT_TRUE(error.empty()) << error;
	ASSERT_EQ(node.inputs.size(), 1u);
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);

	std::stringstream saved;
	{
		cereal::JSONOutputArchive archive(saved);
		neurus::project::HistoryComponent(editor.GetOperations()).Save(archive);
	}
	{
		cereal::JSONInputArchive archive(saved);
		neurus::project::HistoryComponent(editor.GetOperations()).Load(archive);
	}
	editor.GetOperations().Undo();
	ASSERT_EQ(node.inputs.size(), 2u);
	EXPECT_EQ(node.inputs.back()->name, "extraInput");
	ASSERT_TRUE(node.inputs.back()->IsConnected());
	EXPECT_EQ(node.inputs.back()->incoming.from->owner->name, "compose");
	editor.GetOperations().Redo();
	EXPECT_EQ(node.inputs.size(), 1u);
}

TEST(EditorRenderGraph, CustomCodeUndoRetainsTemporarilyRemovedSocketAlias)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	const int uid = CreateCustomDraftPass(editor, true);
	auto& events = editor.GetEventQueue();
	const auto& graph = editor.GetRenderGraph();
	const auto& node = *graph.nodes.back();
	events.Emit(neurus::editor::event::GraphAliasSetRequested{
		graph.GetObjectID(), {"custom", neurus::PortDirection::Input, "extraInput"}, "Second color"});
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(uid);
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto before = neurus::project::ToRecord(node);
	const auto original = editor.GetRenderManager().Defaults().ShaderFor("custom_compute")->GetStage(stage).code;
	events.Emit(neurus::editor::intent::SetShaderUnitCode{uid, static_cast<int>(stage), original});
	events.Emit(neurus::editor::event::ShaderCompileRequested{uid, stage, false});
	ASSERT_EQ(node.inputs.size(), 1u);
	EXPECT_EQ(node.data.inputAliases.at("extraInput"), "Second color");
	editor.GetOperations().Undo();
	EXPECT_EQ(node.inputs.size(), 1u); // Compile undo retains the current source draft's sockets.
	editor.GetOperations().Undo();
	EXPECT_EQ(neurus::project::ToRecord(node), before);
	editor.GetOperations().Redo();
	EXPECT_EQ(node.inputs.size(), 1u);
	EXPECT_EQ(node.data.inputAliases.at("extraInput"), "Second color");
}

TEST(EditorRenderGraph, ExplicitPublicationWaitsForSuccessfulScriptCompletion)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto history = editor.GetHistory().undo.size();
	editor.ClearDirty();
	sink.posted.clear();
	std::vector<neurus::CPUGraphDiagnostic> diagnostics;
	for (const bool success : {false, true})
	{
		editor.GetOperations().BeginScriptScope("Publish graph");
		events.Emit(neurus::editor::intent::PublishRenderGraph{&diagnostics});
		EXPECT_TRUE(diagnostics.empty());
		EXPECT_TRUE(sink.posted.empty());
		EXPECT_TRUE(editor.GetOperations().EndScriptScope(success).empty());
		EXPECT_EQ(sink.LastGraphRequest() != nullptr, success);
		EXPECT_EQ(editor.GetHistory().undo.size(), history);
		EXPECT_FALSE(editor.IsDirty());
	}
}

TEST(EditorRenderGraph, RemovingInvalidCustomDraftRestoresNodeAndWiresOnUndo)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	const int uid = CreateCustomDraftPass(editor, false);
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"fxaa", "outputFXAA"}, {"custom", "inputImage"}});
	AddUnsupportedCustomUniform(editor, uid);
	const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
	events.Emit(neurus::editor::intent::RemoveRenderGraphNode{"custom"});
	ASSERT_EQ(editor.GetRenderGraph().nodes.size(), before.nodes.size() - 1);
	editor.GetOperations().Undo();
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	ASSERT_FALSE(editor.GetHistory().redo.empty());
	editor.GetOperations().Redo();
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), before.nodes.size() - 1);
}

TEST(EditorRenderGraph, ClearingInvalidCustomDraftRestoresSavedSocketsAfterHistoryReload)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	const int uid = CreateCustomDraftPass(editor, true);
	auto& events = editor.GetEventQueue();
	AddUnsupportedCustomUniform(editor, uid);
	const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
	events.Emit(neurus::editor::intent::SetRenderGraphShader{"custom", std::nullopt});
	const auto& node = *editor.GetRenderGraph().nodes.back();
	ASSERT_FALSE(node.data.Pass()->shader);
	ASSERT_EQ(node.inputs.size(), 1u);
	const auto cleared = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto history = editor.GetHistory().undo.size();
	std::string error;
	events.Emit(neurus::editor::intent::SetRenderGraphShader{"custom", uid, &error});
	EXPECT_FALSE(error.empty());
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), cleared);

	std::stringstream saved;
	{
		cereal::JSONOutputArchive archive(saved);
		neurus::project::HistoryComponent(editor.GetOperations()).Save(archive);
	}
	{
		cereal::JSONInputArchive archive(saved);
		neurus::project::HistoryComponent(editor.GetOperations()).Load(archive);
	}
	editor.GetOperations().Undo();
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	ASSERT_FALSE(editor.GetHistory().redo.empty());
	editor.GetOperations().Redo();
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), cleared);
}

TEST(EditorRenderGraph, RejectedCustomDraftShaderClearRestoresAssignmentAndWiring)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	const int uid = CreateCustomDraftPass(editor, true);
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"fxaa", "outputFXAA"}, {"custom", "inputImage"}});
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"compose", "outputComposed"}, {"custom", "extraInput"}});
	events.Emit(neurus::editor::intent::ConnectRenderGraph{{"custom", "outputImage"}, {{}, "color"}});
	AddUnsupportedCustomUniform(editor, uid);
	const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto history = editor.GetHistory().undo.size();
	std::string error;
	events.Emit(neurus::editor::intent::SetRenderGraphShader{"custom", std::nullopt, &error});
	EXPECT_FALSE(error.empty());
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
}

TEST(EditorRenderGraph, CameraSourceCreationIsUndoableAndRejectsShaderAuthoring)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	const auto initial = editor.GetRenderGraphView();
	editor.OnUIEvent(neurus::editor::intent::AddGraphDocumentNode{
		{initial.projectEpoch, 0, initial.revision}, -120.0f, 75.0f, "Camera"});
	editor.Edit();
	const auto* node = editor.GetRenderGraph().FindNode("camera_2");
	ASSERT_NE(node, nullptr);
	EXPECT_EQ(node->data.Kind(), "Camera");
	EXPECT_EQ(node->data.x, -120.0f);
	EXPECT_EQ(node->data.y, 75.0f);
	EXPECT_TRUE(node->inputs.empty());
	ASSERT_EQ(node->outputs.size(), 1u);
	EXPECT_EQ(node->outputs.front()->data.type, "CameraUBO");
	EXPECT_FALSE(editor.GetActiveShaderView().canCreate);
	EXPECT_TRUE(editor.GetActiveShaderView().stages.empty());
	const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto history = editor.GetHistory().undo.size();
	editor.OnUIEvent(neurus::editor::intent::CreateEditorShader{editor.GetActiveShaderView().target});
	editor.Edit();
	EXPECT_EQ(editor.GetHistory().undo.size(), history);

	std::string error;
	editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraphShader{"camera_2", nullptr, &error});
	EXPECT_FALSE(error.empty());
	auto shader = editor.GetResourceManager().Load<neurus::ComputeShader>();
	error.clear();
	editor.GetEventQueue().Emit(neurus::editor::intent::SetRenderGraphShader{
		"camera_2", shader->GetObjectID(), &error});
	EXPECT_FALSE(error.empty());
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetRenderGraphView().graph, nullptr);
	editor.GetOperations().Redo();
	EXPECT_EQ(neurus::project::ToRecord(editor.GetRenderGraph()), before);
}

TEST(EditorRenderGraph, MiddleNodeUndoRestoresUidMembershipSelectionAndWires)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto& graph = editor.GetRenderGraph();
	const int graphUid = graph.GetObjectID();
	ASSERT_NE(graph.FindNode("compose"), nullptr);
	ASSERT_NE(graph.FindNode("fxaa"), nullptr);
	ASSERT_LT(graph.NodeIndex(graph.FindNode("compose")), graph.nodes.size() - 1);
	std::string error;
	// Bypass compose before removal so fxaa's required input stays connected.
	events.Emit(neurus::editor::intent::ConnectRenderGraph{
		{"lighting", "outputImage"}, {"fxaa", "gInput"}, &error});
	ASSERT_TRUE(error.empty()) << error;
	// The middle node retains its incoming wires, restored on undo.
	events.Emit(neurus::editor::event::SelectionRestoreRequested{
		{}, 0, graphUid, {graph.NodeUid(*graph.FindNode("fxaa")), graph.NodeUid(*graph.FindNode("compose")),
		                 graph.NodeUid(*graph.FindNode("geometry"))}, graph.NodeUid(*graph.FindNode("fxaa"))});
	ASSERT_EQ(graph.selections.GetSelectedList(),
	          (std::vector<std::string>{"fxaa", "compose", "geometry"}));
	ASSERT_EQ(graph.selections.GetActiveObject(), "fxaa");
	const auto before = neurus::project::ToRecord(graph);
	const auto saved = SaveOptionalRenderState(editor);
	const auto beforeHistory = editor.GetHistory().undo.size();
	events.Emit(neurus::editor::intent::RemoveRenderGraphNode{"compose", &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeHistory + 1);
	ASSERT_EQ(graph.FindNode("compose"), nullptr);
	const auto removed = neurus::project::ToRecord(graph);
	EXPECT_EQ(graph.selections.GetSelectedList(),
	          (std::vector<std::string>{"fxaa", "geometry"}));
	EXPECT_EQ(graph.selections.GetActiveObject(), "fxaa");
	EXPECT_EQ(graph.sceneOutputs.at("color"), (neurus::GraphEndpoint{"fxaa", "outputFXAA"}));
	ASSERT_NE(graph.FindNode("fxaa")->FindInput("gInput")->incoming.from, nullptr);
	EXPECT_EQ(graph.FindNode("fxaa")->FindInput("gInput")->incoming.from->owner->name, "lighting");

	for (int cycle = 0; cycle < 2; ++cycle)
	{
		editor.GetOperations().Undo();
		EXPECT_EQ(neurus::project::ToRecord(graph), before);
		EXPECT_EQ(graph.selections.GetSelectedList(),
		          (std::vector<std::string>{"fxaa", "compose", "geometry"}));
		EXPECT_EQ(graph.selections.GetActiveObject(), "fxaa");
		EXPECT_EQ(graph.GetObjectID(), graphUid);
		ASSERT_NE(graph.FindNode("compose"), nullptr);
		const auto composeRecord = std::ranges::find(before.nodes, "compose", &neurus::project::RenderGraphNodeRecord::name);
		ASSERT_NE(composeRecord, before.nodes.end());
		EXPECT_EQ(graph.NodeUid(*graph.FindNode("compose")), composeRecord->uid);
		EXPECT_EQ(graph.sceneOutputs.at("color"), (neurus::GraphEndpoint{"fxaa", "outputFXAA"}));
		for (size_t index = 0; index < before.nodes.size(); ++index)
			EXPECT_EQ(graph.NodeUid(*graph.nodes[index]), before.nodes[index].uid);
		editor.GetOperations().Redo();
		EXPECT_EQ(neurus::project::ToRecord(graph), removed);
	}
	editor.GetOperations().Undo();
	EXPECT_EQ(neurus::project::ToRecord(graph), before);
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	LoadOptionalRenderState(reopened, saved);
	EXPECT_EQ(neurus::project::ToRecord(reopened.GetRenderGraph()), before);
}

TEST(EditorRenderGraph, DuplicateGraphNodeDeepCopyAndRejectedScope)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	auto& ops = editor.GetOperations();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	std::string error, source;
	events.Emit(neurus::editor::intent::AddRenderGraphNode{
		"CustomComputePass", "deep_source", &source, &error});
	ASSERT_TRUE(error.empty()) << error;
	int shaderUid = 0;
	events.Emit(neurus::editor::intent::CreateRenderGraphShader{source, &shaderUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_GT(shaderUid, 0);
	const int sourceUid = editor.GetRenderGraph().NodeUid(*editor.GetRenderGraph().FindNode(source));
	std::string copy;
	events.Emit(neurus::editor::intent::DuplicateRenderGraphNode{
		source, "deep_copy", true, &copy, &error});
	ASSERT_TRUE(error.empty()) << error;
	const auto& graph = editor.GetRenderGraph();
	const auto* copied = graph.FindNode(copy);
	ASSERT_NE(copied, nullptr);
	const int copyUid = graph.NodeUid(*copied);
	ASSERT_TRUE(copied->data.Pass()->shader);
	const int copyShaderUid = copied->data.Pass()->shader.id();
	EXPECT_NE(copyUid, sourceUid);
	EXPECT_NE(copyShaderUid, shaderUid);
	EXPECT_TRUE(editor.GetResourceManager().Contains(copyShaderUid));
	const auto sourceShader = editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid);
	const auto deepShader = editor.GetResourceManager().Get<neurus::ShaderData>(copyShaderUid);
	ASSERT_TRUE(sourceShader);
	ASSERT_TRUE(deepShader);
	EXPECT_EQ(deepShader->GetStage(neurus::ShaderType::COMPUTE).code,
	          sourceShader->GetStage(neurus::ShaderType::COMPUTE).code);
	const auto copyBefore = neurus::project::ToRecord(graph);
	editor.GetOperations().Undo();
	EXPECT_EQ(graph.FindNode(copy), nullptr);
	editor.GetOperations().Redo();
	ASSERT_NE(graph.FindNode(copy), nullptr);
	EXPECT_EQ(graph.NodeUid(*graph.FindNode(copy)), copyUid);
	EXPECT_EQ(graph.FindNode(copy)->data.Pass()->shader.id(), copyShaderUid);
	EXPECT_EQ(neurus::project::ToRecord(graph), copyBefore);
	const auto history = editor.GetHistory().undo.size();
	ops.BeginScriptScope("Reject duplicate");
	std::string rejected;
	events.Emit(neurus::editor::intent::DuplicateRenderGraphNode{
		source, "discarded_copy", true, &rejected, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_NE(graph.FindNode(rejected), nullptr);
	const int rejectedUid = graph.NodeUid(*graph.FindNode(rejected));
	const int rejectedShaderUid = graph.FindNode(rejected)->data.Pass()->shader.id();
	EXPECT_NE(rejectedShaderUid, shaderUid);
	EXPECT_NE(rejectedShaderUid, copyShaderUid);
	ops.EndScriptScope(false);
	EXPECT_EQ(graph.FindNode(rejected), nullptr);
	EXPECT_FALSE(editor.GetResourceManager().Contains(rejectedUid));
	EXPECT_FALSE(editor.GetResourceManager().Contains(rejectedShaderUid));
	EXPECT_TRUE(editor.GetResourceManager().Contains(sourceUid));
	EXPECT_TRUE(editor.GetResourceManager().Contains(shaderUid));
	EXPECT_TRUE(editor.GetResourceManager().Contains(copyUid));
	EXPECT_TRUE(editor.GetResourceManager().Contains(copyShaderUid));
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_EQ(neurus::project::ToRecord(graph), copyBefore);
}

TEST(EditorRenderGraph, ReusedGraphNodeNameCannotRedirectRecordedEdit)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto& graph = editor.GetRenderGraph();
	const int originalUid = graph.NodeUid(*graph.FindNode("compose"));
	std::string error, replacement;
	events.Emit(neurus::editor::intent::RenameRenderGraphNode{"compose", "old_compose", &error});
	ASSERT_TRUE(error.empty()) << error;
	events.Emit(neurus::editor::intent::AddRenderGraphNode{
		"ComposePass", "compose", &replacement, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_NE(graph.FindNode(replacement), nullptr);
	const int replacementUid = graph.NodeUid(*graph.FindNode(replacement));
	ASSERT_NE(originalUid, replacementUid);
	const auto view = editor.GetRenderGraphView();
	editor.OnUIEvent(neurus::editor::intent::MoveGraphDocumentNode{
		{view.projectEpoch, graph.GetObjectID(), view.revision}, "old_compose", 83.f, -17.f});
	editor.Edit();
	ASSERT_EQ(graph.FindNode("old_compose")->data.x, 83.f);
	std::ostringstream savedMove;
	{
		cereal::JSONOutputArchive archive(savedMove);
		neurus::project::HistoryComponent(editor.GetOperations()).Save(archive);
	}
	const auto movedX = graph.FindNode("old_compose")->data.x;
	events.Emit(neurus::editor::intent::RenameRenderGraphNode{"old_compose", "renamed_again", &error});
	ASSERT_TRUE(error.empty()) << error;
	std::string reused;
	events.Emit(neurus::editor::intent::AddRenderGraphNode{
		"ComposePass", "old_compose", &reused, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_EQ(reused, "old_compose");
	const int reusedUid = graph.NodeUid(*graph.FindNode(reused));
	const auto reusedX = graph.FindNode(reused)->data.x;
	// Replay only the previously recorded move against the renamed original and
	// an unrelated node now using its old spelling.
	neurus::project::HistoryComponent(editor.GetOperations()).LoadJson(savedMove.str());
	editor.GetOperations().Undo();
	ASSERT_NE(graph.FindNode("renamed_again"), nullptr);
	EXPECT_EQ(graph.NodeUid(*graph.FindNode("renamed_again")), originalUid);
	EXPECT_NE(graph.FindNode("renamed_again")->data.x, movedX);
	EXPECT_EQ(graph.NodeUid(*graph.FindNode(reused)), reusedUid);
	EXPECT_EQ(graph.FindNode(reused)->data.x, reusedX);
	editor.GetOperations().Redo();
	EXPECT_EQ(graph.FindNode("renamed_again")->data.x, 83.f);
	EXPECT_EQ(graph.FindNode(reused)->data.x, reusedX);
	// The recorded move followed its UID, not the node now using its old name.
	ASSERT_NE(graph.FindNode("renamed_again"), nullptr);
	EXPECT_EQ(graph.NodeUid(*graph.FindNode("renamed_again")), originalUid);
	ASSERT_NE(graph.FindNode(replacement), nullptr);
	EXPECT_EQ(graph.NodeUid(*graph.FindNode(replacement)), replacementUid);
	EXPECT_EQ(graph.NodeUid(*graph.FindNode("old_compose")), reusedUid);
}

TEST(EditorRenderGraph, RenameDuplicateReplayAndSnapshotOwnership)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	auto& graph = editor.GetRenderGraph();
	const int graphUid = graph.GetObjectID();
	std::string error;
	std::string original;
	events.Emit(neurus::editor::intent::AddRenderGraphNode{
		"CustomComputePass", "original", &original, &error});
	ASSERT_TRUE(error.empty()) << error;
	int shaderUid = -1;
	events.Emit(neurus::editor::intent::CreateRenderGraphShader{original, &shaderUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_GT(shaderUid, 0);
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid);
	ASSERT_TRUE(shader);
	const auto stage = neurus::ShaderType::COMPUTE;
	auto structure = shader->GetStage(stage).parsed;
	const int extraBinding = static_cast<int>(structure.uniform_list.size());
	structure.uniform_list.push_back({"authoredInput", neurus::ShaderStruct::ParseType("sampler2D"),
		1, extraBinding, {}, "sampler2D", {}});
	events.Emit(neurus::editor::intent::SetShaderUnitStruct{
		shaderUid, static_cast<int>(stage), structure, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_NE(graph.FindNode(original)->FindInput("authoredInput"), nullptr);
	const int sourceUid = graph.NodeUid(*graph.FindNode(original));
	const auto sourceDefinition = editor.GetResourceManager().Get<neurus::RenderGraphNodeData>(sourceUid);
	ASSERT_TRUE(sourceDefinition);
	const auto authoredOutput = graph.FindNode(original)->outputs.front()->name;
	// The shader declares an image output: its authored tag must match that
	// attachment, rather than turning the image into a logical ordering token.
	const auto authoredTag = graph.FindNode(original)->FindOutput(authoredOutput)->data.tag;
	ASSERT_TRUE(authoredTag.has_value());
	EXPECT_EQ(authoredTag->usage, neurus::GraphUsage::StorageSampled);
	EXPECT_NE(authoredTag->format, neurus::GraphFormat::None);
	ASSERT_EQ(graph.FindNode(original)->FindOutput(authoredOutput)->data.tag, authoredTag);
	const auto* camera = graph.FindNode("camera");
	ASSERT_NE(camera, nullptr);
	const auto cameraPorts = camera->outputs.size();
	error.clear();
	events.Emit(neurus::editor::intent::CreateRenderGraphShader{"camera", nullptr, &error});
	EXPECT_FALSE(error.empty()) << "Fixed Camera interfaces cannot be extended by a shader";
	EXPECT_EQ(graph.FindNode("camera")->outputs.size(), cameraPorts);
	error.clear();
	events.Emit(neurus::editor::intent::ConnectRenderGraph{
		{"fxaa", "outputFXAA"}, {original, "inputImage"}, &error});
	ASSERT_TRUE(error.empty()) << error;

	// Public duplication copies the authored node. By default only the shader is shared.
	std::string duplicate;
	events.Emit(neurus::editor::intent::DuplicateRenderGraphNode{
		original, "duplicate", false, &duplicate, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_NE(graph.FindNode(original), nullptr);
	ASSERT_NE(graph.FindNode(duplicate), nullptr);
	const int copiedUid = graph.NodeUid(*graph.FindNode(duplicate));
	EXPECT_NE(copiedUid, sourceUid);
	EXPECT_TRUE(editor.GetResourceManager().Contains(copiedUid));
	ASSERT_TRUE(graph.FindNode(original)->data.Pass()->shader);
	ASSERT_TRUE(graph.FindNode(duplicate)->data.Pass()->shader);
	EXPECT_EQ(graph.FindNode(original)->data.Pass()->shader.id(), shaderUid);
	EXPECT_EQ(graph.FindNode(duplicate)->data.Pass()->shader.id(), shaderUid);
	EXPECT_NE(graph.FindNode(duplicate)->FindInput("authoredInput"), nullptr);
	EXPECT_EQ(graph.FindNode(duplicate)->FindOutput(authoredOutput)->data.tag, authoredTag);
	const auto copiedDefinition = editor.GetResourceManager().Get<neurus::RenderGraphNodeData>(copiedUid);
	ASSERT_TRUE(copiedDefinition);
	EXPECT_EQ(copiedDefinition->inputs,
	          sourceDefinition->inputs);
	EXPECT_EQ(copiedDefinition->outputs,
	          sourceDefinition->outputs);
	// Image tags are constrained by the shader interface. Edit the duplicate's
	// independent graph-local output alias instead, leaving both valid image tags.
	const auto sourceTag = graph.FindNode(original)->FindOutput(authoredOutput)->data.tag;
	const auto originalAlias = graph.FindNode(original)->data.outputAliases;
	const auto duplicateBeforeAlias = graph.FindNode(duplicate)->data.outputAliases;
	const auto duplicateView = editor.GetRenderGraphView();
	editor.OnUIEvent(neurus::editor::intent::SetGraphDocumentAlias{
		{duplicateView.projectEpoch, graphUid, duplicateView.revision},
		{duplicate, neurus::PortDirection::Output, authoredOutput}, "Duplicate image"});
	editor.Edit();
	EXPECT_EQ(graph.FindNode(original)->data.outputAliases, originalAlias);
	EXPECT_EQ(graph.FindNode(duplicate)->data.outputAliases.at(authoredOutput), "Duplicate image");
	EXPECT_EQ(graph.FindNode(original)->FindOutput(authoredOutput)->data.tag, sourceTag);
	EXPECT_EQ(graph.FindNode(duplicate)->FindOutput(authoredOutput)->data.tag, sourceTag);
	editor.GetOperations().Undo();
	EXPECT_EQ(graph.FindNode(duplicate)->data.outputAliases, duplicateBeforeAlias);
	editor.GetOperations().Redo();
	EXPECT_EQ(graph.FindNode(duplicate)->data.outputAliases.at(authoredOutput), "Duplicate image");
	const auto duplicateRecord = neurus::project::ToRecord(graph);
	editor.GetOperations().Undo(); // Independent alias edit.
	editor.GetOperations().Undo(); // Duplicate membership.
	EXPECT_EQ(graph.FindNode(duplicate), nullptr);
	EXPECT_TRUE(editor.GetResourceManager().Contains(copiedUid)); // Redo retains its definition.
	editor.GetOperations().Redo();
	ASSERT_NE(graph.FindNode(duplicate), nullptr);
	EXPECT_EQ(graph.NodeUid(*graph.FindNode(duplicate)), copiedUid);
	editor.GetOperations().Redo();
	EXPECT_EQ(neurus::project::ToRecord(graph), duplicateRecord);

	// Selection order is intentionally different from membership order; active is
	// independent even of the last selected node.
	events.Emit(neurus::editor::event::SelectionRestoreRequested{
		{}, 0, graphUid, {copiedUid, sourceUid}, copiedUid});
	ASSERT_EQ(graph.selections.GetSelectedList(), (std::vector<std::string>{duplicate, original}));
	ASSERT_EQ(graph.selections.GetActiveObject(), duplicate);
	const auto selected = graph.selections.GetSelectedList();
	const auto beforeRename = neurus::project::ToRecord(graph);
	const auto savedBeforeRename = SaveOptionalRenderState(editor);
	const auto pooledBeforeRename = editor.GetResourceManager().Size();
	const auto originalUid = [&]() -> std::optional<int> {
		const auto json = nlohmann::json::parse(savedBeforeRename);
		std::optional<int> found;
		const auto scan = [&](const auto& self, const nlohmann::json& value) -> void {
			if (value.is_object())
			{
				if (value.contains("name") && value["name"] == original && value.contains("uid")
				    && value["uid"].is_number_integer()) found = value["uid"].get<int>();
				for (const auto& [key, child] : value.items()) self(self, child);
			}
			else if (value.is_array())
				for (const auto& child : value) self(self, child);
		};
		scan(scan, json);
		return found;
	}();
	events.Emit(neurus::editor::intent::RenameRenderGraphNode{original, "renamed", &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_NE(graph.FindNode("renamed"), nullptr);
	ASSERT_TRUE(graph.FindNode("renamed")->FindInput("inputImage"));
	EXPECT_TRUE(graph.FindNode("renamed")->FindInput("inputImage")->IsConnected());
	EXPECT_EQ(editor.GetResourceManager().Size(), pooledBeforeRename);
	const auto savedRenamed = SaveOptionalRenderState(editor);

	// Identity-bearing fields must be numeric node UIDs rather than mutable names.
	// Check the public saved document, not a private graph implementation detail.
	const auto document = nlohmann::json::parse(savedRenamed);
	std::optional<int> renamedUid, duplicateUid;
	bool foundUidSelection = false;
	bool foundUidEdge = false;
	const auto inspect = [&](const auto& self, const nlohmann::json& value) -> void {
		if (value.is_object())
		{
			if (value.contains("name") && value["name"].is_string()
			    && value.contains("uid") && value["uid"].is_number_integer())
			{
				if (value["name"] == "renamed") renamedUid = value["uid"].get<int>();
				if (value["name"] == duplicate) duplicateUid = value["uid"].get<int>();
			}
			if (value.contains("selectedNodes") && value["selectedNodes"].is_array()
			    && !value["selectedNodes"].empty())
				foundUidSelection = value["selectedNodes"].front().is_number_integer();
			if (value.contains("edges") && value["edges"].is_array())
				for (const auto& edge : value["edges"])
					if (edge.is_object())
						for (const auto& [key, endpoint] : edge.items())
							if (endpoint.is_number_integer()
							    || (endpoint.is_object() && endpoint.contains("uid")
							        && endpoint["uid"].is_number_integer()))
								foundUidEdge = true;
			for (const auto& [key, child] : value.items()) self(self, child);
		}
		else if (value.is_array())
			for (const auto& child : value) self(self, child);
	};
	inspect(inspect, document);
	EXPECT_TRUE(renamedUid.has_value()) << "A renamed node needs its own persistent resource UID";
	EXPECT_TRUE(duplicateUid.has_value()) << "A duplicate needs its own persistent resource UID";
	EXPECT_TRUE(originalUid.has_value()) << "The source node needs a persistent UID before rename";
	if (originalUid && renamedUid) EXPECT_EQ(*originalUid, *renamedUid);
	if (renamedUid && duplicateUid)
	{
		EXPECT_NE(*renamedUid, *duplicateUid);
		EXPECT_TRUE(editor.GetResourceManager().Contains(*renamedUid));
		EXPECT_TRUE(editor.GetResourceManager().Contains(*duplicateUid));
	}
	EXPECT_TRUE(foundUidSelection) << "Selection must persist node UIDs, not script names";
	EXPECT_TRUE(foundUidEdge) << "Connections must address stable node UIDs";

	// Snapshot/clone mutations must not reach back into the live editor graph.
	auto clone = graph.Clone();
	ASSERT_NE(clone->FindNode("renamed"), nullptr);
	clone->FindNode("renamed")->data.alias = "detached";
	EXPECT_NE(graph.FindNode("renamed")->data.alias, "detached");
	const auto liveBeforeLayout = neurus::project::ToRecord(graph);
	const auto hashBeforeLayout = graph.Hash();
	sink.posted.clear();
	const auto view = editor.GetRenderGraphView();
	editor.OnUIEvent(neurus::editor::intent::MoveGraphDocumentNode{
		{view.projectEpoch, graphUid, view.revision}, "renamed", 37.f, -19.f});
	editor.Edit();
	EXPECT_EQ(graph.Hash(), hashBeforeLayout);
	EXPECT_TRUE(std::ranges::none_of(sink.posted, [](const auto& request) {
		return std::holds_alternative<neurus::render::CompileRenderGraphRequest>(request);
	}));
	const auto laidOut = neurus::project::ToRecord(graph);
	editor.GetOperations().Undo();
	EXPECT_EQ(neurus::project::ToRecord(graph), liveBeforeLayout);
	editor.GetOperations().Undo();
	EXPECT_EQ(neurus::project::ToRecord(graph), beforeRename);
	editor.GetOperations().Redo();
	EXPECT_EQ(neurus::project::ToRecord(graph), liveBeforeLayout);
	editor.GetOperations().Redo();
	EXPECT_EQ(neurus::project::ToRecord(graph), laidOut);
	EXPECT_EQ(graph.GetObjectID(), graphUid);

	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	LoadOptionalRenderState(reopened, savedBeforeRename);
	EXPECT_EQ(neurus::project::ToRecord(reopened.GetRenderGraph()), beforeRename);
	EXPECT_EQ(reopened.GetRenderGraph().selections.GetSelectedList(), selected);
	EXPECT_EQ(reopened.GetRenderGraph().selections.GetActiveObject(), duplicate);
	EXPECT_EQ(neurus::project::ToRecord(graph), laidOut);
}
