/**
 * @file LightingPass.cpp
 * @brief PBR lighting pass implementation.
 */

#include "passes/LightingPass.hpp"

#include "../PipelineBuilder.hpp"
#include "DescriptorLayout.hpp"
#include "RenderCache.hpp"
#include "render_api/RenderContext.hpp"
#include "render_api/RenderFrameSnapshot.hpp"
#include "Image.hpp"
#include "core/RenderConfig.hpp"
#include "asset/data/render_graph/PassKinds.hpp"

#include "core/Log.hpp"

#include "scene/Light.hpp"
#include "scene/Scene.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace neurus {

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

LightingPass::LightingPass(RenderCache& cache, const vk::raii::Device& device,
                           const vk::raii::PhysicalDevice& physicalDevice,
                           uint32_t numSets)
	: LightingPass(device, physicalDevice, numSets,
	               cache.EnsureDefaultShader(kLightingShaders[0].name))
{
}

LightingPass::LightingPass(const vk::raii::Device& device,
                           const vk::raii::PhysicalDevice& physicalDevice,
                           uint32_t numSets,
                           std::shared_ptr<const ShaderGPU> shader)
	: ComputePass(device, physicalDevice,
	              MakeDescriptorLayout(device, RequireShader(shader), kLightingOptionalBindings), numSets)
	, p_shader(std::move(shader))
{
	BuildPipeline(device, "LightingPass");

	NEURUS_LOG("[LightingPass] numSets=" << numSets
	           << " shader=" << (p_shader ? "OK" : "FAIL"));

#ifdef _DEBUG
	for (uint32_t i = 0; i < numSets; ++i)
	{
		const std::string dsName = "LightingPass_Set" + std::to_string(i);
		p_descriptorSets[i].SetDebugName(dsName.c_str());
	}
#endif
}

LightingPass::~LightingPass() = default;

// ---------------------------------------------------------------------------
// Pipeline creation
// ---------------------------------------------------------------------------

void LightingPass::BuildPipeline(const vk::raii::Device& device,
                                  const std::string& debugName)
{
	if (!p_shader)
	{
		throw std::runtime_error("LightingPass: Compute shader not loaded or invalid");
	}

	const auto module = p_shader->Module(ShaderType::COMPUTE);
	vk::PipelineShaderStageCreateInfo stageCI({}, vk::ShaderStageFlagBits::eCompute, module, "main");

	vk::PushConstantRange pushRange = MakePushConstantRange(
		*p_shader, vk::ShaderStageFlagBits::eCompute);  // 176 bytes

	PipelineBuilder builder;
	p_pipelines.push_back(
		builder.AddShaderStage(stageCI)
			.SetDebugName(debugName.c_str())
			.AddDescriptorSetLayout(*p_descriptorSetLayout.layout())
			.AddPushConstantRange(pushRange)
			.BuildComputePipeline(device));
}

// ---------------------------------------------------------------------------
// Descriptor writes
// ---------------------------------------------------------------------------


// ---------------------------------------------------------------------------
// Record
// ---------------------------------------------------------------------------

PassStats LightingPass::Record(vk::CommandBuffer cmdBuf, const PassFrame& frame)
{
	PassStats stats{};

	const RenderFrameSnapshot& snapshot = frame.ctx.Frame();
	if (!snapshot.HasScene())
	{
		NEURUS_LOG("[LightingPass] No scene, skipping");
		return stats;
	}
	if (!snapshot.HasCamera())
	{
		NEURUS_LOG("[LightingPass] No camera in RenderContext, skipping");
		return stats;
	}

	const glm::vec3 cameraPos = snapshot.camera.position;
	const glm::mat4 viewMatrix = snapshot.camera.view;
	const glm::mat4 invProjView = glm::inverse(snapshot.camera.projection * snapshot.camera.view);
	const vk::Extent2D renderExtent{frame.ctx.width, frame.ctx.height};
	const uint32_t frameIndex = frame.frameIndex;

	Image* gPosition         = frame.resources.Input("gPosition");
	Image* gNormal           = frame.resources.Input("gNormal");
	Image* gAlbedo           = frame.resources.Input("gAlbedo");
	Image* gMetallicRoughness = frame.resources.Input("gMetallicRoughness");
	Image* ssao              = frame.resources.Input("U_AO");
	Image* shadowArray       = frame.resources.Input("U_ShadowArray");
	Image* hdrColor          = frame.resources.Output("outputImage");
	Image* irradiance        = frame.resources.Input("U_Irradiance");
	Image* prefiltered       = frame.resources.Input("U_Prefiltered");
	if (!gPosition || !gNormal || !gAlbedo || !gMetallicRoughness
	    || !ssao || !shadowArray || !hdrColor || !irradiance || !prefiltered)
	{
		NEURUS_ERR("[LightingPass] graph did not provide the full input/output set");
		return stats;
	}

	cmdBuf.bindPipeline(vk::PipelineBindPoint::eCompute, *p_pipelines[0].pipeline);

	cmdBuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute,
	                          *p_pipelines[0].pipelineLayout,
	                          0,                                    // firstSet
	                          {p_descriptorSets[frameIndex].handle()},
	                          {});

	{
		LightingPushConstants pc = {};

		const auto* lightingCache = frame.cache.GetLightingCache();
		pc.lightCount     = lightingCache ? static_cast<int32_t>(lightingCache->GetPointLightCount()) : 0;
		pc.sunLightCount  = lightingCache ? static_cast<int32_t>(lightingCache->GetSunLightCount()) : 0;
		pc.spotLightCount = lightingCache ? static_cast<int32_t>(lightingCache->GetSpotLightCount()) : 0;
		pc.areaLightCount = lightingCache ? static_cast<int32_t>(lightingCache->GetAreaLightCount()) : 0;

		pc.camX = cameraPos.x;
		pc.camY = cameraPos.y;
		pc.camZ = cameraPos.z;
		const float* vm = &viewMatrix[0][0];
		for (int i = 0; i < 16; ++i)
			pc.view[i] = vm[i];

		pc.iblEnabled   = snapshot.HasEnvironment() ? 1 : 0;
		pc.transEnabled = snapshot.Settings().r_transparent ? 1 : 0;

		const float* ipv = &invProjView[0][0];
		for (int i = 0; i < 16; ++i)
			pc.invProjView[i] = ipv[i];

		cmdBuf.pushConstants<LightingPushConstants>(
			*p_pipelines[0].pipelineLayout,
			vk::ShaderStageFlagBits::eCompute,
			0,
			pc);
	}

	const uint32_t groupCountX = (renderExtent.width  + 15) / 16;
	const uint32_t groupCountY = (renderExtent.height + 15) / 16;
	++stats.dispatches;
	cmdBuf.dispatch(groupCountX, groupCountY, 1);

	return stats;
}

std::vector<GraphPortAccessOverride> LightingPass::GraphPortAccessOverrides() const
{
	const vk::ClearColorValue black(std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f});
	const vk::ClearColorValue white(std::array<float, 4>{1.0f, 1.0f, 1.0f, 1.0f});
	return {
		{"U_Irradiance", PortDirection::Input, GraphImageUsage::SampledRead, GraphAccessPhase::Pass, black},
		{"U_Prefiltered", PortDirection::Input, GraphImageUsage::SampledRead, GraphAccessPhase::Pass, black},
		{"U_AO", PortDirection::Input, GraphImageUsage::SampledRead, GraphAccessPhase::Pass, white},
		{"U_ShadowArray", PortDirection::Input, GraphImageUsage::SampledRead, GraphAccessPhase::Pass, black},
		{"U_LTC1", PortDirection::Input, GraphImageUsage::SampledRead},
		{"U_LTC2", PortDirection::Input, GraphImageUsage::SampledRead},
	};
}

PassIO LightingPass::GetIO() const
{
	PassIO io;
	io.name = "LightingPass";
	return io;
}

std::vector<const ShaderGPU*> LightingPass::GetShaders() const
{
	return {p_shader.get()};
}

} // namespace neurus
