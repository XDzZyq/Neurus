/**
 * @file test_render_graph_document.cpp
 * @brief The CPU graph as a saved document, and its validation.
 */

#include <gtest/gtest.h>

#include "shared/TestPassPorts.hpp"

#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "shader/BuiltInRenderData.hpp"

#include <cereal/archives/json.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

class TestShader final : public neurus::ShaderData
{
public:
	neurus::ShaderType GetType() const override { return neurus::ShaderType::COMPUTE; }
};

using neurus::project::RenderGraphEdgeRecord;
using neurus::project::RenderGraphNodeRecord;
using neurus::project::RenderGraphRecord;
using neurus::CPUGraphDiagnostic;
using neurus::RenderGraphData;

const RenderGraphData::NodeType* FindNode(const RenderGraphData& graph,
                                         const std::string& name)
{
	for (const auto& node : graph.nodes)
	{
		if (node->name == name)
			return node.get();
	}
	return nullptr;
}

RenderGraphData::NodeType* FindNode(RenderGraphData& graph, const std::string& name)
{
	for (const auto& node : graph.nodes)
	{
		if (node->name == name)
			return node.get();
	}
	return nullptr;
}

std::string Serialize(const RenderGraphRecord& record)
{
	std::ostringstream out;
	{
		cereal::JSONOutputArchive ar(out);
		ar(cereal::make_nvp("graph", record));
	}
	return out.str();
}

RenderGraphRecord Deserialize(const std::string& text)
{
	std::istringstream in(text);
	cereal::JSONInputArchive ar(in);
	RenderGraphRecord record;
	ar(cereal::make_nvp("graph", record));
	return record;
}

bool HasDiagnostic(const std::vector<CPUGraphDiagnostic>& diagnostics,
                   const std::string& node, const std::string& fragment)
{
	return std::any_of(diagnostics.begin(), diagnostics.end(),
		[&](const CPUGraphDiagnostic& diagnostic)
		{
			return diagnostic.node == node
			    && diagnostic.message.find(fragment) != std::string::npos;
		});
}

} // anonymous namespace

TEST(RenderGraphDocument, DefaultGraph)
{
	const neurus::test::FakePortSource ports = neurus::test::MakeRealPortSource();
	const RenderGraphData graph(ports);

	ASSERT_EQ(graph.nodes.size(), 8u);
	const std::vector<std::string> expected = {
		"geometry", "shadow_depth", "shadow_intensity", "ssao",
		"lighting", "compose", "fxaa", "camera",
	};
	for (size_t i = 0; i < expected.size(); ++i)
		EXPECT_EQ(graph.nodes[i]->name, expected[i]);

	std::set<std::pair<float, float>> positions;
	for (const auto& node : graph.nodes)
	{
		EXPECT_EQ(node->id, node->name);
		EXPECT_TRUE(positions.emplace(node->data.x, node->data.y).second) << node->name;
		EXPECT_TRUE(!node->data.Pass() || !node->data.Pass()->shader);
		EXPECT_FALSE(node->data.alias.empty());
		EXPECT_EQ(node->data.inputAliases.size(), node->inputs.size());
		EXPECT_EQ(node->data.outputAliases.size(), node->outputs.size());
		for (const auto& input : node->inputs)
		{
			EXPECT_EQ(input->id, input->name);
			EXPECT_FALSE(node->data.inputAliases.at(input->name).empty());
		}
		for (const auto& output : node->outputs)
		{
			EXPECT_EQ(output->id, output->name);
			EXPECT_FALSE(node->data.outputAliases.at(output->name).empty());
			EXPECT_TRUE(output->data.tag.has_value())
				<< node->name << "." << output->name;
		}
	}

	// FXAA is the only node whose outputs are all unconsumed (an unused output
	// such as the G-Buffer depth is still allowed).
	for (const auto& node : graph.nodes)
	{
		const bool consumed = std::any_of(
			node->outputs.begin(), node->outputs.end(),
			[](const auto& output) { return !output->targets.empty(); });
		if (!consumed)
			EXPECT_EQ(node->name, "fxaa") << node->name;
	}

	EXPECT_TRUE(neurus::ValidateCPUGraph(graph, ports).empty());
}

TEST(RenderGraphDocument, ShadowSocketsHaveSeparateConnectionsAndDisplayNames)
{
	const auto ports = neurus::test::MakeRealPortSource();
	const RenderGraphData graph(ports);
	const auto* depth = FindNode(graph, "shadow_depth");
	const auto* mapping = FindNode(graph, "shadow_intensity");
	ASSERT_NE(depth, nullptr);
	ASSERT_NE(mapping, nullptr);
	EXPECT_EQ(depth->data.alias, "Shadow Depth");
	EXPECT_EQ(mapping->data.alias, "Shadow Mapping");
	ASSERT_EQ(depth->outputs.size(), 3u);
	ASSERT_EQ(mapping->inputs.size(), 4u);
	ASSERT_EQ(mapping->outputs.size(), 1u);
	EXPECT_EQ(mapping->data.inputAliases.at("gPosition"), "Position");
	EXPECT_EQ(mapping->data.outputAliases.at("outputShadow"), "Shadows");

	struct ShadowConnection
	{
		const char* output;
		const char* input;
		const char* alias;
	};
	constexpr ShadowConnection expected[] = {
		{"point_shadow", "u_ShadowCube", "Point Shadow"},
		{"sun_shadow", "u_SunShadowMap", "Sun Shadow"},
		{"spot_shadow", "spot_shadow", "Spot Shadow"},
	};
	for (const auto& entry : expected)
	{
		SCOPED_TRACE(entry.alias);
		const auto input = std::ranges::find_if(mapping->inputs,
			[&](const auto& socket) { return socket->name == entry.input; });
		ASSERT_NE(input, mapping->inputs.end());
		ASSERT_TRUE((*input)->IsConnected());
		const auto* producer = (*input)->incoming.from;
		EXPECT_EQ(producer->owner, depth);
		EXPECT_EQ(producer->name, entry.output);
		EXPECT_EQ(producer->targets.size(), 1u);
		ASSERT_TRUE(producer->data.tag.has_value());
		EXPECT_EQ(producer->data.tag->usage, neurus::GraphUsage::Logical);
		EXPECT_EQ(depth->data.outputAliases.at(entry.output), entry.alias);
		EXPECT_EQ(mapping->data.inputAliases.at(entry.input), entry.alias);
	}
	EXPECT_TRUE(neurus::ValidateCPUGraph(graph, ports).empty());
}

TEST(RenderGraphDocument, ShadowLogicalRolesRemainDistinctDuringShaderReconciliation)
{
	const auto ports = neurus::test::MakeRealPortSource();
	RenderGraphData graph(ports);
	auto* depth = FindNode(graph, "shadow_depth");
	ASSERT_NE(depth, nullptr);
	const auto* builtin = ports.FindPassPorts("ShadowDepthPass");
	ASSERT_NE(builtin, nullptr);
	const auto contract = neurus::WithShaderPortNames(*builtin, {});
	ASSERT_TRUE(contract.problems.empty());
	for (const auto& port : contract.ports)
	{
		const auto* role = builtin->FindRole(port);
		ASSERT_NE(role, nullptr);
		EXPECT_EQ(role->name, port.name);
	}
	const auto before = neurus::project::ToRecord(graph);
	neurus::ReconcilePassPorts(graph, *depth, contract);
	EXPECT_EQ(neurus::project::ToRecord(graph), before);
	EXPECT_TRUE(neurus::ValidateCPUGraph(graph, ports).empty());
}

TEST(RenderGraphDocument, RoundTripPreservesTopology)
{
	const neurus::test::FakePortSource ports = neurus::test::MakeRealPortSource();
	const RenderGraphData graph(ports);
	const RenderGraphRecord original = neurus::project::ToRecord(graph);

	const RenderGraphRecord restored = Deserialize(Serialize(original));
	EXPECT_EQ(restored, original);

	std::vector<std::string> problems;
	const auto copy = neurus::project::FromRecord(restored, problems);
	EXPECT_TRUE(problems.empty());
	EXPECT_EQ(neurus::project::ToRecord(*copy), original);
	EXPECT_EQ(copy->Hash(), graph.Hash());

	EXPECT_EQ(copy->nodes.size(), graph.nodes.size());
	for (size_t i = 0; i < copy->nodes.size(); ++i)
	{
		EXPECT_EQ(copy->nodes[i]->name, graph.nodes[i]->name);
		EXPECT_EQ(copy->nodes[i]->id, graph.nodes[i]->id);
		ASSERT_EQ(copy->nodes[i]->inputs.size(), graph.nodes[i]->inputs.size());
		ASSERT_EQ(copy->nodes[i]->outputs.size(), graph.nodes[i]->outputs.size());
		for (size_t p = 0; p < copy->nodes[i]->outputs.size(); ++p)
		{
			EXPECT_EQ(copy->nodes[i]->outputs[p]->name,
			          graph.nodes[i]->outputs[p]->name);
		}
	}
}

TEST(RenderGraphDocument, MissingAliasesAndSelectionUseDefaults)
{
	const auto ports = neurus::test::MakeRealPortSource();
	const RenderGraphData graph(ports);
	auto expected = neurus::project::ToRecord(graph);
	auto document = nlohmann::ordered_json::parse(Serialize(expected));
	for (auto& node : document["graph"]["nodes"])
	{
		node.erase("alias");
		node.erase("inputAliases");
		node.erase("outputAliases");
	}
	document["graph"].erase("selectedNodes");
	document["graph"].erase("activeNode");
	for (auto& node : expected.nodes)
	{
		node.alias.clear();
		node.inputAliases.clear();
		node.outputAliases.clear();
	}

	const auto restored = Deserialize(document.dump());
	EXPECT_EQ(restored, expected);
	std::vector<std::string> problems;
	const auto copy = neurus::project::FromRecord(restored, problems);
	ASSERT_TRUE(problems.empty());
	EXPECT_EQ(copy->Hash(), graph.Hash());
	EXPECT_EQ(neurus::project::ToRecord(*copy), expected);
	EXPECT_TRUE(neurus::ValidateCPUGraph(*copy, ports).empty());
}

TEST(RenderGraphDocument, MissingPresentationFieldsKeepTheirSiblings)
{
	RenderGraphRecord original;
	RenderGraphNodeRecord node;
	node.name = "custom";
	node.pass = "CustomComputePass";
	node.shaderUid = 42;
	node.alias = "Custom pass";
	node.width = 320.0f;
	node.inputAliases["inputImage"] = "Source";
	node.outputAliases["outputImage"] = "Result";
	original.nodes.push_back(node);
	original.selectedNodes = {node.name};
	original.activeNode = node.name;
	for (const std::string field : {"width", "alias", "inputAliases", "outputAliases", "selectedNodes", "activeNode"})
	{
		SCOPED_TRACE(field);
		auto document = nlohmann::ordered_json::parse(Serialize(original));
		auto expected = original;
		if (field == "selectedNodes" || field == "activeNode")
			document["graph"].erase(field);
		else
			document["graph"]["nodes"][0].erase(field);
		if (field == "alias") expected.nodes[0].alias.clear();
		if (field == "width") expected.nodes[0].width = 0.0f;
		if (field == "inputAliases") expected.nodes[0].inputAliases.clear();
		if (field == "outputAliases") expected.nodes[0].outputAliases.clear();
		if (field == "selectedNodes") expected.selectedNodes.clear();
		if (field == "activeNode") expected.activeNode.clear();
		EXPECT_EQ(Deserialize(document.dump()), expected);
	}
}

TEST(RenderGraphDocument, PresentMalformedAliasesAndSelectionAreRejected)
{
	RenderGraphRecord record;
	RenderGraphNodeRecord node;
	node.name = "node";
	node.pass = "CustomComputePass";
	node.inputAliases["inputImage"] = "Source";
	node.outputAliases["outputImage"] = "Result";
	record.nodes.push_back(node);
	const auto saved = nlohmann::ordered_json::parse(Serialize(record));
	std::vector<nlohmann::ordered_json> corrupt;
	corrupt.push_back(saved);
	corrupt.back()["graph"]["nodes"][0]["alias"] = 42;
	for (const auto* field : {"inputAliases", "outputAliases"})
	{
		corrupt.push_back(saved);
		corrupt.back()["graph"]["nodes"][0][field] = nullptr;
		corrupt.push_back(saved);
		corrupt.back()["graph"]["nodes"][0][field] = nlohmann::ordered_json::object();
		for (const auto* member : {"key", "value"})
		{
			corrupt.push_back(saved);
			corrupt.back()["graph"]["nodes"][0][field][0].erase(member);
			corrupt.push_back(saved);
			corrupt.back()["graph"]["nodes"][0][field][0][member] = 42;
		}
	}
	corrupt.push_back(saved);
	corrupt.back()["graph"]["selectedNodes"] = "node";
	corrupt.push_back(saved);
	corrupt.back()["graph"]["selectedNodes"] = nlohmann::ordered_json::array({42});
	corrupt.push_back(saved);
	corrupt.back()["graph"]["selectedNodes"] = nlohmann::ordered_json::object();
	corrupt.push_back(saved);
	corrupt.back()["graph"]["activeNode"] = false;
	for (const auto& document : corrupt)
	{
		SCOPED_TRACE(document.dump());
		EXPECT_THROW(Deserialize(document.dump()), cereal::Exception);
	}
}

TEST(RenderGraphDocument, SavedInputsLoadWithoutAPassCatalog)
{
	RenderGraphRecord record;
	neurus::project::RenderGraphNodeRecord node;
	node.name = "lighting";
	node.pass = "LightingPass";
	node.inputs.push_back({"savedPosition", neurus::PortDirection::Input, "sampler2D", 7, 0});
	record.nodes.push_back(node);

	std::vector<std::string> problems;
	const auto graph = neurus::project::FromRecord(Deserialize(Serialize(record)), problems);
	EXPECT_TRUE(problems.empty());

	ASSERT_EQ(graph->nodes.size(), 1u);
	ASSERT_EQ(graph->nodes[0]->inputs.size(), 1u);
	EXPECT_EQ(graph->nodes[0]->inputs[0]->name, "savedPosition");
	EXPECT_EQ(graph->nodes[0]->inputs[0]->data, node.inputs[0]);
	EXPECT_TRUE(graph->nodes[0]->outputs.empty());
}

TEST(RenderGraphDocument, DoubleProducerIsReportedAtLoad)
{
	RenderGraphRecord record;

	neurus::project::RenderGraphNodeRecord geometry;
	geometry.name = "geometry";
	geometry.pass = "GeometryPass";
	geometry.outputs = {
		{"gPosition", neurus::PortDirection::Output, "vec4", 0, 0, neurus::GraphOutputTag{
			neurus::GraphFormat::Rgba16f, neurus::GraphUsage::ColorSampled}},
		{"gNormal", neurus::PortDirection::Output, "vec4", 0, 1, neurus::GraphOutputTag{
			neurus::GraphFormat::Rgba16f, neurus::GraphUsage::ColorSampled}},
	};
	record.nodes.push_back(geometry);

	neurus::project::RenderGraphNodeRecord ssao;
	ssao.name = "ssao";
	ssao.pass = "SSAOPass";
	ssao.inputs.push_back({"gPosition", neurus::PortDirection::Input, "sampler2D", 0, 0});
	record.nodes.push_back(ssao);

	record.edges = {
		{"geometry", "gPosition", "ssao", "gPosition"},
		{"geometry", "gNormal", "ssao", "gPosition"},
	};

	std::vector<std::string> problems;
	const auto graph = neurus::project::FromRecord(record, problems);
	EXPECT_EQ(graph->nodes.size(), 2u);
	ASSERT_EQ(problems.size(), 1u);
	EXPECT_NE(problems[0].find("more than one producer"), std::string::npos);
}

TEST(RenderGraphDocument, UnknownPassIsNamed)
{
	const neurus::test::FakePortSource ports = neurus::test::MakeRealPortSource();

	RenderGraphRecord record;
	neurus::project::RenderGraphNodeRecord node;
	node.name = "bogus";
	node.pass = "NopePass";
	record.nodes.push_back(node);

	std::vector<std::string> problems;
	const auto graph = neurus::project::FromRecord(record, problems);
	EXPECT_TRUE(problems.empty());

	const std::vector<CPUGraphDiagnostic> diagnostics =
		neurus::ValidateCPUGraph(*graph, ports);
	EXPECT_TRUE(HasDiagnostic(diagnostics, "bogus", "unknown pass kind"));
}

TEST(CPUGraphValidation, MissingTagIsNamed)
{
	const neurus::test::FakePortSource ports = neurus::test::MakeRealPortSource();
	RenderGraphData graph(ports);

	RenderGraphData::NodeType* geometry = FindNode(graph, "geometry");
	ASSERT_NE(geometry, nullptr);
	geometry->outputs[0]->data.tag.reset();

	const std::vector<CPUGraphDiagnostic> diagnostics =
		neurus::ValidateCPUGraph(graph, ports);
	EXPECT_TRUE(HasDiagnostic(diagnostics, "geometry", "no tag"));
}

TEST(CPUGraphValidation, SpotShadowConnectionIsRequired)
{
	const auto ports = neurus::test::MakeRealPortSource();
	RenderGraphData graph(ports);
	auto* mapping = FindNode(graph, "shadow_intensity");
	ASSERT_NE(mapping, nullptr);
	const auto input = std::ranges::find_if(mapping->inputs,
		[](const auto& socket) { return socket->name == "spot_shadow"; });
	ASSERT_NE(input, mapping->inputs.end());
	ASSERT_TRUE((*input)->IsConnected());
	graph.Disconnect((*input)->incoming.from, input->get());
	const auto diagnostics = neurus::ValidateCPUGraph(graph, ports);
	ASSERT_EQ(diagnostics.size(), 1u);
	EXPECT_EQ(diagnostics.front().node, "shadow_intensity");
	EXPECT_EQ(diagnostics.front().port, "spot_shadow");
	EXPECT_NE(diagnostics.front().message.find("not connected"), std::string::npos);
}

TEST(CPUGraphValidation, ShadowLightKindsCannotBeCrossConnected)
{
	const auto ports = neurus::test::MakeRealPortSource();
	RenderGraphData graph(ports);
	auto* depth = FindNode(graph, "shadow_depth");
	auto* mapping = FindNode(graph, "shadow_intensity");
	ASSERT_NE(depth, nullptr);
	ASSERT_NE(mapping, nullptr);
	const auto input = std::ranges::find_if(mapping->inputs,
		[](const auto& socket) { return socket->name == "u_ShadowCube"; });
	const auto output = std::ranges::find_if(depth->outputs,
		[](const auto& socket) { return socket->name == "sun_shadow"; });
	ASSERT_NE(input, mapping->inputs.end());
	ASSERT_NE(output, depth->outputs.end());
	graph.Disconnect((*input)->incoming.from, input->get());
	ASSERT_TRUE(graph.Connect(output->get(), input->get()));
	const auto diagnostics = neurus::ValidateCPUGraph(graph, ports);
	ASSERT_EQ(diagnostics.size(), 1u);
	EXPECT_EQ(diagnostics.front().node, "shadow_intensity");
	EXPECT_EQ(diagnostics.front().port, "u_ShadowCube");
}

TEST(CPUGraphValidation, StaleOutputPortIsReported)
{
	const neurus::test::FakePortSource ports = neurus::test::MakeRealPortSource();
	RenderGraphData graph(ports);

	RenderGraphData::NodeType* geometry = FindNode(graph, "geometry");
	ASSERT_NE(geometry, nullptr);
	geometry->AddOutput("ghost")->data =
		neurus::CPUPort{"ghost", neurus::PortDirection::Output, "vec4", 0, 0,
		                neurus::GraphOutputTag{neurus::GraphFormat::Rgba16f,
		                                       neurus::GraphUsage::ColorSampled}};

	const std::vector<CPUGraphDiagnostic> diagnostics =
		neurus::ValidateCPUGraph(graph, ports);
	EXPECT_TRUE(HasDiagnostic(diagnostics, "geometry", "no longer declared"));
}

TEST(CPUGraphValidation, CycleIsNamed)
{
	const neurus::test::FakePortSource ports = neurus::test::MakeRealPortSource();
	RenderGraphData graph(ports);

	// Wire a back edge by hand: Connect refuses a cycle, the public sockets do
	// not, and validation must still name it.
	RenderGraphData::NodeType* geometry = FindNode(graph, "geometry");
	RenderGraphData::NodeType* lighting = FindNode(graph, "lighting");
	ASSERT_NE(geometry, nullptr);
	ASSERT_NE(lighting, nullptr);

	RenderGraphData::SocketOutT* lightingOut = lighting->outputs[0].get();
	RenderGraphData::SocketInT* geometryIn = geometry->inputs.empty()
		? geometry->AddInput("gInput")
		: geometry->inputs[0].get();

	lightingOut->targets.push_back(geometryIn);
	geometryIn->incoming.from = lightingOut;

	const std::vector<CPUGraphDiagnostic> diagnostics =
		neurus::ValidateCPUGraph(graph, ports);
	const bool named = std::any_of(diagnostics.begin(), diagnostics.end(),
		[](const CPUGraphDiagnostic& diagnostic)
		{
			return diagnostic.message.find("cycle") != std::string::npos;
		});
	EXPECT_TRUE(named);
}

TEST(RenderGraphDocument, SavedShaderUidResolvesToOwnedPoolResource)
{
	const auto ports = neurus::test::MakeRealPortSource();
	neurus::ResourceManager resources;
	auto shader = resources.Load<TestShader>();
	auto& stage = shader->GetStage(neurus::ShaderType::COMPUTE);
	stage.code = "restored content";
	stage.spv = {1, 2, 3};
	RenderGraphData graph(ports);
	graph.nodes[3]->data.Pass()->shader = shader;
	const auto saved = Serialize(neurus::project::ToRecord(graph));
	const auto record = Deserialize(saved);
	EXPECT_EQ(record.nodes[3].shaderUid, shader->GetObjectID());
	EXPECT_FALSE(record.nodes[0].shaderUid);

	std::vector<std::string> problems;
	const auto restored = neurus::project::FromRecord(record, problems, &resources);
	EXPECT_TRUE(problems.empty());
	ASSERT_EQ(restored->nodes.size(), graph.nodes.size());
	EXPECT_EQ(restored->nodes[3]->data.Pass()->shader.get(), shader.get());
	EXPECT_EQ(restored->nodes[0]->data.Pass()->shader.get(), nullptr);
	EXPECT_EQ(restored->Hash(), graph.Hash());
	EXPECT_EQ(neurus::project::ToRecord(*restored), record);
}

TEST(RenderGraphDocument, MissingWrongTypeAndInvalidShadersSelectDefaults)
{
	const auto ports = neurus::test::MakeRealPortSource();
	neurus::ResourceManager resources;
	const auto invalid = resources.Load<TestShader>();
	const auto wrongType = resources.Load<neurus::UID>();
	auto record = neurus::project::ToRecord(RenderGraphData(ports));
	record.nodes[0].shaderUid = invalid->GetObjectID();
	record.nodes[1].shaderUid = wrongType->GetObjectID();
	record.nodes[2].shaderUid = 2147483647;

	std::vector<std::string> problems;
	const auto restored = neurus::project::FromRecord(Deserialize(Serialize(record)), problems, &resources);
	EXPECT_TRUE(problems.empty());
	ASSERT_EQ(restored->nodes.size(), 8u);
	for (const auto& node : restored->nodes)
		EXPECT_TRUE(!node->data.Pass() || !node->data.Pass()->shader);
	for (const auto& node : neurus::project::ToRecord(*restored).nodes)
		EXPECT_FALSE(node.shaderUid);
	EXPECT_EQ(resources.Get<TestShader>(invalid->GetObjectID()), invalid);

	const auto withoutPool = neurus::project::FromRecord(record, problems);
	for (const auto& node : withoutPool->nodes)
		EXPECT_TRUE(!node->data.Pass() || !node->data.Pass()->shader);
}

TEST(RenderGraphDocument, SceneOutputsRoundTripAndExplicitEmptyOutputsStayEmpty)
{
	const auto ports = neurus::test::MakeRealPortSource();
	RenderGraphData graph(ports);
	auto record = neurus::project::ToRecord(graph);
	std::vector<std::string> problems;
	auto restored = neurus::project::FromRecord(Deserialize(Serialize(record)), problems);
	EXPECT_TRUE(problems.empty());
	EXPECT_EQ(restored->sceneOutputs, graph.sceneOutputs);
	record.outputs.clear();
	auto disconnected = neurus::project::FromRecord(Deserialize(Serialize(record)), problems);
	EXPECT_TRUE(disconnected->sceneOutputs.empty());
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(*disconnected, ports), "", "color"));
	auto empty = neurus::project::FromRecord({}, problems);
	EXPECT_TRUE(neurus::ValidateCPUGraph(*empty, ports).empty());
}

TEST(RenderGraphDocument, MissingCustomShaderPreservesSavedSocketsAndEdges)
{
	neurus::ResourceManager resources;
	const auto ports = neurus::test::MakeRealPortSource();
	RenderGraphData graph(ports);
	auto* compose = FindNode(graph, "compose");
	compose->data.Pass()->shader = resources.Load<TestShader>();
	compose->data.alias = "Final composition";
	compose->data.inputAliases[compose->inputs.front()->name] = "Lighting";
	compose->data.outputAliases[compose->outputs.front()->name] = "Composed color";
	auto contract = *ports.FindPassPorts("ComposePass");
	for (auto& port : contract.ports)
		port.name = port.direction == neurus::PortDirection::Input
			? (port.binding == 0 ? "customInput" : "customInput" + std::to_string(port.binding))
			: "customOutput";
	graph.sceneOutputs["color"] = {"compose", "outputComposed"};
	neurus::ReconcilePassPorts(graph, *compose, contract);
	const auto record = Deserialize(Serialize(neurus::project::ToRecord(graph)));
	EXPECT_EQ(graph.sceneOutputs.at("color").port, "customOutput");

	std::vector<std::string> problems;
	auto recovered = neurus::project::FromRecord(record, problems);
	ASSERT_TRUE(problems.empty());
	EXPECT_EQ(recovered->sceneOutputs.at("color").port, "customOutput");
	EXPECT_EQ(FindNode(*recovered, "compose")->inputs.front()->name, "customInput");
	auto* fxaa = FindNode(*recovered, "fxaa");
	ASSERT_TRUE(fxaa->inputs.front()->incoming.from);
	EXPECT_EQ(fxaa->inputs.front()->incoming.from->name, "customOutput");
	EXPECT_EQ(FindNode(*recovered, "compose")->data.Pass()->shader.get(), nullptr);
	EXPECT_EQ(FindNode(*recovered, "compose")->data.alias, "Final composition");
	EXPECT_EQ(FindNode(*recovered, "compose")->data.inputAliases.at("customInput"), "Lighting");
	EXPECT_EQ(FindNode(*recovered, "compose")->data.outputAliases.at("customOutput"), "Composed color");
}

TEST(CPUGraphValidation, EditingThePublicProducerChangesReachabilityAndHash)
{
	const auto ports = neurus::test::MakeRealPortSource();
	const RenderGraphData graph(ports);
	auto bypass = graph.Clone();
	bypass->sceneOutputs["color"] = {"compose", "outputComposed"};
	auto* fxaa = FindNode(*bypass, "fxaa");
	bypass->Disconnect(fxaa->inputs.front()->incoming.from, fxaa->inputs.front().get());
	EXPECT_FALSE(bypass->ActiveNodes().contains("fxaa"));
	EXPECT_NE(bypass->Hash(), graph.Hash());
	EXPECT_TRUE(neurus::ValidateCPUGraph(*bypass, ports).empty());

	bypass->sceneOutputs["color"] = {"geometry", "gObjectID"};
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(*bypass, ports), "geometry", "incompatible scene output"));
	bypass->sceneOutputs["color"] = {"fxaa", "outputFXAA"};
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(*bypass, ports), "fxaa", "not connected"));
}

TEST(CPUGraphValidation, PhysicalImageMustMatchItsPassAttachment)
{
	const auto ports = neurus::test::MakeRealPortSource();
	RenderGraphData graph(ports);
	auto* compose = FindNode(graph, "compose");
	compose->outputs.front()->data.tag->format = neurus::GraphFormat::R32Uint;
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(graph, ports), "compose", "incompatible"));
}

TEST(RenderGraphDocument, SelectionRoundTripAndClonePreserveExplicitActiveNodeWithoutChangingHash)
{
	const auto ports = neurus::test::MakeRealPortSource();
	RenderGraphData graph(ports);
	const auto hash = graph.Hash();
	graph.selections.RestoreState({"compose", "fxaa"}, "compose");
	EXPECT_EQ(graph.Hash(), hash);
	const auto clone = graph.Clone();
	EXPECT_EQ(clone->selections.GetActiveObject(), "compose");
	std::vector<std::string> problems;
	const auto restored = neurus::project::FromRecord(Deserialize(Serialize(neurus::project::ToRecord(graph))), problems);
	ASSERT_TRUE(problems.empty());
	EXPECT_EQ(restored->selections.GetSelectedList(), graph.selections.GetSelectedList());
	EXPECT_EQ(restored->selections.GetActiveObject(), "compose");
	EXPECT_EQ(restored->Hash(), hash);
}

TEST(RenderGraphDocument, CustomComputeNodeRoundTripPreservesIdentityAndInactiveInputs)
{
	neurus::BuiltInRenderData defaults;
	auto graph = defaults.Graph()->Clone();
	neurus::CPUNode data;
	data.Pass()->kind = "CustomComputePass";
	data.x = 2100;
	data.y = 125;
	auto* custom = graph->AddNode("custom", data);
	neurus::ReconcilePassPorts(*graph, *custom, *defaults.Ports().FindPassPorts(data.Kind()));
	EXPECT_FALSE(graph->ActiveNodes().contains("custom"));
	EXPECT_TRUE(neurus::ValidateCPUGraph(*graph, defaults).empty());
	ASSERT_TRUE(graph->Connect(FindNode(*graph, "fxaa")->outputs.front().get(), custom->inputs.front().get()));
	graph->sceneOutputs["color"] = {"custom", "outputImage"};
	EXPECT_TRUE(neurus::ValidateCPUGraph(*graph, defaults).empty());
	const auto record = Deserialize(Serialize(neurus::project::ToRecord(*graph)));
	std::vector<std::string> problems;
	const auto restored = neurus::project::FromRecord(record, problems);
	EXPECT_TRUE(problems.empty());
	EXPECT_EQ(neurus::project::ToRecord(*restored), record);
	EXPECT_TRUE(neurus::ValidateCPUGraph(*restored, defaults).empty());
	FindNode(*restored, "custom")->outputs.front()->data.tag->format = neurus::GraphFormat::Rgba8Unorm;
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(*restored, defaults), "custom", "incompatible"));
}

TEST(RenderGraphDocument, CustomComputeReconciliationPreservesConnectedDraftSockets)
{
	neurus::BuiltInRenderData defaults;
	auto graph = defaults.Graph()->Clone();
	neurus::CPUNode data;
	data.Pass()->kind = "CustomComputePass";
	auto* custom = graph->AddNode("custom", data);
	const auto initial = *defaults.Ports().FindPassPorts(data.Kind());
	neurus::ReconcilePassPorts(*graph, *custom, initial);
	ASSERT_TRUE(graph->Connect(FindNode(*graph, "fxaa")->outputs.front().get(), custom->inputs.front().get()));
	graph->sceneOutputs["color"] = {"custom", "outputImage"};
	auto expanded = initial;
	expanded.Add({"secondInput", neurus::PortDirection::Input, "sampler2D", 2});
	neurus::ReconcilePassPorts(*graph, *custom, expanded);
	ASSERT_EQ(custom->inputs.size(), 2u);
	EXPECT_TRUE(custom->inputs.front()->IsConnected());
	neurus::ReconcilePassPorts(*graph, *custom, initial);
	ASSERT_EQ(custom->inputs.size(), 1u);
	EXPECT_TRUE(custom->inputs.front()->IsConnected());
	auto removed = initial;
	removed.ports.erase(removed.ports.begin());
	neurus::ReconcilePassPorts(*graph, *custom, removed);
	ASSERT_EQ(custom->inputs.size(), 1u);
	EXPECT_TRUE(custom->inputs.front()->IsConnected());
	neurus::ReconcilePassPorts(*graph, *custom, initial);
	EXPECT_TRUE(neurus::ValidateCPUGraph(*graph, defaults).empty());
}

TEST(RenderGraphDocument, CustomComputeKeepsInvalidAssignedShaderAndRejectsMissingShader)
{
	neurus::BuiltInRenderData defaults;
	neurus::ResourceManager resources;
	const auto shader = resources.Load<TestShader>();
	auto graph = defaults.Graph()->Clone();
	neurus::CPUNode data;
	data.Pass()->kind = "CustomComputePass";
	data.Pass()->shader = shader;
	auto* custom = graph->AddNode("custom", data);
	neurus::ReconcilePassPorts(*graph, *custom, *defaults.Ports().FindPassPorts(data.Kind()));
	auto record = Deserialize(Serialize(neurus::project::ToRecord(*graph)));
	std::vector<std::string> problems;
	const auto restored = neurus::project::FromRecord(record, problems, &resources);
	ASSERT_TRUE(problems.empty());
	EXPECT_EQ(FindNode(*restored, "custom")->data.Pass()->shader.get(), shader.get());
	record.nodes.back().shaderUid = 2147483647;
	EXPECT_THROW(neurus::project::FromRecord(record, problems, &resources), std::invalid_argument);
}


TEST(RenderGraphDocument, EmissionConnectionsAndFormatsRoundTrip)
{
	const auto ports = neurus::test::MakeRealPortSource();
	const RenderGraphData graph(ports);
	const auto record = Deserialize(Serialize(neurus::project::ToRecord(graph)));
	std::vector<std::string> problems;
	const auto restored = neurus::project::FromRecord(record, problems);
	ASSERT_TRUE(problems.empty());
	EXPECT_TRUE(neurus::ValidateCPUGraph(*restored, ports).empty());
	const auto* compose = FindNode(*restored, "compose");
	ASSERT_NE(compose, nullptr);
	for (const auto& input : compose->inputs)
	{
		if (input->name != "gEmissionColor" && input->name != "gEmissionStrength") continue;
		ASSERT_TRUE(input->IsConnected());
		const auto* output = input->incoming.from;
		EXPECT_EQ(output->owner->name, "geometry");
		EXPECT_EQ(output->name, input->name);
		ASSERT_TRUE(output->data.tag);
		EXPECT_EQ(output->data.tag->format, input->name == "gEmissionColor"
			? neurus::GraphFormat::Rgba16f : neurus::GraphFormat::R32Sfloat);
	}
}

TEST(RenderGraphDocument, CameraEdgesAreRequiredAndRejectImages)
{
	const auto ports = neurus::test::MakeRealPortSource();
	RenderGraphData graph(ports);
	auto* geometry = FindNode(graph, "geometry");
	auto* camera = FindNode(graph, "camera");
	ASSERT_NE(geometry, nullptr);
	ASSERT_NE(camera, nullptr);
	ASSERT_NE(camera->data.Data(), nullptr);
	EXPECT_EQ(camera->data.Pass(), nullptr);
	EXPECT_EQ(camera->data.Data()->kind, "Camera");
	auto* input = geometry->FindInput("camera");
	ASSERT_NE(input, nullptr);
	ASSERT_TRUE(input->IsConnected());
	EXPECT_EQ(input->incoming.from->owner, camera);
	EXPECT_EQ(camera->FindOutput("camera")->data.tag,
		(neurus::GraphOutputTag{neurus::GraphFormat::None, neurus::GraphUsage::Logical}));
	graph.Disconnect(input->incoming.from, input);
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(graph, ports), "geometry", "not connected"));
	ASSERT_TRUE(graph.Connect(FindNode(graph, "shadow_depth")->FindOutput("point_shadow"), input));
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(graph, ports), "geometry", "CameraUBO input requires"));
	graph.Disconnect(input->incoming.from, input);
	ASSERT_TRUE(graph.Connect(camera->FindOutput("camera"), input));
	auto* color = FindNode(graph, "ssao")->FindInput("gPosition");
	graph.Disconnect(color->incoming.from, color);
	ASSERT_TRUE(graph.Connect(camera->FindOutput("camera"), color));
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(graph, ports), "ssao", "CameraUBO output cannot supply"));
	graph.Disconnect(color->incoming.from, color);
	ASSERT_TRUE(graph.Connect(geometry->FindOutput("gPosition"), color));
	graph.Disconnect(input->incoming.from, input);
	neurus::CPUNode imageData;
	imageData.Pass()->kind = "FXAAPass";
	auto* imageNode = graph.AddNode("imageSource", imageData);
	auto* image = imageNode->AddOutput("outputFXAA");
	image->data = FindNode(graph, "fxaa")->FindOutput("outputFXAA")->data;
	ASSERT_TRUE(graph.Connect(image, input));
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(graph, ports), "geometry", "CameraUBO input requires"));
}

TEST(RenderGraphDocument, LegacyCameraMigrationRunsOnceAndPreservesNewDisconnections)
{
	const auto ports = neurus::test::MakeRealPortSource();
	auto old = neurus::project::ToRecord(RenderGraphData(ports));
	std::erase_if(old.nodes, [](const auto& node) { return node.data == "Camera"; });
	std::erase_if(old.edges, [](const auto& edge) { return edge.from == "camera"; });
	for (auto& node : old.nodes)
		if (node.pass == "GeometryPass")
		{
			std::erase_if(node.inputs, [](const auto& port) { return port.type == "CameraUBO"; });
			node.inputAliases.erase("camera");
		}
	auto document = nlohmann::ordered_json::parse(Serialize(old));
	document["graph"].erase("version");
	const auto legacy = Deserialize(document.dump());
	ASSERT_EQ(legacy.version, 1u);
	std::vector<std::string> problems;
	const auto migrated = neurus::project::FromRecord(legacy, problems);
	ASSERT_TRUE(problems.empty());
	ASSERT_TRUE(neurus::ValidateCPUGraph(*migrated, ports).empty());
	ASSERT_EQ(migrated->nodes.size(), 8u);
	auto* input = FindNode(*migrated, "geometry")->FindInput("camera");
	ASSERT_NE(input, nullptr);
	ASSERT_TRUE(input->IsConnected());
	EXPECT_EQ(input->incoming.from->owner->name, "camera");
	EXPECT_EQ(neurus::project::ToRecord(*migrated).version, 3u);
	migrated->Disconnect(input->incoming.from, input);
	const auto saved = Deserialize(Serialize(neurus::project::ToRecord(*migrated)));
	const auto restored = neurus::project::FromRecord(saved, problems);
	ASSERT_TRUE(problems.empty());
	EXPECT_EQ(restored->nodes.size(), 8u);
	EXPECT_FALSE(FindNode(*restored, "geometry")->FindInput("camera")->IsConnected());
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(*restored, ports), "geometry", "not connected"));
	EXPECT_EQ(neurus::project::ToRecord(*restored), saved);
}

TEST(RenderGraphDocument, LegacyCameraMigrationPreservesOccupiedNamesAndLeavesCustomInputsAlone)
{
	RenderGraphRecord legacy;
	legacy.version = 1;
	RenderGraphNodeRecord geometry;
	geometry.name = "geometry";
	geometry.pass = "GeometryPass";
	legacy.nodes.push_back(geometry);
	RenderGraphNodeRecord custom;
	custom.name = "camera";
	custom.pass = "CustomComputePass";
	custom.inputs.push_back({"cameraInput", neurus::PortDirection::Input, "CameraUBO", 7, 0});
	legacy.nodes.push_back(custom);
	std::vector<std::string> problems;
	const auto migrated = neurus::project::FromRecord(legacy, problems);
	ASSERT_TRUE(problems.empty());
	const auto* input = FindNode(*migrated, "geometry")->FindInput("camera");
	ASSERT_TRUE(input->IsConnected());
	EXPECT_EQ(input->incoming.from->owner->name, "camera_1");
	EXPECT_FALSE(FindNode(*migrated, "camera")->FindInput("cameraInput")->IsConnected());
	EXPECT_EQ(FindNode(*migrated, "camera")->data.Kind(), "CustomComputePass");
}

TEST(RenderGraphDocument, CameraNodesRejectShaderAssignmentsInSavedDocuments)
{
	const auto ports = neurus::test::MakeRealPortSource();
	auto record = neurus::project::ToRecord(RenderGraphData(ports));
	record.nodes.back().shaderUid = 42;
	std::vector<std::string> problems;
	EXPECT_THROW(neurus::project::FromRecord(record, problems), std::invalid_argument);
}

TEST(RenderGraphDocument, VersionTwoCameraBecomesDataWithoutReconnectingDrafts)
{
	const auto ports = neurus::test::MakeRealPortSource();
	auto record = neurus::project::ToRecord(RenderGraphData(ports));
	record.version = 2;
	auto& camera = record.nodes.back();
	ASSERT_EQ(camera.data, "Camera");
	camera.pass = std::move(camera.data);
	camera.data.clear();
	std::erase_if(record.edges, [](const auto& edge) { return edge.from == "camera"; });
	std::vector<std::string> problems;
	const auto graph = neurus::project::FromRecord(Deserialize(Serialize(record)), problems);
	ASSERT_TRUE(problems.empty());
	ASSERT_NE(FindNode(*graph, "camera")->data.Data(), nullptr);
	EXPECT_EQ(FindNode(*graph, "camera")->data.Pass(), nullptr);
	EXPECT_FALSE(FindNode(*graph, "geometry")->FindInput("camera")->IsConnected());
	const auto current = neurus::project::ToRecord(*graph);
	EXPECT_EQ(current.version, 3u);
	EXPECT_EQ(current.nodes.back().data, "Camera");
	EXPECT_TRUE(current.nodes.back().pass.empty());
	EXPECT_FALSE(current.nodes.back().shaderUid);
	const auto json = nlohmann::ordered_json::parse(Serialize(current));
	EXPECT_EQ(json["graph"]["nodes"].back()["data"], "Camera");
	EXPECT_FALSE(json["graph"]["nodes"].back().contains("pass"));
	EXPECT_EQ(Deserialize(json.dump()), current);
}

TEST(RenderGraphDocument, RejectsUnknownOrAmbiguousDataPayloads)
{
	neurus::ResourceManager pool;
	RenderGraphNodeRecord node;
	node.name = "resource";
	node.data = "UnknownResource";
	EXPECT_THROW(neurus::project::FromRecord(node, pool), std::invalid_argument);
	node.data = "Camera";
	node.pass = "CustomComputePass";
	EXPECT_THROW(neurus::project::FromRecord(node, pool), std::invalid_argument);
	node.pass.clear();
	node.shaderUid = 42;
	EXPECT_THROW(neurus::project::FromRecord(node, pool), std::invalid_argument);
}

TEST(RenderGraphDocument, LegacyStandaloneCameraRecordRestoresDataWithoutConnections)
{
	neurus::ResourceManager pool;
	const auto ports = neurus::test::MakeRealPortSource();
	const RenderGraphData graph(ports);
	auto current = neurus::project::ToRecord(*FindNode(graph, "camera"));
	current.name = "saved_camera";
	current.x = 31.0f;
	current.y = 72.0f;
	current.alias = "Saved camera";
	auto legacy = current;
	legacy.pass = std::move(legacy.data);
	legacy.data.clear();
	const auto restored = neurus::project::FromRecord(legacy, pool);
	ASSERT_NE(restored->data.Data(), nullptr);
	EXPECT_EQ(restored->data.Pass(), nullptr);
	EXPECT_EQ(restored->data.Kind(), "Camera");
	EXPECT_TRUE(restored->inputs.empty());
	ASSERT_EQ(restored->outputs.size(), 1u);
	EXPECT_EQ(restored->outputs.front()->data.type, "CameraUBO");
	EXPECT_TRUE(restored->outputs.front()->targets.empty());
	EXPECT_EQ(neurus::project::ToRecord(*restored), current);
	EXPECT_FALSE(neurus::project::ToRecord(*restored).shaderUid);
	legacy.shaderUid = 42;
	EXPECT_THROW(neurus::project::FromRecord(legacy, pool), std::invalid_argument);
}

TEST(RenderGraphDocument, LegacyCameraMigrationUsesDefaultsWhenTheSavedShaderHasNoArtifact)
{
	neurus::ResourceManager resources;
	const auto invalid = resources.Load<TestShader>();
	invalid->GetStage(neurus::ShaderType::COMPUTE).parsed.ubuffer_list.push_back(
		{7, "CameraUBO", {}, "discardedCamera"});
	ASSERT_FALSE(invalid->IsValid());
	RenderGraphRecord legacy;
	legacy.version = 1;
	RenderGraphNodeRecord geometry;
	geometry.name = "geometry";
	geometry.pass = "GeometryPass";
	geometry.shaderUid = invalid->GetObjectID();
	legacy.nodes.push_back(geometry);
	std::vector<std::string> problems;
	const auto migrated = neurus::project::FromRecord(legacy, problems, &resources);
	ASSERT_TRUE(problems.empty());
	const auto* node = FindNode(*migrated, "geometry");
	EXPECT_TRUE(!node->data.Pass() || !node->data.Pass()->shader);
	ASSERT_NE(node->FindInput("camera"), nullptr);
	EXPECT_EQ(node->FindInput("camera")->data.binding, 0u);
	EXPECT_EQ(node->FindInput("discardedCamera"), nullptr);
}
