/**
 * @file test_graph_uploader.cpp
 * @brief The upload service maps a document onto the runtime graph.
 */

#include <gtest/gtest.h>
#include "shader/ComputeShader.hpp"
#include "shader/ShaderLibrary.hpp"
#include "shader/ShaderParser.hpp"

#include "shared/TestVulkanShared.hpp"

#include "render/RenderCache.hpp"
#include "render/UploadManager.hpp"
#include "render/passes/NeuralPass.hpp"
#include "render/render_graph/GraphUploader.hpp"
#include "render/render_graph/PassFactory.hpp"
#include "render/render_graph/RenderGraph.hpp"
#include "render_api/RenderRequests.hpp"

#include "asset/ResourceManager.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/CPUPorts.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/NeuralShader.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

neurus::RenderGraphData::NodeType* FindNode(neurus::RenderGraphData& graph,
                                            const std::string& name)
{
	for (const auto& node : graph.nodes)
	{
		if (node->name == name)
			return node.get();
	}
	return nullptr;
}

bool HasError(const std::vector<neurus::GraphDiagnostic>& errors,
              const std::string& node, const std::string& fragment)
{
	return std::any_of(errors.begin(), errors.end(),
		[&](const neurus::GraphDiagnostic& error)
		{
			return error.node == node
			    && error.message.find(fragment) != std::string::npos;
		});
}

bool HasCPUError(const std::vector<neurus::CPUGraphDiagnostic>& errors,
                 const std::string& node, const std::string& fragment)
{
	return std::any_of(errors.begin(), errors.end(),
		[&](const neurus::CPUGraphDiagnostic& error)
		{
			return error.node == node
			    && error.message.find(fragment) != std::string::npos;
		});
}

neurus::NeuralManifest NeuralUploadManifest()
{
	return neurus::ParseNeuralManifest(R"({
		"inputs": [
			{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"}
		],
		"outputs": [
			{"kind": "image", "name": "mainOut", "type": "image2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"},
			{"kind": "image", "name": "countsOut", "type": "image2D", "model_dtype": "int32",
			 "storage_dtype": "uint32", "shape": ["H", "W", 1], "format": "r32uint",
			 "usage": "storage_sampled"}
		]
	})");
}

} // anonymous namespace

class GraphUploaderTest : public VulkanTestShared
{
protected:
	void SetUp() override
	{
		VulkanTestShared::SetUp();
		if (!HasVulkan())
			return;

		m_defaults = std::make_shared<const neurus::BuiltInRenderData>();
		m_cache = std::make_unique<neurus::RenderCache>(
			*m_device, m_physicalDevices[m_selectedPdIndex], m_defaults);
		m_factory = std::make_unique<neurus::PassFactory>(
			*m_device, m_physicalDevices[m_selectedPdIndex], 2, *m_queue, m_graphicsQueueFamily, *m_cache);
		m_uploader = std::make_unique<neurus::GraphUploader>(*m_factory, m_defaults->Ports(), m_defaults->Graph());
	}

	void TearDown() override
	{
		m_uploader.reset();
		m_factory.reset();
		m_cache.reset();
		VulkanTestShared::TearDown();
	}

	std::unique_ptr<neurus::RenderGraphData> DefaultDocument() const
	{
		return std::make_unique<neurus::RenderGraphData>(m_defaults->Ports());
	}

	void SetPending(std::unique_ptr<neurus::RenderGraphData> document)
	{
		m_uploader->SetPending(neurus::render::MakeCompileRenderGraphRequest(*document));
	}

	void SetPending(const neurus::render::CompileRenderGraphRequest& request)
	{
		m_uploader->SetPending(request);
	}

	neurus::GraphUploadResult Compile(std::unique_ptr<neurus::RenderGraphData> document)
	{
		SetPending(std::move(document));
		return m_uploader->Compile(*m_cache);
	}

	std::shared_ptr<const neurus::BuiltInRenderData> m_defaults;
	std::unique_ptr<neurus::RenderCache> m_cache;
	std::unique_ptr<neurus::PassFactory> m_factory;
	std::unique_ptr<neurus::GraphUploader> m_uploader;
};

TEST_F(GraphUploaderTest, DefaultDocumentCompiles)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	neurus::GraphUploadResult upload = Compile(DefaultDocument());

	std::string problems;
	for (const neurus::GraphDiagnostic& error : upload.errors)
		problems += error.node + "." + error.port + ": " + error.message + "\n";

	ASSERT_TRUE(upload.errors.empty()) << problems;
	ASSERT_NE(upload.graph, nullptr);
	EXPECT_EQ(upload.color, "fxaa/outputFXAA");
	EXPECT_EQ(upload.graph->PassCount(), 7u);

	const auto& compiled = upload.graph->CompiledOrder();
	ASSERT_EQ(compiled.size(), 11u);
	const auto findCompiled = [&](const char* name) -> const neurus::RenderGraph::NodeT* {
		for (const auto* node : compiled)
			if (node->name == name)
				return node;
		return nullptr;
	};
	const std::pair<const char*, const char*> providerKinds[] = {
		{"environment", "Environment"},
		{"area_lut", "AreaLightLUT"},
		{"lighting_data", "LightingData"},
	};
	for (const auto& [name, kind] : providerKinds)
	{
		const auto* node = findCompiled(name);
		ASSERT_NE(node, nullptr) << name;
		ASSERT_NE(node->data.Data(), nullptr) << name;
		EXPECT_EQ(node->data.Data()->kind, kind);
		EXPECT_EQ(node->data.Pass(), nullptr);
	}
	const auto* lighting = findCompiled("lighting");
	ASSERT_NE(lighting, nullptr);
	ASSERT_NE(lighting->data.Pass(), nullptr);
	EXPECT_TRUE(lighting->data.Pass()->externalInputs.empty());
	for (const char* port : {"U_Irradiance", "U_Prefiltered", "U_LTC1", "U_LTC2",
	                         "LightBuffer", "SunLightBuffer", "SpotLightBuffer", "AreaLightBuffer"})
	{
		const auto input = std::ranges::find_if(lighting->inputs,
			[&](const auto& socket) { return socket->name == port; });
		ASSERT_NE(input, lighting->inputs.end()) << port;
		EXPECT_TRUE((*input)->IsConnected()) << port;
	}
}

TEST_F(GraphUploaderTest, DocumentWithoutFxaaKeepsSixPasses)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto document = DefaultDocument();
	document->sceneOutputs["color"] = {"compose", "outputComposed"};
	document->RemoveNode(FindNode(*document, "fxaa"));

	neurus::GraphUploadResult upload = Compile(std::move(document));

	ASSERT_TRUE(upload.errors.empty());
	ASSERT_NE(upload.graph, nullptr);
	EXPECT_EQ(upload.color, "compose/outputComposed");
	EXPECT_EQ(upload.graph->PassCount(), 6u);
}

TEST_F(GraphUploaderTest, NodeAndOrderMatch)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto document = DefaultDocument();
	std::vector<std::string> cpuOrder;
	for (const auto* node : document->TopologicalSort())
		cpuOrder.push_back(node->name);

	// Deduplicating an equivalent document can release the request's nodes.
	// Keep expected order as owned values before transferring the document->
	neurus::GraphUploadResult upload = Compile(std::move(document));
	ASSERT_NE(upload.graph, nullptr);
	ASSERT_TRUE(upload.errors.empty());

	ASSERT_EQ(upload.graph->CompiledOrder().size(), cpuOrder.size());
	for (size_t i = 0; i < cpuOrder.size(); ++i)
	{
		EXPECT_EQ(upload.graph->CompiledOrder()[i]->name, cpuOrder[i]);
		EXPECT_EQ(upload.graph->CompiledOrder()[i]->data.id, cpuOrder[i]);
	}
}

TEST_F(GraphUploaderTest, UnknownPassIsNamed)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto document = DefaultDocument();
	FindNode(*document, "ssao")->data.Pass()->kind = "NopePass";

	neurus::GraphUploadResult upload = Compile(std::move(document));

	EXPECT_EQ(upload.graph, nullptr);
	EXPECT_TRUE(HasError(upload.errors, "", "node 'ssao' is not mapped"));
}

TEST_F(GraphUploaderTest, UncompiledSelectedShaderIsNamed)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto document = DefaultDocument();
	FindNode(*document, "lighting")->data.Pass()->shader = m_resources.Load<neurus::ComputeShader>("uncompiled");

	neurus::GraphUploadResult upload = Compile(std::move(document));

	EXPECT_EQ(upload.graph, nullptr);
	EXPECT_TRUE(HasError(upload.errors, "lighting", "not uploaded"));
}

TEST_F(GraphUploaderTest, CustomGeometryShaderPreservesPassDepthOutput)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto shader = m_defaults->CreatePassShader("GeometryPass", "CustomGeometry");
	m_resources.Register(shader);
	const auto request = neurus::render::MakeUploadShaderRequest(*shader);
	m_cache->UseShader(neurus::UploadManager::UploadShader(*m_device, request));

	auto document = DefaultDocument();
	FindNode(*document, "geometry")->data.Pass()->shader = shader;
	const auto upload = Compile(std::move(document));
	ASSERT_TRUE(upload.errors.empty()) << upload.errors.front().message;
	ASSERT_NE(upload.graph, nullptr);
	EXPECT_TRUE(upload.depth);
	EXPECT_TRUE(m_cache->HasResource("geometry/depth"));
}

TEST_F(GraphUploaderTest, UploadedShaderRenamesSocketByRoleAndPreservesItsUsers)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto shader = std::shared_ptr<neurus::ComputeShader>(
		neurus::ShaderLibrary::LoadComputeShader("RenamedComposePort", "res/shaders/compute/compose.comp.glsl"));
	ASSERT_NE(shader, nullptr);
	m_resources.Register(shader);

	auto& stage = shader->GetStage(neurus::ShaderType::COMPUTE);
	constexpr std::string_view original = "outputComposed";
	constexpr std::string_view replacement = "renamedOutput";
	auto offset = stage.code.find(original);
	ASSERT_NE(offset, std::string::npos);
	while (offset != std::string::npos)
	{
		stage.code.replace(offset, original.size(), replacement);
		offset = stage.code.find(original, offset + replacement.size());
	}

	stage.parsed = neurus::ShaderParser::ParseShaderCode(stage.code, neurus::ShaderType::COMPUTE);
	ASSERT_FALSE(stage.parsed.IsEmpty());
	stage.spv.clear();
	ASSERT_TRUE(shader->CompileToSpv());
	m_cache->UseShader(neurus::UploadManager::UploadShader(*m_device, neurus::render::MakeUploadShaderRequest(*shader)));

	auto document = DefaultDocument();
	auto* compose = FindNode(*document, "compose");
	compose->data.Pass()->shader = shader;
	document->sceneOutputs["color"] = {"compose", "outputComposed"};
	const auto stale = document->Clone();
	const auto staleErrors = neurus::ValidateCPUGraph(*stale, m_defaults->Ports());
	EXPECT_TRUE(HasCPUError(staleErrors, "compose", "no longer declared"));

	neurus::ReconcilePassPorts(*document, *compose, neurus::EffectivePassPorts(compose->data, m_defaults->Ports()));
	const auto authored = compose->outputs.front()->data;
	const auto upload = Compile(std::move(document));
	ASSERT_NE(upload.graph, nullptr);
	EXPECT_TRUE(upload.errors.empty());
	EXPECT_EQ(upload.color, "compose/renamedOutput");
	const auto& nodes = upload.graph->CompiledOrder();
	const auto runtime = std::ranges::find_if(nodes, [](const auto* node) { return node->name == "compose"; });
	ASSERT_NE(runtime, nodes.end());
	ASSERT_EQ((*runtime)->outputs.size(), 1u);
	const auto& socket = *(*runtime)->outputs.front();
	EXPECT_EQ(socket.name, "renamedOutput");
	EXPECT_EQ(socket.data.name, "outputComposed");
	EXPECT_EQ(socket.data.type, authored.type);
	EXPECT_EQ(socket.data.binding, authored.binding);
	EXPECT_EQ(socket.data.location, authored.location);
	EXPECT_EQ(socket.data.tag, authored.tag);
	EXPECT_EQ(upload.graph->PassCount(), 6u);
	EXPECT_TRUE(m_cache->HasResource(upload.color));
}

TEST_F(GraphUploaderTest, StaleSocketIsNamed)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto document = DefaultDocument();
	neurus::RenderGraphData::NodeType* geometry = FindNode(*document, "geometry");
	ASSERT_NE(geometry, nullptr);
	geometry->AddOutput("ghost")->data =
		neurus::CPUPort{"ghost", neurus::PortDirection::Output, "vec4", 0, 0,
		                neurus::GraphOutputTag{neurus::GraphFormat::Rgba16f,
		                                       neurus::GraphUsage::ColorSampled}};

	const auto errors = neurus::ValidateCPUGraph(*document, m_defaults->Ports());

	EXPECT_TRUE(HasCPUError(errors, "geometry", "no longer declared"));
}

TEST_F(GraphUploaderTest, EmptyDocumentCompiles)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	neurus::GraphUploadResult upload = Compile(std::make_unique<neurus::RenderGraphData>());

	EXPECT_TRUE(upload.errors.empty());
	ASSERT_NE(upload.graph, nullptr);
	EXPECT_EQ(upload.graph->PassCount(), 0u);
	EXPECT_TRUE(upload.color.empty());
}

TEST_F(GraphUploaderTest, NullDocumentResolvesCachedBuiltInGraph)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	EXPECT_EQ(m_uploader->DocumentHash(), m_defaults->Graph()->Hash());
	neurus::GraphUploadResult upload = m_uploader->Compile(*m_cache);

	ASSERT_TRUE(upload.errors.empty());
	ASSERT_NE(upload.graph, nullptr);
	EXPECT_EQ(upload.graph->PassCount(), 7u);
	EXPECT_EQ(upload.color, "fxaa/outputFXAA");
}

TEST_F(GraphUploaderTest, ExplicitEmptyDocumentStaysDistinctFromNullFallback)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	const auto defaultHash = m_uploader->DocumentHash();
	auto emptyDocument = std::make_unique<neurus::RenderGraphData>();
	m_uploader->SetPending(neurus::render::MakeCompileRenderGraphRequest(*emptyDocument));
	EXPECT_NE(m_uploader->DocumentHash(), defaultHash);
	neurus::GraphUploadResult upload = m_uploader->Compile(*m_cache);
	ASSERT_TRUE(upload.errors.empty());
	ASSERT_NE(upload.graph, nullptr);
	EXPECT_EQ(upload.graph->PassCount(), 0u);
	EXPECT_TRUE(upload.color.empty());

	m_uploader->SetPending(neurus::render::CompileRenderGraphRequest{});
	EXPECT_EQ(m_uploader->DocumentHash(), defaultHash);
	upload = m_uploader->Compile(*m_cache);
	ASSERT_TRUE(upload.errors.empty());
	ASSERT_NE(upload.graph, nullptr);
	EXPECT_EQ(upload.graph->PassCount(), 7u);
}

TEST_F(GraphUploaderTest, PublishedRequestSurvivesSourcePoolAndDocumentLifetime)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto shader = m_defaults->CreatePassShader("GeometryPass", "CustomGeometry");
	m_resources.Register(shader);
	m_cache->UseShader(neurus::UploadManager::UploadShader(
		*m_device, neurus::render::MakeUploadShaderRequest(*shader)));

	neurus::render::CompileRenderGraphRequest request;
	{
		auto document = DefaultDocument();
		FindNode(*document, "geometry")->data.Pass()->shader = shader;
		request = neurus::render::MakeCompileRenderGraphRequest(*document);
	}
	ASSERT_NE(request.graph, nullptr);

	// The published request owns every value the render thread reads: neither the
	// CPU pool nor the source document outlives it here.
	shader.reset();
	m_resources.Clear();

	SetPending(request);
	neurus::GraphUploadResult upload = m_uploader->Compile(*m_cache);
	ASSERT_TRUE(upload.errors.empty()) << upload.errors.front().message;
	ASSERT_NE(upload.graph, nullptr);
	EXPECT_TRUE(upload.depth);
	EXPECT_TRUE(m_cache->HasResource("geometry/depth"));
}

TEST_F(GraphUploaderTest, VersionMismatchBetweenRequestAndResidentShaderIsNamed)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto shader = m_defaults->CreatePassShader("GeometryPass", "CustomGeometry");
	m_resources.Register(shader);
	m_cache->UseShader(neurus::UploadManager::UploadShader(
		*m_device, neurus::render::MakeUploadShaderRequest(*shader)));

	auto document = DefaultDocument();
	FindNode(*document, "geometry")->data.Pass()->shader = shader;
	const auto request = neurus::render::MakeCompileRenderGraphRequest(*document);

	// A newer resident upload must not silently satisfy an older published
	// identity; the guard rejects the compile instead.
	shader->BumpVersion();
	m_cache->UseShader(neurus::UploadManager::UploadShader(
		*m_device, neurus::render::MakeUploadShaderRequest(*shader)));

	SetPending(request);
	const auto upload = m_uploader->Compile(*m_cache);

	EXPECT_EQ(upload.graph, nullptr);
	EXPECT_TRUE(HasError(upload.errors, "geometry", "version does not match"));
}

TEST_F(GraphUploaderTest, CustomComputeMapsItsOwnPortsAndResourceDependencies)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto shader = m_defaults->CreatePassShader("CustomComputePass", "Multiple custom images");
	auto& stage = shader->GetStage(neurus::ShaderType::COMPUTE);
	stage.code = R"(#version 450
layout(local_size_x = 8, local_size_y = 4, local_size_z = 1) in;
layout(binding = 2) uniform sampler2D firstInput;
layout(binding = 5) uniform sampler2D secondInput;
layout(rgba16f, binding = 7) uniform writeonly image2D resultColor;
layout(rgba8, binding = 9) uniform writeonly image2D secondaryColor;
void main()
{
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pixel, imageSize(resultColor)))) return;
	vec4 color = 0.5 * (texelFetch(firstInput, pixel, 0) + texelFetch(secondInput, pixel, 0));
	imageStore(resultColor, pixel, color);
	imageStore(secondaryColor, pixel, color);
}
)";
	ASSERT_NO_THROW(neurus::ShaderLibrary::CompileEditedUnit(stage, neurus::ShaderType::COMPUTE,
	                                                       "Multiple custom images", false));
	m_resources.Register(shader);
	m_cache->UseShader(neurus::UploadManager::UploadShader(*m_device,
		neurus::render::MakeUploadShaderRequest(*shader)));

	auto document = DefaultDocument();
	auto* custom = document->AddNode("custom", neurus::CPUNode{neurus::PassNode{"CustomComputePass", shader}});
	neurus::ReconcilePassPorts(*document, *custom, neurus::EffectivePassPorts(custom->data, m_defaults->Ports()));
	ASSERT_EQ(custom->inputs.size(), 2u);
	ASSERT_EQ(custom->outputs.size(), 2u);
	document->Connect(FindNode(*document, "fxaa")->outputs.front().get(), custom->inputs[0].get());
	document->Connect(FindNode(*document, "compose")->outputs.front().get(), custom->inputs[1].get());
	document->sceneOutputs["color"] = {"custom", "resultColor"};
	ASSERT_TRUE(neurus::ValidateCPUGraph(*document, *m_defaults).empty());

	const auto upload = Compile(std::move(document));
	ASSERT_TRUE(upload.errors.empty()) << upload.errors.front().message;
	ASSERT_NE(upload.graph, nullptr);
	EXPECT_EQ(upload.graph->PassCount(), 8u);
	EXPECT_EQ(upload.color, "custom/resultColor");
	const auto& nodes = upload.graph->CompiledOrder();
	const auto runtime = std::ranges::find_if(nodes, [](const auto* node) { return node->name == "custom"; });
	ASSERT_NE(runtime, nodes.end());
	EXPECT_EQ((*runtime)->inputs[0]->name, "firstInput");
	EXPECT_EQ((*runtime)->inputs[0]->data.name, "firstInput");
	EXPECT_EQ((*runtime)->outputs[0]->data.name, "resultColor");
	ASSERT_EQ((*runtime)->data.Pass()->imageBindings.size(), 4u);
	EXPECT_EQ((*runtime)->data.Pass()->imageBindings[0].binding, 2u);
	EXPECT_EQ((*runtime)->data.Pass()->imageBindings[1].binding, 5u);
	EXPECT_EQ((*runtime)->data.Pass()->imageBindings[2].binding, 7u);
	EXPECT_EQ((*runtime)->data.Pass()->imageBindings[3].binding, 9u);
	ASSERT_NE(m_cache->GetResourceTag("custom/resultColor"), nullptr);
	ASSERT_NE(m_cache->GetResourceTag("custom/secondaryColor"), nullptr);
	EXPECT_EQ(m_cache->GetResourceTag("custom/resultColor")->format, neurus::GraphFormat::Rgba16f);
	EXPECT_EQ(m_cache->GetResourceTag("custom/secondaryColor")->format, neurus::GraphFormat::Rgba8Unorm);
}

TEST_F(GraphUploaderTest, MultipleNeuralPassesCompileWithDynamicSockets)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto shader = m_resources.Load<neurus::NeuralShader>("neural", "class NeuralPass:\n    pass\n");
	const auto manifest = NeuralUploadManifest();
	shader->SetCompiledProgram("class NeuralPass:\n    pass\n", manifest);
	m_cache->UseShader(neurus::UploadManager::UploadShader(
		*m_device, neurus::render::MakeUploadShaderRequest(*shader)));

	auto document = DefaultDocument();
	const auto ports = neurus::NeuralPassPorts(manifest);
	const auto addNeural = [&](const std::string& name)
	{
		auto* node = document->AddNode(name,
			neurus::CPUNode{neurus::PassNode{"NeuralPass", shader}});
		for (const auto& port : ports.Inputs())
		{
			auto* socket = node->AddInput(port.name);
			socket->id = port.name;
			socket->data = port;
		}
		for (const auto& port : ports.Outputs())
		{
			auto* socket = node->AddOutput(port.name);
			socket->id = port.name;
			socket->data = port;
		}
		return node;
	};
	auto* first = addNeural("neural_first");
	auto* second = addNeural("neural_second");
	ASSERT_TRUE(document->Connect(FindNode(*document, "fxaa")->outputs.front().get(),
	                              first->FindInput("image")));
	ASSERT_TRUE(document->Connect(first->FindOutput("mainOut"), second->FindInput("image")));
	document->sceneOutputs["color"] = {"neural_second", "mainOut"};
	ASSERT_TRUE(neurus::ValidateCPUGraph(*document, m_defaults->Ports()).empty());

	const auto upload = Compile(std::move(document));
	ASSERT_TRUE(upload.errors.empty()) << upload.errors.front().message;
	ASSERT_NE(upload.graph, nullptr);
	EXPECT_EQ(upload.graph->PassCount(), 9u);
	EXPECT_EQ(upload.color, "neural_second/mainOut");
	const auto& nodes = upload.graph->CompiledOrder();
	const auto runtime = std::ranges::find_if(nodes, [](const auto* node) {
		return node->name == "neural_second";
	});
	ASSERT_NE(runtime, nodes.end());
	ASSERT_EQ((*runtime)->inputs.size(), 1u);
	EXPECT_EQ((*runtime)->inputs[0]->name, "image");
	ASSERT_EQ((*runtime)->outputs.size(), 2u);
	EXPECT_EQ((*runtime)->outputs[0]->name, "mainOut");
	EXPECT_EQ((*runtime)->outputs[1]->name, "countsOut");

	auto* runtimePass = dynamic_cast<neurus::NeuralPass*>((*runtime)->data.Pass()->pass);
	ASSERT_NE(runtimePass, nullptr);
	ASSERT_EQ(runtimePass->InputBindings().size(), 1u);
	EXPECT_EQ(runtimePass->InputBindings()[0].name, "image");
	EXPECT_EQ(runtimePass->InputBindings()[0].modelDType, "float16");
	ASSERT_EQ(runtimePass->OutputBindings().size(), 2u);
	EXPECT_EQ(runtimePass->OutputBindings()[0].name, "mainOut");
	EXPECT_EQ(runtimePass->OutputBindings()[0].modelDType, "float16");
	EXPECT_EQ(runtimePass->OutputBindings()[1].name, "countsOut");
	EXPECT_EQ(runtimePass->OutputBindings()[1].modelDType, "int32");
}

TEST_F(GraphUploaderTest, NeuralUploadValidatesManifestVersionAndSockets)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto previous = Compile(DefaultDocument());
	ASSERT_NE(previous.graph, nullptr);
	ASSERT_TRUE(m_cache->HasResource("fxaa/outputFXAA"));
	const auto manifest = NeuralUploadManifest();
	const auto ports = neurus::NeuralPassPorts(manifest);

	const auto makeDocument = [&](const std::shared_ptr<neurus::ShaderData>& shader) {
		auto document = DefaultDocument();
		auto* node = document->AddNode("neural",
			neurus::CPUNode{neurus::PassNode{"NeuralPass", shader}});
		for (const auto& port : ports.Inputs())
		{
			auto* socket = node->AddInput(port.name);
			socket->id = port.name;
			socket->data = port;
		}
		for (const auto& port : ports.Outputs())
		{
			auto* socket = node->AddOutput(port.name);
			socket->id = port.name;
			socket->data = port;
		}
		document->sceneOutputs["color"] = {"neural", "mainOut"};
		return document;
	};
	const auto previousPlan = m_cache->HasResource("fxaa/outputFXAA");

	// A published neural shader without a manifest cannot be uploaded.
	auto missing = m_resources.Load<neurus::NeuralShader>("missing", "class NeuralPass:\n    pass\n");
	missing->GetStage(neurus::ShaderType::NEURAL).m_compiledCode = "class NeuralPass:\n    pass\n";
	missing->BumpVersion();
	m_cache->UseShader(neurus::UploadManager::UploadShader(
		*m_device, neurus::render::MakeUploadShaderRequest(*missing)));
	auto missingUpload = Compile(makeDocument(missing));
	EXPECT_EQ(missingUpload.graph, nullptr);
	EXPECT_TRUE(HasError(missingUpload.errors, "neural", "manifest"));
	EXPECT_EQ(m_cache->HasResource("fxaa/outputFXAA"), previousPlan);
	EXPECT_EQ(previous.graph->PassCount(), 7u);

	// A structurally invalid published manifest is rejected before mapping.
	auto invalid = m_resources.Load<neurus::NeuralShader>("invalid", "class NeuralPass:\n    pass\n");
	auto invalidManifest = manifest;
	invalidManifest.inputs[0].name = "bad-name";
	invalid->SetCompiledProgram("class NeuralPass:\n    pass\n", invalidManifest);
	m_cache->UseShader(neurus::UploadManager::UploadShader(
		*m_device, neurus::render::MakeUploadShaderRequest(*invalid)));
	auto invalidUpload = Compile(makeDocument(invalid));
	EXPECT_EQ(invalidUpload.graph, nullptr);
	EXPECT_TRUE(HasError(invalidUpload.errors, "neural", "invalid published neural manifest"));
	EXPECT_TRUE(m_cache->HasResource("fxaa/outputFXAA"));

	// Authored sockets must match the published manifest.
	auto valid = m_resources.Load<neurus::NeuralShader>("valid", "class NeuralPass:\n    pass\n");
	valid->SetCompiledProgram("class NeuralPass:\n    pass\n", manifest);
	m_cache->UseShader(neurus::UploadManager::UploadShader(
		*m_device, neurus::render::MakeUploadShaderRequest(*valid)));
	auto mismatched = makeDocument(valid);
	auto* mismatchedNode = mismatched->FindNode("neural");
	ASSERT_NE(mismatchedNode, nullptr);
	mismatchedNode->FindOutput("countsOut")->data.tag->format = neurus::GraphFormat::Rgba16f;
	auto socketUpload = Compile(std::move(mismatched));
	EXPECT_EQ(socketUpload.graph, nullptr);
	EXPECT_TRUE(HasError(socketUpload.errors, "neural", "authored sockets"));
	EXPECT_TRUE(m_cache->HasResource("fxaa/outputFXAA"));

	// The published identity must match the resident upload version.
	auto staleDocument = makeDocument(valid);
	auto request = neurus::render::MakeCompileRenderGraphRequest(*staleDocument);
	request.shaders.at("neural").version += 1;
	SetPending(request);
	const auto staleUpload = m_uploader->Compile(*m_cache);
	EXPECT_EQ(staleUpload.graph, nullptr);
	EXPECT_TRUE(HasError(staleUpload.errors, "neural", "version"));
	EXPECT_TRUE(m_cache->HasResource("fxaa/outputFXAA"));
}

TEST_F(GraphUploaderTest, CustomPipelineFailureKeepsPreviousResourcePlan)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto previous = Compile(DefaultDocument());
	ASSERT_NE(previous.graph, nullptr);
	ASSERT_TRUE(m_cache->HasResource("fxaa/outputFXAA"));

	auto shader = m_defaults->CreatePassShader("CustomComputePass", "Invalid custom dispatch");
	m_resources.Register(shader);
	auto shaderUpload = neurus::render::MakeUploadShaderRequest(*shader);
	shaderUpload.stages.at(neurus::ShaderType::COMPUTE).parsed.local_size_x =
		PhysicalDevice().getProperties().limits.maxComputeWorkGroupSize[0] + 1;
	m_cache->UseShader(neurus::UploadManager::UploadShader(*m_device, shaderUpload));

	auto document = DefaultDocument();
	auto* custom = document->AddNode("custom", neurus::CPUNode{neurus::PassNode{"CustomComputePass", shader}});
	neurus::ReconcilePassPorts(*document, *custom, neurus::EffectivePassPorts(custom->data, m_defaults->Ports()));
	document->Connect(FindNode(*document, "fxaa")->outputs.front().get(), custom->inputs.front().get());
	document->sceneOutputs["color"] = {"custom", "outputImage"};
	const auto failed = Compile(std::move(document));
	EXPECT_EQ(failed.graph, nullptr);
	EXPECT_TRUE(HasError(failed.errors, "custom", "workgroup size"));
	EXPECT_TRUE(m_cache->HasResource("fxaa/outputFXAA"));
	EXPECT_FALSE(m_cache->HasResource("custom/outputImage"));
	EXPECT_EQ(previous.graph->PassCount(), 7u);
}
