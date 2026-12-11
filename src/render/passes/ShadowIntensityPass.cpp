/**
 * @file ShadowIntensityPass.cpp
 * @brief Per-pixel point-light shadow intensity compute pass implementation.
 */

#include "RenderCache.hpp"
#include "passes/ShadowIntensityPass.hpp"
#include "asset/data/render_graph/PassKinds.hpp"
#include "core/RenderConfig.hpp"

#include "../PipelineBuilder.hpp"
#include "DescriptorLayout.hpp"
#include "Image.hpp"
#include "render/Barrier.hpp"
#include "render/ShadowSampling.hpp"
#include "render_api/RenderContext.hpp"
#include "render_api/RenderFrameSnapshot.hpp"
#include "core/Log.hpp"

#include "scene/Light.hpp"
#include "scene/Scene.hpp"

#include "render/TemporalAccumulator.hpp"
#include "render/HaltonSequence.hpp"




#include <glm/gtc/matrix_transform.hpp>

#include <optional>
#include <stdexcept>
#include <string>

namespace neurus {

// ---------------------------------------------------------------------------
// Push constant structs - compile-time verified
// ---------------------------------------------------------------------------

namespace {

// Point light shadow eval push constants (48 bytes).
// Must match shadow_eval.comp.glsl layout exactly.
struct ShadowEvalPushConstants
{
    float lightPosX, lightPosY, lightPosZ;  // 12 bytes
    float farPlane;                          //  4 bytes
    float bias;                              //  4 bytes
    int32_t layerIndex;                      //  4 bytes
    float jitterX, jitterY, jitterZ;        // 12 bytes
    float lightRadius;                       //  4 bytes
    float alpha;                             //  4 bytes
    int32_t frameCount;                      //  4 bytes
};  // Total: 48 bytes
static_assert(sizeof(ShadowEvalPushConstants) >= 44,
              "ShadowEvalPushConstants must be at least 44 bytes");

// Sun shadow eval push constants (96 bytes C++ sizeof).
// GLSL layout: mat4(64B) + float(4B) + int(4B) + float(4B)*3 + float(4B) + float(4B) + int(4B) = 96B
// C++ sizeof: 96B due to glm::mat4 16-byte alignment.
struct SunShadowEvalPushConstants
{
    glm::mat4 lightViewProj;   // offset 0,  64 bytes
    float     bias;            // offset 64, 4 bytes
    int32_t   layerIndex;      // offset 68, 4 bytes
    float     jitterX;         // offset 72, 4 bytes
    float     jitterY;         // offset 76, 4 bytes
    float     jitterZ;         // offset 80, 4 bytes
    float     lightRadius;     // offset 84, 4 bytes
    float     alpha;           // offset 88, 4 bytes
    int32_t   frameCount;      // offset 92, 4 bytes
};  // Total: 96 bytes

static_assert(sizeof(SunShadowEvalPushConstants) >= 96,
              "SunShadowEvalPushConstants must be at least 96 bytes");
static_assert(sizeof(SunShadowEvalPushConstants::lightViewProj) == 64,
              "glm::mat4 size mismatch");
static_assert(offsetof(SunShadowEvalPushConstants, bias) == 64,
              "bias offset mismatch");
static_assert(offsetof(SunShadowEvalPushConstants, layerIndex) == 68,
              "layerIndex offset mismatch");
static_assert(offsetof(SunShadowEvalPushConstants, jitterX) == 72,
              "jitterX offset mismatch");
static_assert(offsetof(SunShadowEvalPushConstants, jitterY) == 76,
              "jitterY offset mismatch");
static_assert(offsetof(SunShadowEvalPushConstants, jitterZ) == 80,
              "jitterZ offset mismatch");
static_assert(offsetof(SunShadowEvalPushConstants, lightRadius) == 84,
              "lightRadius offset mismatch");
static_assert(offsetof(SunShadowEvalPushConstants, alpha) == 88,
              "alpha offset mismatch");
static_assert(offsetof(SunShadowEvalPushConstants, frameCount) == 92,
              "frameCount offset mismatch");

} // anon

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

ShadowIntensityPass::ShadowIntensityPass(RenderCache& cache, const vk::raii::Device& device,
                                         const vk::raii::PhysicalDevice& physicalDevice,
                                         uint32_t numSets)
	: ShadowIntensityPass(device, physicalDevice, numSets,
	                      cache.EnsureDefaultShader(kShadowIntensityShaders[0].name),
	                      cache.EnsureDefaultShader(kShadowIntensityShaders[1].name))
{
}

ShadowIntensityPass::ShadowIntensityPass(const vk::raii::Device& device,
                                         const vk::raii::PhysicalDevice& physicalDevice,
                                         uint32_t numSets,
                                         std::shared_ptr<const ShaderGPU> pointLightShader,
                                         std::shared_ptr<const ShaderGPU> sunLightShader)
	: ComputePass(device, physicalDevice,
	              // One set per shadow-casting light per frame slot, so the
	              // per-light loop never updates a set that is still bound.
	              MakeDescriptorLayout(device, RequireShader(pointLightShader)),
	              numSets * kSetsPerFrameSlot)
	, p_pointLightShader(std::move(pointLightShader))
	, p_sunLightShader(std::move(sunLightShader))
{
	// Every shadow-casting light needs its own descriptor set per frame; the
	// per-light loop selects (frameIndex * kSetsPerFrameSlot + lightIndex).
	// Two active lights sharing a set within one command buffer would alias
	// descriptors and drop one light's shadow.
	static_assert(kSetsPerFrameSlot == RenderCache::MAX_SHADOW_LAYERS,
	              "kSetsPerFrameSlot must match RenderCache::MAX_SHADOW_LAYERS");

	if (!p_pointLightShader)
		throw std::runtime_error("[ShadowIntensityPass] Failed to load 'shadow_eval' compute shader");
	if (!p_sunLightShader)
		throw std::runtime_error("[ShadowIntensityPass] Failed to load 'sun_shadow_eval' compute shader");

	p_sunDescSetLayout = MakeDescriptorLayout(device, *p_sunLightShader);

	NEURUS_LOG("[ShadowIntensityPass] numSets=" << numSets
	           << " farPlane=" << Light::point_shadow_far);

	// --- Build both pipelines (cubemap + sun) ---
	BuildPipeline(device, "ShadowIntensityPass");

	const uint32_t sunSetCount = numSets * kSetsPerFrameSlot;

	// --- Sun shadow sampler (clamp-to-border, black border for out-of-bounds UV) ---
	p_sunShadowSampler = CreateSunShadowSampler(device, physicalDevice);

	// --- Sun descriptor pool + sets ---
	p_sunDescPool = DescriptorPool(device,
	                               sunSetCount,
	                               DescriptorPool::CalculatePoolSizes({&p_sunDescSetLayout}, sunSetCount));
	p_sunDescSets = p_sunDescPool.Allocate(p_sunDescSetLayout, sunSetCount);

	NEURUS_LOG("[ShadowIntensityPass] Sun pipeline created, "
	           << sunSetCount << " sun descriptor sets allocated");

#ifdef _DEBUG
	for (uint32_t i = 0; i < numSets * kSetsPerFrameSlot; ++i)
	{
		const std::string dsName = "ShadowIntensityPass_Set" + std::to_string(i);
		p_descriptorSets[i].SetDebugName(dsName.c_str());
	}
	for (uint32_t i = 0; i < sunSetCount; ++i)
	{
		const std::string dsName = "ShadowIntensityPass_SunSet" + std::to_string(i);
		p_sunDescSets[i].SetDebugName(dsName.c_str());
	}
#endif
}

// ---------------------------------------------------------------------------
// Pipeline creation
// ---------------------------------------------------------------------------

void ShadowIntensityPass::BuildPipeline(const vk::raii::Device& device,
                                        const std::string& debugName)
{
	// --- Point-light cubemap pipeline ---
	{
		if (!p_pointLightShader)
		{
			throw std::runtime_error("ShadowIntensityPass: Point-light shader not loaded or invalid");
		}

		const auto module = p_pointLightShader->Module(ShaderType::COMPUTE);
		vk::PipelineShaderStageCreateInfo stageCI({}, vk::ShaderStageFlagBits::eCompute, module, "main");

		vk::PushConstantRange pushRange = MakePushConstantRange(
			*p_pointLightShader, vk::ShaderStageFlagBits::eCompute);  // 48 bytes

		PipelineBuilder builder;
		p_pipelines.push_back(
			builder.AddShaderStage(stageCI)
				.SetDebugName(debugName.c_str())
				.AddDescriptorSetLayout(*p_descriptorSetLayout.layout())
				.AddPushConstantRange(pushRange)
				.BuildComputePipeline(device));
	}

	// --- Sun-light 2D pipeline ---
	{
		if (!p_sunLightShader)
		{
			throw std::runtime_error("ShadowIntensityPass: Sun-light shader not loaded or invalid");
		}

		const auto module2 = p_sunLightShader->Module(ShaderType::COMPUTE);
		vk::PipelineShaderStageCreateInfo stageCI2({}, vk::ShaderStageFlagBits::eCompute, module2, "main");

		vk::PushConstantRange pushRange = MakePushConstantRange(
			*p_sunLightShader, vk::ShaderStageFlagBits::eCompute);  // 96 bytes

		PipelineBuilder sunBuilder;
		p_pipelines.push_back(
			sunBuilder.AddShaderStage(stageCI2)
				.SetDebugName((debugName + "_Sun").c_str())
				.AddDescriptorSetLayout(*p_sunDescSetLayout.layout())
				.AddPushConstantRange(pushRange)
				.BuildComputePipeline(device));
	}
}

// ---------------------------------------------------------------------------
// Sun shadow sampler (clamp-to-border, black = unshadowed)
// ---------------------------------------------------------------------------

vk::raii::Sampler ShadowIntensityPass::CreateSunShadowSampler(
	const vk::raii::Device& device,
	const vk::raii::PhysicalDevice& /*physicalDevice*/)
{
	vk::SamplerCreateInfo samplerCI(
		{},                                        // flags
		vk::Filter::eNearest,                      // magFilter
		vk::Filter::eNearest,                      // minFilter
		vk::SamplerMipmapMode::eNearest,            // mipmapMode
		vk::SamplerAddressMode::eClampToBorder,     // addressModeU
		vk::SamplerAddressMode::eClampToBorder,     // addressModeV
		vk::SamplerAddressMode::eClampToBorder,     // addressModeW
		0.0f,                                       // mipLodBias
		VK_FALSE,                                   // anisotropyEnable
		0.0f,                                       // maxAnisotropy
		VK_FALSE,                                   // compareEnable
		vk::CompareOp::eAlways,                     // compareOp
		0.0f,                                       // minLod
		0.0f,                                       // maxLod
		vk::BorderColor::eFloatOpaqueBlack,         // borderColor (0.0 = unshadowed)
		VK_FALSE                                    // unnormalizedCoordinates
	);

	return vk::raii::Sampler(device, samplerCI);
}

// ---------------------------------------------------------------------------
// Descriptor writes
// ---------------------------------------------------------------------------

void ShadowIntensityPass::WriteDescriptors(uint32_t setIndex, RenderCache& cache,
                                          Image& position, Image& shadowIntensity)
{
	DescriptorSet& dstSet = p_descriptorSets[setIndex];

	{
		vk::DescriptorImageInfo imageInfo(
			*p_sampler,                              // sampler
			*position.ImageViewHandle(),             // imageView
			vk::ImageLayout::eShaderReadOnlyOptimal  // imageLayout
		);

		dstSet.WriteImage(0, imageInfo,
		                  vk::DescriptorType::eCombinedImageSampler);
	}

	{
		LightGPU* lgpu = cache.GetLightGPU(p_currentLightUID);
		if (!lgpu || !lgpu->shadowDepthMap) return;
		auto& shadowCube = *lgpu->shadowDepthMap;

		vk::DescriptorImageInfo imageInfo(
			*p_sampler,                                     // sampler
			*shadowCube.ImageViewHandle(),                  // imageView (cube type, depth aspect)
			vk::ImageLayout::eDepthStencilReadOnlyOptimal   // imageLayout (matches DepthShaderRead)
		);

		dstSet.WriteImage(1, imageInfo,
		                  vk::DescriptorType::eCombinedImageSampler);
	}

	{
		vk::DescriptorImageInfo imageInfo(
			nullptr,                               // sampler (not used for storage images)
			*shadowIntensity.ImageViewHandle(),    // imageView (2D_ARRAY)
			vk::ImageLayout::eGeneral              // imageLayout
		);

		dstSet.WriteImage(2, imageInfo,
		                  vk::DescriptorType::eStorageImage);
	}
}

// ---------------------------------------------------------------------------
// Sun descriptor writes (2D shadow map at binding 1)
// ---------------------------------------------------------------------------

void ShadowIntensityPass::WriteSunDescriptors(uint32_t setIndex, RenderCache& cache,
                                             Image& position, Image& shadowIntensity)
{
	DescriptorSet& dstSet = p_sunDescSets[setIndex];

	{
		vk::DescriptorImageInfo imageInfo(
			*p_sampler,                              // sampler (nearest, clamp-to-edge)
			*position.ImageViewHandle(),             // imageView
			vk::ImageLayout::eShaderReadOnlyOptimal  // imageLayout
		);

		dstSet.WriteImage(0, imageInfo,
		                  vk::DescriptorType::eCombinedImageSampler);
	}

	{
		LightGPU* slgpu = cache.GetLightGPU(p_currentLightUID);
		if (!slgpu || !slgpu->shadowDepthMap) return;
		auto& sunShadowMap = *slgpu->shadowDepthMap;

		vk::DescriptorImageInfo imageInfo(
			*p_sunShadowSampler,                             // sampler (nearest, clamp-to-border, black)
			*sunShadowMap.ImageViewHandle(),                 // imageView (2D, depth aspect)
			vk::ImageLayout::eDepthStencilReadOnlyOptimal   // imageLayout (matches DepthShaderRead)
		);

		dstSet.WriteImage(1, imageInfo,
		                  vk::DescriptorType::eCombinedImageSampler);
	}

	{
		vk::DescriptorImageInfo imageInfo(
			nullptr,                               // sampler (not used for storage images)
			*shadowIntensity.ImageViewHandle(),    // imageView (2D_ARRAY)
			vk::ImageLayout::eGeneral              // imageLayout
		);

		dstSet.WriteImage(2, imageInfo,
		                  vk::DescriptorType::eStorageImage);
	}
}

// ---------------------------------------------------------------------------
// Record
// ---------------------------------------------------------------------------

uint32_t ShadowIntensityPass::FrameSetOffset(uint32_t frameIndex) const
{
	const auto frameSlots = static_cast<uint32_t>(p_descriptorSets.size()) / kSetsPerFrameSlot;
	return frameSlots ? (frameIndex % frameSlots) * kSetsPerFrameSlot : 0;
}

std::vector<DescriptorSet*> ShadowIntensityPass::GraphDescriptorSets(uint32_t frameIndex)
{
	std::vector<DescriptorSet*> sets;
	if (p_descriptorSets.empty()) return sets;
	sets.reserve(kSetsPerFrameSlot);
	const auto first = FrameSetOffset(frameIndex);
	for (uint32_t light = 0; light < kSetsPerFrameSlot; ++light)
		sets.push_back(&p_descriptorSets[first + light]);
	return sets;
}

PassStats ShadowIntensityPass::Record(vk::CommandBuffer cmdBuf, const PassFrame& frame)
{
	PassStats stats{};

	const vk::Extent2D renderExtent{frame.ctx.width, frame.ctx.height};
	const uint32_t    firstSet     = FrameSetOffset(frame.frameIndex);

	const RenderFrameSnapshot& snapshot = frame.ctx.Frame();

	// A frame recorded before a scene exists is legal.
	if (!snapshot.HasScene())
	{
		NEURUS_LOG("[ShadowIntensityPass] No scene, skipping");
		return stats;
	}

	// Settings() is never null and falls back to RenderConfig's own in-class
	// defaults, so there is no literal here to drift from the declaration.
	const RenderConfig& settings = snapshot.Settings();
	const float shadowBias = settings.r_shadow_bias;

	// One alpha mode for both the point and the sun path below.
	const ShadowAlphaMode alphaMode = static_cast<ShadowAlphaMode>(settings.r_sampling_mode);

	Image* position        = frame.resources.Input("gPosition");
	Image* shadowIntensity = frame.resources.Output("outputShadow");
	if (!position || !shadowIntensity)
	{
		NEURUS_ERR("[ShadowIntensityPass] graph did not provide gPosition/outputShadow");
		return stats;
	}

	Barrier::Transition(cmdBuf, *position,        ImageState::ColorShaderRead);
	Barrier::Transition(cmdBuf, *shadowIntensity, ImageState::ShaderWrite);

	cmdBuf.bindPipeline(vk::PipelineBindPoint::eCompute, *p_pipelines[0].pipeline);

	// Each light dispatches against its own descriptor set per frame slot, so
	// updating the descriptor for light N never touches the set still bound
	// from light N-1. Otherwise the update would invalidate the command buffer
	// (VUID-00059 chain).
	uint32_t lightIndex = 0;
	for (const LightSnapshot& ls : snapshot.lights)
	{
		const int uid = ls.objectId;

		// Skip lights that do not cast cubemap shadows (sun lights handled below).
		if (!ls.useShadow) continue;
		if (!ls.visibleInViewport || !ls.rendered) continue;
		if (ls.type != LightType::POINTLIGHT &&
		    ls.type != LightType::SPOTLIGHT &&
		    ls.type != LightType::AREALIGHT) continue;

		LightGPU* lgpu = frame.cache.GetLightGPU(uid);
		if (!lgpu || !lgpu->shadowDepthMap) continue;
		// Lights past MAX_SHADOW_LAYERS have no layer (UpdateLighting stamps their
		// shadowMapIndex = -1). Record nothing for them; lightIndex must not
		// advance, so the next recorded light reuses the free descriptor slot.
		const std::optional<uint32_t> layer = frame.cache.GetShadowIntensityLayer(uid, renderExtent);
		if (!layer) continue;
		p_currentLightUID = uid;
		Barrier::Transition(cmdBuf, *lgpu->shadowDepthMap, ImageState::DepthShaderRead);

		const uint32_t setIdx = firstSet + (lightIndex % kSetsPerFrameSlot);

		WriteDescriptors(setIdx, frame.cache, *position, *shadowIntensity);

		cmdBuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute,
		                          *p_pipelines[0].pipelineLayout,
		                          0,
		                          {p_descriptorSets[setIdx].handle()},
		                          {});

		{
			const glm::vec3 pos = ls.type == LightType::AREALIGHT
				? AreaShadowSamplePosition(ls, frame.ctx.planeJitter) : ls.position;

			ShadowEvalPushConstants pc = {};
			pc.lightPosX   = pos.x;
			pc.lightPosY   = pos.y;
			pc.lightPosZ   = pos.z;
			pc.farPlane    = (ls.type == LightType::SPOTLIGHT || ls.type == LightType::AREALIGHT)
				? Light::spot_shadow_far
				: Light::point_shadow_far;
			pc.bias        = shadowBias;
			pc.layerIndex  = static_cast<int32_t>(*layer);
			pc.jitterX     = frame.ctx.jitter.x;
			pc.jitterY     = frame.ctx.jitter.y;
			pc.jitterZ     = frame.ctx.jitter.z;
			// The area origin already includes the plane sample used by the depth
			// pass. Do not apply the shader's spherical jitter a second time.
			pc.lightRadius = ls.type == LightType::AREALIGHT ? 0.0f : ls.radius;
			pc.alpha       = ComputeShadowAlpha(alphaMode, frame.ctx.iteration);
			pc.frameCount  = static_cast<int32_t>(frame.ctx.iteration);

			cmdBuf.pushConstants<ShadowEvalPushConstants>(
				*p_pipelines[0].pipelineLayout,
				vk::ShaderStageFlagBits::eCompute,
				0,
				pc);
		}

		const uint32_t groupCountX = (renderExtent.width  + 15) / 16;
		const uint32_t groupCountY = (renderExtent.height + 15) / 16;
		++stats.dispatches;
		cmdBuf.dispatch(groupCountX, groupCountY, 1);

		++lightIndex;
	}

	// Sun (directional) lights use the second pipeline and its own sets.
	uint32_t sunLightIndex = 0;
	for (const LightSnapshot& ls : snapshot.lights)
	{
		const int uid = ls.objectId;
		if (!ls.useShadow) continue;
		if (!ls.visibleInViewport || !ls.rendered) continue;
		if (ls.type != LightType::SUNLIGHT) continue;

		LightGPU* slgpu = frame.cache.GetLightGPU(uid);
		if (!slgpu || !slgpu->shadowDepthMap) continue;
		// Same overflow rule as the point loop: a sun past MAX_SHADOW_LAYERS has
		// no layer, so nothing is recorded and sunLightIndex stays put.
		const std::optional<uint32_t> layer = frame.cache.GetShadowIntensityLayer(uid, renderExtent);
		if (!layer) continue;
		p_currentLightUID = uid;
		Barrier::Transition(cmdBuf, *slgpu->shadowDepthMap, ImageState::DepthShaderRead);

		const uint32_t setIdx = firstSet + (sunLightIndex % kSetsPerFrameSlot);

		WriteSunDescriptors(setIdx, frame.cache, *position, *shadowIntensity);

		cmdBuf.bindPipeline(vk::PipelineBindPoint::eCompute, *p_pipelines[1].pipeline);
		cmdBuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute,
		                          *p_pipelines[1].pipelineLayout,
		                          0,
		                          {p_sunDescSets[setIdx].handle()},
		                          {});

		{
			const glm::vec3 lightDir = glm::normalize(ls.direction);
			const float field = Light::sun_shadow_field;
			const float nearPlane = Light::sun_shadow_near;
			const float farPlane = Light::sun_shadow_far;

			// Orthographic projection covering +/-field around the origin.
			const glm::mat4 lightProj = glm::ortho(-field, field, -field, field, nearPlane, farPlane);

			// Degenerate up-vector guard.
			constexpr glm::vec3 kWorldUp(0.0f, 0.0f, 1.0f);
			constexpr glm::vec3 kAltUp(1.0f, 0.0f, 0.0f);
			const glm::vec3 up = (glm::abs(glm::dot(lightDir, kWorldUp)) > 0.999f)
				? kAltUp : kWorldUp;

			// Centre the ortho projection on the camera target, using the camera
			// the frame renders through (the editor injects it into the frame).
			if (!snapshot.HasCamera())
			{
				NEURUS_LOG("[ShadowIntensityPass] No camera in RenderContext, skipping sun light");
				continue;
			}
			const glm::vec3 center = snapshot.camera.target;
			const glm::vec3 lightEye = center - lightDir * Light::sun_depth_range;
			const glm::mat4 lightView = glm::lookAt(lightEye, center, up);
			const glm::mat4 lightViewProj = lightProj * lightView;

			SunShadowEvalPushConstants pc = {};
			pc.lightViewProj = lightViewProj;
			pc.bias          = shadowBias;
			pc.layerIndex    = static_cast<int32_t>(*layer);
			pc.jitterX       = frame.ctx.jitter.x;
			pc.jitterY       = frame.ctx.jitter.y;
			pc.jitterZ       = frame.ctx.jitter.z;
			pc.lightRadius   = ls.radius / (2.0f * Light::sun_shadow_field);
			pc.alpha         = ComputeShadowAlpha(alphaMode, frame.ctx.iteration);
			pc.frameCount    = static_cast<int32_t>(frame.ctx.iteration);

			cmdBuf.pushConstants<SunShadowEvalPushConstants>(
				*p_pipelines[1].pipelineLayout,
				vk::ShaderStageFlagBits::eCompute,
				0,
				pc);
		}

		// --- Dispatch ---
		const uint32_t groupCountX = (renderExtent.width  + 15) / 16;
		const uint32_t groupCountY = (renderExtent.height + 15) / 16;
		++stats.dispatches;
		cmdBuf.dispatch(groupCountX, groupCountY, 1);

		++sunLightIndex;
	}

	// ShadowIntensity is left in ColorShaderRead for the lighting pass.
	Barrier::Transition(cmdBuf, *shadowIntensity, ImageState::ColorShaderRead);

	return stats;
}

PassIO ShadowIntensityPass::GetIO() const
{
	PassIO io;
	io.name = "ShadowIntensityPass";
	return io;
}

std::vector<const ShaderGPU*> ShadowIntensityPass::GetShaders() const
{
	return {p_pointLightShader.get(), p_sunLightShader.get()};
}

} // namespace neurus
