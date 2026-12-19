/**
 * @file LightingCache.cpp
 * @brief Light SSBO storage implementation using ArrayBuffer<T>.
 */

#include "render/resources/LightingCache.hpp"

#include "core/Log.hpp"
#include "asset/BuiltInImages.hpp"

#include <cstdint>
#include <vector>
#include <stdexcept>

namespace neurus {

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

LightingCache::LightingCache(const vk::raii::Device& device,
                         const vk::raii::PhysicalDevice& physicalDevice,
                         SharedQueue& graphicsQueue,
                         uint32_t queueFamilyIndex,
                         vk::ExternalMemoryHandleTypeFlagBits externalHandleType)
	: m_pointLightSSBO(device, physicalDevice, graphicsQueue, queueFamilyIndex,
	                   vk::BufferUsageFlagBits::eStorageBuffer, "PointLightSSBO",
	                   externalHandleType)
	, m_sunLightSSBO(device, physicalDevice, graphicsQueue, queueFamilyIndex,
	                 vk::BufferUsageFlagBits::eStorageBuffer, "SunLightSSBO",
	                 externalHandleType)
	, m_spotLightSSBO(device, physicalDevice, graphicsQueue, queueFamilyIndex,
	                  vk::BufferUsageFlagBits::eStorageBuffer, "SpotLightSSBO",
	                  externalHandleType)
	, m_areaLightSSBO(device, physicalDevice, graphicsQueue, queueFamilyIndex,
	                  vk::BufferUsageFlagBits::eStorageBuffer, "AreaLightSSBO",
	                  externalHandleType)
	, m_externalHandleType(externalHandleType)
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
	m_pointLights = lights;
	m_pointLightSSBO.Upload(m_pointLights);
	NEURUS_LOG("[LightingCache] Uploaded " << m_pointLightSSBO.size() << " point lights");
}

void LightingCache::UpdatePointLight(const PointLightStruct& light, uint32_t index)
{
	m_pointLightSSBO.Update(light, index);
	if (index < m_pointLights.size())
		m_pointLights[index] = light;
}

const GPUBuffer* LightingCache::GetPointLightSSBO() const
{
	return m_pointLightSSBO.gpuBuffer();
}

Buffer* LightingCache::GetPointLightBuffer()
{
	return m_pointLightSSBO.BufferResource();
}

const Buffer* LightingCache::GetPointLightBuffer() const
{
	return m_pointLightSSBO.BufferResource();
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
	m_sunLights = lights;
	m_sunLightSSBO.Upload(m_sunLights);
	NEURUS_LOG("[LightingCache] Uploaded " << m_sunLightSSBO.size() << " sun lights");
}

void LightingCache::UpdateSunLight(const SunLightStruct& light, uint32_t index)
{
	m_sunLightSSBO.Update(light, index);
	if (index < m_sunLights.size())
		m_sunLights[index] = light;
}

const GPUBuffer* LightingCache::GetSunLightSSBO() const
{
	return m_sunLightSSBO.gpuBuffer();
}

Buffer* LightingCache::GetSunLightBuffer()
{
	return m_sunLightSSBO.BufferResource();
}

const Buffer* LightingCache::GetSunLightBuffer() const
{
	return m_sunLightSSBO.BufferResource();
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
	m_spotLights = lights;
	m_spotLightSSBO.Upload(m_spotLights);
	NEURUS_LOG("[LightingCache] Uploaded " << m_spotLightSSBO.size() << " spot lights");
}

void LightingCache::UpdateSpotLight(const SpotLightStruct& light, uint32_t index)
{
	m_spotLightSSBO.Update(light, index);
	if (index < m_spotLights.size())
		m_spotLights[index] = light;
}

const GPUBuffer* LightingCache::GetSpotLightSSBO() const
{
	return m_spotLightSSBO.gpuBuffer();
}

Buffer* LightingCache::GetSpotLightBuffer()
{
	return m_spotLightSSBO.BufferResource();
}

const Buffer* LightingCache::GetSpotLightBuffer() const
{
	return m_spotLightSSBO.BufferResource();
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
	m_areaLights = lights;
	m_areaLightSSBO.Upload(m_areaLights);
}
void LightingCache::UpdateAreaLight(const AreaLightStruct& light, uint32_t index)
{
	m_areaLightSSBO.Update(light, index);
	if (index < m_areaLights.size())
		m_areaLights[index] = light;
}
const GPUBuffer* LightingCache::GetAreaLightSSBO() const { return m_areaLightSSBO.gpuBuffer(); }
Buffer* LightingCache::GetAreaLightBuffer() { return m_areaLightSSBO.BufferResource(); }
const Buffer* LightingCache::GetAreaLightBuffer() const { return m_areaLightSSBO.BufferResource(); }
uint32_t LightingCache::GetAreaLightCount() const { return m_areaLightSSBO.size(); }
uint32_t LightingCache::GetAreaLightCapacity() const { return m_areaLightSSBO.capacity(); }
const Texture& LightingCache::GetLTC(unsigned table) const { return table == 1 ? m_ltc1 : m_ltc2; }

void LightingCache::SetExternalMemoryHandleType(const vk::ExternalMemoryHandleTypeFlagBits handleType)
{
	m_externalHandleType = handleType;
	m_pointLightSSBO.SetExternalMemoryHandleType(handleType);
	m_sunLightSSBO.SetExternalMemoryHandleType(handleType);
	m_spotLightSSBO.SetExternalMemoryHandleType(handleType);
	m_areaLightSSBO.SetExternalMemoryHandleType(handleType);
}

void LightingCache::SetStorageMode(const StorageBufferMode mode)
{
	if (mode == m_storageMode)
		return;

	m_pointLightSSBO.SetStorageMode(mode);
	m_sunLightSSBO.SetStorageMode(mode);
	m_spotLightSSBO.SetStorageMode(mode);
	m_areaLightSSBO.SetStorageMode(mode);
	m_storageMode = mode;

	m_pointLightSSBO.Upload(m_pointLights);
	m_sunLightSSBO.Upload(m_sunLights);
	m_spotLightSSBO.Upload(m_spotLights);
	m_areaLightSSBO.Upload(m_areaLights);

	NEURUS_LOG("[LightingCache] Storage mode changed ("
	           << (mode == StorageBufferMode::DeviceLocal ? "device-local"
	               : mode == StorageBufferMode::DeviceExportable ? "device-exportable"
	                                                             : "host-visible")
	           << ")");
}

} // namespace neurus
