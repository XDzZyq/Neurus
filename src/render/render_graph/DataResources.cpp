/**
 * @file DataResources.cpp
 * @brief Concrete provider resolution for data-node output ports.
 */

#include "render_graph/DataResources.hpp"

#include "../RenderCache.hpp"
#include "../Texture.hpp"
#include "../buffers/GPUBuffer.hpp"
#include "../resources/EnvironmentGPU.hpp"
#include "../resources/LightingCache.hpp"
#include "render_api/RenderContext.hpp"
#include "render_api/RenderFrameSnapshot.hpp"

namespace neurus {

namespace {

/// @brief Builds an image resolution from a provider texture and its sampler.
DataOutputResolution ResolveTexture(const Texture* texture)
{
	if (!texture || !texture->IsValid() || !texture->GetImage() || !texture->HasSampler())
		return {};

	Image* image = texture->GetImage();
	DataOutputResolution result;
	result.descriptorType = vk::DescriptorType::eCombinedImageSampler;
	result.image = vk::DescriptorImageInfo(*texture->GetSampler(),
	                                       *image->ImageViewHandle(),
	                                       vk::ImageLayout::eShaderReadOnlyOptimal);
	result.trackedImage = image;
	return result;
}

DataOutputResolution ResolveCamera(RenderCache& cache)
{
	if (!cache.GetCameraGPU().IsValid())
		return {};
	DataOutputResolution result;
	result.descriptorType = vk::DescriptorType::eUniformBuffer;
	result.buffer = cache.GetCameraGPU().GetDescriptorInfo();
	return result;
}

DataOutputResolution ResolveEnvironment(const std::string_view port,
                                        RenderCache& cache,
                                        const RenderContext& ctx)
{
	const bool irradiance = port == "irradiance";
	if (!irradiance && port != "prefiltered")
		return {};

	const RenderFrameSnapshot& frame = ctx.Frame();
	if (frame.HasEnvironment())
	{
		if (const EnvironmentGPU* environment = cache.GetEnvironmentGPU(frame.environmentId))
		{
			const Texture* texture = irradiance ? environment->diffuseTexture.get()
			                                    : environment->specularTexture.get();
			if (DataOutputResolution resolved = ResolveTexture(texture); resolved.valid())
				return resolved;
		}
	}

	return ResolveTexture(&cache.GetFallbackEnvironmentCube());
}

DataOutputResolution ResolveAreaLightLut(const std::string_view port, RenderCache& cache)
{
	if (port != "ltc1" && port != "ltc2")
		return {};
	const LightingCache* lighting = cache.GetLightingCache();
	if (!lighting)
		return {};
	return ResolveTexture(&lighting->GetLTC(port == "ltc1" ? 1u : 2u));
}

DataOutputResolution ResolveLightingData(const std::string_view port,
                                         RenderCache& cache)
{
	LightingCache* lighting = cache.GetLightingCache();
	if (!lighting)
		return {};

	Buffer* storage = nullptr;
	vk::DeviceSize logicalBytes = 0;
	if (port == "pointLights")
	{
		storage = lighting->GetPointLightBuffer();
		logicalBytes = static_cast<vk::DeviceSize>(lighting->GetPointLightCount()) *
		               sizeof(PointLightStruct);
	}
	else if (port == "sunLights")
	{
		storage = lighting->GetSunLightBuffer();
		logicalBytes = static_cast<vk::DeviceSize>(lighting->GetSunLightCount()) *
		               sizeof(SunLightStruct);
	}
	else if (port == "spotLights")
	{
		storage = lighting->GetSpotLightBuffer();
		logicalBytes = static_cast<vk::DeviceSize>(lighting->GetSpotLightCount()) *
		               sizeof(SpotLightStruct);
	}
	else if (port == "areaLights")
	{
		storage = lighting->GetAreaLightBuffer();
		logicalBytes = static_cast<vk::DeviceSize>(lighting->GetAreaLightCount()) *
		               sizeof(AreaLightStruct);
	}
	else
	{
		return {};
	}
	if (!storage || logicalBytes == 0)
		return {};

	DataOutputResolution result;
	result.descriptorType = vk::DescriptorType::eStorageBuffer;
	// The backing buffer retains capacity after light counts shrink; resolve the
	// descriptor range to the current logical light bytes so consumers (such as
	// neural TensorSpec inference) see the live light payload.
	result.buffer = storage->GetDescriptorInfo(0, logicalBytes);
	// The provider owns a mutable buffer; graph tracking commits its state
	// through the tracked Buffer pointer.
	result.trackedBuffer = storage;
	result.externalBufferView = storage->ExternalMemory();
	result.externalBufferGeneration = storage->ExternalGeneration();
	return result.valid() ? result : DataOutputResolution{};
}

} // anonymous namespace

bool DataOutputResolution::IsBuffer() const
{
	return descriptorType == vk::DescriptorType::eUniformBuffer
	    || descriptorType == vk::DescriptorType::eStorageBuffer;
}

bool DataOutputResolution::IsImage() const
{
	return descriptorType == vk::DescriptorType::eCombinedImageSampler
	    || descriptorType == vk::DescriptorType::eSampledImage
	    || descriptorType == vk::DescriptorType::eStorageImage;
}

bool DataOutputResolution::valid() const
{
	if (IsBuffer())
		return static_cast<bool>(buffer.buffer);
	if (IsImage())
		return static_cast<bool>(image.imageView);
	return false;
}

DataOutputResolution ResolveDataOutput(const std::string_view kind,
                                       const std::string_view port,
                                       RenderCache& cache,
                                       const RenderContext& ctx)
{
	if (kind == "Camera")
		return port == "camera" ? ResolveCamera(cache) : DataOutputResolution{};
	if (kind == "Environment")
		return ResolveEnvironment(port, cache, ctx);
	if (kind == "AreaLightLUT")
		return ResolveAreaLightLut(port, cache);
	if (kind == "LightingData")
		return ResolveLightingData(port, cache);
	return {};
}

} // namespace neurus
