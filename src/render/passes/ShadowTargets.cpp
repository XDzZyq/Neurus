/**
 * @file ShadowTargets.cpp
 * @brief Shared per-light shadow target enumeration for the shadow passes.
 */

#include "passes/ShadowTargets.hpp"

#include "RenderCache.hpp"
#include "passes/Pass.hpp"
#include "render_api/RenderFrameSnapshot.hpp"
#include "scene/Light.hpp"

#include <optional>

namespace neurus {

namespace {

bool IsCubemapShadowLight(const LightType type)
{
	return type == LightType::POINTLIGHT ||
	       type == LightType::SPOTLIGHT ||
	       type == LightType::AREALIGHT;
}

bool CastsVisibleShadow(const LightSnapshot& light)
{
	return light.useShadow && light.visibleInViewport && light.rendered;
}

} // anonymous namespace

std::vector<ShadowDepthTarget> CollectShadowDepthTargets(const PassFrame& frame)
{
	std::vector<ShadowDepthTarget> targets;
	const RenderFrameSnapshot& snapshot = frame.ctx.Frame();
	if (!snapshot.HasScene())
		return targets;

	const vk::Extent2D extent{frame.ctx.width, frame.ctx.height};

	for (const LightSnapshot& light : snapshot.lights)
	{
		if (!CastsVisibleShadow(light))
			continue;
		if (!IsCubemapShadowLight(light.type))
			continue;
		if (!frame.cache.GetShadowIntensityLayer(light.objectId, extent))
			continue;

		const LightGPU* lgpu = frame.cache.GetLightGPU(light.objectId);
		if (!lgpu || !lgpu->shadowDepthMap || !lgpu->shadowColorMap)
			continue;

		ShadowDepthTarget target;
		target.light = &light;
		target.depthMap = lgpu->shadowDepthMap.get();
		target.colorMap = lgpu->shadowColorMap.get();
		targets.push_back(target);
	}

	// The sun path needs the viewing camera to centre its orthographic volume.
	if (!snapshot.HasCamera())
		return targets;

	for (const LightSnapshot& light : snapshot.lights)
	{
		if (light.type != LightType::SUNLIGHT)
			continue;
		if (!CastsVisibleShadow(light))
			continue;
		if (!frame.cache.GetShadowIntensityLayer(light.objectId, extent))
			continue;

		const LightGPU* lgpu = frame.cache.GetLightGPU(light.objectId);
		if (!lgpu || !lgpu->shadowDepthMap)
			continue;

		ShadowDepthTarget target;
		target.light = &light;
		target.isSun = true;
		target.depthMap = lgpu->shadowDepthMap.get();
		targets.push_back(target);
	}

	return targets;
}

std::vector<ShadowIntensityTarget> CollectShadowIntensityTargets(const PassFrame& frame)
{
	std::vector<ShadowIntensityTarget> targets;
	const RenderFrameSnapshot& snapshot = frame.ctx.Frame();
	if (!snapshot.HasScene())
		return targets;
	// Record returns before any shadow work when its port images are missing.
	if (!frame.resources.Input("gPosition") || !frame.resources.Output("outputShadow"))
		return targets;

	const vk::Extent2D extent{frame.ctx.width, frame.ctx.height};

	for (const LightSnapshot& light : snapshot.lights)
	{
		if (!CastsVisibleShadow(light))
			continue;
		if (!IsCubemapShadowLight(light.type))
			continue;

		const LightGPU* lgpu = frame.cache.GetLightGPU(light.objectId);
		if (!lgpu || !lgpu->shadowDepthMap)
			continue;
		const std::optional<uint32_t> layer =
			frame.cache.GetShadowIntensityLayer(light.objectId, extent);
		if (!layer)
			continue;

		ShadowIntensityTarget target;
		target.light = &light;
		target.shadowDepthMap = lgpu->shadowDepthMap.get();
		target.layerIndex = *layer;
		targets.push_back(target);
	}

	// Sun evaluation needs the viewing camera; without it Record dispatches none.
	if (!snapshot.HasCamera())
		return targets;

	for (const LightSnapshot& light : snapshot.lights)
	{
		if (!CastsVisibleShadow(light))
			continue;
		if (light.type != LightType::SUNLIGHT)
			continue;

		const LightGPU* lgpu = frame.cache.GetLightGPU(light.objectId);
		if (!lgpu || !lgpu->shadowDepthMap)
			continue;
		const std::optional<uint32_t> layer =
			frame.cache.GetShadowIntensityLayer(light.objectId, extent);
		if (!layer)
			continue;

		ShadowIntensityTarget target;
		target.light = &light;
		target.isSun = true;
		target.shadowDepthMap = lgpu->shadowDepthMap.get();
		target.layerIndex = *layer;
		targets.push_back(target);
	}

	return targets;
}

void AppendShadowDepthAccesses(const PassFrame& frame,
                               std::vector<GraphImageAccess>& images)
{
	for (const ShadowDepthTarget& target : CollectShadowDepthTargets(frame))
	{
		if (!target.depthMap)
			continue;

		GraphImageAccess depthAccess;
		depthAccess.image = target.depthMap;
		depthAccess.usage = GraphImageUsage::DepthAttachment;
		depthAccess.phase = GraphAccessPhase::Pass;
		depthAccess.timing = GraphAccessTiming::Before;
		images.push_back(depthAccess);

		if (!target.colorMap)
			continue;

		GraphImageAccess colorAccess;
		colorAccess.image = target.colorMap;
		colorAccess.usage = GraphImageUsage::ColorAttachment;
		colorAccess.phase = GraphAccessPhase::Pass;
		colorAccess.timing = GraphAccessTiming::Before;
		images.push_back(colorAccess);
	}
}

void AppendShadowIntensityAccesses(const PassFrame& frame,
                                   std::vector<GraphImageAccess>& images)
{
	for (const ShadowIntensityTarget& target : CollectShadowIntensityTargets(frame))
	{
		if (!target.shadowDepthMap)
			continue;

		GraphImageAccess access;
		access.image = target.shadowDepthMap;
		access.usage = GraphImageUsage::DepthSampledRead;
		access.phase = GraphAccessPhase::Pass;
		access.timing = GraphAccessTiming::Before;
		images.push_back(access);
	}
}

} // namespace neurus
