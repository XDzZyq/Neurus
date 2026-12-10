/**
 * @file test_render_graph_pipeline.cpp
 * @brief The production renderer compiles its scene graph from the CPU document.
 */

#include <gtest/gtest.h>

#include "shared/TestVulkanShared.hpp"

#include "core/RenderConfig.hpp"
#include "editor/Editor.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/ImageData.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/RenderShader.hpp"
#include "asset/data/MeshData.hpp"
#include "scene/Mesh.hpp"
#include "shader/ShaderLibrary.hpp"
#include "shader/ShaderParser.hpp"
#include "render/DeferredRenderer.hpp"
#include "render/SharedQueue.hpp"
#include "render/UploadManager.hpp"
#include "render_api/RenderRequests.hpp"
#include "render/resources/LightingCache.hpp"
#include "scene/Camera.hpp"
#include "scene/Scene.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

namespace
{

constexpr uint32_t kWidth  = 96;
constexpr uint32_t kHeight = 64;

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

neurus::RenderGraphData::SocketOutT* FindOutput(neurus::RenderGraphData::NodeType& node,
                                               const std::string& name)
{
	for (const auto& output : node.outputs)
	{
		if (output->name == name)
			return output.get();
	}
	return nullptr;
}

neurus::RenderGraphData::SocketInT* FindInput(neurus::RenderGraphData::NodeType& node,
                                             const std::string& name)
{
	for (const auto& input : node.inputs)
	{
		if (input->name == name)
			return input.get();
	}
	return nullptr;
}

} // anonymous namespace

class RenderGraphPipelineTest : public VulkanTestShared
{
protected:
	void TearDown() override
	{
		m_renderer.reset();
		m_uploader.reset();
		VulkanTestShared::TearDown();
	}

	void CreateRenderer()
	{
		m_renderer = std::make_unique<neurus::DeferredRenderer>(
			*m_device, m_physicalDevices[m_selectedPdIndex], *m_queue,
			m_graphicsQueueFamily, vk::Extent2D{kWidth, kHeight}, m_defaults);

		m_uploader = std::make_unique<neurus::UploadManager>(
			*m_device, m_physicalDevices[m_selectedPdIndex], *m_queue, m_graphicsQueueFamily);
		m_renderer->GetRenderCache().SetLightingCache(
			m_uploader->CreateLightingCache(*m_device, m_physicalDevices[m_selectedPdIndex]));
		m_renderer->SetUploadManager(m_uploader.get());
	}

	std::unique_ptr<neurus::RenderGraphData> DefaultDocument() const
	{
		return m_defaults->Graph()->Clone();
	}

	void PostDocument(std::unique_ptr<neurus::RenderGraphData> graph)
	{
		m_renderer->Post(neurus::render::RenderRequest{
			neurus::render::MakeCompileRenderGraphRequest(*graph)});
	}

	void DrawOneFrame(const neurus::RenderConfig* config = nullptr,
	                  std::shared_ptr<neurus::Camera> camera = nullptr)
	{
		neurus::Scene scene;
		if (!camera)
			camera = CreateTestCamera(kWidth, kHeight);
		scene.UseCamera(camera);
		scene.ActivateCamera(camera->GetObjectID());

		neurus::RenderFrameSnapshot snapshot{};
		neurus::RenderContext context{};
		PublishFrame(m_renderer->GetRenderCache(), context, snapshot, &scene, config);
		ASSERT_NO_THROW(m_profile = m_renderer->DrawFrame(context));
		m_renderer->WaitIdle();
	}

	neurus::FrameProfile m_profile;
	std::unique_ptr<neurus::UploadManager> m_uploader;
	std::unique_ptr<neurus::DeferredRenderer> m_renderer;
	std::shared_ptr<const neurus::BuiltInRenderData> m_defaults =
		std::make_shared<const neurus::BuiltInRenderData>();
};

TEST_F(RenderGraphPipelineTest, BackgroundCheckerFollowsProjectionOnRetainedTarget)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	ASSERT_NO_FATAL_FAILURE(CreateRenderer());
	auto camera = CreateTestCamera(kWidth, kHeight);
	camera->ChangeCamPersp(8.0f);
	neurus::RenderConfig config{};
	config.r_transparent = true;

	// Measure the first square right and down from the optical axis in the
	// composed image. The attachment stays 96x64 for all three projections.
	const auto checkTile = [&](int expectedWidth, int expectedHeight) {
		m_renderer->Post(neurus::render::ResetAccumulationRequest{});
		ASSERT_NO_FATAL_FAILURE(DrawOneFrame(&config, camera));
		auto& output = m_renderer->GetRenderCache().GetAttachment(neurus::AttachmentName::ComposedOutput,
		                                                         vk::Extent2D{kWidth, kHeight});
		const auto image = output.ReadImageData(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
		ASSERT_NE(image, nullptr);
		const auto* pixels = reinterpret_cast<const uint16_t*>(image->GetPixelData().data());
		const auto red = [&](int x, int y) { return pixels[4 * (y * kWidth + x)]; };
		constexpr int cx = kWidth / 2, cy = kHeight / 2;
		const auto center = red(cx, cy);
		EXPECT_NE(center, red(cx - 1, cy));
		EXPECT_NE(center, red(cx, cy - 1));
		int w = 1, h = 1;
		while (cx + w < static_cast<int>(kWidth) && red(cx + w, cy) == center) ++w;
		while (cy + h < static_cast<int>(kHeight) && red(cx, cy + h) == center) ++h;
		EXPECT_EQ(w, expectedWidth);
		EXPECT_EQ(h, expectedHeight);
	};

	ASSERT_NO_FATAL_FAILURE(checkTile(15, 15));
	camera->ChangeCamRatio(2 * kWidth, kHeight);
	ASSERT_NO_FATAL_FAILURE(checkTile(8, 15));  // Wider view reveals more columns.
	camera->ChangeCamPersp(16.0f);
	ASSERT_NO_FATAL_FAILURE(checkTile(4, 8));   // Wider vertical FOV reveals more rows too.
}

TEST_F(RenderGraphPipelineTest, DefaultDocumentCompilesAndDraws)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ASSERT_NO_FATAL_FAILURE(CreateRenderer());

	// No project graph has been published. The first frame resolves the cached
	// built-in document and builds the normal scene pipeline, including its camera source.
	ASSERT_NO_FATAL_FAILURE(DrawOneFrame());
	EXPECT_TRUE(m_renderer->LastGraphReport().compiled);
	EXPECT_EQ(m_renderer->ScenePassCount(), 8u);
	EXPECT_TRUE(m_renderer->LastGraphReport().diagnostics.empty());

	// Only the final topology in a batch matters. A redundant compile would
	// clear the existing resource plans, including this probe.
	auto& cache = m_renderer->GetRenderCache();
	cache.PlanResource("test/probe", {neurus::GraphFormat::Rgba16f, neurus::GraphUsage::ColorSampled});
	PostDocument(std::make_unique<neurus::RenderGraphData>());
	PostDocument(DefaultDocument());
	ASSERT_NO_FATAL_FAILURE(DrawOneFrame());

	EXPECT_TRUE(cache.HasResource("test/probe"));
	EXPECT_TRUE(m_renderer->LastGraphReport().compiled);
	EXPECT_EQ(m_renderer->ScenePassCount(), 8u);  // the document always has FXAA
	EXPECT_TRUE(m_renderer->LastGraphReport().diagnostics.empty());
}

TEST_F(RenderGraphPipelineTest, FxaaStaysInTheDocumentWhateverTheConfig)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ASSERT_NO_FATAL_FAILURE(CreateRenderer());
	ASSERT_NO_FATAL_FAILURE(PostDocument(DefaultDocument()));
	ASSERT_NO_FATAL_FAILURE(DrawOneFrame());
	ASSERT_EQ(m_renderer->ScenePassCount(), 8u);

	neurus::RenderConfig config{};
	config.r_aa = neurus::AAAlg::FXAA;
	ASSERT_NO_FATAL_FAILURE(DrawOneFrame(&config));
	EXPECT_EQ(m_renderer->ScenePassCount(), 8u);
}

TEST_F(RenderGraphPipelineTest, BypassingAndRestoringFxaaChangesActualDispatches)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ASSERT_NO_FATAL_FAILURE(CreateRenderer());
	neurus::RenderConfig config;
	config.r_aa = neurus::AAAlg::FXAA;
	auto graph = DefaultDocument();
	auto draw = [&]
	{
		PostDocument(graph->Clone());
		DrawOneFrame(&config);
	};
	auto fxaaDispatches = [&]
	{
		uint32_t count = 0;
		for (const auto& pass : m_profile.passes)
			if (pass.name == "FXAAPass")
				count += pass.dispatches;
		return count;
	};
	ASSERT_NO_FATAL_FAILURE(draw());
	EXPECT_EQ(m_renderer->ScenePassCount(), 8u);
	EXPECT_GT(fxaaDispatches(), 0u);

	graph->sceneOutputs["color"] = {"compose", "outputComposed"};
	ASSERT_NO_FATAL_FAILURE(draw());
	EXPECT_EQ(graph->nodes.size(), 8u);
	EXPECT_EQ(m_renderer->ScenePassCount(), 7u);
	EXPECT_EQ(fxaaDispatches(), 0u);
	EXPECT_FALSE(m_renderer->GetRenderCache().HasResource("fxaa/outputFXAA"));

	graph->sceneOutputs["color"] = {"fxaa", "outputFXAA"};
	ASSERT_NO_FATAL_FAILURE(draw());
	EXPECT_EQ(m_renderer->ScenePassCount(), 8u);
	EXPECT_GT(fxaaDispatches(), 0u);
}

TEST_F(RenderGraphPipelineTest, EditedDocumentChangesTopology)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ASSERT_NO_FATAL_FAILURE(CreateRenderer());

	auto document = DefaultDocument();
	neurus::RenderGraphData::NodeType* ssao = FindNode(*document, "ssao");
	neurus::RenderGraphData::NodeType* geometry = FindNode(*document, "geometry");
	neurus::RenderGraphData::NodeType* lighting = FindNode(*document, "lighting");
	ASSERT_NE(ssao, nullptr);
	ASSERT_NE(geometry, nullptr);
	ASSERT_NE(lighting, nullptr);

	// U_AO still has to be fed by something; the topology test only cares that
	// removing a node changes the executed pass list.
	ASSERT_TRUE(document->RemoveNode(ssao));
	ASSERT_TRUE(document->Connect(FindOutput(*geometry, "gAlbedo"),
	                             FindInput(*lighting, "U_AO")));

	ASSERT_NO_FATAL_FAILURE(PostDocument(std::move(document)));
	ASSERT_NO_FATAL_FAILURE(DrawOneFrame());

	EXPECT_TRUE(m_renderer->LastGraphReport().compiled);
	EXPECT_EQ(m_renderer->ScenePassCount(), 7u);
}

TEST_F(RenderGraphPipelineTest, BadDocumentKeepsPreviousGraph)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ASSERT_NO_FATAL_FAILURE(CreateRenderer());
	ASSERT_NO_FATAL_FAILURE(PostDocument(DefaultDocument()));
	ASSERT_NO_FATAL_FAILURE(DrawOneFrame());
	const size_t previousPasses = m_renderer->ScenePassCount();
	ASSERT_EQ(previousPasses, 8u);

	auto bad = DefaultDocument();
	bad->nodes[0]->data.pass = "NopePass";

	ASSERT_NO_FATAL_FAILURE(PostDocument(std::move(bad)));
	ASSERT_NO_FATAL_FAILURE(DrawOneFrame());

	EXPECT_FALSE(m_renderer->LastGraphReport().compiled);
	EXPECT_FALSE(m_renderer->LastGraphReport().diagnostics.empty());
	EXPECT_EQ(m_renderer->ScenePassCount(), previousPasses);
}

TEST_F(RenderGraphPipelineTest, UploadedCustomComposeShaderChangesPixelsAndRetainsOwnedPayload)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	ASSERT_NO_FATAL_FAILURE(CreateRenderer());
	std::shared_ptr<neurus::ComputeShader> shader = neurus::ShaderLibrary::LoadComputeShader(
		"custom compose", "res/shaders/compute/compose.comp.glsl");
	ASSERT_NE(shader, nullptr);
	m_resources.Register(shader);
	auto& unit = shader->GetStage(neurus::ShaderType::COMPUTE);
	const std::string declarations = unit.code.substr(0, unit.code.find("void main("));
	const auto compileColor = [&](const char* color)
	{
		unit.code = declarations + "void main() {\n"
			"ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
			"if (any(greaterThanEqual(p, imageSize(outputComposed)))) return;\n"
			"imageStore(outputComposed, p, vec4(" + color + ", 1.0));\n}\n";
		unit.parsed = neurus::ShaderParser::ParseShaderCode(unit.code, neurus::ShaderType::COMPUTE);
		unit.spv = neurus::ShaderLibrary::Compile(unit, neurus::ShaderType::COMPUTE, "custom compose");
		unit.BumpVersion();
		shader->BumpVersion();
	};

	// The published identity must name the resident version, so every upload is
	// paired with a request built from the shader's current state. The request
	// owns its cloned document: the CPU document is dropped before the draw.
	const auto postUploadAndRequest = [&]
	{
		const auto upload = neurus::render::MakeUploadShaderRequest(*shader);
		EXPECT_FALSE(upload.stages.at(neurus::ShaderType::COMPUTE).spv.empty());
		auto document = DefaultDocument();
		FindNode(*document, "compose")->data.shader = shader;
		m_renderer->Post(neurus::render::RenderRequest{upload});
		m_renderer->Post(neurus::render::RenderRequest{
			neurus::render::MakeCompileRenderGraphRequest(*document)});
		return upload;
	};

	const auto drawColor = [&](const uint16_t red, const uint16_t green)
	{
		DrawOneFrame();
		ASSERT_TRUE(m_renderer->LastGraphReport().compiled);
		auto& output = m_renderer->GetRenderCache().GetAttachment(neurus::AttachmentName::ComposedOutput,
		                                                        vk::Extent2D{kWidth, kHeight});
		const auto image = output.ReadImageData(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
		ASSERT_NE(image, nullptr);
		const auto* pixel = reinterpret_cast<const uint16_t*>(image->GetPixelData().data());
		EXPECT_EQ(pixel[0], red);
		EXPECT_EQ(pixel[1], green);
		EXPECT_EQ(pixel[2], 0u);
	};

	compileColor("1.0, 0.0, 0.0");
	const auto redUpload = postUploadAndRequest();
	drawColor(0x3c00, 0);

	compileColor("0.0, 1.0, 0.0");
	const auto greenUpload = postUploadAndRequest();
	ASSERT_NE(redUpload.stages.at(neurus::ShaderType::COMPUTE).spv,
	          greenUpload.stages.at(neurus::ShaderType::COMPUTE).spv);
	drawColor(0, 0x3c00);

	// Republishing at a fresh version is what lets the re-uploaded red payload
	// take effect; an upload alone would leave the published identity stale.
	compileColor("1.0, 0.0, 0.0");
	postUploadAndRequest();
	drawColor(0x3c00, 0);
}

TEST_F(RenderGraphPipelineTest, ActiveShaderCompilationUpdatesPixelsAndFailureKeepsPipeline)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	ASSERT_NO_FATAL_FAILURE(CreateRenderer());
	neurus::Editor editor(m_renderer.get(), m_defaults);
	editor.Initialize();
	editor.NewScene();
	editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraph{});
	const auto graph = editor.GetRenderGraphView();
	editor.OnUIEvent(neurus::editor::intent::SelectGraphDocumentNode{
		{graph.projectEpoch, graph.graph->GetObjectID(), graph.revision}, "compose"});
	editor.Edit();
	editor.OnUIEvent(neurus::editor::intent::CreateEditorShader{editor.GetActiveShaderView().target});
	editor.Edit();
	const auto view = editor.GetActiveShaderView();
	ASSERT_FALSE(view.readOnly);
	ASSERT_EQ(view.stages.size(), 1u);
	const auto target = view.target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto source = view.stages.front().unit->code;
	const auto declarations = source.substr(0, source.find("void main("));
	const auto editAndCompile = [&](const std::string& code) {
		editor.OnUIEvent(neurus::editor::intent::BeginEditorShaderEdit{target, stage});
		editor.OnUIEvent(neurus::editor::intent::SetEditorShaderCode{target, stage, code});
		editor.OnUIEvent(neurus::editor::intent::EndEditorShaderEdit{target, stage});
		editor.OnUIEvent(neurus::editor::intent::CompileEditorShader{target, stage, false});
		editor.Edit();
	};
	const auto colorSource = [&](const char* color) {
		return declarations + "void main() {\n"
			"ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
			"if (any(greaterThanEqual(p, imageSize(outputComposed)))) return;\n"
			"imageStore(outputComposed, p, vec4(" + color + ", 1.0));\n}\n";
	};
	const auto drawColor = [&](uint16_t red, uint16_t green) {
		DrawOneFrame();
		ASSERT_TRUE(m_renderer->LastGraphReport().compiled);
		auto& output = m_renderer->GetRenderCache().GetAttachment(neurus::AttachmentName::ComposedOutput,
			vk::Extent2D{kWidth, kHeight});
		const auto image = output.ReadImageData(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
		ASSERT_NE(image, nullptr);
		const auto* pixel = reinterpret_cast<const uint16_t*>(image->GetPixelData().data());
		EXPECT_EQ(pixel[0], red);
		EXPECT_EQ(pixel[1], green);
		EXPECT_EQ(pixel[2], 0u);
	};

	editAndCompile(colorSource("1.0, 0.0, 0.0"));
	ASSERT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	drawColor(0x3c00, 0);
	editAndCompile("#version 450\nvoid main() { invalid; }");
	EXPECT_FALSE(editor.GetActiveShaderView().error.empty());
	drawColor(0x3c00, 0);
	editAndCompile(colorSource("0.0, 1.0, 0.0"));
	ASSERT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	drawColor(0, 0x3c00);
	editor.GetOperations().Undo();
	drawColor(0x3c00, 0);
	editor.GetOperations().Redo();
	drawColor(0, 0x3c00);
}

TEST_F(RenderGraphPipelineTest, CustomIdentityPreservesFinalColorAndDispatchesThroughSeparateImage)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	ASSERT_NO_FATAL_FAILURE(CreateRenderer());
	neurus::Editor editor(m_renderer.get(), m_defaults);
	editor.Initialize();
	editor.NewScene();
	editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraph{});
	neurus::RenderConfig config{};
	config.r_transparent = true;
	config.r_aa = neurus::AAAlg::FXAA;
	ASSERT_NO_FATAL_FAILURE(DrawOneFrame(&config));
	auto& cache = m_renderer->GetRenderCache();
	const auto before = cache.GetResource("fxaa/outputFXAA", {kWidth, kHeight})
		.ReadImageData(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
	ASSERT_NE(before, nullptr);
	const auto baseline = before->GetPixelData();
	const auto baselineDispatches = m_profile.dispatches;
	ASSERT_FALSE(baseline.empty());
	bool varied = false;
	for (size_t i = 8; i < baseline.size(); i += 8)
		varied |= !std::equal(baseline.begin(), baseline.begin() + 8, baseline.begin() + i);
	ASSERT_TRUE(varied) << "Identity comparison needs a nonuniform source image";

	std::string name, error;
	editor.GetEventQueue().Emit(neurus::editor::intent::AddRenderGraphNode{
		"CustomComputePass", "identity", &name, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_EQ(name, "identity");
	editor.GetEventQueue().Emit(neurus::editor::intent::ConnectRenderGraph{
		{"fxaa", "outputFXAA"}, {name, "inputImage"}, &error});
	ASSERT_TRUE(error.empty()) << error;
	editor.GetEventQueue().Emit(neurus::editor::intent::ConnectRenderGraph{
		{name, "outputImage"}, {"", "color"}, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_NO_FATAL_FAILURE(DrawOneFrame(&config));
	ASSERT_TRUE(m_renderer->LastGraphReport().compiled);
	EXPECT_EQ(m_renderer->ScenePassCount(), 9u);
	EXPECT_EQ(m_profile.dispatches, baselineDispatches + 1);
	EXPECT_NE(cache.FindPlannedResource("identity/outputImage"), cache.FindPlannedResource("fxaa/outputFXAA"));
	const auto after = cache.GetResource("identity/outputImage", {kWidth, kHeight})
		.ReadImageData(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
	ASSERT_NE(after, nullptr);
	EXPECT_EQ(after->GetPixelData(), baseline);

	// Replacing the final producer is one reversible connection edit.
	editor.GetOperations().Undo();
	ASSERT_NO_FATAL_FAILURE(DrawOneFrame(&config));
	EXPECT_EQ(m_renderer->ScenePassCount(), 8u);
	editor.GetOperations().Redo();
	ASSERT_NO_FATAL_FAILURE(DrawOneFrame(&config));
	EXPECT_EQ(m_renderer->ScenePassCount(), 9u);
	const auto restored = cache.GetResource("identity/outputImage", {kWidth, kHeight})
		.ReadImageData(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
	ASSERT_NE(restored, nullptr);
	EXPECT_EQ(restored->GetPixelData(), baseline);
}

TEST_F(RenderGraphPipelineTest, CustomCameraUniformTracksPoseAndResizedProjectionWithoutRecompilation)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	ASSERT_NO_FATAL_FAILURE(CreateRenderer());
	neurus::Editor editor(m_renderer.get(), m_defaults);
	editor.Initialize();
	editor.NewScene();
	editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraph{});
	std::string name, error;
	editor.GetEventQueue().Emit(neurus::editor::intent::AddRenderGraphNode{
		"CustomComputePass", "camera_probe", &name, &error});
	ASSERT_TRUE(error.empty()) << error;
	editor.GetEventQueue().Emit(neurus::editor::intent::ConnectRenderGraph{
		{"fxaa", "outputFXAA"}, {name, "inputImage"}, &error});
	ASSERT_TRUE(error.empty()) << error;
	editor.GetEventQueue().Emit(neurus::editor::intent::ConnectRenderGraph{
		{name, "outputImage"}, {"", "color"}, &error});
	ASSERT_TRUE(error.empty()) << error;
	const auto graph = editor.GetRenderGraphView();
	editor.OnUIEvent(neurus::editor::intent::SelectGraphDocumentNode{
		{graph.projectEpoch, graph.graph->GetObjectID(), graph.revision}, name});
	editor.Edit();
	editor.OnUIEvent(neurus::editor::intent::CreateEditorShader{editor.GetActiveShaderView().target});
	editor.Edit();
	const auto target = editor.GetActiveShaderView().target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const std::string source = R"glsl(#version 450
layout(local_size_x=8, local_size_y=4, local_size_z=1) in;
layout(set=0, binding=0) uniform sampler2D inputImage;
layout(set=0, binding=1, rgba16f) uniform writeonly image2D outputImage;
layout(std140, set=0, binding=7) uniform CameraUBO { mat4 viewProj; mat4 view; } camera;
void main()
{
	ivec2 p = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(p, imageSize(outputImage)))) return;
	int column = p.x % 8;
	imageStore(outputImage, p, column < 4 ? camera.viewProj[column] : camera.view[column - 4]);
}
)glsl";
	editor.OnUIEvent(neurus::editor::intent::BeginEditorShaderEdit{target, stage});
	editor.OnUIEvent(neurus::editor::intent::SetEditorShaderCode{target, stage, source});
	editor.OnUIEvent(neurus::editor::intent::EndEditorShaderEdit{target, stage});
	editor.Edit();
	editor.GetEventQueue().Emit(neurus::editor::intent::ConnectRenderGraph{
		{"camera", "camera"}, {name, "camera"}, &error});
	ASSERT_TRUE(error.empty()) << error;
	editor.OnUIEvent(neurus::editor::intent::CompileEditorShader{target, stage, false});
	editor.Edit();
	ASSERT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;

	auto camera = CreateTestCamera(kWidth, kHeight);
	camera->SetPosition({1.0f, -4.0f, 2.0f});
	camera->SetTarPos({0.0f, 0.0f, 0.5f});
	vk::Extent2D extent{kWidth, kHeight};
	const auto expectCamera = [&] {
		m_renderer->Post(neurus::render::ResetAccumulationRequest{});
		ASSERT_NO_FATAL_FAILURE(DrawOneFrame(nullptr, camera));
		ASSERT_TRUE(m_renderer->LastGraphReport().compiled);
		ASSERT_TRUE(m_renderer->LastGraphReport().diagnostics.empty());
		auto& output = m_renderer->GetRenderCache().GetResource("camera_probe/outputImage", extent);
		const auto image = output.ReadImageData(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
		ASSERT_NE(image, nullptr);
		ASSERT_EQ(image->GetPixelData().size(), static_cast<size_t>(extent.width) * extent.height * 8);
		const auto* pixels = reinterpret_cast<const uint16_t*>(image->GetPixelData().data());
		const glm::mat4 view = camera->GetViewMatrix();
		const glm::mat4 viewProj = camera->GetProjectionMatrix() * view;
		// Each group of eight pixels contains all columns of both matrices.
		// The last row also proves the resized dispatch covers its new extent.
		for (const uint32_t y : {0u, extent.height - 1})
		{
			for (uint32_t column = 0; column < 8; ++column)
			{
				for (uint32_t row = 0; row < 4; ++row)
				{
					const float expected = column < 4 ? viewProj[column][row] : view[column - 4][row];
					const auto pixel = (static_cast<size_t>(y) * extent.width + column) * 4 + row;
					EXPECT_NEAR(HalfToFloat(pixels[pixel]), expected,
					            std::max(0.001f, std::abs(expected) * 0.001f))
						<< "pixel " << column << ',' << y << " component " << row;
				}
			}
		}
	};

	ASSERT_NO_FATAL_FAILURE(expectCamera());
	editor.GetEventQueue().Emit(neurus::editor::intent::ConnectRenderGraph{
		{"fxaa", "outputFXAA"}, {name, "camera"}, &error});
	EXPECT_FALSE(error.empty()) << "An image must not replace the live camera binding";
	ASSERT_NO_FATAL_FAILURE(expectCamera());
	// No further shader edits, compilation or graph publication: only per-frame camera data changes.
	camera->SetPosition({-2.0f, -6.0f, 3.0f});
	camera->SetTarPos({0.5f, 1.0f, 0.0f});
	ASSERT_NO_FATAL_FAILURE(expectCamera());
	extent = vk::Extent2D{101, 67};
	m_renderer->HandleResize(extent.width, extent.height);
	camera->ChangeCamRatio(static_cast<float>(extent.width), static_cast<float>(extent.height));
	camera->ChangeCamPersp(43.0f);
	ASSERT_NO_FATAL_FAILURE(expectCamera());
}

TEST_F(RenderGraphPipelineTest, ScreenSpaceReflectionsFollowLiveCameraAndPreserveMisses)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	ASSERT_NO_FATAL_FAILURE(CreateRenderer());
	neurus::Editor editor(m_renderer.get(), m_defaults);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(neurus::editor::intent::CreateRenderGraph{});
	std::string error;
	const auto createPass = [&](const std::string& name, const std::string& source) {
		std::string created;
		int uid = 0;
		events.Emit(neurus::editor::intent::AddRenderGraphNode{
			"CustomComputePass", name, &created, &error});
		ASSERT_TRUE(error.empty()) << error;
		ASSERT_EQ(created, name);
		events.Emit(neurus::editor::intent::CreateRenderGraphShader{name, &uid, &error});
		ASSERT_TRUE(error.empty()) << error;
		events.Emit(neurus::editor::intent::SetShaderUnitCode{
			uid, static_cast<int>(neurus::ShaderType::COMPUTE), source, &error});
		ASSERT_TRUE(error.empty()) << error;
		events.Emit(neurus::editor::intent::ConnectRenderGraph{
			{"camera", "camera"}, {name, "camera"}, &error});
		ASSERT_TRUE(error.empty()) << error;
		neurus::ShaderCompileResult result;
		events.Emit(neurus::editor::intent::CompileShaderUnit{
			uid, static_cast<int>(neurus::ShaderType::COMPUTE), 0, &result});
		ASSERT_TRUE(result.ok) << result.error;
	};

	// An analytic scene makes reflection expectations independent of meshes,
	// lights and reference images: a metallic floor and a bright red upright panel.
	const std::string producer = R"glsl(#version 450
layout(local_size_x=8, local_size_y=8, local_size_z=1) in;
layout(set=0, binding=0, rgba16f) uniform writeonly image2D sceneColor;
layout(set=0, binding=1, rgba16f) uniform writeonly image2D worldPosition;
layout(set=0, binding=2, rgba16f) uniform writeonly image2D viewNormal;
layout(set=0, binding=3, rgba16f) uniform writeonly image2D metallicRoughness;
layout(set=0, binding=4, rgba16f) uniform writeonly image2D albedo;
layout(std140, set=0, binding=7) uniform CameraUBO { mat4 viewProj; mat4 view; } camera;
void main()
{
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	ivec2 extent = imageSize(sceneColor);
	if (any(greaterThanEqual(pixel, extent))) return;
	vec2 ndc = (vec2(pixel) + 0.5) / vec2(extent) * 2.0 - 1.0;
	vec4 farPoint = inverse(camera.viewProj) * vec4(ndc, 1.0, 1.0);
	vec3 eye = inverse(camera.view)[3].xyz;
	vec3 ray = normalize(farPoint.xyz / farPoint.w - eye);
	float nearest = 1000.0;
	int material = 0;
	if (ray.z < -0.0001)
	{
		float distance = -eye.z / ray.z;
		vec3 hit = eye + ray * distance;
		if (distance > 0.0 && abs(hit.x) < 4.0 && hit.y > -2.0 && hit.y < 4.0)
		{
			nearest = distance;
			material = 1;
		}
	}
	if (ray.y > 0.0001)
	{
		float distance = (2.0 - eye.y) / ray.y;
		vec3 hit = eye + ray * distance;
		if (distance > 0.0 && distance < nearest && abs(hit.x) < 2.0 && hit.z > 0.0 && hit.z < 3.0)
		{
			nearest = distance;
			material = 2;
		}
	}
	vec3 color = material == 1 ? vec3(0.02) : (material == 2 ? vec3(1.4, 0.02, 0.01) : vec3(0.01, 0.03, 0.06));
	vec3 normal = material == 1 ? vec3(0.0, 0.0, 1.0) : vec3(0.0, -1.0, 0.0);
	imageStore(sceneColor, pixel, vec4(color, 1.0));
	imageStore(worldPosition, pixel, material == 0 ? vec4(0.0) : vec4(eye + ray * nearest, 1.0));
	imageStore(viewNormal, pixel, material == 0 ? vec4(0.0) : vec4(normalize(mat3(camera.view) * normal), 1.0));
	imageStore(metallicRoughness, pixel, material == 1 ? vec4(1.0, 0.02, 0.0, 1.0) : vec4(0.0, 1.0, 0.0, 1.0));
	imageStore(albedo, pixel, vec4(0.9, 0.9, 0.9, 1.0));
}
)glsl";
	ASSERT_NO_FATAL_FAILURE(createPass("synthetic", producer));
	const auto source = neurus::ShaderData::ReadSource("res/shaders/compute/ssr.comp.glsl", &error);
	ASSERT_TRUE(source.has_value()) << error;
	ASSERT_NO_FATAL_FAILURE(createPass("ssr", *source));
	for (const auto* port : {"sceneColor", "worldPosition", "viewNormal", "metallicRoughness", "albedo"})
	{
		events.Emit(neurus::editor::intent::ConnectRenderGraph{
			{"synthetic", port}, {"ssr", port}, &error});
		ASSERT_TRUE(error.empty()) << error;
	}
	events.Emit(neurus::editor::intent::ConnectRenderGraph{
		{"ssr", "outputImage"}, {"", "color"}, &error});
	ASSERT_TRUE(error.empty()) << error;
	const auto graphRevision = editor.GetRenderGraphView().revision;
	auto camera = CreateTestCamera(kWidth, kHeight);
	camera->SetPosition({0.0f, -4.0f, 2.0f});
	camera->SetTarPos({0.0f, 1.0f, 0.0f});
	vk::Extent2D extent{kWidth, kHeight};
	const auto expectReflections = [&] {
		m_renderer->Post(neurus::render::ResetAccumulationRequest{});
		ASSERT_NO_FATAL_FAILURE(DrawOneFrame(nullptr, camera));
		ASSERT_TRUE(m_renderer->LastGraphReport().compiled);
		ASSERT_TRUE(m_renderer->LastGraphReport().diagnostics.empty());
		auto& cache = m_renderer->GetRenderCache();
		const auto result = cache.GetResource("ssr/outputImage", extent)
			.ReadImageData(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
		const auto base = cache.GetResource("synthetic/sceneColor", extent)
			.ReadImageData(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
		const auto positions = cache.GetResource("synthetic/worldPosition", extent)
			.ReadImageData(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
		ASSERT_NE(result, nullptr);
		ASSERT_NE(base, nullptr);
		ASSERT_NE(positions, nullptr);
		const auto* output = reinterpret_cast<const uint16_t*>(result->GetPixelData().data());
		const auto* input = reinterpret_cast<const uint16_t*>(base->GetPixelData().data());
		const auto* position = reinterpret_cast<const uint16_t*>(positions->GetPixelData().data());
		const glm::vec3 eye = camera->GetPosition();
		const glm::vec3 forward = glm::normalize(camera->cam_tar - eye);
		const glm::vec3 right = glm::normalize(glm::cross(forward, glm::vec3(0, 0, 1)));
		const glm::vec3 up = glm::cross(right, forward);
		const float halfHeight = std::tan(glm::radians(camera->cam_pers) * 0.5f);
		const float aspect = camera->cam_w / camera->cam_h;
		int hitCandidates = 0, reflected = 0, misses = 0, backgrounds = 0;
		for (uint32_t y = 0; y < extent.height; ++y)
		{
			for (uint32_t x = 0; x < extent.width; ++x)
			{
				const size_t offset = (static_cast<size_t>(y) * extent.width + x) * 4;
				const auto expectUnchanged = [&] {
					for (size_t c = 0; c < 4; ++c)
						EXPECT_EQ(output[offset + c], input[offset + c]) << "pixel " << x << ',' << y;
				};
				if (HalfToFloat(position[offset + 3]) < 0.5f)
				{
					++backgrounds;
					expectUnchanged();
					continue;
				}
				const float nx = 2.0f * (static_cast<float>(x) + 0.5f) / extent.width - 1.0f;
				const float ny = 2.0f * (static_cast<float>(y) + 0.5f) / extent.height - 1.0f;
				// Independent ray construction and plane intersections; no SSR march
				// or uploaded matrix is reused to decide where reflections belong.
				const glm::vec3 ray = glm::normalize(forward + right * (nx * halfHeight * aspect) - up * (ny * halfHeight));
				if (ray.z >= -0.0001f || ray.y <= 0.0001f) continue;
				const glm::vec3 floor = eye + ray * (-eye.z / ray.z);
				if (std::abs(floor.x) >= 3.8f || floor.y < -1.8f || floor.y > 1.8f) continue;
				for (int c = 0; c < 3; ++c)
					EXPECT_NEAR(HalfToFloat(position[offset + c]), floor[c], 0.012f);
				const glm::vec3 reflection = glm::reflect(ray, glm::vec3(0, 0, 1));
				const glm::vec3 panel = floor + reflection * ((2.0f - floor.y) / reflection.y);
				if (std::abs(floor.x) < 0.5f && std::abs(floor.y) < 0.6f
					&& std::abs(panel.x) < 1.5f && panel.z > 0.3f && panel.z < 2.7f)
				{
					++hitCandidates;
					const float red = HalfToFloat(output[offset]);
					if (red > 0.15f && red > 4.0f * HalfToFloat(output[offset + 1])) ++reflected;
					EXPECT_EQ(output[offset + 3], input[offset + 3]);
				}
				else if (std::abs(panel.x) > 2.6f || panel.z > 3.6f)
				{
					++misses;
					expectUnchanged();
				}
			}
		}
		EXPECT_GE(hitCandidates, 6);
		EXPECT_GE(reflected, hitCandidates * 4 / 5) << "Analytic interior reflection hits";
		EXPECT_GE(misses, 10);
		EXPECT_GE(backgrounds, 10);
		EXPECT_EQ(editor.GetRenderGraphView().revision, graphRevision);
	};
	ASSERT_NO_FATAL_FAILURE(expectReflections());
	// Both custom passes keep their compiled shaders and graph edges throughout.
	camera->SetPosition({0.7f, -4.3f, 2.2f});
	camera->SetTarPos({0.2f, 1.0f, 0.1f});
	ASSERT_NO_FATAL_FAILURE(expectReflections());
	extent = vk::Extent2D{113, 79};
	m_renderer->HandleResize(extent.width, extent.height);
	camera->ChangeCamRatio(static_cast<float>(extent.width), static_cast<float>(extent.height));
	camera->ChangeCamPersp(52.0f);
	ASSERT_NO_FATAL_FAILURE(expectReflections());
}

TEST_F(RenderGraphPipelineTest, CustomShaderCompilationFailureUndoAndResizeKeepCorrectPixels)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	ASSERT_NO_FATAL_FAILURE(CreateRenderer());
	neurus::Editor editor(m_renderer.get(), m_defaults);
	editor.Initialize();
	editor.NewScene();
	editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraph{});
	std::string name, error;
	editor.GetEventQueue().Emit(neurus::editor::intent::AddRenderGraphNode{
		"CustomComputePass", "effect", &name, &error});
	ASSERT_TRUE(error.empty()) << error;
	editor.GetEventQueue().Emit(neurus::editor::intent::ConnectRenderGraph{
		{"fxaa", "outputFXAA"}, {name, "inputImage"}, &error});
	ASSERT_TRUE(error.empty()) << error;
	editor.GetEventQueue().Emit(neurus::editor::intent::ConnectRenderGraph{
		{name, "outputImage"}, {"", "color"}, &error});
	ASSERT_TRUE(error.empty()) << error;
	const auto graph = editor.GetRenderGraphView();
	editor.OnUIEvent(neurus::editor::intent::SelectGraphDocumentNode{
		{graph.projectEpoch, graph.graph->GetObjectID(), graph.revision}, name});
	editor.Edit();
	ASSERT_TRUE(editor.GetActiveShaderView().canCreate);
	editor.OnUIEvent(neurus::editor::intent::CreateEditorShader{editor.GetActiveShaderView().target});
	editor.Edit();
	const auto view = editor.GetActiveShaderView();
	ASSERT_FALSE(view.readOnly);
	ASSERT_EQ(view.stages.size(), 1u);
	const auto target = view.target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto editAndCompile = [&](const std::string& source) {
		editor.OnUIEvent(neurus::editor::intent::BeginEditorShaderEdit{target, stage});
		editor.OnUIEvent(neurus::editor::intent::SetEditorShaderCode{target, stage, source});
		editor.OnUIEvent(neurus::editor::intent::EndEditorShaderEdit{target, stage});
		editor.OnUIEvent(neurus::editor::intent::CompileEditorShader{target, stage, false});
		editor.Edit();
	};
	const auto source = [](const char* color) {
		return std::string("#version 450\n")
			+ "layout(local_size_x=8, local_size_y=4, local_size_z=1) in;\n"
			+ "layout(binding=0) uniform sampler2D inputImage;\n"
			+ "layout(rgba16f, binding=1) uniform writeonly image2D outputImage;\n"
			+ "void main() {\nivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
			+ "if (any(greaterThanEqual(p, imageSize(outputImage)))) return;\n"
			+ "imageStore(outputImage, p, vec4(" + color + ", 1.0));\n}\n";
	};
	vk::Extent2D extent{kWidth, kHeight};
	const auto expectColor = [&](uint16_t red, uint16_t green) {
		m_renderer->Post(neurus::render::ResetAccumulationRequest{});
		ASSERT_NO_FATAL_FAILURE(DrawOneFrame());
		ASSERT_TRUE(m_renderer->LastGraphReport().compiled);
		auto& output = m_renderer->GetRenderCache().GetResource("effect/outputImage", extent);
		const auto image = output.ReadImageData(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
		ASSERT_NE(image, nullptr);
		ASSERT_EQ(image->GetPixelData().size(), static_cast<size_t>(extent.width) * extent.height * 8);
		const auto* pixels = reinterpret_cast<const uint16_t*>(image->GetPixelData().data());
		// Check the last texel as well: a fixed 16x16 dispatch would miss it for this 8x4 shader.
		for (const size_t pixel : {size_t{0}, static_cast<size_t>(extent.width) * extent.height - 1})
		{
			EXPECT_EQ(pixels[pixel * 4], red);
			EXPECT_EQ(pixels[pixel * 4 + 1], green);
			EXPECT_EQ(pixels[pixel * 4 + 2], 0u);
			EXPECT_EQ(pixels[pixel * 4 + 3], 0x3c00u);
		}
	};

	editAndCompile(source("1.0, 0.0, 0.0"));
	ASSERT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	ASSERT_NO_FATAL_FAILURE(expectColor(0x3c00, 0));
	editAndCompile("#version 450\nvoid main() { invalid; }\n");
	EXPECT_FALSE(editor.GetActiveShaderView().error.empty());
	ASSERT_NO_FATAL_FAILURE(expectColor(0x3c00, 0));
	editAndCompile(source("0.0, 1.0, 0.0"));
	ASSERT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	ASSERT_NO_FATAL_FAILURE(expectColor(0, 0x3c00));
	editor.GetOperations().Undo();
	ASSERT_NO_FATAL_FAILURE(expectColor(0x3c00, 0));
	editor.GetOperations().Redo();
	ASSERT_NO_FATAL_FAILURE(expectColor(0, 0x3c00));

	extent = vk::Extent2D{101, 67};
	m_renderer->HandleResize(extent.width, extent.height);
	ASSERT_NO_FATAL_FAILURE(expectColor(0, 0x3c00));

	// A computation-graph edit must travel through the same explicit publication path.
	auto graphSource = source("graphTint(), 0.0, 0.0");
	graphSource.insert(graphSource.find("void main"), "float graphTint() { float t=0.25; if(t>0.3) { t*=2.0; } else { t+=0.125; } return t; }\n");
	editAndCompile(graphSource);
	ASSERT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	ASSERT_NO_FATAL_FAILURE(expectColor(0x3600, 0));
	EXPECT_FALSE(editor.GetActiveShaderView().stages.front().unit->graph);
	editor.OnUIEvent(neurus::editor::intent::CreateEditorShaderGraph{target});
	editor.Edit();
	const auto graphView = editor.GetActiveShaderView();
	const auto& unit = *graphView.stages.front().unit;
	ASSERT_TRUE(unit.graph);
	const auto constant = std::ranges::find_if(unit.graph->nodes, [](const auto& node) {
		return node->data.kind == neurus::ShaderNodeKind::Constant && node->data.value == "0.25";
	});
	ASSERT_NE(constant, unit.graph->nodes.end());
	neurus::editor::intent::EditEditorShaderGraph graphEdit;
	graphEdit.target = target;
	graphEdit.stage = stage;
	graphEdit.revision = unit.GetVersion();
	graphEdit.edit.kind = neurus::ShaderGraphEditKind::SetParameter;
	graphEdit.edit.node = (*constant)->data.id;
	graphEdit.edit.function = (*constant)->data.function;
	graphEdit.edit.parameter = "value";
	graphEdit.edit.value = "0.5";
	editor.OnUIEvent(graphEdit);
	editor.Edit();
	ASSERT_TRUE(editor.GetActiveShaderView().stages.front().unit->graphError.empty());
	ASSERT_NO_FATAL_FAILURE(expectColor(0x3600, 0));
	editor.OnUIEvent(neurus::editor::intent::CompileEditorShader{target, stage, false});
	editor.Edit();
	ASSERT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	ASSERT_NO_FATAL_FAILURE(expectColor(0x3c00, 0));
	editor.GetOperations().Undo();
	ASSERT_NO_FATAL_FAILURE(expectColor(0x3600, 0));
	editor.GetOperations().Redo();
	ASSERT_NO_FATAL_FAILURE(expectColor(0x3c00, 0));
}


TEST_F(RenderGraphPipelineTest, GeometryEmissionComposesInLinearSpaceBeforeGamma)
{
	if (!HasVulkan()) GTEST_SKIP() << "No Vulkan-capable GPU found.";
	ASSERT_NO_FATAL_FAILURE(CreateRenderer());
	ASSERT_NO_FATAL_FAILURE(DrawOneFrame());

	auto data = m_resources.Load<neurus::MeshData>();
	ASSERT_TRUE(data->LoadObjFromString(
		"v -0.8 0 -0.8\nv 0.8 0 -0.8\nv 0 0 0.8\n"
		"vn 0 -1 0\nf 1//1 2//1 3//1\n"));
	auto mesh = m_resources.Load<neurus::Mesh>();
	mesh->o_mesh = data;
	neurus::Scene scene;
	scene.UseMesh(mesh);
	auto camera = CreateTestCamera(kWidth, kHeight);
	scene.UseCamera(camera);
	scene.ActivateCamera(camera->GetObjectID());
	m_renderer->Post(neurus::render::UploadMeshRequest{mesh->GetObjectID(), data});
	neurus::RenderConfig config;
	config.r_transparent = true;

	for (const float strength : {0.0f, 2.0f})
	{
		std::shared_ptr<neurus::RenderShader> shader = neurus::ShaderLibrary::LoadRenderShader(
			"emission", "res/shaders/render/gbuffer.vert.glsl", "res/shaders/render/gbuffer.frag.glsl");
		ASSERT_NE(shader, nullptr);
		m_resources.Register(shader);
		auto& fragment = shader->GetFragment();
		fragment.code.insert(fragment.code.rfind('}'),
			"\ngEmissionColor = vec3(0.25, 0.5, 0.75);\ngEmissionStrength = " + std::to_string(strength) + ";\n");
		fragment.parsed = neurus::ShaderParser::ParseShaderCode(fragment.code, neurus::ShaderType::FRAGMENT);
		fragment.spv.clear();
		ASSERT_TRUE(shader->CompileToSpv());
		mesh->o_shader = shader;
		m_renderer->Post(neurus::render::MakeUploadShaderRequest(*shader));
		m_renderer->Post(neurus::render::MakeEnsurePipelineRequest(*shader));
		for (const float gamma : {1.0f, 2.0f})
		{
			SCOPED_TRACE("strength=" + std::to_string(strength) + " gamma=" + std::to_string(gamma));
			config.r_gamma = gamma;
			neurus::RenderFrameSnapshot snapshot;
			neurus::RenderContext context;
			PublishFrame(m_renderer->GetRenderCache(), context, snapshot, &scene, &config);
			m_renderer->Post(neurus::render::ResetAccumulationRequest{});
			ASSERT_NO_THROW(m_renderer->DrawFrame(context));
			m_renderer->WaitIdle();
			ASSERT_TRUE(m_renderer->LastGraphReport().compiled);
			auto read = [&](neurus::AttachmentName name) {
				return m_renderer->GetRenderCache().GetAttachment(name, {kWidth, kHeight})
					.ReadImageData(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
			};
			const auto color = read(neurus::AttachmentName::EmissionColor);
			const auto scalar = read(neurus::AttachmentName::EmissionStrength);
			const auto hdr = read(neurus::AttachmentName::HDRColor);
			const auto composed = read(neurus::AttachmentName::ComposedOutput);
			ASSERT_TRUE(color && scalar && hdr && composed);
			EXPECT_EQ(scalar->GetFormat(), neurus::PixelFormat::R32F);
			const size_t center = (kHeight / 2) * kWidth + kWidth / 2;
			const auto* values = reinterpret_cast<const float*>(scalar->GetPixelData().data());
			EXPECT_FLOAT_EQ(values[center], strength);
			EXPECT_FLOAT_EQ(values[0], 0.0f);
			const auto* emission = reinterpret_cast<const uint16_t*>(color->GetPixelData().data());
			const auto* lit = reinterpret_cast<const uint16_t*>(hdr->GetPixelData().data());
			const auto* result = reinterpret_cast<const uint16_t*>(composed->GetPixelData().data());
			ASSERT_GT(HalfToFloat(lit[4 * center + 3]), 0.99f);
			for (size_t channel = 0; channel < 3; ++channel)
			{
				const float expectedColor = 0.25f * static_cast<float>(channel + 1);
				EXPECT_FLOAT_EQ(HalfToFloat(emission[4 * center + channel]), expectedColor);
				EXPECT_EQ(emission[channel], 0u);
				const float expected = std::pow(HalfToFloat(lit[4 * center + channel])
					+ expectedColor * strength, 1.0f / gamma);
				EXPECT_NEAR(HalfToFloat(result[4 * center + channel]), expected, 0.003f);
			}
		}
	}
}
