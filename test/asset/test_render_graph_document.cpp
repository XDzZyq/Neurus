/**
 * @file test_render_graph_document.cpp
 * @brief The CPU graph as a saved document, and its validation.
 */

#include <gtest/gtest.h>

#include "shared/TestPassPorts.hpp"

#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "core/Log.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/NeuralShader.hpp"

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

bool HasDiagnostic(const std::vector<CPUGraphDiagnostic>& diagnostics,
                   const std::string& node, const std::string& port, const std::string& fragment)
{
	return std::any_of(diagnostics.begin(), diagnostics.end(),
		[&](const CPUGraphDiagnostic& diagnostic)
		{
			return diagnostic.node == node && diagnostic.port == port
			    && diagnostic.message.find(fragment) != std::string::npos;
		});
}

std::shared_ptr<neurus::NeuralShader> MakeNeuralShader(
	neurus::ResourceManager& resources, const neurus::NeuralManifest& manifest)
{
	auto shader = resources.Load<neurus::NeuralShader>("neural", "class NeuralPass:\n    pass\n");
	shader->SetCompiledProgram("class NeuralPass:\n    pass\n", manifest);
	return shader;
}

constexpr char kNeuralImageManifest[] = R"({
	"inputs": [
		{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	],
	"outputs": [
		{"kind": "image", "name": "outputImage", "type": "image2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	]
})";

} // anonymous namespace

TEST(RenderGraphDocument, DefaultGraph)
{
	const neurus::test::FakePortSource ports = neurus::test::MakeRealPortSource();
	const RenderGraphData graph(ports);

	ASSERT_EQ(graph.nodes.size(), 11u);
	const std::vector<std::string> expected = {
		"geometry", "shadow_depth", "shadow_intensity", "ssao", "lighting",
		"compose", "fxaa", "environment", "area_lut", "lighting_data", "camera",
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

	const auto* environment = FindNode(graph, "environment");
	const auto* areaLut = FindNode(graph, "area_lut");
	const auto* lightingData = FindNode(graph, "lighting_data");
	ASSERT_NE(environment, nullptr);
	ASSERT_NE(areaLut, nullptr);
	ASSERT_NE(lightingData, nullptr);
	EXPECT_EQ(environment->data.Data()->kind, "Environment");
	EXPECT_EQ(areaLut->data.Data()->kind, "AreaLightLUT");
	EXPECT_EQ(lightingData->data.Data()->kind, "LightingData");
	const auto* lighting = FindNode(graph, "lighting");
	ASSERT_NE(lighting, nullptr);
	const auto expectProducer = [&](const std::string& inputPort, const char* producerNode,
	                                const char* producerPort)
	{
		const auto* input = lighting->FindInput(inputPort);
		ASSERT_NE(input, nullptr) << inputPort;
		ASSERT_TRUE(input->IsConnected()) << inputPort;
		EXPECT_EQ(input->incoming.from->owner->name, producerNode) << inputPort;
		EXPECT_EQ(input->incoming.from->name, producerPort) << inputPort;
	};
	expectProducer("U_Irradiance", "environment", "irradiance");
	expectProducer("U_Prefiltered", "environment", "prefiltered");
	expectProducer("U_LTC1", "area_lut", "ltc1");
	expectProducer("U_LTC2", "area_lut", "ltc2");
	expectProducer("LightBuffer", "lighting_data", "pointLights");
	expectProducer("SunLightBuffer", "lighting_data", "sunLights");
	expectProducer("SpotLightBuffer", "lighting_data", "spotLights");
	expectProducer("AreaLightBuffer", "lighting_data", "areaLights");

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
	const auto copy = neurus::project::FromRecord(restored, problems, graph);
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
	const auto copy = neurus::project::FromRecord(restored, problems, graph);
	ASSERT_TRUE(problems.empty());
	EXPECT_EQ(copy->Hash(), graph.Hash());
	EXPECT_EQ(neurus::project::ToRecord(*copy), expected);
	EXPECT_TRUE(neurus::ValidateCPUGraph(*copy, ports).empty());
}

TEST(RenderGraphDocument, MissingPresentationFieldsKeepTheirSiblings)
{
	RenderGraphRecord original;
	RenderGraphNodeRecord node;
	node.uid = 42;
	node.name = "custom";
	node.alias = "Custom pass";
	node.width = 320.0f;
	node.inputAliases["inputImage"] = "Source";
	node.outputAliases["outputImage"] = "Result";
	original.nodes.push_back(node);
	original.selectedNodes = {node.uid};
	original.activeNode = node.uid;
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
		if (field == "activeNode") expected.activeNode = 0;
		EXPECT_EQ(Deserialize(document.dump()), expected);
	}
}

TEST(RenderGraphDocument, PresentMalformedAliasesAndSelectionAreRejected)
{
	RenderGraphRecord record;
	RenderGraphNodeRecord node;
	node.uid = 1;
	node.name = "node";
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
	corrupt.back()["graph"]["selectedNodes"] = nlohmann::ordered_json::array({"node"});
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
	neurus::ResourceManager resources;
	auto definition = resources.Load<neurus::RenderGraphNodeData>("lighting");
	// A custom pass can retain an incomplete authored socket draft without a
	// built-in catalog; fixed LightingPass ports are not resource-authored.
	definition->payload = neurus::PassNode{"CustomComputePass", {}};
	definition->inputs.push_back({"savedPosition", neurus::PortDirection::Input, "sampler2D", 7, 0});
	RenderGraphRecord record;
	neurus::project::RenderGraphNodeRecord node;
	node.uid = definition->GetObjectID();
	node.name = "lighting";
	record.nodes.push_back(node);

	std::vector<std::string> problems;
	const auto graph = neurus::project::FromRecord(Deserialize(Serialize(record)), problems, &resources);
	EXPECT_TRUE(problems.empty());

	ASSERT_EQ(graph->nodes.size(), 1u);
	ASSERT_EQ(graph->nodes[0]->inputs.size(), 1u);
	EXPECT_EQ(graph->nodes[0]->inputs[0]->name, "savedPosition");
	EXPECT_EQ(graph->nodes[0]->inputs[0]->data, definition->inputs[0]);
	EXPECT_TRUE(graph->nodes[0]->outputs.empty());
}

TEST(RenderGraphDocument, FixedInterfacesRejectTamperedNodeDefinitionsButCustomDraftsRecover)
{
	neurus::ResourceManager resources;
	const auto camera = resources.Load<neurus::RenderGraphNodeData>("camera");
	camera->payload = neurus::DataNode{"Camera"};
	// Neither a forged image output nor a forged CameraUBO shape may redefine
	// the fixed Camera interface, even when the topology references that port.
	camera->outputs.push_back({"camera", neurus::PortDirection::Output, "sampler2D"});
	camera->outputs.push_back({"forgedImage", neurus::PortDirection::Output, "sampler2D"});
	RenderGraphRecord cameraRecord;
	cameraRecord.nodes.push_back({.uid = camera->GetObjectID(), .name = "camera"});
	cameraRecord.outputs.push_back({"color", camera->GetObjectID(), "forgedImage"});
	std::vector<std::string> problems;
	EXPECT_THROW(neurus::project::FromRecord(cameraRecord, problems, &resources), std::invalid_argument);

	const auto fixed = resources.Load<neurus::RenderGraphNodeData>("geometry");
	fixed->payload = neurus::PassNode{"GeometryPass", {}};
	fixed->outputs.push_back({"invented", neurus::PortDirection::Output, "vec4"});
	RenderGraphRecord fixedRecord;
	fixedRecord.nodes.push_back({.uid = fixed->GetObjectID(), .name = "geometry"});
	problems.clear();
	EXPECT_THROW(neurus::project::FromRecord(fixedRecord, problems, &resources), std::invalid_argument);

	// A custom pass is different: its saved interface is an editable draft.
	// Missing shader declarations must not erase its sockets or their wiring.
	const auto custom = resources.Load<neurus::RenderGraphNodeData>("custom");
	custom->payload = neurus::PassNode{"CustomComputePass", {}};
	custom->inputs.push_back({"draftInput", neurus::PortDirection::Input, "sampler2D", 7});
	custom->outputs.push_back({"draftOutput", neurus::PortDirection::Output, "image2D", 8, 0,
		neurus::GraphOutputTag{neurus::GraphFormat::Rgba16f, neurus::GraphUsage::StorageSampled}});
	RenderGraphRecord draftRecord;
	draftRecord.nodes.push_back({.uid = custom->GetObjectID(), .name = "custom"});
	draftRecord.outputs.push_back({"color", custom->GetObjectID(), "draftOutput"});
	problems.clear();
	const auto draft = neurus::project::FromRecord(draftRecord, problems, &resources);
	ASSERT_TRUE(problems.empty());
	ASSERT_EQ(draft->nodes.size(), 1u);
	ASSERT_EQ(draft->nodes.front()->inputs.size(), 1u);
	ASSERT_EQ(draft->nodes.front()->outputs.size(), 1u);
	EXPECT_EQ(draft->nodes.front()->inputs.front()->data, custom->inputs.front());
	EXPECT_EQ(draft->nodes.front()->outputs.front()->data, custom->outputs.front());
	EXPECT_EQ(neurus::project::ToRecord(*draft), draftRecord);
	neurus::CPUPorts savedInterface;
	savedInterface.kind = "CustomComputePass";
	savedInterface.ports = custom->inputs;
	savedInterface.ports.insert(savedInterface.ports.end(), custom->outputs.begin(), custom->outputs.end());
	neurus::test::FakePortSource catalog;
	catalog.Set("CustomComputePass", savedInterface);
	auto declared = savedInterface;
	declared.ports.front().binding = 9; // New shader declaration disagrees with saved draft binding 7.
	const auto diagnostics = neurus::ValidateCPUGraph(*draft, catalog,
		[&](const neurus::CPUNode&) { return declared; });
	EXPECT_TRUE(HasDiagnostic(diagnostics, "custom", "socket differs from declared input role"));
	EXPECT_EQ(draft->nodes.front()->inputs.front()->data.binding, 7u);
}

TEST(RenderGraphDocument, FixedGeometryContractCannotBeOverriddenBySavedSockets)
{
	const auto ports = neurus::test::MakeRealPortSource();
	const RenderGraphData defaults(ports);
	const auto* geometry = FindNode(defaults, "geometry");
	ASSERT_NE(geometry, nullptr);
	ASSERT_FALSE(geometry->inputs.empty());
	ASSERT_FALSE(geometry->outputs.empty());
	const auto* canonical = defaults.Definition(defaults.NodeUid(*geometry));
	ASSERT_NE(canonical, nullptr);
	const auto restore = [canonical](const auto& edit, bool withShader = false) {
		neurus::ResourceManager pool;
		auto node = pool.Load<neurus::RenderGraphNodeData>("geometry_definition");
		node->payload = neurus::PassNode{"GeometryPass", {}};
		// The default graph is the fixture; only the tested field is tampered.
		node->inputs = canonical->inputs;
		node->outputs = canonical->outputs;
		if (withShader) node->Pass()->shader = pool.Load<TestShader>();
		edit(*node);
		RenderGraphRecord record;
		record.nodes.push_back({.uid = node->GetObjectID(), .name = "geometry_local"});
		std::vector<std::string> problems;
		return neurus::project::FromRecord(record, problems, &pool);
	};

	// Establish that the untampered default fixture itself is accepted.
	ASSERT_NO_THROW(restore([](auto&) {}));
	EXPECT_THROW(restore([](auto& node) {
		node.inputs.push_back({"forgedInput", neurus::PortDirection::Input, "sampler2D", 200});
	}), std::invalid_argument);
	EXPECT_THROW(restore([](auto& node) { node.outputs.front().binding += 1; }), std::invalid_argument);
	EXPECT_THROW(restore([](auto& node) { node.outputs.pop_back(); }), std::invalid_argument);
	EXPECT_THROW(restore([](auto& node) { node.inputs.front().direction = neurus::PortDirection::Output; }), std::invalid_argument);
	EXPECT_THROW(restore([](auto& node) { node.outputs.front().type = "image2D"; }), std::invalid_argument);
	// A descriptor that belongs to the input role is still invalid when stored
	// in the output container, even though its direction field is unchanged.
	EXPECT_THROW(restore([](auto& node) {
		node.outputs.push_back(node.inputs.front());
		node.inputs.erase(node.inputs.begin());
	}), std::invalid_argument);
	// Shader-selected fixed passes can rename existing roles, but may not invent
	// extra descriptor roles or redefine a fixed output's physical tag.
	const auto renamed = restore([](auto& node) {
		node.inputs.front().name = "renamedInput";
		node.outputs.front().name = "renamedOutput";
	}, true);
	ASSERT_NE(renamed, nullptr);
	ASSERT_EQ(renamed->nodes.size(), 1u);
	EXPECT_EQ(renamed->nodes.front()->inputs.front()->name, "renamedInput");
	EXPECT_EQ(renamed->nodes.front()->outputs.front()->name, "renamedOutput");
	const auto* geometryPorts = ports.FindPassPorts("GeometryPass");
	ASSERT_NE(geometryPorts, nullptr);
	auto shaderRoles = *geometryPorts;
	for (auto& port : shaderRoles.ports)
	{
		if (port.name == canonical->inputs.front().name && port.direction == neurus::PortDirection::Input)
			port.name = "renamedInput";
		if (port.name == canonical->outputs.front().name && port.direction == neurus::PortDirection::Output)
			port.name = "renamedOutput";
	}
	const auto effective = neurus::WithShaderPortNames(*geometryPorts, shaderRoles);
	ASSERT_TRUE(effective.problems.empty());
	const auto diagnostics = neurus::ValidateCPUGraph(*renamed, ports,
		[&](const neurus::CPUNode&) { return effective; });
	EXPECT_FALSE(HasDiagnostic(diagnostics, "geometry_local", "socket differs"));
	EXPECT_THROW(restore([](auto& node) {
		node.outputs.push_back({"forgedOutput", neurus::PortDirection::Output, "vec4", 200});
	}, true), std::invalid_argument);
	EXPECT_THROW(restore([](auto& node) {
		node.outputs.front().tag = neurus::GraphOutputTag{
			neurus::GraphFormat::R32Uint, neurus::GraphUsage::ColorSampled};
	}, true), std::invalid_argument);
	// Role equality alone must not make unusable port keys authoritative.
	EXPECT_THROW(restore([](auto& node) { node.inputs.front().name.clear(); }, true), std::invalid_argument);
	EXPECT_THROW(restore([](auto& node) { node.outputs.front().name.clear(); }, true), std::invalid_argument);
	EXPECT_THROW(restore([](auto& node) {
		node.outputs[1].name = node.outputs.front().name;
	}, true), std::invalid_argument);
	const auto* lighting = FindNode(defaults, "lighting");
	ASSERT_NE(lighting, nullptr);
	const auto* lightingDefinition = defaults.Definition(defaults.NodeUid(*lighting));
	ASSERT_NE(lightingDefinition, nullptr);
	ASSERT_GE(lightingDefinition->inputs.size(), 2u);
	const auto duplicateInput = [lightingDefinition] {
		neurus::ResourceManager pool;
		auto node = pool.Load<neurus::RenderGraphNodeData>("lighting_definition");
		node->payload = neurus::PassNode{"LightingPass", {}};
		node->Pass()->shader = pool.Load<TestShader>();
		node->inputs = lightingDefinition->inputs;
		node->outputs = lightingDefinition->outputs;
		node->inputs[1].name = node->inputs.front().name;
		RenderGraphRecord record;
		record.nodes.push_back({.uid = node->GetObjectID(), .name = "lighting_local"});
		std::vector<std::string> problems;
		return neurus::project::FromRecord(record, problems, &pool);
	};
	EXPECT_THROW(duplicateInput(), std::invalid_argument);

	neurus::ResourceManager pool;
	auto mounted = pool.Load<neurus::RenderGraphNodeData>("mounted_geometry");
	mounted->payload = canonical->payload;
	mounted->inputs = canonical->inputs;
	mounted->outputs = canonical->outputs;
	mounted->inputs.push_back({"forgedInput", neurus::PortDirection::Input, "sampler2D", 200});
	RenderGraphData target;
	EXPECT_THROW(target.MountAt(mounted, 0, "geometry_local"), std::invalid_argument);
	EXPECT_TRUE(target.nodes.empty());
	EXPECT_TRUE(target.members.empty());
	EXPECT_FALSE(neurus::RenderGraphData::IsMounted(*mounted));
	// Direct mounting must reject the same malformed keys before taking ownership.
	const auto mountBadKey = [canonical](const auto& edit) {
		neurus::ResourceManager pool;
		auto definition = pool.Load<neurus::RenderGraphNodeData>("mounted_geometry");
		definition->payload = canonical->payload;
		definition->Pass()->shader = pool.Load<TestShader>();
		definition->inputs = canonical->inputs;
		definition->outputs = canonical->outputs;
		edit(*definition);
		RenderGraphData graph;
		EXPECT_THROW(graph.MountAt(definition, 0, "geometry_local"), std::invalid_argument);
		EXPECT_TRUE(graph.nodes.empty());
		EXPECT_TRUE(graph.members.empty());
		EXPECT_FALSE(RenderGraphData::IsMounted(*definition));
	};
	mountBadKey([](auto& node) { node.inputs.front().name.clear(); });
	mountBadKey([](auto& node) { node.outputs.front().name.clear(); });
	mountBadKey([](auto& node) { node.outputs[1].name = node.outputs.front().name; });
	// The same input-key collision on a multi-input built-in is rejected on mount.
	{
		neurus::ResourceManager resources;
		auto definition = resources.Load<neurus::RenderGraphNodeData>("mounted_lighting");
		definition->payload = neurus::PassNode{"LightingPass", {}};
		definition->Pass()->shader = resources.Load<TestShader>();
		definition->inputs = lightingDefinition->inputs;
		definition->outputs = lightingDefinition->outputs;
		definition->inputs[1].name = definition->inputs.front().name;
		RenderGraphData graph;
		EXPECT_THROW(graph.MountAt(definition, 0, "lighting_local"), std::invalid_argument);
		EXPECT_TRUE(graph.nodes.empty());
		EXPECT_TRUE(graph.members.empty());
		EXPECT_FALSE(RenderGraphData::IsMounted(*definition));
	}
}

TEST(RenderGraphDocument, DoubleProducerIsReportedAtLoad)
{
	neurus::ResourceManager resources;
	auto geometryDefinition = resources.Load<neurus::RenderGraphNodeData>("geometry");
	geometryDefinition->payload = neurus::PassNode{"CustomComputePass", {}};
	auto ssaoDefinition = resources.Load<neurus::RenderGraphNodeData>("ssao");
	ssaoDefinition->payload = neurus::PassNode{"CustomComputePass", {}};
	RenderGraphRecord record;

	neurus::project::RenderGraphNodeRecord geometry;
	geometry.uid = geometryDefinition->GetObjectID();
	geometry.name = "geometry";
	geometryDefinition->outputs = {
		{"gPosition", neurus::PortDirection::Output, "vec4", 0, 0, neurus::GraphOutputTag{
			neurus::GraphFormat::Rgba16f, neurus::GraphUsage::ColorSampled}},
		{"gNormal", neurus::PortDirection::Output, "vec4", 0, 1, neurus::GraphOutputTag{
			neurus::GraphFormat::Rgba16f, neurus::GraphUsage::ColorSampled}},
	};
	record.nodes.push_back(geometry);

	neurus::project::RenderGraphNodeRecord ssao;
	ssao.uid = ssaoDefinition->GetObjectID();
	ssao.name = "ssao";
	ssaoDefinition->inputs.push_back({"gPosition", neurus::PortDirection::Input, "sampler2D", 0, 0});
	record.nodes.push_back(ssao);

	record.edges = {
		{geometry.uid, "gPosition", ssao.uid, "gPosition"},
		{geometry.uid, "gNormal", ssao.uid, "gPosition"},
	};

	std::vector<std::string> problems;
	const auto graph = neurus::project::FromRecord(record, problems, &resources);
	EXPECT_EQ(graph->nodes.size(), 0u);
	ASSERT_EQ(problems.size(), 1u);
	EXPECT_NE(problems[0].find("more than one producer"), std::string::npos);
}

TEST(RenderGraphDocument, UnknownPassIsNamed)
{
	const neurus::test::FakePortSource ports = neurus::test::MakeRealPortSource();
	neurus::ResourceManager resources;
	auto definition = resources.Load<neurus::RenderGraphNodeData>("bogus");
	definition->payload = neurus::PassNode{"NopePass", {}};

	RenderGraphRecord record;
	neurus::project::RenderGraphNodeRecord node;
	node.uid = definition->GetObjectID();
	node.name = "bogus";
	record.nodes.push_back(node);

	std::vector<std::string> problems;
	const auto graph = neurus::project::FromRecord(record, problems, &resources);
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

TEST(CPUGraphValidation, ProviderDataOutputsToLightingAreAccepted)
{
	auto ports = neurus::test::MakeRealPortSource();
	RenderGraphData graph(ports);
	const auto diagnostics = neurus::ValidateCPUGraph(graph, ports);
	EXPECT_TRUE(diagnostics.empty());
	auto* lighting = FindNode(graph, "lighting");
	ASSERT_NE(lighting, nullptr);
	for (const char* port : {"U_Irradiance", "U_Prefiltered", "U_LTC1", "U_LTC2",
	                         "LightBuffer", "SunLightBuffer", "SpotLightBuffer", "AreaLightBuffer"})
	{
		SCOPED_TRACE(port);
		const auto* input = lighting->FindInput(port);
		ASSERT_NE(input, nullptr);
		ASSERT_TRUE(input->IsConnected());
		const auto* output = input->incoming.from;
		ASSERT_NE(output, nullptr);
		ASSERT_NE(output->owner->data.Data(), nullptr);
	}
}

TEST(CPUGraphValidation, DataOutputsToPhysicalImageConsumersAreRejected)
{
	neurus::BuiltInRenderData defaults;
	{
		auto graph = defaults.Graph()->Clone();
		auto* environment = FindNode(*graph, "environment");
		auto* mapping = FindNode(*graph, "shadow_intensity");
		ASSERT_NE(environment, nullptr);
		ASSERT_NE(mapping, nullptr);
		auto* input = mapping->FindInput("u_ShadowCube");
		auto* output = environment->FindOutput("irradiance");
		ASSERT_NE(input, nullptr);
		ASSERT_NE(output, nullptr);
		ASSERT_TRUE(graph->Connect(output, input));
		EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(*graph, defaults),
		                          "shadow_intensity", "incompatible shadow light type"));
	}
	{
		auto graph = defaults.Graph()->Clone();
		auto* lut = FindNode(*graph, "area_lut");
		auto* mapping = FindNode(*graph, "shadow_intensity");
		ASSERT_NE(lut, nullptr);
		ASSERT_NE(mapping, nullptr);
		auto* input = mapping->FindInput("u_SunShadowMap");
		auto* output = lut->FindOutput("ltc1");
		ASSERT_NE(input, nullptr);
		ASSERT_NE(output, nullptr);
		ASSERT_TRUE(graph->Connect(output, input));
		EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(*graph, defaults),
		                          "shadow_intensity", "incompatible shadow light type"));
	}
	{
		auto graph = defaults.Graph()->Clone();
		neurus::CPUNode data;
		data.Pass()->kind = "CustomComputePass";
		auto* custom = graph->AddNode("custom", data);
		neurus::ReconcilePassPorts(*graph, *custom,
		                           *defaults.Ports().FindPassPorts(data.Kind()));
		auto* lut = FindNode(*graph, "area_lut");
		ASSERT_NE(lut, nullptr);
		auto* output = lut->FindOutput("ltc1");
		ASSERT_NE(output, nullptr);
		ASSERT_FALSE(custom->inputs.empty());
		ASSERT_TRUE(graph->Connect(output, custom->inputs.front().get()));
		EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(*graph, defaults),
		                          "custom", "custom compute input requires"));
	}
	{
		auto graph = defaults.Graph()->Clone();
		neurus::ResourceManager resources;
		const auto manifest = neurus::ParseNeuralManifest(kNeuralImageManifest);
		auto shader = MakeNeuralShader(resources, manifest);
		auto* neural = graph->AddNode("neural",
			neurus::CPUNode{neurus::PassNode{"NeuralPass", shader}});
		neurus::ReconcilePassPorts(*graph, *neural,
		                           neurus::EffectivePassPorts(neural->data, defaults.Ports()));
		auto* lut = FindNode(*graph, "area_lut");
		ASSERT_NE(lut, nullptr);
		auto* output = lut->FindOutput("ltc1");
		ASSERT_NE(output, nullptr);
		auto* input = neural->FindInput("image");
		ASSERT_NE(input, nullptr);
		ASSERT_TRUE(graph->Connect(output, input));
		EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(*graph, defaults),
		                          "neural", "neural input requires"));
	}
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
	const auto graph = resources.Load<RenderGraphData>(ports);
	graph->nodes[3]->data.Pass()->shader = shader;
	graph->SyncMembers();
	const auto saved = Serialize(neurus::project::ToRecord(*graph));
	const auto record = Deserialize(saved);
	EXPECT_FALSE(nlohmann::ordered_json::parse(saved)["graph"]["nodes"][3].contains("shader"));
	EXPECT_EQ(resources.Get<neurus::RenderGraphNodeData>(record.nodes[3].uid)->Pass()->shader.get(), shader.get());
	EXPECT_FALSE(resources.Get<neurus::RenderGraphNodeData>(record.nodes[0].uid)->Pass()->shader);

	std::vector<std::string> problems;
	const auto restored = neurus::project::FromRecord(record, problems, &resources);
	EXPECT_TRUE(problems.empty());
	ASSERT_EQ(restored->nodes.size(), graph->nodes.size());
	EXPECT_EQ(restored->nodes[3]->data.Pass()->shader.get(), shader.get());
	EXPECT_EQ(restored->nodes[0]->data.Pass()->shader.get(), nullptr);
	EXPECT_EQ(restored->Hash(), graph->Hash());
	EXPECT_EQ(neurus::project::ToRecord(*restored), record);
}

TEST(RenderGraphDocument, MissingWrongTypeAndInvalidShadersSelectDefaults)
{
	const auto ports = neurus::test::MakeRealPortSource();
	neurus::ResourceManager resources;
	const auto invalid = resources.Load<TestShader>();
	const auto wrongType = resources.Load<neurus::UID>();
	const auto graph = resources.Load<RenderGraphData>(ports);
	auto record = neurus::project::ToRecord(*graph);
	EXPECT_NE(invalid->GetObjectID(), wrongType->GetObjectID());
	for (const auto& node : nlohmann::ordered_json::parse(Serialize(record))["graph"]["nodes"])
		EXPECT_FALSE(node.contains("shader"));

	std::vector<std::string> problems;
	const auto restored = neurus::project::FromRecord(Deserialize(Serialize(record)), problems, &resources);
	EXPECT_TRUE(problems.empty());
	ASSERT_EQ(restored->nodes.size(), 11u);
	for (const auto& node : restored->nodes)
		EXPECT_TRUE(!node->data.Pass() || !node->data.Pass()->shader);
	EXPECT_EQ(resources.Get<TestShader>(invalid->GetObjectID()), invalid);
	EXPECT_THROW(neurus::project::FromRecord(record, problems), std::invalid_argument);
}

TEST(RenderGraphDocument, SceneOutputsRoundTripAndExplicitEmptyOutputsStayEmpty)
{
	const auto ports = neurus::test::MakeRealPortSource();
	RenderGraphData graph(ports);
	auto record = neurus::project::ToRecord(graph);
	std::vector<std::string> problems;
	auto restored = neurus::project::FromRecord(Deserialize(Serialize(record)), problems, graph);
	EXPECT_TRUE(problems.empty());
	EXPECT_EQ(restored->sceneOutputs, graph.sceneOutputs);
	record.outputs.clear();
	auto disconnected = neurus::project::FromRecord(Deserialize(Serialize(record)), problems, graph);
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
	const auto shader = resources.Load<TestShader>();
	compose->data.Pass()->shader = shader;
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
	graph.SnapshotNode(*compose);
	const auto record = Deserialize(Serialize(neurus::project::ToRecord(graph)));
	EXPECT_EQ(graph.sceneOutputs.at("color").port, "customOutput");

	std::vector<std::string> problems;
	auto recovered = neurus::project::FromRecord(record, problems, graph);
	ASSERT_TRUE(problems.empty());
	EXPECT_EQ(recovered->sceneOutputs.at("color").port, "customOutput");
	EXPECT_EQ(FindNode(*recovered, "compose")->inputs.front()->name, "customInput");
	auto* fxaa = FindNode(*recovered, "fxaa");
	ASSERT_TRUE(fxaa->inputs.front()->incoming.from);
	EXPECT_EQ(fxaa->inputs.front()->incoming.from->name, "customOutput");
	EXPECT_EQ(FindNode(*recovered, "compose")->data.Pass()->shader.get(), shader.get());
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
	const auto restored = neurus::project::FromRecord(Deserialize(Serialize(neurus::project::ToRecord(graph))), problems, graph);
	ASSERT_TRUE(problems.empty());
	EXPECT_EQ(restored->selections.GetSelectedList(), graph.selections.GetSelectedList());
	EXPECT_EQ(restored->selections.GetActiveObject(), "compose");
	EXPECT_EQ(restored->Hash(), hash);
}

TEST(RenderGraphDocument, NodeUidAndSelectionOrderRoundTrip)
{
	const auto ports = neurus::test::MakeRealPortSource();
	neurus::ResourceManager resources;
	const auto graph = resources.Load<RenderGraphData>(ports);
	const auto shader = resources.Load<TestShader>();
	FindNode(*graph, "compose")->data.Pass()->shader = shader;
	graph->SyncMembers();
	// Deliberately select in neither membership nor edge order; active is not last.
	graph->selections.RestoreState({"fxaa", "geometry", "compose"}, "geometry");
	const auto original = neurus::project::ToRecord(*graph);
	const auto document = nlohmann::ordered_json::parse(Serialize(original));
	const auto& saved = document.at("graph");

	ASSERT_EQ(original.nodes.size(), graph->nodes.size());
	EXPECT_EQ(original.nodes.front().name, "geometry");
	EXPECT_EQ(original.selectedNodes,
	          (std::vector<int>{graph->NodeUid(*FindNode(*graph, "fxaa")),
	                            graph->NodeUid(*FindNode(*graph, "geometry")),
	                            graph->NodeUid(*FindNode(*graph, "compose"))}));
	EXPECT_EQ(original.activeNode, graph->NodeUid(*FindNode(*graph, "geometry")));
	// Node definitions must be independently pooled UID resources, not merely
	// inline graph entries. A graph can then leave a node in the pool unmounted.
	EXPECT_GE(resources.Size(), graph->nodes.size() + 2u); // graph + shader + member nodes
	for (const auto& node : saved.at("nodes"))
	{
		const auto uid = node.value("uid", nlohmann::ordered_json{});
		EXPECT_TRUE(uid.is_number_integer()) << node.dump();
		if (uid.is_number_integer())
			EXPECT_NE(resources.Get(uid.get<int>()), nullptr);
	}
	for (const auto& edge : saved.at("edges"))
	{
		EXPECT_TRUE(edge.at("from").is_number_integer()) << edge.dump();
		EXPECT_TRUE(edge.at("to").is_number_integer()) << edge.dump();
	}
	for (const auto& output : saved.at("outputs"))
		EXPECT_TRUE(output.at("node").is_number_integer()) << output.dump();
	for (const auto& selected : saved.at("selectedNodes"))
		EXPECT_TRUE(selected.is_number_integer()) << selected.dump();
	EXPECT_TRUE(saved.at("activeNode").is_number_integer());

	const auto roundTrip = Deserialize(Serialize(original));
	std::vector<std::string> problems;
	const auto restored = neurus::project::FromRecord(roundTrip, problems, &resources);
	ASSERT_TRUE(problems.empty());
	ASSERT_NE(restored, nullptr);
	EXPECT_EQ(neurus::project::ToRecord(*restored), original);
	EXPECT_EQ(restored->selections.GetSelectedList(), graph->selections.GetSelectedList());
	EXPECT_EQ(restored->selections.GetActiveObject(), "geometry");
	EXPECT_EQ(restored->sceneOutputs, graph->sceneOutputs);
	EXPECT_EQ(FindNode(*restored, "compose")->data.Pass()->shader.get(), shader.get());

	const auto before = neurus::project::ToRecord(*graph);
	const auto clone = graph->Clone();
	ASSERT_NE(clone, nullptr);
	FindNode(*clone, "geometry")->data.alias = "Independent clone";
	FindNode(*clone, "geometry")->data.x += 50.0f;
	clone->selections.RestoreState({"compose"}, "compose");
	clone->sceneOutputs["color"] = {"compose", "outputComposed"};
	EXPECT_EQ(neurus::project::ToRecord(*graph), before);
	EXPECT_NE(neurus::project::ToRecord(*clone), before);
}

TEST(RenderGraphDocument, StandaloneNodeRemainsOutsideGraphUntilMounted)
{
	neurus::ResourceManager resources;
	const auto standalone = resources.Load<neurus::RenderGraphNodeData>("standalone");
	standalone->payload = neurus::DataNode{"Camera"};
	standalone->outputs.push_back({"camera", neurus::PortDirection::Output, "CameraUBO", 0, 0,
		neurus::GraphOutputTag{neurus::GraphFormat::None, neurus::GraphUsage::Logical}});
	const auto graph = resources.Load<RenderGraphData>();
	EXPECT_TRUE(graph->nodes.empty());
	EXPECT_TRUE(graph->members.empty());
	ASSERT_NE(resources.Get<neurus::RenderGraphNodeData>(standalone->GetObjectID()), nullptr);
	ASSERT_NE(graph->Mount(standalone), nullptr);
	ASSERT_EQ(graph->members.size(), 1u);
	EXPECT_EQ(graph->members.front().id(), standalone->GetObjectID());
	EXPECT_THROW(RenderGraphData{}.Mount(standalone), std::invalid_argument);
	const auto record = Deserialize(Serialize(neurus::project::ToRecord(*graph)));
	EXPECT_EQ(record.nodes.front().uid, standalone->GetObjectID());
}

TEST(RenderGraphDocument, NodeResourceLabelIsRegisteredIndependentlyOfGraphLocalName)
{
	neurus::ResourceManager resources;
	auto definition = resources.Load<neurus::RenderGraphNodeData>("resource_label");
	definition->payload = neurus::PassNode{"CustomComputePass", {}};
	const int uid = definition->GetObjectID();
	EXPECT_EQ(resources.RegisteredName(uid), "resource_label");
	RenderGraphData graph;
	graph.MountAt(definition, 0, "graph_local_name");
	EXPECT_EQ(graph.nodes.front()->name, "graph_local_name");
	EXPECT_EQ(definition->name, "resource_label");
	EXPECT_EQ(resources.RegisteredName(uid), "resource_label");
}

TEST(RenderGraphDocument, MountAtPreservesMembershipAndUidOrder)
{
	neurus::ResourceManager resources;
	auto first = resources.Load<neurus::RenderGraphNodeData>("first");
	auto middle = resources.Load<neurus::RenderGraphNodeData>("middle");
	auto last = resources.Load<neurus::RenderGraphNodeData>("last");
	for (const auto& definition : {first, middle, last})
	{
		definition->payload = neurus::DataNode{"Camera"};
		definition->outputs.push_back({"camera", neurus::PortDirection::Output, "CameraUBO", 0, 0,
			neurus::GraphOutputTag{neurus::GraphFormat::None, neurus::GraphUsage::Logical}});
	}
	RenderGraphData graph;
	graph.Mount(first);
	graph.Mount(last);
	EXPECT_THROW(graph.MountAt(middle, 3), std::out_of_range);
	ASSERT_EQ(graph.nodes.size(), 2u);
	ASSERT_EQ(graph.members.size(), 2u);
	graph.MountAt(middle, 1);
	ASSERT_EQ(graph.nodes.size(), 3u);
	ASSERT_EQ(graph.members.size(), 3u);
	for (size_t i = 0; i < graph.nodes.size(); ++i)
		EXPECT_EQ(graph.NodeUid(*graph.nodes[i]), graph.members[i].id());
	EXPECT_EQ(graph.NodeUid(*graph.nodes[1]), middle->GetObjectID());
	EXPECT_EQ(neurus::project::ToRecord(graph).nodes[1].uid, middle->GetObjectID());
}

TEST(RenderGraphDocument, RestoreGraphRemapsOverlappingSourceUidsWithoutPublishingInvalidEndpoints)
{
	neurus::ResourceManager destination;
	const auto filler = destination.Load<neurus::UID>();
	const auto consumer = destination.Load<neurus::RenderGraphNodeData>("consumer");
	const auto producer = destination.Load<neurus::RenderGraphNodeData>("producer");
	producer->payload = neurus::DataNode{"Camera"};
	producer->outputs.push_back({"camera", neurus::PortDirection::Output, "CameraUBO", 0, 0,
		neurus::GraphOutputTag{neurus::GraphFormat::None, neurus::GraphUsage::Logical}});
	consumer->payload = neurus::PassNode{"CustomComputePass", {}};
	consumer->inputs.push_back({"camera", neurus::PortDirection::Input, "CameraUBO"});
	ASSERT_EQ(filler->GetObjectID(), 1);
	ASSERT_EQ(consumer->GetObjectID(), 2);
	ASSERT_EQ(producer->GetObjectID(), 3);

	class SourceLookup final : public neurus::IResourceResolver
	{
	public:
		std::shared_ptr<neurus::UID> Get(int uid) const override
		{
			if (uid == 1) return producer;
			if (uid == 2) return consumer;
			return {};
		}
		std::shared_ptr<neurus::RenderGraphNodeData> producer, consumer;
	} source;
	source.producer = producer;
	source.consumer = consumer;
	RenderGraphRecord record;
	record.nodes = {{.uid = 1, .name = "source"}, {.uid = 2, .name = "sink"}};
	record.edges = {{1, "camera", 2, "camera"}};
	record.outputs = {{"camera", 1, "camera"}};
	record.selectedNodes = {2, 1};
	record.activeNode = 0;
	RenderGraphData graph;
	ASSERT_TRUE(neurus::project::RestoreGraph(graph, Deserialize(Serialize(record)), source));
	ASSERT_EQ(graph.nodes.size(), 2u);
	EXPECT_EQ(graph.NodeUid(*graph.nodes[0]), producer->GetObjectID());
	EXPECT_EQ(graph.NodeUid(*graph.nodes[1]), consumer->GetObjectID());
	EXPECT_EQ(graph.FindNode("sink")->FindInput("camera")->incoming.from->owner->name, "source");
	EXPECT_EQ(graph.selections.GetSelectedList(), (std::vector<std::string>{"sink", "source"}));
	EXPECT_TRUE(graph.selections.GetActiveObject().empty());
	const auto before = neurus::project::ToRecord(graph);

	// Source UID 3 is not a member, despite colliding with the producer's
	// destination UID. Neither the edge nor the prior graph may be published.
	record.edges[0].from = 3;
	EXPECT_FALSE(neurus::project::RestoreGraph(graph, record, source));
	EXPECT_EQ(neurus::project::ToRecord(graph), before);
	record.edges[0].from = 1;
	record.outputs[0].node = 3;
	EXPECT_FALSE(neurus::project::RestoreGraph(graph, record, source));
	EXPECT_EQ(neurus::project::ToRecord(graph), before);
	record.outputs[0].node = 1;
	record.selectedNodes = {2, 3};
	EXPECT_FALSE(neurus::project::RestoreGraph(graph, record, source));
	EXPECT_EQ(neurus::project::ToRecord(graph), before);
	record.selectedNodes = {2, 1};
	record.activeNode = 3;
	EXPECT_FALSE(neurus::project::RestoreGraph(graph, record, source));
	EXPECT_EQ(neurus::project::ToRecord(graph), before);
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
	graph->AssignLocalUid(*custom);
	graph->SnapshotNode(*custom);
	EXPECT_FALSE(graph->ActiveNodes().contains("custom"));
	EXPECT_TRUE(neurus::ValidateCPUGraph(*graph, defaults).empty());
	ASSERT_TRUE(graph->Connect(FindNode(*graph, "fxaa")->outputs.front().get(), custom->inputs.front().get()));
	graph->sceneOutputs["color"] = {"custom", "outputImage"};
	EXPECT_TRUE(neurus::ValidateCPUGraph(*graph, defaults).empty());
	const auto record = Deserialize(Serialize(neurus::project::ToRecord(*graph)));
	std::vector<std::string> problems;
	const auto restored = neurus::project::FromRecord(record, problems, *graph);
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
	graph->AssignLocalUid(*custom);
	graph->SnapshotNode(*custom);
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
	graph->AssignLocalUid(*custom);
	graph->SnapshotNode(*custom);
	auto record = Deserialize(Serialize(neurus::project::ToRecord(*graph)));
	std::vector<std::string> problems;
	const auto restored = neurus::project::FromRecord(record, problems, *graph);
	ASSERT_TRUE(problems.empty());
	EXPECT_EQ(FindNode(*restored, "custom")->data.Pass()->shader.get(), shader.get());
	record.nodes.back().uid = 2147483647;
	EXPECT_THROW(neurus::project::FromRecord(record, problems, *graph), std::invalid_argument);
}


TEST(RenderGraphDocument, EmissionConnectionsAndFormatsRoundTrip)
{
	const auto ports = neurus::test::MakeRealPortSource();
	const RenderGraphData graph(ports);
	const auto record = Deserialize(Serialize(neurus::project::ToRecord(graph)));
	std::vector<std::string> problems;
	const auto restored = neurus::project::FromRecord(record, problems, graph);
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

TEST(RenderGraphDocument, NeuralPassManifestRoundTripsSocketsAndTags)
{
	neurus::BuiltInRenderData defaults;
	neurus::ResourceManager resources;
	const auto manifest = neurus::ParseNeuralManifest(R"({
		"inputs": [
			{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"},
			{"kind": "image", "name": "ids", "type": "usampler2D", "model_dtype": "int32",
			 "storage_dtype": "uint32", "shape": ["H", "W", 1], "format": "r32uint",
			 "usage": "storage_sampled"}
		],
		"outputs": [
			{"kind": "image", "name": "outputImage", "type": "image2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"},
			{"kind": "image", "name": "counts", "type": "image2D", "model_dtype": "int32",
			 "storage_dtype": "uint32", "shape": ["H", "W", 1], "format": "r32uint",
			 "usage": "storage_sampled"}
		]
	})");
	auto shader = MakeNeuralShader(resources, manifest);
	auto graph = defaults.Graph()->Clone();
	auto* neural = graph->AddNode("neural",
		neurus::CPUNode{neurus::PassNode{"NeuralPass", shader}});
	neurus::ReconcilePassPorts(*graph, *neural,
	                           neurus::EffectivePassPorts(neural->data, defaults.Ports()));
	auto* fxaa = FindNode(*graph, "fxaa");
	auto* geometry = FindNode(*graph, "geometry");
	ASSERT_NE(fxaa, nullptr);
	ASSERT_NE(geometry, nullptr);
	ASSERT_TRUE(graph->Connect(fxaa->FindOutput("outputFXAA"), neural->FindInput("image")));
	ASSERT_TRUE(graph->Connect(geometry->FindOutput("gObjectID"), neural->FindInput("ids")));
	graph->sceneOutputs["color"] = {"neural", "outputImage"};
	graph->AssignLocalUid(*neural);
	graph->SnapshotNode(*neural);
	ASSERT_TRUE(neurus::ValidateCPUGraph(*graph, defaults).empty());

	const auto record = Deserialize(Serialize(neurus::project::ToRecord(*graph)));
	std::vector<std::string> problems;
	const auto restored = neurus::project::FromRecord(record, problems, *graph);
	ASSERT_TRUE(problems.empty());
	EXPECT_EQ(neurus::project::ToRecord(*restored), record);
	EXPECT_EQ(restored->Hash(), graph->Hash());
	EXPECT_TRUE(neurus::ValidateCPUGraph(*restored, defaults).empty());
	const auto* restoredNeural = FindNode(*restored, "neural");
	ASSERT_NE(restoredNeural, nullptr);
	ASSERT_EQ(restoredNeural->inputs.size(), 2u);
	ASSERT_EQ(restoredNeural->outputs.size(), 2u);
	EXPECT_EQ(restoredNeural->inputs[1]->name, "ids");
	EXPECT_EQ(restoredNeural->inputs[1]->data.type, "usampler2D");
	EXPECT_EQ(restoredNeural->outputs[1]->name, "counts");
	EXPECT_EQ(restoredNeural->outputs[1]->data.tag->format, neurus::GraphFormat::R32Uint);
	EXPECT_EQ(restoredNeural->data.Pass()->shader.get(), shader.get());
}

TEST(RenderGraphDocument, NeuralPassReconciliationPreservesConnectedObsoleteSockets)
{
	neurus::BuiltInRenderData defaults;
	neurus::ResourceManager resources;
	const auto initialManifest = neurus::ParseNeuralManifest(kNeuralImageManifest);
	auto shader = MakeNeuralShader(resources, initialManifest);
	auto graph = defaults.Graph()->Clone();
	auto* neural = graph->AddNode("neural",
		neurus::CPUNode{neurus::PassNode{"NeuralPass", shader}});
	neurus::ReconcilePassPorts(*graph, *neural,
	                           neurus::EffectivePassPorts(neural->data, defaults.Ports()));
	auto* fxaa = FindNode(*graph, "fxaa");
	ASSERT_NE(fxaa, nullptr);
	ASSERT_TRUE(graph->Connect(fxaa->FindOutput("outputFXAA"), neural->FindInput("image")));
	graph->sceneOutputs["color"] = {"neural", "outputImage"};
	neural->data.outputAliases["outputImage"] = "Result";
	ASSERT_TRUE(neurus::ValidateCPUGraph(*graph, defaults).empty());

	const auto expandedManifest = neurus::ParseNeuralManifest(R"({
		"inputs": [
			{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"},
			{"kind": "image", "name": "mask", "type": "sampler2D", "model_dtype": "float16",
			 "storage_dtype": "uint8", "shape": ["H", "W", 4], "format": "rgba8unorm",
			 "usage": "storage_sampled"}
		],
		"outputs": [
			{"kind": "image", "name": "outputImage", "type": "image2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"},
			{"kind": "image", "name": "extraOut", "type": "image2D", "model_dtype": "float16",
			 "storage_dtype": "uint8", "shape": ["H", "W", 4], "format": "rgba8unorm",
			 "usage": "storage_sampled"}
		]
	})");
	shader->SetCompiledProgram("class NeuralPass:\n    pass\n", expandedManifest);
	neurus::ReconcilePassPorts(*graph, *neural,
	                           neurus::EffectivePassPorts(neural->data, defaults.Ports()));
	ASSERT_EQ(neural->inputs.size(), 2u);
	ASSERT_EQ(neural->outputs.size(), 2u);
	EXPECT_NE(neural->FindInput("mask"), nullptr);
	EXPECT_NE(neural->FindOutput("extraOut"), nullptr);
	auto* geometry = FindNode(*graph, "geometry");
	ASSERT_NE(geometry, nullptr);
	ASSERT_TRUE(graph->Connect(geometry->FindOutput("gMetallicRoughness"), neural->FindInput("mask")));
	ASSERT_TRUE(neurus::ValidateCPUGraph(*graph, defaults).empty());

	// Dropping an unconnected output removes it, while a selected obsolete
	// output stays wired as a diagnostic until the manifest is restored.
	const auto replacedManifest = neurus::ParseNeuralManifest(R"({
		"inputs": [
			{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"}
		],
		"outputs": [
			{"kind": "image", "name": "nextOut", "type": "image2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"}
		]
	})");
	shader->SetCompiledProgram("class NeuralPass:\n    pass\n", replacedManifest);
	neurus::ReconcilePassPorts(*graph, *neural,
	                           neurus::EffectivePassPorts(neural->data, defaults.Ports()));
	EXPECT_NE(neural->FindOutput("outputImage"), nullptr);
	EXPECT_EQ(neural->FindOutput("extraOut"), nullptr);
	EXPECT_NE(neural->FindOutput("nextOut"), nullptr);
	EXPECT_NE(neural->FindInput("mask"), nullptr);
	EXPECT_TRUE(neural->FindInput("mask")->IsConnected());
	EXPECT_TRUE(neural->FindOutput("outputImage")->targets.empty());
	EXPECT_EQ(graph->sceneOutputs.at("color").node, "neural");
	EXPECT_EQ(graph->sceneOutputs.at("color").port, "outputImage");
	const auto diagnostics = neurus::ValidateCPUGraph(*graph, defaults);
	EXPECT_TRUE(HasDiagnostic(diagnostics, "neural", "outputImage", "no longer declared"));
	EXPECT_TRUE(HasDiagnostic(diagnostics, "neural", "mask", "no longer declared"));

	// Restoring the previous manifest restores names, aliases and validity.
	shader->SetCompiledProgram("class NeuralPass:\n    pass\n", expandedManifest);
	neurus::ReconcilePassPorts(*graph, *neural,
	                           neurus::EffectivePassPorts(neural->data, defaults.Ports()));
	EXPECT_NE(neural->FindOutput("outputImage"), nullptr);
	EXPECT_NE(neural->FindOutput("extraOut"), nullptr);
	EXPECT_EQ(neural->FindOutput("nextOut"), nullptr);
	EXPECT_EQ(neural->data.outputAliases.at("outputImage"), "Result");
	EXPECT_TRUE(neurus::ValidateCPUGraph(*graph, defaults).empty());
}

TEST(RenderGraphDocument, NeuralPassTamperedSocketRejectedByRecordValidation)
{
	neurus::ResourceManager resources;
	const auto manifest = neurus::ParseNeuralManifest(kNeuralImageManifest);
	auto shader = MakeNeuralShader(resources, manifest);
	const auto ports = neurus::NeuralPassPorts(manifest);
	auto definition = resources.Load<neurus::RenderGraphNodeData>("neural");
	definition->payload = neurus::PassNode{"NeuralPass", shader};
	definition->inputs = ports.Inputs();
	definition->outputs = ports.Outputs();
	RenderGraphRecord record;
	record.nodes.push_back({.uid = definition->GetObjectID(), .name = "neural"});
	std::vector<std::string> problems;
	auto restored = neurus::project::FromRecord(record, problems, &resources);
	EXPECT_TRUE(problems.empty());
	ASSERT_NE(restored, nullptr);

	const auto validInputs = definition->inputs;
	const auto validOutputs = definition->outputs;
	const auto validPayload = definition->payload;
	definition->inputs[0].type = "usampler2D";
	EXPECT_THROW(neurus::project::FromRecord(record, problems, &resources), std::invalid_argument);
	definition->inputs = validInputs;
	definition->inputs[0].binding = 7;
	EXPECT_THROW(neurus::project::FromRecord(record, problems, &resources), std::invalid_argument);
	definition->inputs = validInputs;
	definition->outputs[0].tag->usage = neurus::GraphUsage::ColorSampled;
	EXPECT_THROW(neurus::project::FromRecord(record, problems, &resources), std::invalid_argument);
	definition->outputs = validOutputs;
	definition->payload = neurus::PassNode{"NeuralPass", {}};
	EXPECT_THROW(neurus::project::FromRecord(record, problems, &resources), std::invalid_argument);
	definition->payload = validPayload;
	EXPECT_NO_THROW(neurus::project::FromRecord(record, problems, &resources));
}

TEST(RenderGraphDocument, NeuralPassSavedObsoleteSocketIsDiagnosedOnRestore)
{
	neurus::ResourceManager resources;
	const auto manifest = neurus::ParseNeuralManifest(kNeuralImageManifest);
	auto shader = MakeNeuralShader(resources, manifest);
	const auto ports = neurus::NeuralPassPorts(manifest);
	auto definition = resources.Load<neurus::RenderGraphNodeData>("neural");
	definition->payload = neurus::PassNode{"NeuralPass", shader};
	definition->inputs = ports.Inputs();
	definition->outputs = ports.Outputs();
	definition->outputs.push_back({"obsolete", neurus::PortDirection::Output, "image2D", 0, 0,
		neurus::GraphOutputTag{neurus::GraphFormat::Rgba16f,
		                       neurus::GraphUsage::StorageSampled,
		                       neurus::GraphExtent::Render,
		                       neurus::GraphLayers::Single}});
	RenderGraphRecord record;
	record.nodes.push_back({.uid = definition->GetObjectID(), .name = "neural"});
	RenderGraphData target;
	auto& log = neurus::LogBuffer::instance();
	const auto first = log.HeadSeq() + 1;
	EXPECT_TRUE(neurus::project::RestoreGraph(target, record, resources));
	bool diagnosed = false;
	for (auto seq = first; seq <= log.HeadSeq(); ++seq)
	{
		neurus::LogEntry entry{};
		if (log.BySeq(seq, entry) && entry.level == neurus::LogLevel::Error
		    && entry.message.find("saved socket 'obsolete' differs from the shader declaration")
		           != std::string::npos)
			diagnosed = true;
	}
	EXPECT_TRUE(diagnosed);
}

TEST(RenderGraphDocument, NeuralPassCamerasAndStorageBuffersAreRequiredAndTyped)
{
	neurus::BuiltInRenderData defaults;
	neurus::ResourceManager resources;
	const auto manifest = neurus::ParseNeuralManifest(R"({
		"inputs": [
			{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"},
			{"kind": "camera", "name": "camera", "type": "CameraUBO"},
			{"kind": "camera", "name": "camera2", "type": "CameraUBO"},
			{"kind": "buffer", "name": "lights", "type": "StorageBuffer", "dtype": "float32",
			 "shape": ["N", 12]},
			{"kind": "buffer", "name": "suns", "type": "StorageBuffer", "dtype": "float32",
			 "shape": ["N", 16]}
		],
		"outputs": [
			{"kind": "image", "name": "outputImage", "type": "image2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"}
		]
	})");
	auto shader = MakeNeuralShader(resources, manifest);
	auto graph = defaults.Graph()->Clone();
	auto* neural = graph->AddNode("neural",
		neurus::CPUNode{neurus::PassNode{"NeuralPass", shader}});
	neurus::ReconcilePassPorts(*graph, *neural,
	                           neurus::EffectivePassPorts(neural->data, defaults.Ports()));
	graph->sceneOutputs["color"] = {"neural", "outputImage"};
	auto* cameraInput = neural->FindInput("camera");
	auto* camera2Input = neural->FindInput("camera2");
	ASSERT_NE(cameraInput, nullptr);
	ASSERT_NE(camera2Input, nullptr);
	EXPECT_FALSE(cameraInput->data.optional);
	EXPECT_FALSE(camera2Input->data.optional);

	const auto missing = neurus::ValidateCPUGraph(*graph, defaults);
	EXPECT_TRUE(HasDiagnostic(missing, "neural", "camera", "not connected"));
	EXPECT_TRUE(HasDiagnostic(missing, "neural", "camera2", "not connected"));
	EXPECT_TRUE(HasDiagnostic(missing, "neural", "lights", "not connected"));
	EXPECT_TRUE(HasDiagnostic(missing, "neural", "suns", "not connected"));

	auto* camera = FindNode(*graph, "camera");
	auto* fxaa = FindNode(*graph, "fxaa");
	auto* lightingData = FindNode(*graph, "lighting_data");
	ASSERT_NE(camera, nullptr);
	ASSERT_NE(fxaa, nullptr);
	ASSERT_NE(lightingData, nullptr);
	ASSERT_TRUE(graph->Connect(fxaa->FindOutput("outputFXAA"), neural->FindInput("image")));
	ASSERT_TRUE(graph->Connect(camera->FindOutput("camera"), cameraInput));
	ASSERT_TRUE(graph->Connect(camera->FindOutput("camera"), camera2Input));
	ASSERT_TRUE(graph->Connect(lightingData->FindOutput("pointLights"), neural->FindInput("lights")));
	ASSERT_TRUE(graph->Connect(lightingData->FindOutput("sunLights"), neural->FindInput("suns")));
	EXPECT_TRUE(neurus::ValidateCPUGraph(*graph, defaults).empty());

	graph->Disconnect(camera2Input->incoming.from, camera2Input);
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(*graph, defaults),
	                          "neural", "camera2", "not connected"));
	ASSERT_TRUE(graph->Connect(fxaa->FindOutput("outputFXAA"), camera2Input));
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(*graph, defaults),
	                          "neural", "camera2", "CameraUBO input requires"));
	graph->Disconnect(fxaa->FindOutput("outputFXAA"), camera2Input);
	ASSERT_TRUE(graph->Connect(camera->FindOutput("camera"), camera2Input));

	auto* sunsInput = neural->FindInput("suns");
	ASSERT_NE(sunsInput, nullptr);
	graph->Disconnect(sunsInput->incoming.from, sunsInput);
	ASSERT_TRUE(graph->Connect(fxaa->FindOutput("outputFXAA"), sunsInput));
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(*graph, defaults),
	                          "neural", "suns", "data node buffer output"));
	graph->Disconnect(fxaa->FindOutput("outputFXAA"), sunsInput);
	ASSERT_TRUE(graph->Connect(lightingData->FindOutput("sunLights"), sunsInput));
	EXPECT_TRUE(neurus::ValidateCPUGraph(*graph, defaults).empty());
}

TEST(RenderGraphDocument, RejectsMissingOrUnsupportedVersions)
{
	const auto ports = neurus::test::MakeRealPortSource();
	auto record = neurus::project::ToRecord(RenderGraphData(ports));
	auto document = nlohmann::ordered_json::parse(Serialize(record));
	document["graph"].erase("version");
	EXPECT_THROW(Deserialize(document.dump()), cereal::Exception);
	neurus::ResourceManager pool;
	for (const auto version : {1u, 2u, 3u, 5u})
	{
		record.version = version;
		std::vector<std::string> problems;
		EXPECT_THROW(neurus::project::FromRecord(Deserialize(Serialize(record)), problems), std::invalid_argument);
		RenderGraphData target;
		EXPECT_THROW(neurus::project::RestoreGraph(target, record, pool), std::invalid_argument);
		EXPECT_TRUE(target.nodes.empty());
	}
}

TEST(RenderGraphDocument, CameraNodesRejectShaderAssignmentsInSavedDocuments)
{
	neurus::ResourceManager resources;
	auto camera = resources.Load<neurus::RenderGraphNodeData>("camera");
	camera->payload = neurus::DataNode{"Camera"};
	camera->outputs.push_back({"camera", neurus::PortDirection::Output, "CameraUBO", 0, 0,
		neurus::GraphOutputTag{neurus::GraphFormat::None, neurus::GraphUsage::Logical}});
	// A data node has no shader slot in its authoritative resource payload.
	RenderGraphData graph;
	graph.Mount(camera);
	auto document = nlohmann::ordered_json::parse(Serialize(neurus::project::ToRecord(graph)));
	EXPECT_FALSE(document["graph"]["nodes"][0].contains("shader"));
	EXPECT_FALSE(document["graph"]["nodes"][0].contains("data"));
	EXPECT_FALSE(document["graph"]["nodes"][0].contains("pass"));
	EXPECT_EQ(camera->Data()->kind, "Camera");
}

TEST(RenderGraphDocument, CameraDataRoundTripsWithoutReconnectingDrafts)
{
	const auto ports = neurus::test::MakeRealPortSource();
	const RenderGraphData original(ports);
	auto record = neurus::project::ToRecord(original);
	std::erase_if(record.edges, [&](const auto& edge) { return edge.from == record.nodes.back().uid; });
	std::vector<std::string> problems;
	const auto graph = neurus::project::FromRecord(Deserialize(Serialize(record)), problems, original);
	ASSERT_TRUE(problems.empty());
	ASSERT_NE(FindNode(*graph, "camera")->data.Data(), nullptr);
	EXPECT_EQ(FindNode(*graph, "camera")->data.Pass(), nullptr);
	EXPECT_FALSE(FindNode(*graph, "geometry")->FindInput("camera")->IsConnected());
	const auto current = neurus::project::ToRecord(*graph);
	EXPECT_EQ(current.version, 4u);
	EXPECT_EQ(original.Definition(current.nodes.back().uid)->Data()->kind, "Camera");
	const auto json = nlohmann::ordered_json::parse(Serialize(current));
	EXPECT_FALSE(json["graph"]["nodes"].back().contains("data"));
	EXPECT_FALSE(json["graph"]["nodes"].back().contains("pass"));
	EXPECT_FALSE(json["graph"]["nodes"].back().contains("shader"));
	EXPECT_EQ(Deserialize(json.dump()), current);
}

TEST(RenderGraphDocument, RejectsUnknownOrAmbiguousDataPayloads)
{
	neurus::ResourceManager pool;
	auto node = pool.Load<neurus::RenderGraphNodeData>("resource");
	node->payload = neurus::DataNode{"Camera"};
	RenderGraphRecord record;
	record.nodes.push_back({.uid = node->GetObjectID(), .name = "resource"});
	auto document = nlohmann::ordered_json::parse(Serialize(record));
	EXPECT_FALSE(document["graph"]["nodes"][0].contains("data"));
	EXPECT_FALSE(document["graph"]["nodes"][0].contains("pass"));
	EXPECT_FALSE(document["graph"]["nodes"][0].contains("shader"));
	std::vector<std::string> problems;
	EXPECT_THROW(neurus::project::FromRecord({.nodes = {{.uid = 2147483647, .name = "resource"}}},
	                                       problems, &pool), std::invalid_argument);
}

TEST(RenderGraphDocument, StandaloneCameraRecordRestoresDataWithoutConnections)
{
	neurus::ResourceManager pool;
	const auto ports = neurus::test::MakeRealPortSource();
	const RenderGraphData graph(ports);
	auto definition = pool.Load<neurus::RenderGraphNodeData>("camera");
	definition->payload = graph.Definition(graph.NodeUid(*FindNode(graph, "camera")))->payload;
	definition->inputs = graph.Definition(graph.NodeUid(*FindNode(graph, "camera")))->inputs;
	definition->outputs = graph.Definition(graph.NodeUid(*FindNode(graph, "camera")))->outputs;
	auto current = neurus::project::ToRecord(*FindNode(graph, "camera"), definition->GetObjectID());
	current.name = "saved_camera";
	current.x = 31.0f;
	current.y = 72.0f;
	current.alias = "Saved camera";
	const auto restored = neurus::project::FromRecord(current, pool);
	ASSERT_NE(restored->data.Data(), nullptr);
	EXPECT_EQ(restored->data.Pass(), nullptr);
	EXPECT_EQ(restored->data.Kind(), "Camera");
	EXPECT_TRUE(restored->inputs.empty());
	ASSERT_EQ(restored->outputs.size(), 1u);
	EXPECT_EQ(restored->outputs.front()->data.type, "CameraUBO");
	EXPECT_TRUE(restored->outputs.front()->targets.empty());
	EXPECT_EQ(neurus::project::ToRecord(*restored, definition->GetObjectID()), current);
	current.uid = 2147483647;
	EXPECT_THROW(neurus::project::FromRecord(current, pool), std::invalid_argument);
}
