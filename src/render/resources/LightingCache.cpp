/**
 * @file LightingCache.cpp
 * @brief Light SSBO storage implementation using ArrayBuffer<T>.
 */

#include "render/resources/LightingCache.hpp"

#include "core/Log.hpp"
#include "asset/BuiltInImages.hpp"
#include "render/Barrier.hpp"

#include <cstdint>
#include <vector>
#include <stdexcept>

namespace neurus {

namespace {

/// @brief Leaves a provider-owned light buffer in the shader-readable state.
void MarkShaderReadable(const GPUBuffer* buffer)
{
	if (buffer)
		Barrier::SetState(*const_cast<GPUBuffer*>(buffer), BufferState::ShaderRead);
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

LightingCache::LightingCache(const vk::raii::Device& device,
                         const vk::raii::PhysicalDevice& physicalDevice,
                         SharedQueue& graphicsQueue,
                         uint32_t queueFamilyIndex)
	: m_pointLightSSBO(device, physicalDevice, graphicsQueue, queueFamilyIndex,
	                   vk::BufferUsageFlagBits::eStorageBuffer, "PointLightSSBO")
	, m_sunLightSSBO(device, physicalDevice, graphicsQueue, queueFamilyIndex,
	                 vk::BufferUsageFlagBits::eStorageBuffer, "SunLightSSBO")
	, m_spotLightSSBO(device, physicalDevice, graphicsQueue, queueFamilyIndex,
	                  vk::BufferUsageFlagBits::eStorageBuffer, "SpotLightSSBO")
	, m_areaLightSSBO(device, physicalDevice, graphicsQueue, queueFamilyIndex,
	                  vk::BufferUsageFlagBits::eStorageBuffer, "AreaLightSSBO")
{
	// LTC fits are sampled at LOD 0. Upload a single level so every subresource
	// in the descriptor view has the read-only layout established by the upload.
	const auto uploadTable = [&](unsigned table) {
		const auto data = BuiltInImages::LoadLTC(table);
		const std::string name = "LTC" + std::to_string(table);
		auto image = std::make_unique<Image>(Image::FromImageData(
			device, physicalDevice, graphicsQueue, queueFamilyIndex, *data, name.c_str()));
		vk::SamplerCreateInfo sampler;
		sampler.magFilter = vk::Filter::eLinear;
		sampler.minFilter = vk::Filter::eLinear;
		sampler.mipmapMode = vk::SamplerMipmapMode::eNearest;
		sampler.addressModeU = vk::SamplerAddressMode::eClampToEdge;
		sampler.addressModeV = vk::SamplerAddressMode::eClampToEdge;
		sampler.addressModeW = vk::SamplerAddressMode::eClampToEdge;
		sampler.maxLod = 0.0f;
		return Texture::FromImage(std::move(image), vk::raii::Sampler(device, sampler));
	};
	m_ltc1 = uploadTable(1);
	m_ltc2 = uploadTable(2);
	if (!m_ltc1.IsValid() || !m_ltc2.IsValid())
		throw std::runtime_error("Failed to upload LTC coefficient textures");
	NEURUS_LOG("[LightingCache] Created");
}

// ---------------------------------------------------------------------------
// Point light SSBO
// ---------------------------------------------------------------------------

void LightingCache::UpdatePointLights(const std::vector<PointLightStruct>& lights)
{
	m_pointLightSSBO.Upload(lights);
	MarkShaderReadable(m_pointLightSSBO.gpuBuffer());
	NEURUS_LOG("[LightingCache] Uploaded " << m_pointLightSSBO.size() << " point lights");
}

void LightingCache::UpdatePointLight(const PointLightStruct& light, uint32_t index)
{
	m_pointLightSSBO.Update(light, index);
	MarkShaderReadable(m_pointLightSSBO.gpuBuffer());
}

const GPUBuffer* LightingCache::GetPointLightSSBO() const
{
	return m_pointLightSSBO.gpuBuffer();
}

uint32_t LightingCache::GetPointLightCount() const
{
	return m_pointLightSSBO.size();
}

uint32_t LightingCache::GetPointLightCapacity() const
{
	return m_pointLightSSBO.capacity();
}

// ---------------------------------------------------------------------------
// Sun light SSBO
// ---------------------------------------------------------------------------

void LightingCache::UpdateSunLights(const std::vector<SunLightStruct>& lights)
{
	m_sunLightSSBO.Upload(lights);
	MarkShaderReadable(m_sunLightSSBO.gpuBuffer());
	NEURUS_LOG("[LightingCache] Uploaded " << m_sunLightSSBO.size() << " sun lights");
}

void LightingCache::UpdateSunLight(const SunLightStruct& light, uint32_t index)
{
	m_sunLightSSBO.Update(light, index);
	MarkShaderReadable(m_sunLightSSBO.gpuBuffer());
}

const GPUBuffer* LightingCache::GetSunLightSSBO() const
{
	return m_sunLightSSBO.gpuBuffer();
}

uint32_t LightingCache::GetSunLightCount() const
{
	return m_sunLightSSBO.size();
}

uint32_t LightingCache::GetSunLightCapacity() const
{
	return m_sunLightSSBO.capacity();
}

// ---------------------------------------------------------------------------
// Spot light SSBO
// ---------------------------------------------------------------------------

void LightingCache::UpdateSpotLights(const std::vector<SpotLightStruct>& lights)
{
	m_spotLightSSBO.Upload(lights);
	MarkShaderReadable(m_spotLightSSBO.gpuBuffer());
	NEURUS_LOG("[LightingCache] Uploaded " << m_spotLightSSBO.size() << " spot lights");
}

void LightingCache::UpdateSpotLight(const SpotLightStruct& light, uint32_t index)
{
	m_spotLightSSBO.Update(light, index);
	MarkShaderReadable(m_spotLightSSBO.gpuBuffer());
}

const GPUBuffer* LightingCache::GetSpotLightSSBO() const
{
	return m_spotLightSSBO.gpuBuffer();
}

uint32_t LightingCache::GetSpotLightCount() const
{
	return m_spotLightSSBO.size();
}

uint32_t LightingCache::GetSpotLightCapacity() const
{
	return m_spotLightSSBO.capacity();
}

void LightingCache::UpdateAreaLights(const std::vector<AreaLightStruct>& lights)
{
	m_areaLightSSBO.Upload(lights);
	MarkShaderReadable(m_areaLightSSBO.gpuBuffer());
}
void LightingCache::UpdateAreaLight(const AreaLightStruct& light, uint32_t index)
{
	m_areaLightSSBO.Update(light, index);
	MarkShaderReadable(m_areaLightSSBO.gpuBuffer());
}
const GPUBuffer* LightingCache::GetAreaLightSSBO() const { return m_areaLightSSBO.gpuBuffer(); }
uint32_t LightingCache::GetAreaLightCount() const { return m_areaLightSSBO.size(); }
uint32_t LightingCache::GetAreaLightCapacity() const { return m_areaLightSSBO.capacity(); }
const Texture& LightingCache::GetLTC(unsigned table) const { return table == 1 ? m_ltc1 : m_ltc2; }

} // namespace neurus
