/**
 * @file test_lighting.cpp
 * @brief Tests for LightingPass - PBR Cook-Torrance GGX compute shader.
 *
 * Validates:
 *   - LightingPass constructor creates a valid pipeline
 *   - Single point light dispatch produces non-zero HDR output
 *   - G-Buffer reading and HDR writing work correctly
 *   - Push constants (light count, camera pos, view matrix) are consumed
 *   - PointLightStruct SSBO layout matches shader expectation
 *
 * @note Requires a Vulkan 1.4-capable GPU. Skipped in CI without GPU.
 */

#include <gtest/gtest.h>

#include "shared/TestVulkanShared.hpp"

#include "render/RenderCache.hpp"
#include "render_api/RenderContext.hpp"
#include "render/UploadManager.hpp"
#include "render/resources/LightingCache.hpp"
#include "render/passes/GeometryPass.hpp"
#include "render/passes/LightingPass.hpp"
#include "render/buffers/GPUBuffer.hpp"
#include "render/buffers/IndexBuffer.hpp"
#include "render/buffers/VertexBuffer.hpp"

#include "scene/Light.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"

#include "asset/data/MeshData.hpp"
#include "shared/TestReferenceImage.hpp"
#include "render/Screenshot.hpp"
#include <cmath>

#include <glm/gtc/matrix_transform.hpp>

#include <array>
#include <memory>
#include <string>

using namespace neurus;

// ---------------------------------------------------------------------------
// Test fixture
// ---------------------------------------------------------------------------

/**
 * @brief GPU test fixture for LightingPass.
 *
 * Creates a headless Vulkan device, G-Buffer attachments, renders a triangle
 * via GeometryPass, then dispatches the PBR lighting compute shader and
 * reads back the HDR colour output.
 */
class LightingPassTest : public VulkanTestShared
{
protected:
	void SetUp() override
	{
		VulkanTestShared::SetUp();
		if (!m_hasVulkan) return;

		auto& pd = PhysicalDevice();

		// --- Check push-constant size support ---
		const auto& limits = pd.getProperties().limits;
		if (limits.maxPushConstantsSize < sizeof(LightingPushConstants))
		{
			m_hasVulkan = false;
			return;
		}

		// --- Attachment manager (G-Buffer + HDR color + depth) - attachments created lazily ---
		m_renderCache = std::make_unique<RenderCache>(*m_device, pd);
		m_renderCache->SetLightingCache(
		std::make_unique<neurus::LightingCache>(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily));

		// --- Upload manager for CPU→GPU struct conversion ---

		// --- Geometry pass ---
		m_geometryPass = std::make_unique<GeometryPass>(
			*m_renderCache, *m_device, pd);

		// --- Lighting pass ---
		m_lightingPass = std::make_unique<LightingPass>(
			*m_renderCache, *m_device, pd,
			2u);                          // numSets = kMaxFramesInFlight
	}

	/**
	 * @brief Renders the test triangle into the G-Buffer.
	 *
	 * Creates a test scene with camera, uploads meshes, and records
	 * the geometry pass. Camera is registered on the scene so passes
	 * can retrieve it via scene->GetActiveCamera().
	 */
	void RenderTestTriangle()
	{
		// Transition GBuffer → renderable
		VulkanTestShared::TransitionGbufferToColorAttachment(*m_renderCache, {kRenderWidth, kRenderHeight}, *this);

		// Build test triangle mesh from inline OBJ data
		const std::string triObj =
			"o TestTriangle\n"
			"v  0.0  0.0 -0.5\n"
			"v  0.5  0.0  0.5\n"
			"v -0.5  0.0  0.5\n"
			"vn 0.0 -1.0 0.0\n"
			"vn 0.0 -1.0 0.0\n"
			"vn 0.0 -1.0 0.0\n"
			"vt 0.5 1.0\n"
			"vt 1.0 0.0\n"
			"vt 0.0 0.0\n"
			"f 1/1/1 2/2/2 3/3/3\n";

		auto meshData = m_resources.Load<MeshData>();
		meshData->LoadObjFromString(triObj);
		auto mesh = m_resources.Load<Mesh>();
		mesh->o_mesh = meshData;

		Scene testScene;
		testScene.UseMesh(mesh);

		VulkanTestShared::EnsureMeshesUploaded(*m_renderCache, testScene, *m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);

		auto testCam = VulkanTestShared::CreateTestCamera(kRenderWidth, kRenderHeight);
		testScene.UseCamera(testCam);
		testScene.ActivateCamera(testCam->GetObjectID());

		{
			auto& cmd = BeginCmd();
			RenderFrameSnapshot frameSnapshot;
			RenderContext ctx{
				.width = kRenderWidth, .height = kRenderHeight,
			};
			PublishFrame(*m_renderCache, ctx, frameSnapshot, &testScene);
			RecordPass(*m_geometryPass, *cmd, *m_renderCache, ctx);
			EndSubmitWait(cmd);
		}
	}

	// --- Constants ---
	static constexpr uint32_t kRenderWidth  = 128;
	static constexpr uint32_t kRenderHeight = 128;

	// --- Render pass infrastructure ---
	std::unique_ptr<RenderCache>  m_renderCache;


	// --- Systems under test ---
	std::unique_ptr<GeometryPass>  m_geometryPass;
	std::unique_ptr<LightingPass>  m_lightingPass;
};

// ---------------------------------------------------------------------------
// 1. Constructor - pipeline is created successfully
// ---------------------------------------------------------------------------

TEST_F(LightingPassTest, Constructor_CreatesValidPipeline)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	ASSERT_NE(m_lightingPass, nullptr);
	for (unsigned table = 1; table <= 2; ++table)
	{
		const Texture& ltc = m_renderCache->GetLightingCache()->GetLTC(table);
		EXPECT_EQ(ltc.MipLevels(), 1u);
		EXPECT_EQ(ltc.GetImage()->State(), ImageState::ColorShaderRead);
	}

	const auto overrides = m_lightingPass->GraphPortAccessOverrides();
	ASSERT_EQ(overrides.size(), 6u);
	for (const auto& override : overrides)
	{
		SCOPED_TRACE(std::string(override.port));
		EXPECT_EQ(override.direction, PortDirection::Input);
		EXPECT_EQ(override.usage, GraphImageUsage::SampledRead);
		EXPECT_EQ(override.phase, GraphAccessPhase::Pass);
		const bool whiteFallback = override.port == "U_AO";
		const bool blackFallback = override.port == "U_Irradiance"
		                        || override.port == "U_Prefiltered"
		                        || override.port == "U_ShadowArray";
		EXPECT_EQ(override.clearWhenUndefined.has_value(), whiteFallback || blackFallback);
		if (whiteFallback || blackFallback)
			for (const float value : override.clearWhenUndefined->float32)
				EXPECT_EQ(value, whiteFallback ? 1.0f : 0.0f);
	}
}

// ---------------------------------------------------------------------------
// 2. PointLightStruct - size matches shader expectation (std140, 48 bytes)
// ---------------------------------------------------------------------------

static_assert(sizeof(PointLightStruct) == 48u);

// ---------------------------------------------------------------------------
// 3. LightingPushConstants - size matches shader expectation (176 bytes)
// ---------------------------------------------------------------------------

static_assert(sizeof(LightingPushConstants) == 176u);

// ---------------------------------------------------------------------------
// 4. Non-copyable / movable
// ---------------------------------------------------------------------------

static_assert(!std::is_copy_constructible_v<LightingPass>,
              "LightingPass must not be copy-constructible");
static_assert(!std::is_copy_assignable_v<LightingPass>,
              "LightingPass must not be copy-assignable");

static_assert(std::is_move_constructible_v<LightingPass>,
              "LightingPass must be move-constructible");
static_assert(std::is_move_assignable_v<LightingPass>,
              "LightingPass must be move-assignable");

// ---------------------------------------------------------------------------
// 5. Single point light - dispatch produces non-zero HDR output
// ---------------------------------------------------------------------------

TEST_F(LightingPassTest, SinglePointLight_ProducesNonZeroOutput)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	// --- Step 1: Render test triangle into G-Buffer ---
	RenderTestTriangle();

	// --- Step 2: Upload point light via UploadManager → RenderCache ---
	{
		Scene scene;
		auto light = m_resources.Load<Light>(LightType::POINTLIGHT, 50.0f, glm::vec3(1.0f, 1.0f, 1.0f));
		light->SetPosition(glm::vec3(0.0f, 0.0f, 3.0f));  // Z-up: above the triangle
		scene.UseLight(light);

		auto lightDict = m_uploadManager->UploadLighting(scene.light_list);
		m_renderCache->UpdateLighting(lightDict);
	}

	// --- Step 3: Record lighting pass ---
	{
		auto& cmd = BeginCmd();

		Scene scene;
		auto testCam = VulkanTestShared::CreateTestCamera(kRenderWidth, kRenderHeight);
		scene.UseCamera(testCam);
		scene.ActivateCamera(testCam->GetObjectID());

		RenderFrameSnapshot frameSnapshot;
		RenderContext ctx{
			.width = kRenderWidth, .height = kRenderHeight,
			.frameIndex = 0,
		};
		PublishFrame(*m_renderCache, ctx, frameSnapshot, &scene);
		RecordPass(*m_lightingPass, *cmd, *m_renderCache, ctx);

		EndSubmitWait(cmd);
	}

	// --- Step 4: Read back HDR output ---
	std::vector<float> hdrPixels = VulkanTestShared::ReadbackHdrOutput(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily,
		*m_renderCache, kRenderWidth, kRenderHeight);

	// --- Step 5: Verify at least one pixel has non-zero colour ---
	bool foundNonZero = false;
	for (size_t i = 0; i < hdrPixels.size(); i += 4)
	{
		float r = hdrPixels[i + 0];
		float g = hdrPixels[i + 1];
		float b = hdrPixels[i + 2];

		if (r > 0.01f || g > 0.01f || b > 0.01f)
		{
			foundNonZero = true;
			break;
		}
	}

	EXPECT_TRUE(foundNonZero)
		<< "No non-zero pixel found in HDR output after single point light dispatch. "
		<< "The lighting pass should produce visible illumination on the test triangle.";

	if (!foundNonZero)
	{
		// Dump center pixel for debugging
		const size_t centerIdx = (kRenderHeight / 2 * kRenderWidth + kRenderWidth / 2) * 4;
		ADD_FAILURE()
			<< "Center pixel RGBA: ("
			<< hdrPixels[centerIdx + 0] << ", "
			<< hdrPixels[centerIdx + 1] << ", "
			<< hdrPixels[centerIdx + 2] << ", "
			<< hdrPixels[centerIdx + 3] << ")";
	}
}

// ---------------------------------------------------------------------------
// 6. Zero lights with PARTIALLY_BOUND descriptor — validates that the
//    VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT on the SSBO binding works
//    correctly. When the point SSBO is null, the shader must not crash because
//    lightCount=0 prevents any SSBO reads.
// ---------------------------------------------------------------------------

TEST_F(LightingPassTest, ZeroLights_PartiallyBoundDescriptor)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	// --- Render triangle ---
	RenderTestTriangle();

	// --- Upload zero lights (empty variant map — SSBOs become null) ---
	{
		m_renderCache->UpdateLighting(std::unordered_map<int, LightUpload>{});
	}

	// --- Record lighting pass with 0 lights (PARTIALLY_BOUND SSBO) ---
	{
		auto& cmd = BeginCmd();

		Scene scene;
		auto testCam = VulkanTestShared::CreateTestCamera(kRenderWidth, kRenderHeight);
		scene.UseCamera(testCam);
		scene.ActivateCamera(testCam->GetObjectID());

		RenderFrameSnapshot frameSnapshot;
		RenderContext ctx{
			.width = kRenderWidth, .height = kRenderHeight,
			.frameIndex = 0,
		};
		PublishFrame(*m_renderCache, ctx, frameSnapshot, &scene);
		RecordPass(*m_lightingPass, *cmd, *m_renderCache, ctx);
		EndSubmitWait(cmd);
	}

	// --- Read back ---
	std::vector<float> hdrPixels = VulkanTestShared::ReadbackHdrOutput(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily,
		*m_renderCache, kRenderWidth, kRenderHeight);

	// --- Verify: the GPU didn't crash, no VUID errors, HDR data is valid ---
	bool foundLit = false;
	for (size_t i = 0; i < hdrPixels.size(); i += 4)
	{
		float r = hdrPixels[i + 0];
		if (r > 0.001f && r < 0.05f)
		{
			foundLit = true;
			break;
		}
	}

	EXPECT_TRUE(foundLit)
		<< "Zero-light dispatch with PARTIALLY_BOUND SSBO should produce "
		<< "valid output (ambient ~0.03) on the test triangle. "
		<< "If the GPU crashed, the test harness would have caught it.";
}

TEST_F(LightingPassTest, EmptyEnvironmentCubeComesFromDataNode)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	RenderTestTriangle();
	{
		Scene scene;
		auto light = m_resources.Load<Light>(LightType::POINTLIGHT, 50.0f, glm::vec3(1.0f));
		light->SetPosition(glm::vec3(0.0f, 0.0f, 3.0f));
		scene.UseLight(light);
		m_renderCache->UpdateLighting(m_uploadManager->UploadLighting(scene.light_list));
	}

	Scene scene;
	auto camera = CreateTestCamera(kRenderWidth, kRenderHeight);
	scene.UseCamera(camera);
	scene.ActivateCamera(camera->GetObjectID());

	RenderFrameSnapshot snapshot;
	RenderContext ctx{
		.width = kRenderWidth, .height = kRenderHeight,
		.frameIndex = 0,
	};
	PublishFrame(*m_renderCache, ctx, snapshot, &scene);
	Image* fallback = m_renderCache->GetFallbackEnvironmentCube().GetImage();
	ASSERT_NE(fallback, nullptr);
	ASSERT_EQ(fallback->State(), ImageState::Undefined);

	const RenderGraph::DataBody environment{"Environment"};
	const auto irradiance = environment.ResolveOutput("irradiance", *m_renderCache, ctx);
	const auto prefiltered = environment.ResolveOutput("prefiltered", *m_renderCache, ctx);
	ASSERT_TRUE(irradiance.valid());
	ASSERT_TRUE(prefiltered.valid());
	EXPECT_EQ(irradiance.trackedImage, fallback);
	EXPECT_EQ(prefiltered.trackedImage, fallback);

	auto render = [&] {
		auto& cmd = BeginCmd();
		RecordPass(*m_lightingPass, *cmd, *m_renderCache, ctx);
		EndSubmitWait(cmd);
		return ReadbackHdrOutput(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily,
			*m_renderCache, kRenderWidth, kRenderHeight);
	};
	const auto first = render();
	EXPECT_EQ(fallback->State(), ImageState::ColorShaderRead);
	const auto second = render();
	EXPECT_EQ(fallback->State(), ImageState::ColorShaderRead);
	ASSERT_EQ(first.size(), second.size());
	for (size_t i = 0; i < first.size(); ++i)
		EXPECT_NEAR(first[i], second[i], 1e-5f);
	bool foundNonZero = false;
	for (size_t i = 0; i < first.size(); i += 4)
		foundNonZero |= first[i] > 0.01f || first[i + 1] > 0.01f || first[i + 2] > 0.01f;
	EXPECT_TRUE(foundNonZero);
}

TEST_F(LightingPassTest, AreaLightLTC_MatchesReferenceAndRejectsBackFace)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";
	RenderTestTriangle();
	Scene scene;
	auto light = m_resources.Load<Light>(AREALIGHT, 4.0f, glm::vec3(1.0f, 0.65f, 0.25f));
	light->SetPosition(glm::vec3(0.0f, -2.0f, 0.0f));
	light->SetScale(glm::vec3(0.8f));
	light->SetRatio(1.5f);
	light->use_shadow = false;
	scene.UseLight(light);
	auto camera = CreateTestCamera(kRenderWidth, kRenderHeight);
	scene.UseCamera(camera);
	scene.ActivateCamera(camera->GetObjectID());
	auto render = [&]() {
		m_renderCache->UpdateLighting(UploadManager::UploadLighting(scene.light_list));
		auto& cmd = BeginCmd();
		RenderFrameSnapshot snapshot;
		RenderContext ctx{.width = kRenderWidth, .height = kRenderHeight};
		PublishFrame(*m_renderCache, ctx, snapshot, &scene);
		RecordPass(*m_lightingPass, *cmd, *m_renderCache, ctx);
		EndSubmitWait(cmd);
		return ReadbackHdrOutput(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily,
			*m_renderCache, kRenderWidth, kRenderHeight);
	};
	const auto front = render();
	float frontEnergy = 0.0f;
	for (size_t i = 0; i < front.size(); i += 4)
	{
		ASSERT_TRUE(std::isfinite(front[i]));
		frontEnergy += front[i] + front[i + 1] + front[i + 2];
	}
	EXPECT_GT(frontEnergy, 10.0f);
	const auto ref = test::ReferencePath::Make("area/AreaLTC_HDRColor.png");
	ASSERT_TRUE(Screenshot::CaptureAttachment(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily,
		m_renderCache->GetAttachment(AttachmentName::HDRColor, {kRenderWidth, kRenderHeight}), ref + ".tmp"));
	const int reference = test::CheckReferenceOrGenerate(ref, 2, 0.01);
	light->SetRotation(glm::vec3(0.0f, 0.0f, 180.0f));
	const auto back = render();
	float backEnergy = 0.0f;
	for (size_t i = 0; i < back.size(); i += 4) backEnergy += back[i] + back[i + 1] + back[i + 2];
	EXPECT_GT(frontEnergy, backEnergy * 2.0f);
	light->SetPower(0.0f);
	const auto ambient = render();
	for (size_t i = 0; i < back.size(); ++i)
		EXPECT_NEAR(back[i], ambient[i], 1e-5f);
	if (reference == -1) GTEST_SKIP() << "Area-light reference generated; rerun to compare.";
	EXPECT_EQ(reference, 0);
}
