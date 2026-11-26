/**
 * @file test_editor_render_graph.cpp
 * @brief Nullable project render state stays separate from cached CPU defaults.
 */

#include <gtest/gtest.h>

#include <cereal/archives/json.hpp>

#include "editor/Editor.hpp"
#include "editor/RenderGraphView.hpp"
#include "editor/RenderManager.hpp"
#include "editor/components/HistoryComponent.hpp"
#include "editor/events/ConfigEvents.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/ScriptEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/components/ConfigComponent.hpp"
#include "asset/components/GraphComponent.hpp"
#include "asset/components/ResourceComponent.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "render_api/RenderRequestSink.hpp"
#include "render_api/RenderRequests.hpp"
#include "scene/Mesh.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/RenderShader.hpp"
#include "shader/registrations/ShaderRegistration.hpp"

#include <algorithm>
#include <limits>
#include <memory>
#include <sstream>
#include <variant>
#include <utility>
#include <vector>

namespace {

std::string SaveOptionalRenderState(neurus::Editor& editor);
void LoadOptionalRenderState(neurus::Editor& editor, const std::string& text);

class RecordingSink : public neurus::RenderRequestSink
{
public:
	void Post(neurus::RenderRequest&& request) override
	{
		posted.push_back(std::move(request));
	}

	const neurus::CompileRenderGraphRequest* LastGraphRequest() const
	{
		if (posted.empty())
			return nullptr;
		return std::get_if<neurus::CompileRenderGraphRequest>(&posted.back());
	}

	std::vector<neurus::RenderRequest> posted;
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

TEST(EditorRenderGraph, NewScenePublishesNullWithoutPoolingDefaults)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.EditRenderConfig() = NonDefaultConfig();
	editor.NewScene();
	EXPECT_EQ(editor.GetRenderConfig(), neurus::RenderConfig{});
	EXPECT_FALSE(editor.GetRenderConfigData());
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	ASSERT_EQ(editor.GetRenderGraph().nodes.size(), 7u);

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
	events.Emit(neurus::RenderGraphCreateRequested{});
	const auto authored = editor.GetRenderGraphView();
	ASSERT_EQ(authored.graph, &editor.GetRenderGraph());
	EXPECT_EQ(authored.catalog, &editor.GetRenderManager().Defaults());
	EXPECT_EQ(editor.GetRenderGraphView().revision, authored.revision);
	EXPECT_TRUE(authored.graph->ActiveNodes().contains("fxaa"));
	events.Emit(neurus::RenderGraphConnectRequested{{"compose", "outputComposed"}, {"", "color"}});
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
	editor.GetEventQueue().Emit(neurus::RenderGraphCreateRequested{});
	const auto& graph = editor.GetRenderGraph();
	const auto before = neurus::project::ToRecord(graph);
	const auto view = editor.GetRenderGraphView();
	const neurus::GraphDocumentTarget target{view.projectEpoch, graph.GetObjectID(), view.revision};
	const auto history = editor.GetHistory().undo.size();
	const auto hash = graph.Hash();
	sink.posted.clear();
	editor.ClearDirty();

	ASSERT_FALSE(before.nodes.empty());
	ASSERT_EQ(before.nodes.back().name, "fxaa");
	ASSERT_TRUE(before.nodes.back().x != 0.f || before.nodes.back().y != 0.f);
	const neurus::RenderGraphNodeMoveRequested move{target, "fxaa", 0.f, 0.f};
	editor.OnUIEvent(move);
	editor.Edit();
	const auto after = neurus::project::ToRecord(graph);
	ASSERT_EQ(after.nodes.size(), before.nodes.size());
	ASSERT_FALSE(after.nodes.empty());
	ASSERT_EQ(after.nodes.back().name, "fxaa");
	for (size_t i = 0; i + 1 < after.nodes.size(); ++i)
		EXPECT_EQ(after.nodes[i], before.nodes[i]);
	EXPECT_EQ(after.nodes.back().x, 0.f);
	EXPECT_EQ(after.nodes.back().y, 0.f);
	EXPECT_TRUE(editor.IsDirty());
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	EXPECT_NE(editor.GetRenderGraphView().revision, view.revision);
	EXPECT_EQ(graph.Hash(), hash);

	editor.GetOperations().Undo();
	EXPECT_EQ(neurus::project::ToRecord(graph), before);
	editor.GetOperations().Redo();
	EXPECT_EQ(neurus::project::ToRecord(graph), after);
	EXPECT_TRUE(std::ranges::none_of(sink.posted, [](const auto& request) {
		return std::holds_alternative<neurus::CompileRenderGraphRequest>(request);
	}));

	// A delayed drop from the old canvas must not overwrite newer coordinates.
	editor.OnUIEvent(neurus::RenderGraphNodeMoveRequested{target, "fxaa", 999.f, 999.f});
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

TEST(EditorRenderGraph, NodeMoveRejectsStaleTargetsUnknownNamesAndNonfinitePositions)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	editor.GetEventQueue().Emit(neurus::RenderGraphCreateRequested{});
	const auto& graph = editor.GetRenderGraph();
	const auto original = neurus::project::ToRecord(graph);
	const auto history = editor.GetHistory().undo.size();
	editor.ClearDirty();

	auto currentTarget = [&] {
		const auto view = editor.GetRenderGraphView();
		return neurus::GraphDocumentTarget{view.projectEpoch, graph.GetObjectID(), view.revision};
	};
	auto expectRejected = [&](const neurus::RenderGraphNodeMoveRequested& request) {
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

TEST(EditorRenderGraph, RestoresLegacyMultiNodeLayoutHistory)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto graph = editor.GetRenderGraph().Clone();
	graph->nodes.front()->data.x = 40.f;
	graph->nodes.front()->data.y = 90.f;
	graph->nodes.back()->data.x = 210.f;
	graph->nodes.back()->data.y = 35.f;
	editor.SetRenderGraph(std::move(graph));
	const auto& document = editor.GetRenderGraph();

	// The original operation serialized two arrays of positions. Keep the
	// historical type name and payload literal so a format change breaks the test.
	std::ostringstream saved;
	saved << R"({"m_history":{"undo":[{
		"polymorphic_id":2147483649, "polymorphic_name":"neurus::SetGraphNodePositionsOp",
		"ptr_wrapper":{"valid":1,"data":{"m_uid":)" << document.GetObjectID() << R"(,
		"m_before":[{"node":"geometry","x":1,"y":2},{"node":"fxaa","x":3,"y":4}],
		"m_after":[{"node":"geometry","x":40,"y":90},{"node":"fxaa","x":210,"y":35}]
		}}}],"redo":[]}})";
	auto& ops = editor.GetOperations();
	neurus::project::HistoryComponent(ops).LoadJson(saved.str());
	ASSERT_EQ(ops.GetUndoStack().size(), 1u);
	ops.Undo();
	ASSERT_TRUE(ops.CanRedo());
	EXPECT_EQ(document.nodes.front()->data.x, 1.f);
	EXPECT_EQ(document.nodes.front()->data.y, 2.f);
	EXPECT_EQ(document.nodes.back()->data.x, 3.f);
	EXPECT_EQ(document.nodes.back()->data.y, 4.f);
	ops.Redo();
	EXPECT_EQ(document.nodes.front()->data.x, 40.f);
	EXPECT_EQ(document.nodes.front()->data.y, 90.f);
	EXPECT_EQ(document.nodes.back()->data.x, 210.f);
	EXPECT_EQ(document.nodes.back()->data.y, 35.f);
}

TEST(EditorRenderGraph, GraphComponentResolvesBeforeFinishLoadPublishes)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.NewScene();

	auto& render = editor.GetRenderManager();
	auto& resources = editor.GetResourceManager();
	auto graph = resources.Load<neurus::RenderGraphData>(render.Defaults().Ports());
	graph->RemoveNode(graph->nodes.back().get());
	graph->sceneOutputs["color"] = {"compose", "outputComposed"};
	sink.posted.clear();
	neurus::project::GraphComponent(render.GraphData(), resources, render.Problems())
		.LoadJson("{\"proj_render_graph\":{\"uid\":" + std::to_string(graph->GetObjectID()) + "}}");
	ASSERT_TRUE(editor.GetRenderManager().GraphData());
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 6u);
	EXPECT_TRUE(sink.posted.empty());
	const neurus::RenderConfig expected = NonDefaultConfig();
	editor.EditRenderConfig() = expected;

	editor.FinishLoad();

	EXPECT_EQ(editor.GetRenderConfig(), expected);
	EXPECT_EQ(editor.BuildSnapshot().Settings(), expected);

	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 6u);
	EXPECT_EQ(editor.GetRenderGraph().nodes[5]->name, "compose");
	EXPECT_FALSE(editor.IsDirty());

	const neurus::CompileRenderGraphRequest* request = sink.LastGraphRequest();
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
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 7u);
	EXPECT_NE(sink.LastGraphRequest(), nullptr);
	EXPECT_FALSE(editor.IsDirty());
}

TEST(EditorRenderGraph, ResetConfigPreservesGraphAndDoesNotPublish)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.NewScene();
	auto graph = editor.GetRenderGraph().Clone();
	graph->RemoveNode(graph->nodes.back().get());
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
	graph->RemoveNode(graph->nodes.back().get());
	graph->sceneOutputs["color"] = {"compose", "outputComposed"};
	editor.SetRenderGraph(std::move(graph));
	const neurus::RenderConfig expected = NonDefaultConfig();
	editor.EditRenderConfig() = expected;
	sink.posted.clear();

	editor.GetRenderManager().ResetGraph();

	EXPECT_EQ(editor.GetRenderConfig(), expected);
	EXPECT_EQ(editor.BuildSnapshot().Settings(), expected);
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 7u);
	EXPECT_FALSE(editor.GetRenderManager().GraphData());
	EXPECT_TRUE(editor.GetRenderConfigData());
	const neurus::CompileRenderGraphRequest* request = sink.LastGraphRequest();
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

TEST(EditorRenderGraph, RedoRestoresLayoutOfUnselectedLegacyGraphAfterLoad)
{
	neurus::Editor source(nullptr);
	source.Initialize();
	source.NewScene();
	const auto defaults = neurus::project::ToRecord(source.GetRenderGraph());
	source.GetEventQueue().Emit(neurus::RenderGraphCreateRequested{});
	const auto& authored = source.GetRenderManager().GraphData();
	ASSERT_TRUE(authored);
	const int uid = authored.id();
	for (const auto& pass : authored->nodes)
		pass->data.x = pass->data.y = 0.f;
	source.GetOperations().Undo();
	ASSERT_FALSE(source.GetRenderManager().GraphData());

	std::ostringstream history;
	{
		cereal::JSONOutputArchive archive(history);
		neurus::project::HistoryComponent(source.GetOperations()).Save(archive);
	}
	RecordingSink sink;
	neurus::Editor reopened(&sink);
	reopened.Initialize();
	LoadOptionalRenderState(reopened, SaveOptionalRenderState(source));
	neurus::project::HistoryComponent(reopened.GetOperations()).LoadJson(history.str());
	ASSERT_FALSE(reopened.GetRenderManager().GraphData());
	sink.posted.clear();
	reopened.GetOperations().Redo();
	ASSERT_EQ(reopened.GetRenderManager().GraphData().identity(), uid);
	EXPECT_EQ(neurus::project::ToRecord(reopened.GetRenderGraph()), defaults);
	EXPECT_EQ(std::ranges::count_if(sink.posted, [](const auto& request) {
		return std::holds_alternative<neurus::CompileRenderGraphRequest>(request);
	}), 1);
}

TEST(EditorRenderGraph, LegacyPassesAtOriginRecoverTheirLayoutOnAssignmentAndProjectLoad)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	const auto defaults = neurus::project::ToRecord(editor.GetRenderGraph());
	auto legacy = editor.GetRenderGraph().Clone();
	float defaultBottom = 0.f;
	for (const auto& pass : legacy->nodes)
	{
		defaultBottom = std::max(defaultBottom, pass->data.y);
		pass->data.x = pass->data.y = 0.f;
		if (pass->name == "ssao")
			pass->name = "custom_ao";
	}
	const auto hash = legacy->Hash();
	editor.SetRenderGraph(std::move(legacy));
	const auto& graph = editor.GetRenderManager().GraphData();
	ASSERT_TRUE(graph);
	const auto migrated = neurus::project::ToRecord(*graph);
	ASSERT_EQ(migrated.nodes.size(), defaults.nodes.size());
	for (size_t i = 0; i < migrated.nodes.size(); ++i)
	{
		const auto& pass = migrated.nodes[i];
		if (pass.name == "custom_ao")
			EXPECT_GT(pass.y, defaultBottom);
		else
		{
			EXPECT_EQ(pass.x, defaults.nodes[i].x) << pass.name;
			EXPECT_EQ(pass.y, defaults.nodes[i].y) << pass.name;
		}
	}
	EXPECT_EQ(graph->Hash(), hash);

	// Recreate an old file so restoration exercises the project load path.
	for (const auto& pass : graph->nodes)
		pass->data.x = pass->data.y = 0.f;
	neurus::Editor reopened(nullptr);
	reopened.Initialize();
	LoadOptionalRenderState(reopened, SaveOptionalRenderState(editor));
	ASSERT_TRUE(reopened.GetRenderManager().GraphData());
	EXPECT_EQ(neurus::project::ToRecord(reopened.GetRenderGraph()), migrated);
	EXPECT_FALSE(reopened.IsDirty());
	EXPECT_TRUE(reopened.GetHistory().undo.empty());
}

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
	topology->RemoveNode(topology->nodes.back().get());
	topology->sceneOutputs["color"] = {"compose", "outputComposed"};
	const auto previous = sink.LastGraphRequest()->graph;
	const auto poolSize = editor.GetResourceManager().Size();
	editor.ClearDirty();
	editor.SetRenderGraph(std::move(topology));
	EXPECT_TRUE(editor.IsDirty());
	EXPECT_EQ(resource, render.GraphData());
	EXPECT_EQ(sink.LastGraphRequest()->graph->nodes.size(), 6u);
	const auto published = sink.LastGraphRequest()->graph;
	EXPECT_EQ(neurus::project::ToRecord(*published), neurus::project::ToRecord(editor.GetRenderGraph()));
	EXPECT_EQ(published->GetObjectID(), -1);
	EXPECT_EQ(editor.GetResourceManager().Size(), poolSize);
	EXPECT_EQ(previous->nodes.size(), 7u);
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
	graph->nodes[5]->data.shader = shader;
	sink.posted.clear();
	editor.SetRenderGraph(std::move(graph));
	ASSERT_EQ(sink.posted.size(), 2u);
	const auto* firstUpload = std::get_if<neurus::UploadShaderRequest>(&sink.posted[0]);
	ASSERT_NE(firstUpload, nullptr);
	const auto firstBytes = firstUpload->stages.at(neurus::ShaderType::COMPUTE).spv;
	EXPECT_EQ(firstUpload->shaderId, shader->GetObjectID());
	EXPECT_EQ(firstUpload->primaryType, neurus::ShaderType::COMPUTE);
	const auto* firstRequest = sink.LastGraphRequest();
	ASSERT_NE(firstRequest, nullptr);
	ASSERT_TRUE(firstRequest->graph);
	const auto first = firstRequest->graph;
	// The render thread receives a plain identity, never a live CPU reference.
	EXPECT_FALSE(first->nodes[5]->data.shader);
	EXPECT_EQ(firstRequest->shaders.at("compose").uid, shader->GetObjectID());
	EXPECT_EQ(firstRequest->shaders.at("compose").version, shader->GetVersion());
	EXPECT_NE(first.get(), editor.GetRenderManager().GraphData().get());
	const auto firstHash = firstRequest->hash;

	shader->GetStage(neurus::ShaderType::COMPUTE).spv.back() ^= 1;
	EXPECT_EQ(firstUpload->stages.at(neurus::ShaderType::COMPUTE).spv, firstBytes);
	EXPECT_EQ(editor.GetRenderGraph().Hash(), firstHash);
	editor.GetRenderManager().Publish();
	ASSERT_EQ(sink.posted.size(), 4u);
	const auto* secondUpload = std::get_if<neurus::UploadShaderRequest>(&sink.posted[2]);
	ASSERT_NE(secondUpload, nullptr);
	EXPECT_NE(secondUpload->stages.at(neurus::ShaderType::COMPUTE).spv, firstBytes);
	const auto* secondRequest = sink.LastGraphRequest();
	ASSERT_NE(secondRequest, nullptr);
	ASSERT_TRUE(secondRequest->graph);
	EXPECT_FALSE(secondRequest->graph->nodes[5]->data.shader);
	EXPECT_EQ(secondRequest->shaders.at("compose").version, shader->GetVersion());

	// Publication carries no CPU reference: the project may drop the shader while
	// the published request keeps only the plain identity the renderer resolves.
	editor.GetRenderManager().ResetGraph();
	editor.GetResourceManager().Clear();
	const std::weak_ptr<const neurus::ShaderData> lifetime = shader;
	shader.reset();
	EXPECT_TRUE(lifetime.expired());
	EXPECT_FALSE(first->nodes[5]->data.shader);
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
	graph->nodes[5]->data.shader = shader;
	// The compose shader changes the FXAA port contract, so that node falls back.
	graph->nodes[6]->data.shader = shader;
	sink.posted.clear();
	render.Publish();
	ASSERT_EQ(sink.posted.size(), 2u);
	EXPECT_TRUE(std::holds_alternative<neurus::UploadShaderRequest>(sink.posted[0]));
	const auto* compile = std::get_if<neurus::CompileRenderGraphRequest>(&sink.posted[1]);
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
	compose.data.shader = shader;
	auto& input = *compose.inputs.at(0);
	auto& output = *compose.outputs.at(0);
	ASSERT_TRUE(input.IsConnected());
	const auto sourceNode = input.incoming.from->owner->name;
	input.name = input.data.name = "gInput";
	output.name = output.data.name = "outputFXAA";
	const auto saved = SaveOptionalRenderState(editor);

	sink.posted.clear();
	LoadOptionalRenderState(editor, saved);

	const auto& restored = render.GraphData();
	ASSERT_TRUE(restored);
	const auto& restoredCompose = *restored->nodes.at(5);
	ASSERT_TRUE(restoredCompose.data.shader);
	EXPECT_EQ(restoredCompose.data.shader.id(), shaderId);
	EXPECT_EQ(restoredCompose.inputs.at(0)->name, "gInput");
	EXPECT_EQ(restoredCompose.outputs.at(0)->name, "outputFXAA");

	const auto* request = sink.LastGraphRequest();
	ASSERT_NE(request, nullptr);
	ASSERT_TRUE(request->graph);
	const auto& published = *request->graph->nodes.at(5);
	EXPECT_FALSE(published.data.shader);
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
	graph->nodes[5]->data.shader = shader;
	editor.SetRenderGraph(std::move(graph));
	sink.posted.clear();
	editor.GetEventQueue().Emit(neurus::ShaderCompiled{shader->GetObjectID()});
	ASSERT_EQ(sink.posted.size(), 2u);
	ASSERT_TRUE(std::holds_alternative<neurus::UploadShaderRequest>(sink.posted.front()));
	ASSERT_TRUE(std::holds_alternative<neurus::CompileRenderGraphRequest>(sink.posted.back()));
	ASSERT_TRUE(sink.LastGraphRequest()->graph->nodes[5]->data.shader == nullptr);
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
	graph->nodes[0]->data.shader = shader;
	editor.SetRenderGraph(std::move(graph));
	sink.posted.clear();
	editor.GetEventQueue().Emit(neurus::ShaderCompiled{shader->GetObjectID()});
	ASSERT_EQ(sink.posted.size(), 2u);
	EXPECT_TRUE(std::holds_alternative<neurus::UploadShaderRequest>(sink.posted.front()));
	EXPECT_TRUE(std::holds_alternative<neurus::CompileRenderGraphRequest>(sink.posted.back()));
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
	graph->nodes[0]->data.shader = shader;
	editor.SetRenderGraph(std::move(graph));
	sink.posted.clear();
	editor.GetEventQueue().Emit(neurus::ShaderCompiled{shader->GetObjectID()});
	ASSERT_EQ(sink.posted.size(), 3u);
	ASSERT_TRUE(std::holds_alternative<neurus::UploadShaderRequest>(sink.posted[0]));
	ASSERT_TRUE(std::holds_alternative<neurus::CompileRenderGraphRequest>(sink.posted[1]));
	const auto* ensure = std::get_if<neurus::EnsurePipelineRequest>(&sink.posted[2]);
	ASSERT_NE(ensure, nullptr);
	EXPECT_EQ(ensure->shaderId, shader->GetObjectID());
	EXPECT_EQ(ensure->version, shader->GetVersion());

	// A mesh-only shader follows the same upload path without remapping the graph.
	editor.GetRenderManager().ResetGraph();
	sink.posted.clear();
	editor.GetEventQueue().Emit(neurus::ShaderCompiled{shader->GetObjectID()});
	ASSERT_EQ(sink.posted.size(), 2u);
	EXPECT_TRUE(std::holds_alternative<neurus::UploadShaderRequest>(sink.posted[0]));
	EXPECT_TRUE(std::holds_alternative<neurus::EnsurePipelineRequest>(sink.posted[1]));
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
	editor.GetEventQueue().Emit(neurus::ShaderCompiled{shaderId});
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
		EXPECT_FALSE(node->data.shader) << node->name;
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
	bus.Emit(neurus::ScriptRunStarted{"Create and fail"});
	bus.Emit(neurus::RenderGraphCreateRequested{});
	int shader = -1;
	bus.Emit(neurus::RenderGraphCreateShaderRequested{"compose", &shader});
	ASSERT_TRUE(editor.GetResourceManager().Get<neurus::ShaderData>(shader));
	bus.Emit(neurus::RenderGraphDisconnectRequested{{"", "color"}});
	std::string diagnostic;
	bus.Emit(neurus::ScriptRunFinished{true, &diagnostic});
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
	events.Emit(neurus::RenderGraphCreateRequested{});
	events.Emit(neurus::RenderConfigChangedEvent{changed});
	events.Emit(neurus::RenderGraphDisconnectRequested{{"", "color"}});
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
	bus.Emit(neurus::RenderGraphCreateRequested{});
	sink.posted.clear();
	bus.Emit(neurus::ScriptRunStarted{"Edit output"});
	bus.Emit(neurus::RenderGraphDisconnectRequested{{"", "color"}});
	bus.Emit(neurus::RenderGraphRenameRequested{"compose", "finish"});
	bus.Emit(neurus::RenderGraphConnectRequested{{"finish", "outputComposed"}, {"", "color"}});
	EXPECT_TRUE(sink.posted.empty());
	std::string error;
	bus.Emit(neurus::ScriptRunFinished{true, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 7u);
	const auto& selected = editor.GetRenderGraph().sceneOutputs.at("color");
	EXPECT_EQ(selected.node, "finish");
	auto count = std::count_if(sink.posted.begin(), sink.posted.end(), [](const auto& request) {
		return std::holds_alternative<neurus::CompileRenderGraphRequest>(request);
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
	bus.Emit(neurus::RenderGraphCreateRequested{});
	bus.Emit(neurus::ScriptRunStarted{"Create two shaders"});
	std::string name;
	bus.Emit(neurus::RenderGraphAddRequested{"ComposePass", "other", &name});
	bus.Emit(neurus::RenderGraphConnectRequested{{"lighting", "outputImage"}, {"other", "gHDRColor"}});
	int first = -1, second = -1, repeated = -1;
	bus.Emit(neurus::RenderGraphCreateShaderRequested{"compose", &first});
	bus.Emit(neurus::RenderGraphCreateShaderRequested{"other", &second});
	bus.Emit(neurus::RenderGraphCreateShaderRequested{"other", &repeated});
	EXPECT_NE(first, second);
	EXPECT_EQ(second, repeated);
	std::string diagnostic;
	bus.Emit(neurus::ScriptRunFinished{true, &diagnostic});
	ASSERT_TRUE(diagnostic.empty()) << diagnostic;

	bus.Emit(neurus::RenderGraphShaderRequested{"other", first});
	EXPECT_EQ(editor.GetRenderGraph().nodes.back()->data.shader, editor.GetRenderGraph().nodes[5]->data.shader);
	bus.Emit(neurus::RenderGraphShaderRequested{"other", {}});
	EXPECT_FALSE(editor.GetRenderGraph().nodes.back()->data.shader);
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetRenderGraph().nodes.back()->data.shader, editor.GetRenderGraph().nodes[5]->data.shader);
}

TEST(EditorRenderGraph, StageWritesCompileTogetherAndAnInvalidBatchPreservesLastGoodShader)
{
	RecordingSink sink;
	neurus::Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& bus = editor.GetEventQueue();
	bus.Emit(neurus::RenderGraphCreateRequested{});
	int uid = -1;
	bus.Emit(neurus::RenderGraphCreateShaderRequested{"compose", &uid});
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(uid);
	ASSERT_TRUE(shader);
	const auto& unit = shader->GetStage(neurus::ShaderType::COMPUTE);
	const std::string original = unit.code;
	constexpr int stage = static_cast<int>(neurus::ShaderType::COMPUTE);
	const int version = shader->GetVersion();
	const auto initialHistory = editor.GetHistory().undo.size();
	sink.posted.clear();
	editor.ClearDirty();

	// Intermediate draft source may be incomplete. Reverting before commit is a no-op.
	bus.Emit(neurus::ScriptRunStarted{"Draft"});
	bus.Emit(neurus::ShaderUnitCodeSet{uid, stage, "broken intermediate edit"});
	bus.Emit(neurus::ShaderUnitCodeSet{uid, stage, original});
	std::string error;
	bus.Emit(neurus::ScriptRunFinished{true, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(shader->GetVersion(), version);
	EXPECT_EQ(editor.GetHistory().undo.size(), initialHistory);
	EXPECT_TRUE(sink.posted.empty());

	bus.Emit(neurus::ScriptRunStarted{"Invalid"});
	bus.Emit(neurus::ShaderUnitCodeSet{uid, stage, "#version 450\ninvalid GLSL"});
	bus.Emit(neurus::ScriptRunFinished{true, &error});
	EXPECT_NE(error.find("compose"), std::string::npos);
	EXPECT_EQ(unit.code, original);
	EXPECT_EQ(shader->GetVersion(), version);
	EXPECT_EQ(editor.GetHistory().undo.size(), initialHistory);
	EXPECT_TRUE(sink.posted.empty());
	EXPECT_FALSE(editor.IsDirty());
}

TEST(EditorRenderGraph, SavedRedoRecreatesGraphAndEditedShaderWithOriginalIdentities)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& bus = editor.GetEventQueue();
	bus.Emit(neurus::ScriptRunStarted{"Customize compose"});
	bus.Emit(neurus::RenderGraphCreateRequested{});
	const int graphUid = editor.GetRenderManager().GraphData()->GetObjectID();
	int shaderUid = -1;
	bus.Emit(neurus::RenderGraphCreateShaderRequested{"compose", &shaderUid});
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid);
	ASSERT_TRUE(shader);
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto code = shader->GetStage(stage).code + "\n// project-owned edit\n";
	bus.Emit(neurus::ShaderUnitCodeSet{shaderUid, static_cast<int>(stage), code});
	std::string error;
	bus.Emit(neurus::ScriptRunFinished{true, &error});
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
	EXPECT_EQ(graph->nodes[5]->data.shader.get(), restoredShader.get());
	EXPECT_EQ(restoredShader->GetStage(stage).code, code);
	EXPECT_TRUE(restoredShader->IsValid());
}

TEST(EditorRenderGraph, ReplaysAShaderPortRenameBeforeConnectionsUsingTheNewName)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::RenderGraphCreateRequested{});
	int shaderUid = -1;
	events.Emit(neurus::RenderGraphCreateShaderRequested{"compose", &shaderUid});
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
	events.Emit(neurus::ScriptRunStarted{"Rename and route compose output"});
	events.Emit(neurus::ShaderUnitCodeSet{shaderUid, static_cast<int>(stage), renamedCode, &error});
	EXPECT_TRUE(error.empty()) << error;
	const neurus::GraphEndpoint renamed{"compose", newPort};
	events.Emit(neurus::RenderGraphConnectRequested{renamed, {"", "color"}, &error});
	EXPECT_TRUE(error.empty()) << error;
	events.Emit(neurus::ScriptRunFinished{true, &error});
	ASSERT_TRUE(error.empty()) << error;
	const auto after = neurus::project::ToRecord(editor.GetRenderGraph());
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color"), renamed);
	EXPECT_TRUE(std::ranges::any_of(after.edges, [&](const auto& edge) {
		return edge.from == "compose" && edge.fromPort == newPort && edge.to == "fxaa" && edge.toPort == "gInput";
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
	graph->nodes[5]->data.shader = shader;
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
	graph->nodes[5]->data.shader = shader;
	LoadOptionalRenderState(editor, SaveOptionalRenderState(editor));
	ASSERT_TRUE(render.GraphData());
	EXPECT_EQ(render.Graph().nodes.size(), 7u);
	const auto restoredShader = editor.GetResourceManager().Get<neurus::ShaderData>(shaderUid);
	ASSERT_TRUE(restoredShader);
	EXPECT_EQ(render.Graph().nodes[5]->data.shader.get(), restoredShader.get());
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
		bus.Emit(neurus::RenderGraphCreateRequested{});
		const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
		const auto initialCount = ops.GetUndoStack().size();

		int producerChanges = 0;
		bus.Subscribe<neurus::GraphProducerChanged>([&](const auto&) { ++producerChanges; });
		const neurus::GraphEndpoint source{"lighting", "outputImage"};
		bus.Emit(neurus::RenderGraphConnectRequested{source, destination});
		EXPECT_EQ(producerChanges, 1); // A live request changes the occupied input atomically.
		const auto after = neurus::project::ToRecord(editor.GetRenderGraph());
		if (destination.node.empty())
			EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at(destination.port), source);
		else
			EXPECT_TRUE(std::ranges::any_of(after.edges, [&](const auto& edge) {
				return edge.from == source.node && edge.fromPort == source.port &&
				       edge.to == destination.node && edge.toPort == destination.port;
			}));

		ASSERT_EQ(ops.GetUndoStack().size(), initialCount + 1);
		const auto* rewire = dynamic_cast<const neurus::CompositeOp*>(ops.GetUndoStack().back().get());
		ASSERT_NE(rewire, nullptr);
		EXPECT_EQ(rewire->Label(), "Replace Graph Connection");
		ASSERT_EQ(rewire->Children().size(), 2u);
		EXPECT_EQ(rewire->Children()[0]->Label(), "Unlink Graph Socket");
		EXPECT_EQ(rewire->Children()[1]->Label(), "Link Graph Socket");

		bus.Emit(neurus::RenderGraphConnectRequested{source, destination});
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
	bus.Emit(neurus::RenderGraphCreateRequested{});
	const auto before = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto initialCount = editor.GetOperations().GetUndoStack().size();
	editor.ClearDirty();
	sink.posted.clear();

	// The first replacement introduces a cycle. The second fails output validation.
	for (auto request : {neurus::RenderGraphConnectRequested{{"fxaa", "outputFXAA"}, {"compose", "gHDRColor"}},
	                     neurus::RenderGraphConnectRequested{{"geometry", "gObjectID"}, {"", "color"}}})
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

TEST(EditorRenderGraph, StandaloneTagRenameAndRemoveUndoIndependently)
{
	neurus::Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& bus = editor.GetEventQueue();
	auto& ops = editor.GetOperations();
	bus.Emit(neurus::RenderGraphCreateRequested{});
	// Bypass compose so its removal leaves a valid active graph.
	bus.Emit(neurus::RenderGraphConnectRequested{{"lighting", "outputImage"}, {"fxaa", "gInput"}});
	const auto original = neurus::project::ToRecord(editor.GetRenderGraph());
	const auto initialCount = ops.GetUndoStack().size();

	const neurus::GraphOutputTag logical{neurus::GraphFormat::None, neurus::GraphUsage::Logical,
	                                     neurus::GraphExtent::Shadow};
	bus.Emit(neurus::RenderGraphTagRequested{{"shadow_depth", "shadow_depth"}, logical});
	const auto tagged = neurus::project::ToRecord(editor.GetRenderGraph());
	EXPECT_NE(tagged, original);
	bus.Emit(neurus::RenderGraphRenameRequested{"compose", "standby"});
	const auto renamed = neurus::project::ToRecord(editor.GetRenderGraph());
	EXPECT_NE(renamed, tagged);
	bus.Emit(neurus::RenderGraphRemoveRequested{"standby"});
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
	ops.Redo();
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
	events.Emit(neurus::RenderGraphCreateRequested{});
	const auto history = ops.GetUndoStack().size();
	sink.posted.clear();

	ops.BeginCommandScope("Bypass FXAA");
	events.Emit(neurus::RenderGraphDisconnectRequested{{"", "color"}});
	events.Emit(neurus::RenderGraphConnectRequested{{"compose", "outputComposed"}, {"", "color"}});
	EXPECT_TRUE(sink.posted.empty());
	ASSERT_EQ(ops.EndCommandScope(), "");
	EXPECT_EQ(ops.GetUndoStack().size(), history + 1);
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, "compose");

	ops.BeginCommandScope("Rejected rename");
	events.Emit(neurus::RenderGraphRenameRequested{"compose", "finish"});
	std::string error;
	events.Emit(neurus::RenderGraphRenameRequested{"finish", "geometry", &error});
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
	editor.OnUIEvent(neurus::GraphDocumentCreateRequested{editor.GetRenderGraphView().projectEpoch});
	editor.NewScene();
	editor.Edit();
	EXPECT_EQ(editor.GetRenderGraphView().graph, nullptr);
	EXPECT_TRUE(editor.GetOperations().GetUndoStack().empty());

	const auto builtin = editor.GetRenderGraphView();
	const neurus::GraphDocumentCreateRequested create{builtin.projectEpoch};
	editor.OnUIEvent(create);
	editor.OnUIEvent(create);
	editor.Edit();
	const auto authored = editor.GetRenderGraphView();
	ASSERT_EQ(authored.graph, &editor.GetRenderGraph());
	EXPECT_EQ(authored.graph->nodes.size(), 7u);
	ASSERT_EQ(editor.GetOperations().GetUndoStack().size(), 1u);
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetRenderGraphView().graph, nullptr);
}
