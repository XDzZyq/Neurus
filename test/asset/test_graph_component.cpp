/**
 * @file test_graph_component.cpp
 * @brief Project persistence for the render graph document.
 */

#include <gtest/gtest.h>

#include "asset/components/GraphComponent.hpp"
#include "asset/components/ConfigComponent.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "asset/components/ResourceComponent.hpp"
#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "asset/data/MeshData.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/Project.hpp"
#include "core/Log.hpp"
#include "core/RenderConfig.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "shader/ComputeShader.hpp"

#include <cereal/archives/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>

#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

template<class Json>
auto& PoolEntry(Json& pool, int uid)
{
	for (auto& entry : pool.at("m_resources").at("resources_"))
		if (entry.at("key") == uid) return entry;
	throw std::logic_error("Missing pool entry " + std::to_string(uid));
}

class GraphComponent : public ::testing::Test
{
protected:
	neurus::BuiltInRenderData catalog;
	neurus::ResourceManager resources;
	neurus::ResourceRef<neurus::RenderGraphData> selected;
	std::vector<std::string> diagnostics;

	std::string Save(neurus::ResourceRef<neurus::RenderGraphData> graph)
	{
		std::ostringstream stream;
		{
			cereal::JSONOutputArchive archive(stream);
			const bool fixture = true;
			archive(cereal::make_nvp("fixture", fixture));
			neurus::project::GraphComponent(graph, resources, diagnostics).Save(archive);
		}
		return stream.str();
	}

	void Load(const std::string& text)
	{
		neurus::project::GraphComponent(selected, resources, diagnostics).LoadJson(text);
	}

	nlohmann::ordered_json SavePool(neurus::ResourceManager& pool)
	{
		std::ostringstream stream;
		{
			cereal::JSONOutputArchive archive(stream);
			neurus::project::ResourceComponent(pool).Save(archive);
		}
		return nlohmann::ordered_json::parse(stream.str());
	}
};

} // anonymous namespace

TEST_F(GraphComponent, ActiveUidSelectsOnePooledPayload)
{
	const auto& ports = catalog.Ports();
	neurus::ResourceManager pool;
	auto graph = pool.Load<neurus::RenderGraphData>(ports);
	graph->nodes.front()->data.x = 16.0f;
	graph->sceneOutputs["color"] = {"compose", "outputComposed"};
	const auto expected = neurus::project::ToRecord(*graph);

	const auto project = nlohmann::ordered_json::parse(Save(graph));
	const auto& active = project.at("proj_render_graph");
	ASSERT_EQ(active.size(), 1u);
	ASSERT_EQ(active.at("uid"), graph->GetObjectID());

	const auto savedPool = SavePool(pool);
	const auto& entries = savedPool.at("m_resources").at("resources_");
	ASSERT_EQ(entries.size(), expected.nodes.size() + 1u);
	const auto& payload = PoolEntry(savedPool, graph->GetObjectID()).at("data").at("topology");
	EXPECT_EQ(payload.at("version"), 4);
	ASSERT_EQ(payload.at("nodes").size(), expected.nodes.size());
	const auto& membership = payload.at("nodes").at(5);
	EXPECT_FALSE(membership.contains("inputs"));
	const int uid = membership.at("uid").get<int>();
	EXPECT_EQ(uid, expected.nodes.at(5).uid);
	const auto definition = pool.Get<neurus::RenderGraphNodeData>(uid);
	ASSERT_TRUE(definition);
	const auto& entry = PoolEntry(savedPool, uid);
	EXPECT_EQ(entry.at("type"), "neurus::RenderGraphNodeData");
	const auto& inputs = entry.at("data").at("inputs");
	ASSERT_EQ(inputs.size(), definition->inputs.size());
	EXPECT_EQ(inputs.at(0).at("binding"), definition->inputs.at(0).binding);
	EXPECT_EQ(payload.at("edges").size(), expected.edges.size());

	neurus::project::ResourceComponent(resources).LoadJson(savedPool.dump());
	Load(project.dump());
	ASSERT_TRUE(selected);
	EXPECT_EQ(selected, resources.Get<neurus::RenderGraphData>(graph->GetObjectID()));
	EXPECT_EQ(neurus::project::ToRecord(*selected), expected);

	// A save after editing must read the live topology, not the original record.
	selected->nodes.front()->data.x = 32.0f;
	const auto edited = SavePool(resources);
	EXPECT_EQ(PoolEntry(edited, graph->GetObjectID())
	              .at("data").at("topology").at("nodes")[0].at("x"), 32.0f);
}

TEST_F(GraphComponent, CorruptFirstGraphDoesNotDiscardSiblingResources)
{
	neurus::ResourceManager pool;
	pool.Load<neurus::RenderGraphData>();
	pool.Load<neurus::RenderGraphData>();
	auto mesh = pool.Load<neurus::MeshData>();

	auto saved = SavePool(pool);
	int rejected = -1;
	for (auto& entry : saved.at("m_resources").at("resources_"))
	{
		if (entry.at("type") == "neurus::RenderGraphData")
		{
			rejected = entry.at("key").get<int>();
			entry.at("data").at("topology")["edges"] = 42;
			break;
		}
	}
	ASSERT_GE(rejected, 0);
	neurus::ResourceManager restored;
	neurus::project::ResourceComponent(restored).LoadJson(saved.dump());
	EXPECT_FALSE(restored.Get<neurus::RenderGraphData>(rejected));
	EXPECT_TRUE(restored.Get<neurus::MeshData>(mesh->GetObjectID()));
	EXPECT_EQ(restored.Size(), 2u);
}

TEST_F(GraphComponent, NullGraphIsOmittedOnSave)
{
	const std::string saved = Save(nullptr);
	EXPECT_EQ(saved.find("proj_render_graph"), std::string::npos);
	Load(saved);
	EXPECT_FALSE(selected);
}

TEST_F(GraphComponent, ExplicitEmptyGraphRemainsPresent)
{
	const auto graph = resources.Load<neurus::RenderGraphData>();
	const std::string saved = Save(graph);
	EXPECT_NE(saved.find("proj_render_graph"), std::string::npos);
	Load(saved);
	EXPECT_EQ(selected, graph);
}

TEST_F(GraphComponent, MissingOrCorruptGraphClearsPreviousSelection)
{
	for (const std::string text : {"{}", "{\"proj_render_graph\": 42}"})
	{
		SCOPED_TRACE(text);
		selected = resources.Load<neurus::RenderGraphData>();
		Load(text);
		EXPECT_FALSE(selected);
	}
}

TEST_F(GraphComponent, NullShaderReferencesAreOmittedAndLoadAsDefaults)
{
	const auto& ports = catalog.Ports();
	neurus::ResourceManager source;
	const auto graph = source.Load<neurus::RenderGraphData>(ports);
	const std::string saved = SavePool(source).dump();
	EXPECT_EQ(saved.find("\"shader\""), std::string::npos);
	neurus::project::ResourceComponent(resources).LoadJson(saved);
	Load(Save(graph));
	ASSERT_TRUE(selected);
	ASSERT_EQ(selected->nodes.size(), graph->nodes.size());
	for (const auto& node : selected->nodes)
		EXPECT_TRUE(!node->data.Pass() || !node->data.Pass()->shader);
}

TEST_F(GraphComponent, CustomComputeInvalidInlineSourceSurvivesPoolAndGraphReload)
{
	neurus::ResourceManager pool;
	const auto graph = pool.Load<neurus::RenderGraphData>(catalog.Ports());
	const auto shader = catalog.CreatePassShader("CustomComputePass", "EditableCustom");
	pool.Register(shader);
	neurus::CPUNode data;
	data.Pass()->kind = "CustomComputePass";
	data.Pass()->shader = shader;
	auto* custom = graph->AddNode("custom", data);
	neurus::ReconcilePassPorts(*graph, *custom, neurus::EffectivePassPorts(data, catalog.Ports()));
	graph->RegisterNode(pool, *custom);
	ASSERT_TRUE(graph->Connect(graph->nodes[6]->outputs.front().get(), custom->inputs.front().get()));
	graph->sceneOutputs["color"] = {"custom", "outputImage"};
	const auto validSource = shader->GetStage(neurus::ShaderType::COMPUTE).code;
	shader->GetStage(neurus::ShaderType::COMPUTE).code = "unfinished custom compute source";
	const auto expected = neurus::project::ToRecord(*graph);
	const auto saved = SavePool(pool);
	const auto& membership = PoolEntry(saved, graph->GetObjectID()).at("data").at("topology").at("nodes").back();
	EXPECT_FALSE(membership.contains("shader"));
	EXPECT_EQ(PoolEntry(saved, membership.at("uid").get<int>()).at("data").at("shader"), shader->GetObjectID());
	neurus::project::ResourceComponent(resources).LoadJson(saved.dump());
	Load(Save(graph));
	ASSERT_TRUE(selected);
	const auto loaded = resources.Get<neurus::ComputeShader>(shader->GetObjectID());
	ASSERT_TRUE(loaded);
	EXPECT_FALSE(loaded->IsValid());
	EXPECT_EQ(selected->nodes.back()->data.Pass()->shader.get(), loaded.get());
	EXPECT_EQ(neurus::project::ToRecord(*selected), expected);
	auto& unit = loaded->GetStage(neurus::ShaderType::COMPUTE);
	EXPECT_EQ(unit.code, "unfinished custom compute source");
	EXPECT_FALSE(unit.compileError.empty());
	EXPECT_FALSE(neurus::ValidateCPUGraph(*selected, catalog).empty());
	EXPECT_NE(SavePool(resources).dump().find(unit.code), std::string::npos);
	unit.code = validSource;
	ASSERT_TRUE(loaded->CompileToSpv());
	EXPECT_TRUE(neurus::ValidateCPUGraph(*selected, catalog).empty());
}

TEST_F(GraphComponent, InvalidFileBackedComputeShaderStillRejectsPoolRestoration)
{
	neurus::ResourceManager pool;
	const auto shader = pool.Load<neurus::ComputeShader>("BrokenFile", "missing.comp.glsl");
	shader->GetStage(neurus::ShaderType::COMPUTE).code = "unfinished file source";
	neurus::project::ResourceComponent(resources).LoadJson(SavePool(pool).dump());
	EXPECT_FALSE(resources.Get<neurus::ComputeShader>(shader->GetObjectID()));
}

TEST_F(GraphComponent, InactiveGraphResolvesShadersStoredLaterInPool)
{
	const auto& ports = catalog.Ports();
	neurus::ResourceManager pool;
	auto graph = pool.Load<neurus::RenderGraphData>(ports);
	auto shader = pool.Load<neurus::ComputeShader>("Custom",
		neurus::ShaderData::ResolveSourcePath("res/shaders/compute/compose.comp.glsl"));
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	auto* compose = graph->nodes[5].get();
	compose->data.Pass()->shader = shader;
	auto* second = graph->AddNode("compose_again", compose->data);
	for (const auto& input : compose->inputs)
		second->AddInput(input->name)->data = input->data;
	for (const auto& output : compose->outputs)
		second->AddOutput(output->name)->data = output->data;
	graph->RegisterNode(pool, *second);
	graph->SyncMembers();
	ASSERT_TRUE(graph->Connect(compose->outputs.front().get(), second->inputs.front().get()));
	// The second composition still consumes both geometry emission inputs.
	for (size_t i = 1; i < compose->inputs.size(); ++i)
	{
		ASSERT_TRUE(compose->inputs[i]->IsConnected());
		ASSERT_TRUE(graph->Connect(compose->inputs[i]->incoming.from, second->inputs[i].get()));
	}
	graph->sceneOutputs["color"] = {second->name, second->outputs.front()->name};

	neurus::ResourceManager restored;
	auto saved = SavePool(pool);
	auto& entries = saved.at("m_resources").at("resources_");
	ASSERT_EQ(entries.size(), graph->nodes.size() + 2u);
	std::swap(entries.front(), PoolEntry(saved, graph->GetObjectID()));
	std::swap(entries.back(), PoolEntry(saved, shader->GetObjectID()));
	neurus::project::ResourceComponent(restored).LoadJson(saved.dump());
	ASSERT_EQ(restored.Size(), entries.size());
	const auto loaded = restored.Get<neurus::RenderGraphData>(graph->GetObjectID());
	ASSERT_TRUE(loaded);
	const auto loadedShader = restored.Get<neurus::ComputeShader>(shader->GetObjectID());
	ASSERT_TRUE(loadedShader);
	ASSERT_EQ(loaded->nodes.size(), 12u);
	EXPECT_EQ(loaded->nodes[5]->data.Pass()->shader.get(), loadedShader.get());
	EXPECT_EQ(loaded->nodes[11]->data.Pass()->shader.get(), loadedShader.get());
	EXPECT_TRUE(neurus::ValidateCPUGraph(*loaded, ports).empty());
	EXPECT_FALSE(loaded->nodes[4]->data.Pass()->shader);
}

TEST_F(GraphComponent, ReportsSocketMismatchWithoutChangingSavedGraph)
{
	neurus::ResourceManager pool;
	const auto graph = pool.Load<neurus::RenderGraphData>(catalog.Ports());
	const auto shader = std::dynamic_pointer_cast<neurus::ComputeShader>(
		catalog.CreatePassShader("CustomComputePass", "ArchivedCustom"));
	ASSERT_TRUE(shader);
	pool.Register(shader);
	neurus::CPUNode data;
	data.Pass()->kind = "CustomComputePass";
	data.Pass()->shader = shader;
	auto* custom = graph->AddNode("custom", data);
	neurus::ReconcilePassPorts(*graph, *custom, neurus::EffectivePassPorts(data, catalog.Ports()));
	graph->RegisterNode(pool, *custom);
	ASSERT_TRUE(graph->Connect(graph->nodes[6]->outputs.front().get(), custom->inputs.front().get()));
	graph->sceneOutputs["color"] = {"custom", "outputImage"};
	const auto graphUid = graph->GetObjectID();
	ASSERT_FALSE(custom->inputs.empty());
	const auto socketName = custom->inputs.front()->name;
	const auto declaredBinding = custom->inputs.front()->data.binding;
	ASSERT_NE(declaredBinding, 29u);
	custom->inputs.front()->data.binding = 29;
	graph->SyncMembers();

	neurus::project::ResourceComponent(resources).LoadJson(SavePool(pool).dump());
	ASSERT_FALSE(resources.GetLive(graphUid));
	auto& log = neurus::LogBuffer::instance();
	const auto first = log.HeadSeq() + 1;
	const auto loaded = resources.Get<neurus::RenderGraphData>(graphUid);
	ASSERT_TRUE(loaded);
	EXPECT_EQ(loaded->nodes.back()->inputs.front()->data.binding, 29u);
	ASSERT_TRUE(loaded->nodes.back()->data.Pass()->shader);
	EXPECT_EQ(loaded->nodes.back()->data.Pass()->shader->GetObjectID(), shader->GetObjectID());

	bool diagnosed = false;
	for (auto seq = first; seq <= log.HeadSeq(); ++seq)
	{
		neurus::LogEntry entry{};
		if (log.BySeq(seq, entry) && entry.level == neurus::LogLevel::Error
			&& entry.message.find("saved socket '" + socketName + "' differs from the shader declaration") != std::string::npos)
			diagnosed = true;
	}
	EXPECT_TRUE(diagnosed);
	const auto restoredShader = resources.Get<neurus::ComputeShader>(shader->GetObjectID());
	ASSERT_TRUE(restoredShader);
	neurus::ReconcilePassPorts(*loaded, *loaded->nodes.back(),
		neurus::EffectivePassPorts(loaded->nodes.back()->data, catalog.Ports()));
	EXPECT_EQ(loaded->nodes.back()->inputs.front()->data.binding, declaredBinding);
	EXPECT_TRUE(neurus::ValidateCPUGraph(*loaded, catalog).empty());
}

TEST_F(GraphComponent, FixedComposeRejectsForgedSocketWithSelectedShader)
{
	neurus::ResourceManager pool;
	const auto graph = pool.Load<neurus::RenderGraphData>(catalog.Ports());
	const auto shader = catalog.CreatePassShader("ComposePass", "SelectedCompose");
	pool.Register(shader);
	graph->nodes[5]->data.Pass()->shader = shader;
	graph->nodes[5]->inputs.front()->data.binding = 29;
	graph->SyncMembers();
	const auto graphUid = graph->GetObjectID();
	const auto saved = SavePool(pool);
	neurus::project::ResourceComponent(resources).LoadJson(saved.dump());
	EXPECT_FALSE(resources.Get<neurus::RenderGraphData>(graphUid));
	EXPECT_FALSE(resources.Contains(graphUid));
	EXPECT_TRUE(resources.Get<neurus::ComputeShader>(shader->GetObjectID()));
}

TEST_F(GraphComponent, IncompatibleCompiledShaderCannotAuthorizeInventedFixedSocket)
{
	neurus::ResourceManager pool;
	const auto graph = pool.Load<neurus::RenderGraphData>(catalog.Ports());
	const auto shader = catalog.CreatePassShader("FXAAPass", "WrongForCompose");
	pool.Register(shader);
	ASSERT_TRUE(shader->IsValid());
	graph->nodes[5]->data.Pass()->shader = shader;
	graph->nodes[5]->inputs.front()->data.binding = 29;
	graph->SyncMembers();
	const auto graphUid = graph->GetObjectID();
	neurus::project::ResourceComponent(resources).LoadJson(SavePool(pool).dump());
	EXPECT_FALSE(resources.Get<neurus::RenderGraphData>(graphUid));
	EXPECT_FALSE(resources.Contains(graphUid));
	EXPECT_TRUE(resources.Get<neurus::ComputeShader>(shader->GetObjectID()));
}

TEST_F(GraphComponent, LookingUpDeferredGraphRestoresItsShader)
{
	neurus::ResourceManager source;
	const auto graph = source.Load<neurus::RenderGraphData>(catalog.Ports());
	const auto shader = catalog.CreatePassShader(graph->nodes.at(5)->data.Kind(), "ArchivedCompose");
	source.Register(shader);
	graph->nodes[5]->data.Pass()->shader = shader;
	graph->SyncMembers();

	neurus::ResourceManager restored;
	neurus::project::ResourceComponent(restored)
		.LoadJson(SavePool(source).dump());
	EXPECT_FALSE(restored.GetLive(graph->GetObjectID()));
	EXPECT_FALSE(restored.GetLive(shader->GetObjectID()));

	const auto loadedGraph = restored.Get<neurus::RenderGraphData>(graph->GetObjectID());
	ASSERT_TRUE(loadedGraph);
	ASSERT_EQ(loadedGraph->nodes.size(), graph->nodes.size());
	const auto loadedShader = restored.Get<neurus::ShaderData>(shader->GetObjectID());
	ASSERT_TRUE(loadedShader);
	EXPECT_EQ(loadedGraph->nodes[5]->data.Pass()->shader.get(), loadedShader.get());
	EXPECT_EQ(neurus::project::ToRecord(*loadedGraph), neurus::project::ToRecord(*graph));
}

TEST_F(GraphComponent, ProjectLoadRejectsMalformedSelectionWithoutDiscardingLaterConfig)
{
	struct TemporaryProject
	{
		std::filesystem::path path = std::filesystem::temp_directory_path()
			/ ("neurus-malformed-graph-" + std::to_string(
				std::chrono::steady_clock::now().time_since_epoch().count()) + ".json");
		~TemporaryProject()
		{
			std::error_code error;
			std::filesystem::remove(path, error);
		}
	} temporary;
	{
		std::ofstream file(temporary.path);
		ASSERT_TRUE(file.is_open());
		file << R"({"project":{"proj_render_graph":{"uid":"bad"},
			"proj_config":{"r_gamma":1.5,"r_shadow_bias":0.002}}})";
	}
	selected = resources.Load<neurus::RenderGraphData>();
	std::shared_ptr<neurus::RenderConfig> config;
	neurus::project::Project project;
	// Loading graph before config verifies malformed data cannot poison its sibling.
	project.Register<neurus::project::GraphComponent>(selected, resources, diagnostics);
	project.Register<neurus::project::ConfigComponent>(config);
	ASSERT_NO_THROW(project.Load(temporary.path.string()));
	EXPECT_FALSE(selected);
	ASSERT_TRUE(config);
	EXPECT_FLOAT_EQ(config->r_gamma, 1.5f);
	EXPECT_FLOAT_EQ(config->r_shadow_bias, 0.002f);
}

TEST_F(GraphComponent, PoolReaderRejectsMalformedTopology)
{
	neurus::ResourceManager source;
	const auto graph = source.Load<neurus::RenderGraphData>(catalog.Ports());
	const auto saved = SavePool(source);
	auto topology = [&](auto& pool) -> auto& {
		return PoolEntry(pool, graph->GetObjectID()).at("data").at("topology");
	};
	auto definition = [&](auto& pool) -> auto& {
		return PoolEntry(pool, graph->members.front().id()).at("data");
	};
	std::vector<nlohmann::ordered_json> corrupt;
	corrupt.push_back(saved);
	definition(corrupt.back())["pass"] = 42;
	corrupt.push_back(saved);
	definition(corrupt.back())["shader"] = "bad";
	corrupt.push_back(saved);
	topology(corrupt.back())["nodes"][0]["x"] = "bad";
	corrupt.push_back(saved);
	definition(corrupt.back())["outputs"][0]["binding"] = -1;
	corrupt.push_back(saved);
	definition(corrupt.back())["outputs"][0]["tag"]["nullopt"] = "bad";
	corrupt.push_back(saved);
	definition(corrupt.back())["outputs"][0]["tag"]["data"]["extent"] = 42;
	corrupt.push_back(saved);
	definition(corrupt.back())["outputs"][0]["tag"]["data"]["extent"] = 256;
	corrupt.push_back(saved);
	definition(corrupt.back())["shader"] = -1;
	corrupt.push_back(saved);
	topology(corrupt.back())["nodes"][0]["uid"] = -1;
	corrupt.push_back(saved);
	topology(corrupt.back())["edges"][0]["from"] = "bad";
	corrupt.push_back(saved);
	topology(corrupt.back())["edges"][0]["from"] = 42;
	for (const auto& document : corrupt)
	{
		SCOPED_TRACE(document.dump());
		neurus::project::ResourceComponent(resources).LoadJson(document.dump());
		const int id = graph->GetObjectID();
		ASSERT_TRUE(resources.Contains(id));
		EXPECT_FALSE(resources.Get<neurus::RenderGraphData>(id));
		EXPECT_FALSE(resources.Contains(id));
	}
}

TEST_F(GraphComponent, InlineTopologyIsNotAnActiveUid)
{
	Load(R"({"proj_render_graph":{"nodes":[],"edges":[]}})");
	EXPECT_FALSE(selected);
	EXPECT_EQ(resources.Size(), 0u);
}
