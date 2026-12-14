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
#include "editor/events/ConfigEvents.hpp"
#include "editor/events/ExportEvents.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/events/ScriptEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/Project.hpp"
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

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <set>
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
	const nlohmann::json manifest = {
		{"name", "Neurus"}, {"namespace", "Neurus"}, {"version", "1.0"},
		{"display_name", "Neurus"}, {"manifest_digest", digest}, {"python_root", "res/python"},
		{"dependencies", nlohmann::json::array()},
		{"contributions", nlohmann::json::array()},
		{"libraries", nlohmann::json::array({{{"source", "passes/tint.neurus.json"}},
		                                  {{"source", "render_graphs/preview.neurus.json"}}})},
		{"exports", nlohmann::json::array({
			{{"id", "Neurus:tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"}, {"source", "passes/tint.neurus.json"}},
			{{"id", "Neurus:tint"}, {"uid", 9}, {"type", "neurus::RenderGraphNodeData"}, {"source", "passes/tint.neurus.json"}},
			{{"id", "Neurus:preview"}, {"uid", 2}, {"type", "neurus::RenderGraphData"}, {"source", "render_graphs/preview.neurus.json"}}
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
	ASSERT_EQ(catalog.plugins.front().libraries.size(), 2u);
	ASSERT_EQ(catalog.plugins.front().exports.size(), 3u);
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
	// Publish a new provider revision: changing a file within an already pinned
	// snapshot must not alter what the old generation means to an import.
	auto revisedManifest = manifest;
	const auto revisedDigest = std::string(64, 'b');
	const auto revisedPackage = store / "Neurus" / "versions" / "1.1" / revisedDigest;
	for (const auto& path : {"passes/tint.neurus.json", "render_graphs/preview.neurus.json",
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
	editor.GetEventQueue().Emit(neurus::editor::intent::ApplyGraphDocumentTemplate{
		{secondView.projectEpoch, graphUid, secondView.revision}, "Neurus:preview", revisedCatalog.generation, &error});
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
		{scopeView.projectEpoch, graphUid, scopeView.revision}, "Neurus:preview", revisedCatalog.generation, &error});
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
