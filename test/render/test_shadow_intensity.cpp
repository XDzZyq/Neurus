/**
 * @file test_shadow_intensity.cpp
 * @brief GPU test: renders cube+plane scene through GeometryPass → ShadowDepthPass →
 *        ShadowIntensityPass, reads back R8 shadow intensity data, and verifies
 *        against mathematically-computed expected shadow values.
 *
 * Mathematical verification:
 *   - Cube at [-0.5, 0.5] x [-0.5, 0.5] x [2.5, 3.5] (centre at (0,0,3))
 *   - Plane at z=0, spanning [-10, 10] in XY
 *   - Point light at (0, 0, 6), farPlane = Light::point_shadow_far = 10.0
 *   - Camera at (0, 0.001, 2) looking at (0, 0, 0), FOV=75°, 256×256
 *   - Unproject each pixel to world-space; intersect with plane; ray-AABB
 *     test to determine shadow = 1.0 (occluded) or 0.0 (lit).
 *   - Tolerance: ±2/255 for binary shadow values.
 *
 * Reference image regression:
 *   - First run: generates reference PNG → GTEST_SKIP
 *   - Second run: compares pixel-by-pixel with ±2 tolerance → PASS
 */

#include <gtest/gtest.h>

#include "shared/TestVulkanShared.hpp"
#include "shared/TestSimpleShadow.hpp"

#include "shader/ComputeShader.hpp"
#include "shader/RenderShader.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/ShaderLibrary.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"

#include "render/passes/ShadowDepthPass.hpp"
#include "render/passes/ShadowIntensityPass.hpp"
#include "render/passes/GeometryPass.hpp"
#include "render_api/RenderContext.hpp"
#include "render/Image.hpp"
#include "render/Screenshot.hpp"
#include "render/HaltonSequence.hpp"
#include "render/Barrier.hpp"
#include "render/RenderCache.hpp"
#include "render/UploadManager.hpp"
#include "render/render_graph/PassBindings.hpp"
#include "asset/data/ImageData.hpp"
#include "scene/Camera.hpp"
#include "scene/Light.hpp"
#include "scene/Scene.hpp"

#include "shared/TestReferenceImage.hpp"



#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iostream>
#include <memory>
#include <optional>
#include <vector>

using namespace neurus;

class ShadowIntensityTest : public VulkanTestShared
{
protected:
	static constexpr uint32_t kRes       = 256;
	static constexpr float    kTolerance = 2.0f / 255.0f;

	void SetUp() override
	{
		VulkanTestShared::SetUp();
		if (!m_hasVulkan) return;
		auto& pd = PhysicalDevice();
		m_renderCache = std::make_unique<RenderCache>(*m_device, pd);
		m_renderCache->SetLightingCache(
		std::make_unique<neurus::LightingCache>(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily));
		m_geometryPass = std::make_unique<GeometryPass>(
			*m_renderCache, *m_device, pd);
		m_shadowDepthPass = std::make_unique<ShadowDepthPass>(
			*m_renderCache, *m_device, pd, *m_queue, m_graphicsQueueFamily,
			ShadowDepthPass::kDefaultResolution);
		m_shadowIntensityPass = std::make_unique<ShadowIntensityPass>(
			*m_renderCache, *m_device, pd, 1u);
	}
	void TearDown() override { VulkanTestShared::TearDown(); }

	static float ComputeExpectedShadow(uint32_t px, uint32_t py,
		const glm::mat4& invProjView, const glm::vec3& cameraPos,
		const glm::vec3& lightPos, const glm::vec3& cubeAABBLo,
		const glm::vec3& cubeAABBHi)
	{
		const float ndcX = 2.0f * (px + 0.5f) / kRes - 1.0f;
		const float ndcY = 2.0f * (py + 0.5f) / kRes - 1.0f;
		const glm::vec4 wn4 = invProjView * glm::vec4(ndcX, ndcY, 0.0f, 1.0f);
		const glm::vec3 wn = glm::vec3(wn4) / wn4.w;
		const glm::vec3 rd = glm::normalize(wn - cameraPos);

		const float tP = -cameraPos.z / rd.z;
		if (tP <= 0.0f) return 0.0f;
		const glm::vec3 pHit = cameraPos + tP * rd;
		if (std::abs(pHit.x) > 10.0f || std::abs(pHit.y) > 10.0f) return 0.0f;

		const glm::vec3 tf = pHit - lightPos;
		const float df = glm::length(tf);
		const glm::vec3 ld = tf / df;
		constexpr float eps = 0.001f;
		float tMin = eps, tMax = df;
		for (int a = 0; a < 3; ++a)
		{
			const float o = (&lightPos.x)[a], d = (&ld.x)[a];
			const float lo = (&cubeAABBLo.x)[a], hi = (&cubeAABBHi.x)[a];
			if (std::abs(d) > 1e-7f)
			{
				const float t1 = (lo - o) / d, t2 = (hi - o) / d;
				tMin = std::max(tMin, std::min(t1, t2));
				tMax = std::min(tMax, std::max(t1, t2));
			}
			else if (o < lo || o > hi) return 0.0f;
		}
		return (tMin < tMax) ? 1.0f : 0.0f;
	}

	std::unique_ptr<RenderCache>         m_renderCache;
	std::unique_ptr<GeometryPass>        m_geometryPass;
	std::unique_ptr<ShadowDepthPass>     m_shadowDepthPass;
	std::unique_ptr<ShadowIntensityPass> m_shadowIntensityPass;
};

TEST_F(ShadowIntensityTest, ShadowIntensity_MatchesExpectedAndReference)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto& pd = PhysicalDevice();
	const vk::Extent2D renderExtent(kRes, kRes);

	// -------------------------------------------------------------------
	// Step 1: Load test scene
	// -------------------------------------------------------------------
	auto shadowRes = neurus::test::LoadSimpleShadow(m_resources,
		*m_device, pd, *m_queue, m_graphicsQueueFamily);
	ASSERT_EQ(shadowRes.scene->mesh_list.size(), 2u);

	// Pre-register GPU resources before pass recording
	VulkanTestShared::EnsureMeshesUploaded(*m_renderCache, *shadowRes.scene, *m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
	VulkanTestShared::EnsureLightShadowsUploaded(*m_renderCache, *shadowRes.scene, *m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);

	const auto& camera   = shadowRes.scene->cam_list.begin()->second;
	const int   lightUID = shadowRes.scene->light_list.begin()->first;
	const auto& light    = shadowRes.scene->light_list.begin()->second;

	const glm::vec3 lightPos  = light->GetPosition();
	const glm::vec3 cubePos   = shadowRes.cubePos;
	const glm::vec3 cameraPos = camera->GetPosition();
	const glm::vec3 cubeAABBLo(cubePos.x - 0.5f, cubePos.y - 0.5f, cubePos.z - 0.5f);
	const glm::vec3 cubeAABBHi(cubePos.x + 0.5f, cubePos.y + 0.5f, cubePos.z + 0.5f);

	camera->ChangeCamRatio(static_cast<float>(kRes), static_cast<float>(kRes));
	const CameraUBOData camUBO = VulkanTestShared::ComputeCameraUBO(*camera);
	const glm::mat4 invProjView = glm::inverse(camUBO.viewProj);

	NEURUS_LOG("[ShadowIntensityTest] cube@("
	           << cubePos.x << "," << cubePos.y << "," << cubePos.z << ")"
	           << " light@(" << lightPos.x << "," << lightPos.y << "," << lightPos.z << ")"
	           << " camera@(" << cameraPos.x << "," << cameraPos.y << "," << cameraPos.z << ")");

	// -------------------------------------------------------------------
	// Step 2: One shared RenderContext for all three passes
	// -------------------------------------------------------------------
	RenderFrameSnapshot snap;
	RenderContext ctx{};
	ctx.width = renderExtent.width; ctx.height = renderExtent.height;
	const RenderConfig config = ShadowReferenceConfig();

	// -------------------------------------------------------------------
	// Step 3: Record all passes in a single command buffer
	// -------------------------------------------------------------------
	{
		auto& cmd = BeginCmd();
		PublishFrame(*m_renderCache, ctx, snap, shadowRes.scene.get(), &config);
		RecordPass(*m_geometryPass, *cmd, *m_renderCache, ctx);
		RecordPass(*m_shadowDepthPass, *cmd, *m_renderCache, ctx);
		RecordPass(*m_shadowIntensityPass, *cmd, *m_renderCache, ctx);
		EndSubmitWait(cmd);
	}

	// -------------------------------------------------------------------
	// Step 4: Read back R8 shadow intensity from the layered array
	// -------------------------------------------------------------------
	auto& intensityArray = m_renderCache->GetShadowIntensityArray(renderExtent);
	const std::optional<uint32_t> layerOpt =
		m_renderCache->GetShadowIntensityLayer(lightUID, renderExtent);
	ASSERT_TRUE(layerOpt.has_value()) << "Light UID " << lightUID << " has no shadow intensity layer";
	const uint32_t layer = *layerOpt;
	const vk::DeviceSize bufSize = static_cast<vk::DeviceSize>(kRes) * kRes;
	std::vector<uint8_t> u8ShadowData(kRes * kRes);
	{
		auto& cmd = BeginCmd();
		Barrier::Transition(*cmd, intensityArray, ImageState::TransferSrc);
		vk::raii::Buffer stagingBuf(*m_device,
			vk::BufferCreateInfo({}, bufSize, vk::BufferUsageFlagBits::eTransferDst));
		auto memReqs = stagingBuf.getMemoryRequirements();
		uint32_t memType = VulkanTestShared::FindMemoryType(pd, memReqs.memoryTypeBits,
			vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
		ASSERT_LT(memType, UINT32_MAX);
		vk::raii::DeviceMemory stagingMem(*m_device, vk::MemoryAllocateInfo(memReqs.size, memType));
		stagingBuf.bindMemory(*stagingMem, 0);
		vk::BufferImageCopy copy{};
		copy.imageSubresource = vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, layer, 1);
		copy.imageExtent = vk::Extent3D(kRes, kRes, 1);
		cmd.copyImageToBuffer(*intensityArray.ImageHandle(),
		                      vk::ImageLayout::eTransferSrcOptimal, *stagingBuf, copy);
		EndSubmitWait(cmd);
		void* mapped = stagingMem.mapMemory(0, bufSize);
		std::memcpy(u8ShadowData.data(), mapped, bufSize);
		stagingMem.unmapMemory();
	}

	std::vector<float> actualShadow(kRes * kRes);
	for (size_t i = 0; i < kRes * kRes; ++i)
		actualShadow[i] = static_cast<float>(u8ShadowData[i]) / 255.0f;

	// -------------------------------------------------------------------
	// Step 5: Compute expected shadow + pixel-by-pixel validation
	// -------------------------------------------------------------------
	std::vector<float> expectedShadow(kRes * kRes);
	for (uint32_t py = 0; py < kRes; ++py)
		for (uint32_t px = 0; px < kRes; ++px)
			expectedShadow[py * kRes + px] = ComputeExpectedShadow(
				px, py, invProjView, cameraPos, lightPos, cubeAABBLo, cubeAABBHi);

	int shadowedExp = 0, litExp = 0, shadowedAct = 0, litAct = 0;
	int badCount = 0, totalPixels = kRes * kRes;

	for (uint32_t py = 0; py < kRes; ++py)
	{
		for (uint32_t px = 0; px < kRes; ++px)
		{
			const float exp = expectedShadow[py * kRes + px];
			const float act = actualShadow[py * kRes + px];
			if (exp > 0.5f) ++shadowedExp; else ++litExp;
			if (act > 0.5f) ++shadowedAct; else ++litAct;
			if (std::abs(act - exp) > kTolerance && ++badCount <= 5)
				std::cout << "[ShadowIntensity] BAD(" << px << "," << py
				          << "): act=" << act << " exp=" << exp << std::endl;
		}
	}

	std::cout << "[ShadowIntensity] GPU: shadowed=" << shadowedAct
	          << " lit=" << litAct
	          << " | Expected: shadowed=" << shadowedExp
	          << " lit=" << litExp
	          << " | Bad:" << badCount
	          << " (tol=" << kTolerance << ")"
	          << std::endl;

	EXPECT_GT(shadowedAct, 50) << "Expected at least 50 shadowed pixels";
	EXPECT_GT(litAct, 100)     << "Expected at least 100 lit pixels";
	EXPECT_EQ(badCount, 0) << badCount << " of " << totalPixels
		<< " pixel(s) differ from analytically-expected shadow (tol=" << kTolerance << ")";

	// -------------------------------------------------------------------
	// Step 6: Reference image regression
	// -------------------------------------------------------------------
	{
		const std::string refPath =
			neurus::test::ReferencePath::Make("shadow_intensity/ShadowIntensity.png");
		ImageData img(u8ShadowData.data(), kRes, kRes, PixelFormat::R8U);
		ASSERT_TRUE(img.SavePNG(refPath + ".tmp")) << "Failed to save shadow intensity PNG";
		const int refResult = neurus::test::CheckReferenceOrGenerate(refPath, 2);
		if (refResult < 0)
			GTEST_SKIP() << "Reference image generated. Re-run the test to compare.";
		else
			EXPECT_EQ(refResult, 0) << refResult << " pixel(s) differ from reference";
	}
}

TEST_F(ShadowIntensityTest, AreaPlaneSampling_ProducesSoftShadowReference)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";
	auto& pd = PhysicalDevice();
	auto resources = test::LoadSimpleShadow(m_resources, *m_device, pd, *m_queue, m_graphicsQueueFamily);
	auto light = resources.scene->light_list.begin()->second;
	light->light_type = AREALIGHT;
	light->SetRotation(glm::vec3(-90.0f, 0.0f, 0.0f));
	light->SetScale(glm::vec3(0.6f));
	light->SetRatio(1.75f);
	// The point fixture sees only +/-1.53 at the receiver. The finite rectangle
	// broadens its penumbra beyond that crop; frame +/-2.86 to retain lit ground.
	resources.scene->cam_list.begin()->second->ChangeCamPersp(110.0f);
	EnsureMeshesUploaded(*m_renderCache, *resources.scene, *m_device, pd, *m_queue, m_graphicsQueueFamily);
	EnsureLightShadowsUploaded(*m_renderCache, *resources.scene, *m_device, pd, *m_queue, m_graphicsQueueFamily);
	const RenderConfig config = ShadowReferenceConfig();
	RenderContext ctx{.width = kRes, .height = kRes};
	RenderFrameSnapshot snapshot;
	for (uint32_t sample = 0; sample < 32; ++sample)
	{
		ctx.iteration = sample;
		ctx.planeJitter = glm::vec2(2.0f * HaltonSequence::Halton2(sample + 1) - 1.0f,
			2.0f * HaltonSequence::Halton3(sample + 1) - 1.0f);
		PublishFrame(*m_renderCache, ctx, snapshot, resources.scene.get(), &config);
		auto& cmd = BeginCmd();
		if (sample == 0)
			RecordPass(*m_geometryPass, *cmd, *m_renderCache, ctx);
		// Every sample needs depth rendered from its own emitter position.
		RecordPass(*m_shadowDepthPass, *cmd, *m_renderCache, ctx);
		RecordPass(*m_shadowIntensityPass, *cmd, *m_renderCache, ctx);
		EndSubmitWait(cmd);
	}
	const auto layer = m_renderCache->GetShadowIntensityLayer(light->GetObjectID(), {kRes, kRes});
	ASSERT_TRUE(layer.has_value());
	const auto ref = test::ReferencePath::Make("area/AreaPlaneShadow.png");
	ASSERT_TRUE(Screenshot::CaptureImageLayer(*m_device, pd, *m_queue, m_graphicsQueueFamily,
		m_renderCache->GetShadowIntensityArray({kRes, kRes}), *layer, ref + ".tmp"));
	const ImageData captured(ref + ".tmp");
	size_t softPixels = 0, litPixels = 0, darkPixels = 0;
	const auto& pixels = captured.GetPixelData();
	for (size_t i = 0; i < pixels.size(); i += 4)
	{
		if (pixels[i] > 10 && pixels[i] < 245) ++softPixels;
		if (pixels[i] <= 10) ++litPixels;
		if (pixels[i] >= 245) ++darkPixels;
	}
	EXPECT_GT(softPixels, 100u);
	EXPECT_GT(litPixels, 100u);
	EXPECT_GT(darkPixels, 100u);
	const int reference = test::CheckReferenceOrGenerate(ref, 2, 0.01);
	if (reference == -1) GTEST_SKIP() << "Area shadow reference generated; rerun to compare.";
	EXPECT_EQ(reference, 0);
}

TEST_F(ShadowIntensityTest, CameraGraphBufferReachesEveryLightAcrossFrameSlots)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";
	const vk::Extent2D extent{32, 32};
	auto& pd = PhysicalDevice();
	auto scene = test::LoadSimpleShadow(m_resources, *m_device, pd, *m_queue, m_graphicsQueueFamily);
	auto secondLight = m_resources.Load<Light>(LightType::POINTLIGHT, 10.0f, glm::vec3(1.0f));
	secondLight->SetPosition(glm::vec3(2.0f, 0.0f, 6.0f));
	scene.scene->UseLight(secondLight);
	ASSERT_EQ(scene.scene->light_list.size(), 2u);
	EnsureMeshesUploaded(*m_renderCache, *scene.scene, *m_device, pd, *m_queue, m_graphicsQueueFamily);
	EnsureLightShadowsUploaded(*m_renderCache, *scene.scene, *m_device, pd, *m_queue, m_graphicsQueueFamily);
	const auto& camera = scene.scene->cam_list.begin()->second;
	camera->ChangeCamRatio(static_cast<float>(extent.width), static_cast<float>(extent.height));

	BuiltInRenderData defaults;
	auto shader = defaults.CreatePassShader("ShadowIntensityPass", "Shadow camera binding probe");
	auto& stage = shader->GetStage(ShaderType::COMPUTE);
	const auto main = stage.code.find("void main()");
	ASSERT_NE(main, std::string::npos);
	stage.code.insert(main,
		"layout(std140, set=0, binding=5) uniform CameraUBO { mat4 viewProj; mat4 view; } camera;\n");
	const std::string original = "vec4(newAccum)";
	const auto store = stage.code.find(original);
	ASSERT_NE(store, std::string::npos);
	// Retain baseline descriptor/push-constant uses, while giving each layer
	// a distinct output driven primarily by the live camera matrix.
	stage.code.replace(store, original.size(),
		"vec4(0.4 + 0.05 * camera.view[3].z + 0.1 * float(layerIndex) + 0.001 * newAccum)");
	ASSERT_NO_THROW(ShaderLibrary::CompileEditedUnit(stage, ShaderType::COMPUTE, "Shadow camera binding probe", false));
	ASSERT_NO_THROW(ValidatePassShader("ShadowIntensityPass", *shader, defaults));
	auto selected = UploadManager::UploadShader(*m_device, render::MakeUploadShaderRequest(*shader));
	ShadowIntensityPass pass(*m_device, pd, 2, std::move(selected),
		m_renderCache->EnsureDefaultShader("sun_shadow_eval"));

	std::array<uint32_t, 2> layers{};
	size_t lightIndex = 0;
	for (const auto& [uid, light] : scene.scene->light_list)
	{
		const auto layer = m_renderCache->GetShadowIntensityLayer(uid, extent);
		ASSERT_TRUE(layer.has_value());
		layers[lightIndex++] = *layer;
	}
	ASSERT_NE(layers[0], layers[1]);
	const vk::DeviceSize layerBytes = static_cast<vk::DeviceSize>(extent.width) * extent.height;
	const vk::DeviceSize bytes = layerBytes * layers.size();
	vk::raii::Buffer staging(*m_device, vk::BufferCreateInfo({}, bytes, vk::BufferUsageFlagBits::eTransferDst));
	const auto requirements = staging.getMemoryRequirements();
	const auto memoryType = FindMemoryType(pd, requirements.memoryTypeBits,
		vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
	ASSERT_NE(memoryType, UINT32_MAX);
	vk::raii::DeviceMemory memory(*m_device, vk::MemoryAllocateInfo(requirements.size, memoryType));
	staging.bindMemory(*memory, 0);
	const RenderConfig config = ShadowReferenceConfig();
	RenderFrameSnapshot snapshot;
	RenderContext ctx{.width = extent.width, .height = extent.height};
	const std::array<GraphBufferPortBinding, 1> bindings = {{{"camera", 5, vk::DescriptorType::eUniformBuffer}}};
	float previousCameraSignal = -1.0f;
	for (uint32_t frame = 0; frame < 3; ++frame)
	{
		ctx.frameIndex = frame % 2;
		SCOPED_TRACE("frame slot " + std::to_string(ctx.frameIndex));
		camera->SetPosition(glm::vec3(0.0f, 0.001f, 2.0f + 2.0f * static_cast<float>(frame)));
		camera->SetTarPos(glm::vec3(0.0f));
		PublishFrame(*m_renderCache, ctx, snapshot, scene.scene.get(), &config);
		const float cameraSignal = 0.4f + 0.05f * camera->GetViewMatrix()[3].z;
		if (frame) ASSERT_GT(std::abs(cameraSignal - previousCameraSignal), 0.04f);
		previousCameraSignal = cameraSignal;
		auto& intensity = m_renderCache->GetShadowIntensityArray(extent);
		PassResources resources;
		resources.SetInput("gPosition", &m_renderCache->GetAttachment(AttachmentName::Position, extent));
		resources.SetOutput("outputShadow", &intensity);
		resources.SetInputBuffer("camera", m_renderCache->GetCameraGPU().GetDescriptorInfo());
		auto& cmd = BeginCmd();
		RecordPass(*m_geometryPass, *cmd, *m_renderCache, ctx);
		RecordPass(*m_shadowDepthPass, *cmd, *m_renderCache, ctx);
		WritePassBindings(pass, *m_renderCache, ctx, resources, {}, bindings);
		const auto stats = pass.Record(*cmd, PassFrame{*m_renderCache, ctx, std::move(resources), ctx.frameIndex});
		EXPECT_EQ(stats.dispatches, 2u);
		Barrier::Transition(*cmd, intensity, ImageState::TransferSrc);
		for (size_t i = 0; i < layers.size(); ++i)
		{
			vk::BufferImageCopy copy{};
			copy.bufferOffset = layerBytes * i;
			copy.imageSubresource = vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, layers[i], 1);
			copy.imageExtent = vk::Extent3D(extent.width, extent.height, 1);
			cmd.copyImageToBuffer(*intensity.ImageHandle(), vk::ImageLayout::eTransferSrcOptimal, *staging, copy);
		}
		EndSubmitWait(cmd);
		const auto* pixels = static_cast<const uint8_t*>(memory.mapMemory(0, bytes));
		for (size_t i = 0; i < layers.size(); ++i)
		{
			const float expected = cameraSignal + 0.1f * static_cast<float>(layers[i]);
			size_t wrongPixels = 0;
			for (size_t pixel = 0; pixel < layerBytes; ++pixel)
				if (std::abs(static_cast<float>(pixels[i * layerBytes + pixel]) / 255.0f - expected) > kTolerance)
					++wrongPixels;
			EXPECT_EQ(wrongPixels, 0u) << "shadow layer " << layers[i] << " did not consume the current camera buffer";
		}
		memory.unmapMemory();
	}
}

TEST_F(ShadowIntensityTest, AreaSingleSampleMatchesTranslatedCubemapSource)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";
	auto& pd = PhysicalDevice();
	auto resources = test::LoadSimpleShadow(m_resources, *m_device, pd, *m_queue, m_graphicsQueueFamily);
	auto light = resources.scene->light_list.begin()->second;
	light->SetRotation(glm::vec3(-55.0f, 20.0f, 30.0f));
	light->SetScale(glm::vec3(1.2f, 0.8f, 0.6f));
	light->SetRatio(1.75f);
	light->SetRadius(0.0f);
	resources.scene->cam_list.begin()->second->ChangeCamPersp(110.0f);
	EnsureMeshesUploaded(*m_renderCache, *resources.scene, *m_device, pd, *m_queue, m_graphicsQueueFamily);
	EnsureLightShadowsUploaded(*m_renderCache, *resources.scene, *m_device, pd, *m_queue, m_graphicsQueueFamily);
	RenderConfig config = ShadowReferenceConfig();
	config.r_sample_pf = 1;
	config.r_sampling_count = 1;
	RenderContext ctx{.width = kRes, .height = kRes};
	ctx.jitter = glm::vec3(0.3f, -0.4f, 0.5f);
	RenderFrameSnapshot snapshot;
	const glm::vec3 center = light->GetPosition();
	const glm::mat4 model = light->GetModelMatrix();
	const auto capture = [&]() {
		PublishFrame(*m_renderCache, ctx, snapshot, resources.scene.get(), &config);
		auto& cmd = BeginCmd();
		RecordPass(*m_geometryPass, *cmd, *m_renderCache, ctx);
		RecordPass(*m_shadowDepthPass, *cmd, *m_renderCache, ctx);
		RecordPass(*m_shadowIntensityPass, *cmd, *m_renderCache, ctx);
		EndSubmitWait(cmd);
		const auto layer = m_renderCache->GetShadowIntensityLayer(light->GetObjectID(), {kRes, kRes});
		if (!layer) throw std::runtime_error("Missing single-sample shadow layer");
		const auto path = test::ReferencePath::Make("area/AreaSingleSample.png.tmp");
		if (!Screenshot::CaptureImageLayer(*m_device, pd, *m_queue, m_graphicsQueueFamily,
			m_renderCache->GetShadowIntensityArray({kRes, kRes}), *layer, path))
			throw std::runtime_error("Cannot capture single-sample shadow");
		return ImageData(path).GetPixelData();
	};
	std::vector<uint8_t> previous;
	for (const glm::vec2 sample : {glm::vec2(0.75f, -0.5f), glm::vec2(-0.75f, 0.5f)})
	{
		light->light_type = AREALIGHT;
		light->SetPosition(center);
		ctx.planeJitter = sample;
		const auto area = capture();
		// Zero-radius spot: same cubemap and far plane, no area sampling logic.
		light->light_type = SPOTLIGHT;
		light->SetPosition(center + glm::vec3(model[0]) * light->area_ratio * sample.x
			- glm::vec3(model[2]) * sample.y);
		const auto translated = capture();
		size_t different = 0, lit = 0, shadowed = 0, soft = 0;
		for (size_t i = 0; i < area.size(); i += 4)
		{
			if (area[i] != translated[i]) ++different;
			if (area[i] == 0) ++lit;
			else if (area[i] == 255) ++shadowed;
			else ++soft;
		}
		EXPECT_EQ(different, 0u) << "Depth and intensity must use the same sampled emitter position";
		EXPECT_GT(lit, 100u);
		EXPECT_GT(shadowed, 100u);
		EXPECT_EQ(soft, 0u) << "One subsample must produce a hard shadow";
		if (!previous.empty()) EXPECT_NE(area, previous) << "Moving the sample must move the shadow";
		previous = area;
	}
}
