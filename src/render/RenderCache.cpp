#include "RenderCache.hpp"
#include "UploadManager.hpp"
#include "buffers/CPUBuffer.hpp"
#include "buffers/InteropBuffer.hpp"
#include "shader/BuiltInRenderData.hpp"

#include "core/Log.hpp"
#include "render_api/overlay/DebugDrawList.hpp"
#include "render_api/overlay/GizmoDrawList.hpp"
#include "render_graph/ResourceTag.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <stdexcept>
#include <utility>

namespace neurus {
// ---------------------------------------------------------------------------
// Uploaded shaders
// ---------------------------------------------------------------------------

std::shared_ptr<const ShaderGPU> RenderCache::GetShader(const int id) const
{
	const auto found = m_shaders.find(id);
	return found == m_shaders.end() ? nullptr : found->second;
}

void RenderCache::UseShader(std::shared_ptr<const ShaderGPU> shader)
{
	if (!shader)
	{
		throw std::invalid_argument("Cannot cache a null GPU shader");
	}
	const int id = shader->GetObjectID();
	m_shaders.insert_or_assign(id, std::move(shader));
	++m_shaderGeneration;
}

std::shared_ptr<const ShaderGPU> RenderCache::EnsureDefaultShader(const std::string_view name)
{
	const std::string key(name);
	if (const auto found = m_defaultShaders.find(key); found != m_defaultShaders.end())
	{
		return found->second;
	}
	const auto source = m_renderDefaults->ShaderFor(name);
	if (!source)
	{
		throw std::invalid_argument("Unknown default shader " + key);
	}
	auto uploaded = UploadManager::UploadShader(*rc_device, render::MakeUploadShaderRequest(*source));
	m_defaultShaders.emplace(key, uploaded);
	return uploaded;
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

RenderCache::RenderCache(const vk::raii::Device& device,
                       const vk::raii::PhysicalDevice& physicalDevice,
                       std::shared_ptr<const BuiltInRenderData> renderDefaults,
                       vk::ExternalMemoryHandleTypeFlagBits externalMemoryHandleType)
	: m_renderDefaults(renderDefaults ? std::move(renderDefaults) : std::make_shared<const BuiltInRenderData>())
	, rc_device(&device)
	, rc_physicalDevice(&physicalDevice)
	, rc_externalMemoryHandleType(externalMemoryHandleType)
	, rc_cameraGPU(std::make_unique<CameraGPU>(device, physicalDevice))
	, rc_debugCache(std::make_unique<DebugCache>(device, physicalDevice))
	, rc_gizmoCache(std::make_unique<GizmoCache>(device, physicalDevice))
{
	NEURUS_LOG("[RenderCache] Created");
}

RenderCache::~RenderCache() = default;

void RenderCache::SetLightingCache(std::unique_ptr<LightingCache> lightingCache)
{
	rc_lightingCache = std::move(lightingCache);
	if (rc_lightingCache)
	{
		if (rc_externalMemoryHandleType != vk::ExternalMemoryHandleTypeFlagBits{})
			rc_lightingCache->SetExternalMemoryHandleType(rc_externalMemoryHandleType);
		if (rc_lightingStorageModeConfigured &&
		    rc_lightingCache->StorageMode() != rc_lightingStorageMode)
		{
			rc_lightingCache->SetStorageMode(rc_lightingStorageMode);
		}
		else if (!rc_lightingStorageModeConfigured)
		{
			rc_lightingStorageMode = rc_lightingCache->StorageMode();
		}
	}
	NEURUS_LOG("[RenderCache] LightingCache set");
}

void RenderCache::SetLightingStorageMode(const StorageBufferMode mode)
{
	if (rc_lightingCache && rc_lightingCache->StorageMode() != mode)
		rc_lightingCache->SetStorageMode(mode);
	rc_lightingStorageMode = mode;
	rc_lightingStorageModeConfigured = true;
}

// ---------------------------------------------------------------------------
// Lazy attachment creation
// ---------------------------------------------------------------------------

void RenderCache::createAttachment(const AttachmentName name, const vk::Extent2D extent)
{
	AttachmentConfig config{vk::Format::eUndefined, {}, Image::ImageType::e2D};
	uint32_t arrayLayers = 1;

	// A planned resource alias supplies the config; ConfigFor remains the
	// fallback for the overlay and for legacy attachments.
	const auto aliasIt = rc_graphPlan.attachments.find(name);
	if (aliasIt != rc_graphPlan.attachments.end())
	{
		const auto tagIt = rc_graphPlan.tags.find(aliasIt->second);
		if (tagIt != rc_graphPlan.tags.end())
		{
			const GraphOutputTag& tag = tagIt->second;
			config      = {FormatFromTag(tag), UsageFromTag(tag), ImageTypeFromTag(tag)};
			arrayLayers = LayerCountFromTag(tag);
		}
		else
		{
			config = ConfigFor(name);
		}
	}
	else
	{
		config = ConfigFor(name);
	}

	Image image(*rc_device,
	                  *rc_physicalDevice,
	                  extent,
	                  config.format,
	                  config.usage,
	                  1,                // mipLevels
	                  config.imageType,
	                  AttachmentNameToString(name),  // debug name
	                  false,            // arrayView
	                  arrayLayers);

	rc_attachments.emplace(name, std::move(image));
}

// ---------------------------------------------------------------------------
// Planned graph resources
// ---------------------------------------------------------------------------

void RenderCache::PlanResource(std::string key, GraphOutputTag tag)
{
	rc_graphPlan.tags.insert_or_assign(std::move(key), std::move(tag));
}

void RenderCache::InstallResourcePlan(ResourcePlan plan)
{
	CleanScreenSpace();
	rc_graphPlan = std::move(plan);
}

void RenderCache::ResourcePlan::Alias(AttachmentName attachment, std::string key)
{
	if (auto old = attachments.find(attachment); old != attachments.end())
		aliases.erase(old->second);
	if (auto old = aliases.find(key); old != aliases.end())
		attachments.erase(old->second);
	attachments.insert_or_assign(attachment, key);
	aliases.insert_or_assign(std::move(key), attachment);
}

bool RenderCache::HasResource(const std::string_view key) const
{
	return rc_graphPlan.tags.contains(std::string(key));
}

const GraphOutputTag* RenderCache::GetResourceTag(const std::string_view key) const
{
	const auto it = rc_graphPlan.tags.find(std::string(key));
	return it == rc_graphPlan.tags.end() ? nullptr : &it->second;
}

void RenderCache::AliasResourceToAttachment(const AttachmentName name, std::string key)
{
	const auto existing = rc_graphPlan.attachments.find(name);
	if (existing != rc_graphPlan.attachments.end() && existing->second != key)
	{
		// A different plan used to own this attachment. Drop the created image so
		// the next GetAttachment() takes the new tag's config. The caller must
		// have drained in-flight frames before replacing a topology.
		rc_attachments.erase(name);
	}

	rc_graphPlan.Alias(name, std::move(key));
}

Image* RenderCache::FindPlannedResource(const std::string_view key)
{
	const auto aliasIt = rc_graphPlan.aliases.find(std::string(key));
	if (aliasIt != rc_graphPlan.aliases.end())
	{
		const auto attachmentIt = rc_attachments.find(aliasIt->second);
		return attachmentIt == rc_attachments.end() ? nullptr : &attachmentIt->second;
	}

	const auto it = rc_resources.find(std::string(key));
	return it == rc_resources.end() ? nullptr : &it->second;
}

Image& RenderCache::createResource(const std::string& key, const vk::Extent2D extent)
{
	const auto tagIt = rc_graphPlan.tags.find(key);
	if (tagIt == rc_graphPlan.tags.end())
		throw std::invalid_argument("RenderCache::createResource: resource not planned: " + key);

	const GraphOutputTag& tag = tagIt->second;
	Image image(*rc_device,
	            *rc_physicalDevice,
	            extent,
	            FormatFromTag(tag),
	            UsageFromTag(tag),
	            1,
	            ImageTypeFromTag(tag),
	            key.c_str(),
	            false,
	            LayerCountFromTag(tag));

	const auto [it, inserted] = rc_resources.emplace(key, std::move(image));
	(void)inserted;
	return it->second;
}

Image& RenderCache::GetResource(const std::string_view key, const vk::Extent2D extent)
{
	const auto tagIt = rc_graphPlan.tags.find(std::string(key));
	if (tagIt == rc_graphPlan.tags.end())
		throw std::invalid_argument("RenderCache::GetResource: resource not planned: "
		                            + std::string(key));

	if (IsLogicalTag(tagIt->second))
		throw std::invalid_argument("RenderCache::GetResource: logical resource has no image: "
		                            + std::string(key));

	const auto aliasIt = rc_graphPlan.aliases.find(std::string(key));
	if (aliasIt != rc_graphPlan.aliases.end())
		return GetAttachment(aliasIt->second, extent);

	const auto it = rc_resources.find(std::string(key));
	if (it != rc_resources.end())
		return it->second;

	return createResource(std::string(key), extent);
}

// ---------------------------------------------------------------------------
// Accessors
// ---------------------------------------------------------------------------

Image& RenderCache::GetAttachment(const AttachmentName name, const vk::Extent2D extent)
{
	auto it = rc_attachments.find(name);
	if (it == rc_attachments.end())
	{
		NEURUS_LOG("[RenderCache] Lazily creating attachment \""
		          << AttachmentNameToString(name) << "\" at "
		          << extent.width << "x" << extent.height);
		createAttachment(name, extent);
		it = rc_attachments.find(name);
	}
	return it->second;
}

const Image& RenderCache::GetAttachment(const AttachmentName name) const
{
	const auto it = rc_attachments.find(name);
	if (it == rc_attachments.end())
	{
		throw std::out_of_range("RenderCache::GetAttachment: attachment not found");
	}
	return it->second;
}

// ---------------------------------------------------------------------------
// Lazy attachment creation
// ---------------------------------------------------------------------------

Image& RenderCache::GetShadowIntensityArray(const vk::Extent2D extent)
{
	// A planned outputShadow resource owns the array once the graph compiles;
	// the legacy lazy path stays for tests and single-pass callers.
	if (rc_graphPlan.attachments.contains(AttachmentName::ShadowIntensity))
		return GetAttachment(AttachmentName::ShadowIntensity, extent);

	if (rc_shadowIntensityArray)
	{
		return *rc_shadowIntensityArray;
	}

	NEURUS_LOG("[RenderCache] Lazily creating shadow intensity array at "
	           << extent.width << "x" << extent.height
	           << " with " << MAX_SHADOW_LAYERS << " layers");

	rc_shadowIntensityArray = std::make_unique<Image>(
		*rc_device,
		*rc_physicalDevice,
		extent,
		vk::Format::eR8Unorm,
		vk::ImageUsageFlagBits::eStorage |
			vk::ImageUsageFlagBits::eSampled |
			vk::ImageUsageFlagBits::eTransferSrc |
			vk::ImageUsageFlagBits::eTransferDst,
		1,                              // mipLevels
		Image::ImageType::eArray,
		"ShadowIntensityArray",         // debug name
		false,                          // arrayView
		MAX_SHADOW_LAYERS);             // arrayLayers

	return *rc_shadowIntensityArray;
}

std::optional<uint32_t> RenderCache::GetShadowIntensityLayer(const int lightUID, const vk::Extent2D /*extent*/)
{
	// Fast path: the shadow index map is always in sync with the SSBO's
	// shadowMapIndex field and the current visibility state.
	auto it = rc_uidToShadowLayer.find(lightUID);
	if (it != rc_uidToShadowLayer.end())
	{
		return it->second;
	}

	// Only standalone pass contexts without a lighting upload may allocate here.
	// Once SSBOs exist, absent means unshadowed even when there are free slots.
	if (rc_hasLightingAssignments) return std::nullopt;
	std::array<bool, MAX_SHADOW_LAYERS> occupied{};
	for (const auto& [uid, layer] : rc_uidToShadowLayer)
		occupied[layer] = true;
	const auto free = std::find(occupied.begin(), occupied.end(), false);
	if (free == occupied.end()) return std::nullopt;
	const auto layer = static_cast<uint32_t>(free - occupied.begin());

	rc_uidToShadowLayer[lightUID] = layer;
	NEURUS_LOG("[RenderCache] Allocated shadow intensity layer " << layer
	           << " for lightUID=" << lightUID);
	return layer;
}

Image* RenderCache::GetShadowIntensityArray() const
{
	return rc_shadowIntensityArray.get();
}

std::optional<uint32_t> RenderCache::GetShadowIntensityLayerIndex(const int lightUID) const
{
	const auto it = rc_uidToShadowLayer.find(lightUID);
	if (it == rc_uidToShadowLayer.end())
	{
		return std::nullopt;
	}
	return it->second;
}

std::vector<int> RenderCache::GetShadowMapUIDs() const
{
	std::vector<int> uids;
	uids.reserve(rc_lightGPUs.size());
	for (const auto& [uid, lgpu] : rc_lightGPUs)
	{
		if (lgpu.shadowDepthMap)
		{
			uids.push_back(uid);
		}
	}
	return uids;
}

void RenderCache::RemoveLight(const int lightUID)
{
	auto it = rc_lightGPUs.find(lightUID);
	if (it != rc_lightGPUs.end())
	{
		it->second.shadowDepthMap.reset();
		it->second.shadowColorMap.reset();
	}
	rc_uidToShadowLayer.erase(lightUID);
}

bool RenderCache::HasAttachment(const AttachmentName name) const
{
	return rc_attachments.find(name) != rc_attachments.end();
}

// ---------------------------------------------------------------------------
// Mesh GPU resources (refcounted table, copy on write)
// ---------------------------------------------------------------------------

const MeshGPU* RenderCache::GetMeshGPU(const int objectId) const
{
	const auto it = rc_meshGPUs->find(objectId);
	return (it != rc_meshGPUs->end()) ? it->second.get() : nullptr;
}

std::shared_ptr<const MeshTable> RenderCache::Meshes() const
{
	return rc_meshGPUs;
}

void RenderCache::RemoveMeshGPU(const int objectId)
{
	// Nothing to release and nothing to copy for an id that was never there.
	if (rc_meshGPUs->find(objectId) == rc_meshGPUs->end())
		return;

	auto table = std::make_shared<MeshTable>(*rc_meshGPUs);
	table->erase(objectId);
	rc_meshGPUs = std::move(table);
}

void RenderCache::UseMeshGPU(const int objectId, MeshGPU meshGPU)
{
	auto table = std::make_shared<MeshTable>(*rc_meshGPUs);
	(*table)[objectId] = std::make_shared<const MeshGPU>(std::move(meshGPU));
	rc_meshGPUs = std::move(table);
	NEURUS_LOG("[RenderCache] Registered MeshGPU for objectId=" << objectId);
}

// ---------------------------------------------------------------------------
// External-memory buffer pool
// ---------------------------------------------------------------------------

RenderCache::ExternalBufferLease RenderCache::AcquireExternalBuffer(const std::string_view key,
                                                                    const vk::DeviceSize size,
                                                                    const bool hostVisible,
                                                                    vk::ExternalMemoryHandleTypeFlagBits handleType,
                                                                    const char* debugName)
{
	if (size == 0)
		throw std::invalid_argument("RenderCache::AcquireExternalBuffer: size must be non-zero");
	if (!hostVisible && handleType == vk::ExternalMemoryHandleTypeFlagBits{})
		throw std::invalid_argument("RenderCache::AcquireExternalBuffer: device-external buffer requires a handle type");

	// Host-visible entries have no export handle; ignore any handle type the
	// caller passed so mode changes still key cleanly.
	const vk::ExternalMemoryHandleTypeFlagBits effectiveHandleType =
		hostVisible ? vk::ExternalMemoryHandleTypeFlagBits{} : handleType;

	const std::string mapKey(key);
	if (const auto existing = rc_externalBuffers.find(mapKey); existing != rc_externalBuffers.end())
	{
		const ExternalBufferEntry& entry = existing->second;
		if (entry.size == size &&
		    entry.hostVisible == hostVisible &&
		    entry.handleType == effectiveHandleType)
		{
			return {entry.buffer.get(), entry.view, entry.size, entry.handleType,
			        entry.hostVisible, entry.generation};
		}
	}

	ExternalBufferEntry entry;
	entry.size = size;
	entry.hostVisible = hostVisible;
	entry.handleType = effectiveHandleType;
	entry.generation = ++rc_nextExternalBufferGeneration;

	const std::string fallbackName = mapKey.empty() ? std::string("ExternalBuffer") : mapKey;
	const char* effectiveDebugName = debugName ? debugName : fallbackName.c_str();

	if (hostVisible)
	{
		auto buffer = std::make_unique<CPUBuffer>(
			*rc_device, *rc_physicalDevice, size,
			vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst,
			effectiveDebugName);
		bridge::ExternalMemoryView view;
		view.kind = bridge::ExternalMemoryKind::HostPointer;
		view.nativeHandle = static_cast<std::uint64_t>(
			reinterpret_cast<std::uintptr_t>(buffer->Data()));
		view.allocationSize = static_cast<std::uint64_t>(size);
		entry.view = view;
		entry.buffer = std::move(buffer);
	}
	else
	{
		auto buffer = std::make_unique<InteropBuffer>(
			*rc_device, *rc_physicalDevice, size, effectiveHandleType, effectiveDebugName);
		entry.view = buffer->View();
		entry.buffer = std::move(buffer);
	}

	const ExternalBufferLease lease{entry.buffer.get(), entry.view, entry.size, entry.handleType,
	                                entry.hostVisible, entry.generation};
	rc_externalBuffers.insert_or_assign(mapKey, std::move(entry));
	NEURUS_LOG("[RenderCache] External buffer '" << mapKey << "' "
	           << (hostVisible ? "host-visible" : "device-external")
	           << " size=" << size << " generation=" << lease.generation);
	return lease;
}

Buffer& RenderCache::GetExternalBuffer(const std::string_view key,
                                      const vk::DeviceSize size,
                                      const bool hostVisible,
                                      const vk::ExternalMemoryHandleTypeFlagBits handleType,
                                      const char* debugName)
{
	const ExternalBufferLease lease = AcquireExternalBuffer(key, size, hostVisible, handleType, debugName);
	return *lease.buffer;
}

bridge::ExternalMemoryView RenderCache::ExternalBufferView(const std::string_view key) const
{
	const auto it = rc_externalBuffers.find(std::string(key));
	if (it == rc_externalBuffers.end())
		throw std::out_of_range("RenderCache::ExternalBufferView: unknown key: " + std::string(key));
	return it->second.view;
}

std::uint64_t RenderCache::ExternalBufferGeneration(const std::string_view key) const
{
	const auto it = rc_externalBuffers.find(std::string(key));
	return it == rc_externalBuffers.end() ? 0 : it->second.generation;
}

RenderCache::ExternalBufferLease RenderCache::FindExternalBuffer(const std::string_view key) const
{
	const auto it = rc_externalBuffers.find(std::string(key));
	if (it == rc_externalBuffers.end())
		return {};
	const ExternalBufferEntry& entry = it->second;
	return {entry.buffer.get(), entry.view, entry.size, entry.handleType,
	        entry.hostVisible, entry.generation};
}

bool RenderCache::IsExternalBufferCurrent(const std::string_view key,
                                          const std::uint64_t generation) const
{
	const auto it = rc_externalBuffers.find(std::string(key));
	return it != rc_externalBuffers.end() && it->second.generation == generation;
}

// ---------------------------------------------------------------------------
// Clean / CleanScreenSpace
// ---------------------------------------------------------------------------

void RenderCache::Clean()
{
	m_shaders.clear();
	m_defaultShaders.clear();
	++m_shaderGeneration;
	rc_attachments.clear();
	rc_shadowIntensityArray.reset();
	rc_resources.clear();
	rc_graphPlan = {};
	rc_fallbackEnvironmentCube.reset();
	// External-memory pool entries own vk::raii allocations and exported
	// handles; the caller drained the device and synchronized accelerator
	// consumers before calling Clean().
	rc_externalBuffers.clear();
	// Fresh empty tables rather than clears: a frame still holding the old one
	// keeps drawing from it until its fence is seen signalled.
	rc_meshGPUs = std::make_shared<const MeshTable>();
	rc_environmentGPUs = std::make_shared<const EnvironmentTable>();
	rc_lightGPUs.clear();
	rc_uidToShadowLayer.clear();
	rc_hasLightingAssignments = false;
	rc_lightingCache.reset();
	rc_lightingStorageMode = StorageBufferMode::DeviceLocal;
	rc_lightingStorageModeConfigured = false;
	rc_pipelineCache.Clear();
}

void RenderCache::RemoveSceneResources()
{
	m_shaders.clear();
	++m_shaderGeneration;
	rc_meshGPUs = std::make_shared<const MeshTable>();
	rc_environmentGPUs = std::make_shared<const EnvironmentTable>();
	rc_lightGPUs.clear();
	rc_uidToShadowLayer.clear();
	rc_hasLightingAssignments = false;
	rc_uidToSSBOIdx.clear();

	// Project files may restore the same shader UID/version with different code.
	// Only project pipelines live here; built-in pass pipelines stay cached in
	// PassFactory and survive this scene replacement.
	rc_pipelineCache.Clear();

	// Shadow intensities are indexed by caster, and a new scene may have more or
	// fewer of them, so the array is dropped and recreated at the right layer
	// count on the next frame.
	rc_shadowIntensityArray.reset();

	NEURUS_LOG("[RenderCache] Dropped scene resources");
}

void RenderCache::CleanScreenSpace()
{
	rc_attachments.clear();
	rc_resources.clear();
	rc_shadowIntensityArray.reset();
	// Drop pooled external buffers so the next neural frame allocates at the
	// new extent. Callers drain in-flight frames and accelerator consumers
	// before clearing: entries own Vulkan allocations and exported handles.
	rc_externalBuffers.clear();
	// rc_uidTo*Index maps preserved — shadow indexing survives resize
	// rc_meshGPUs preserved — mesh GPU buffers survive resize
	// rc_environmentGPUs preserved — IBL cubemaps survive resize
	// rc_lightGPUs preserved — shadow depth maps survive resize
}

// ---------------------------------------------------------------------------
// Environment GPU resources (refcounted table, copy on write)
// ---------------------------------------------------------------------------

const EnvironmentGPU* RenderCache::GetEnvironmentGPU(const int envId) const
{
	const auto it = rc_environmentGPUs->find(envId);
	return (it != rc_environmentGPUs->end()) ? it->second.get() : nullptr;
}

Texture& RenderCache::GetFallbackEnvironmentCube()
{
	if (!rc_fallbackEnvironmentCube)
	{
		auto image = std::make_unique<Image>(
			*rc_device,
			*rc_physicalDevice,
			vk::Extent2D{1, 1},
			vk::Format::eR8G8B8A8Unorm,
			vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
			1,
			Image::ImageType::eCube,
			"RenderCache_FallbackEnvironmentCube");
		const vk::SamplerCreateInfo samplerInfo(
			{},
			vk::Filter::eLinear,
			vk::Filter::eLinear,
			vk::SamplerMipmapMode::eNearest,
			vk::SamplerAddressMode::eClampToEdge,
			vk::SamplerAddressMode::eClampToEdge,
			vk::SamplerAddressMode::eClampToEdge,
			0.0f,
			VK_FALSE,
			0.0f,
			VK_FALSE,
			vk::CompareOp::eNever,
			0.0f,
			0.0f,
			vk::BorderColor::eFloatOpaqueBlack,
			VK_FALSE);
		rc_fallbackEnvironmentCube = std::make_unique<Texture>(
			Texture::FromImage(std::move(image),
			                   vk::raii::Sampler(*rc_device, samplerInfo)));
	}
	return *rc_fallbackEnvironmentCube;
}

std::shared_ptr<const EnvironmentTable> RenderCache::Environments() const
{
	return rc_environmentGPUs;
}

void RenderCache::RemoveEnvironmentGPU(const int envId)
{
	if (rc_environmentGPUs->find(envId) == rc_environmentGPUs->end())
		return;

	auto table = std::make_shared<EnvironmentTable>(*rc_environmentGPUs);
	table->erase(envId);
	rc_environmentGPUs = std::move(table);
}

void RenderCache::UseEnvironmentGPU(const int envId, EnvironmentGPU envGPU)
{
	auto table = std::make_shared<EnvironmentTable>(*rc_environmentGPUs);
	(*table)[envId] = std::make_shared<const EnvironmentGPU>(std::move(envGPU));
	rc_environmentGPUs = std::move(table);
	NEURUS_LOG("[RenderCache] Registered EnvironmentGPU for envId=" << envId);
}

// ---------------------------------------------------------------------------
// Per-light GPU resource registration
// ---------------------------------------------------------------------------

void RenderCache::UseLightGPU(const int lightUID, LightGPU lightGPU)
{
	rc_lightGPUs[lightUID] = std::move(lightGPU);
	NEURUS_LOG("[RenderCache] Registered LightGPU for lightUID=" << lightUID);
}

LightGPU* RenderCache::GetLightGPU(const int lightUID)
{
	auto it = rc_lightGPUs.find(lightUID);
	return (it != rc_lightGPUs.end()) ? &it->second : nullptr;
}

const LightGPU* RenderCache::GetLightGPU(const int lightUID) const
{
	auto it = rc_lightGPUs.find(lightUID);
	return (it != rc_lightGPUs.end()) ? &it->second : nullptr;
}

void RenderCache::RemoveLightGPU(const int lightUID)
{
	rc_lightGPUs.erase(lightUID);
}

// ---------------------------------------------------------------------------
// Pipeline cache
// ---------------------------------------------------------------------------

PipelineCache& RenderCache::GetPipelineCache()
{
	return rc_pipelineCache;
}

Pipeline* RenderCache::GetPipeline(const int uid)
{
	return rc_pipelineCache.Get(uid);
}

Pipeline* RenderCache::GetPipeline(const int uid, const int version)
{
	return rc_pipelineCache.GetPipeline(uid, version);
}

void RenderCache::UsePipeline(const int uid, Pipeline pipeline)
{
	rc_pipelineCache.Store(uid, std::move(pipeline));
}

void RenderCache::UsePipeline(const int uid, Pipeline pipeline, const int version)
{
	rc_pipelineCache.UsePipeline(uid, std::move(pipeline), version);
}

void RenderCache::RemovePipeline(const int uid)
{
	rc_pipelineCache.Remove(uid);
}

// ---------------------------------------------------------------------------
// Lighting GPU resources
// ---------------------------------------------------------------------------

namespace
{
	/**
	 * @brief The light dict split by kind, each entry keeping its UID.
	 *
	 * Both the full rebuild and the growth test key on this partition: the
	 * rebuild builds its SSBO vectors from it, the growth test compares each
	 * kind's count against the SSBO that rebuild would upload into. Splitting the
	 * dict by hand in two places is how the two would drift apart.
	 */
	struct LightPartition
	{
		std::vector<std::pair<int, PointLightStruct>> points;
		std::vector<std::pair<int, SunLightStruct>> suns;
		std::vector<std::pair<int, SpotLightStruct>> spots;
		std::vector<std::pair<int, AreaLightStruct>> areas;
	};

	LightPartition PartitionLights(
		const std::unordered_map<int, LightUpload>& lightDict)
	{
		LightPartition partition;

		for (const auto& [uid, upload] : lightDict)
		{
			const auto& lightVariant = upload.data;
			if (const auto* point = std::get_if<PointLightStruct>(&lightVariant))
			{
				partition.points.push_back({uid, *point});
			}
			else if (const auto* sun = std::get_if<SunLightStruct>(&lightVariant))
			{
				partition.suns.push_back({uid, *sun});
			}
			else if (const auto* spot = std::get_if<SpotLightStruct>(&lightVariant))
			{
				partition.spots.push_back({uid, *spot});
			}
			else if (const auto* area = std::get_if<AreaLightStruct>(&lightVariant))
			{
				partition.areas.push_back({uid, *area});
			}
		}

		return partition;
	}
} // namespace

void RenderCache::UpdateLighting(const std::unordered_map<int, LightUpload>& lightDict)
{
	assert(rc_lightingCache && "InitLightingCache must be called before UpdateLighting");

	// SSBO order may change; shadow ownership survives while the caster is eligible.
	rc_uidToSSBOIdx.clear();
	rc_hasLightingAssignments = true;

	// --- Separate by kind; the SSBO order is UID-sorted for determinism ---
	LightPartition partition = PartitionLights(lightDict);
	std::vector<std::pair<int, PointLightStruct>>& pointEntries = partition.points;
	std::vector<std::pair<int, SunLightStruct>>& sunEntries = partition.suns;
	std::vector<std::pair<int, SpotLightStruct>>& spotEntries = partition.spots;
	std::vector<std::pair<int, AreaLightStruct>>& areaEntries = partition.areas;

	std::sort(pointEntries.begin(), pointEntries.end(),
	          [](const auto& a, const auto& b) { return a.first < b.first; });
	std::sort(sunEntries.begin(), sunEntries.end(),
	          [](const auto& a, const auto& b) { return a.first < b.first; });
	std::sort(spotEntries.begin(), spotEntries.end(),
	          [](const auto& a, const auto& b) { return a.first < b.first; });
	std::sort(areaEntries.begin(), areaEntries.end(),
	          [](const auto& a, const auto& b) { return a.first < b.first; });

	// --- Build SSBO vectors and populate uid→index map ---
	std::vector<PointLightStruct> pointVec;
	for (size_t i = 0; i < pointEntries.size(); ++i)
	{
		rc_uidToSSBOIdx[pointEntries[i].first] = static_cast<uint32_t>(i);
		pointVec.push_back(pointEntries[i].second);
	}

	std::vector<SunLightStruct> sunVec;
	for (size_t i = 0; i < sunEntries.size(); ++i)
	{
		rc_uidToSSBOIdx[sunEntries[i].first] = static_cast<uint32_t>(i);
		sunVec.push_back(sunEntries[i].second);
	}

	std::vector<SpotLightStruct> spotVec;
	for (size_t i = 0; i < spotEntries.size(); ++i)
	{
		rc_uidToSSBOIdx[spotEntries[i].first] = static_cast<uint32_t>(i);
		spotVec.push_back(spotEntries[i].second);
	}
	std::vector<AreaLightStruct> areaVec;
	for (size_t i = 0; i < areaEntries.size(); ++i)
	{
		rc_uidToSSBOIdx[areaEntries[i].first] = static_cast<uint32_t>(i);
		areaVec.push_back(areaEntries[i].second);
	}

	// Keep existing casters in their layers. A new point light must not evict
	// an existing sun or spot, and disabling shadows must release the slot.
	std::erase_if(rc_uidToShadowLayer, [&](const auto& entry) {
		const auto light = lightDict.find(entry.first);
		return light == lightDict.end() || !light->second.castsShadow;
	});
	std::array<bool, MAX_SHADOW_LAYERS> occupied{};
	for (const auto& [uid, layer] : rc_uidToShadowLayer)
		occupied[layer] = true;
	std::vector<int> pendingCasters;
	size_t casterCount = 0;
	for (const auto& [uid, upload] : lightDict)
	{
		if (!upload.castsShadow) continue;
		++casterCount;
		if (!rc_uidToShadowLayer.contains(uid)) pendingCasters.push_back(uid);
	}
	std::sort(pendingCasters.begin(), pendingCasters.end());
	for (const int uid : pendingCasters)
	{
		const auto free = std::find(occupied.begin(), occupied.end(), false);
		if (free == occupied.end()) break;
		const auto layer = static_cast<uint32_t>(free - occupied.begin());
		rc_uidToShadowLayer[uid] = layer;
		*free = true;
	}

	// --- Stamp shadowMapIndex on each struct ---
	for (size_t i = 0; i < pointEntries.size(); ++i)
	{
		const int uid = pointEntries[i].first;
		auto it = rc_uidToShadowLayer.find(uid);
		pointVec[i].shadowMapIndex = (it != rc_uidToShadowLayer.end())
			? static_cast<int32_t>(it->second) : -1;
	}
	for (size_t i = 0; i < sunEntries.size(); ++i)
	{
		const int uid = sunEntries[i].first;
		auto it = rc_uidToShadowLayer.find(uid);
		sunVec[i].shadowMapIndex = (it != rc_uidToShadowLayer.end())
			? static_cast<int32_t>(it->second) : -1;
	}
	for (size_t i = 0; i < spotEntries.size(); ++i)
	{
		const int uid = spotEntries[i].first;
		auto it = rc_uidToShadowLayer.find(uid);
		spotVec[i].shadowMapIndex = (it != rc_uidToShadowLayer.end())
			? static_cast<int32_t>(it->second) : -1;
	}
	for (size_t i = 0; i < areaEntries.size(); ++i)
	{
		const int uid = areaEntries[i].first;
		auto it = rc_uidToShadowLayer.find(uid);
		areaVec[i].shadowMapIndex = (it != rc_uidToShadowLayer.end())
			? static_cast<int32_t>(it->second) : -1;
	}

	// --- Upload to GPU ---
	rc_lightingCache->UpdatePointLights(pointVec);
	rc_lightingCache->UpdateSunLights(sunVec);
	rc_lightingCache->UpdateSpotLights(spotVec);
	rc_lightingCache->UpdateAreaLights(areaVec);

	if (rc_uidToShadowLayer.size() < casterCount)
	{
		NEURUS_LOG("[RenderCache] " << (casterCount - rc_uidToShadowLayer.size())
		           << " light(s) got no shadow layer (MAX_SHADOW_LAYERS="
		           << MAX_SHADOW_LAYERS << "), they cast no shadow");
	}

	NEURUS_LOG("[RenderCache] UpdateLighting: " << pointVec.size()
	           << " point lights, " << sunVec.size() << " sun lights, "
	           << spotVec.size() << " spot lights, "
	           << rc_uidToShadowLayer.size() << " shadow casters");
}

bool RenderCache::UpdateLightingReallocates(const std::unordered_map<int, LightUpload>& lightDict) const
{
	// No lighting storage means the rebuild asserts; nothing can be replaced.
	if (!rc_lightingCache)
		return false;

	// ArrayBuffer::Upload resizes only when the count exceeds the capacity, and
	// Resize is what destroys the old backing buffer (GPUBuffer or CPUBuffer).
	// Equal or smaller counts write over the existing allocation, and a zero
	// capacity has no buffer to destroy, so neither is a replacement. Storage
	// mode switches preserve capacity and are drained by the renderer before
	// RenderCache::SetLightingStorageMode, so they do not enter this answer.
	const auto grows = [](const size_t count, const uint32_t capacity)
	{
		return capacity > 0 && static_cast<uint32_t>(count) > capacity;
	};

	const LightPartition partition = PartitionLights(lightDict);
	return grows(partition.points.size(), rc_lightingCache->GetPointLightCapacity())
	    || grows(partition.suns.size(), rc_lightingCache->GetSunLightCapacity())
	    || grows(partition.spots.size(), rc_lightingCache->GetSpotLightCapacity())
	    || grows(partition.areas.size(), rc_lightingCache->GetAreaLightCapacity());
}

void RenderCache::UpdateLight(int lightUID,
                              const std::variant<PointLightStruct, SunLightStruct, AreaLightStruct, SpotLightStruct>& light)
{
	assert(rc_lightingCache && "InitLightingCache must be called before UpdateLight");

	if (std::holds_alternative<PointLightStruct>(light))
	{
		auto it = rc_uidToSSBOIdx.find(lightUID);
		if (it == rc_uidToSSBOIdx.end()) return;

		PointLightStruct updated = std::get<PointLightStruct>(light);
		auto shadowIt = rc_uidToShadowLayer.find(lightUID);
		updated.shadowMapIndex = (shadowIt != rc_uidToShadowLayer.end())
			? static_cast<int32_t>(shadowIt->second) : -1;

		rc_lightingCache->UpdatePointLight(updated, it->second);
	}
	else if (std::holds_alternative<SunLightStruct>(light))
	{
		auto it = rc_uidToSSBOIdx.find(lightUID);
		if (it == rc_uidToSSBOIdx.end()) return;

		SunLightStruct updated = std::get<SunLightStruct>(light);
		auto shadowIt = rc_uidToShadowLayer.find(lightUID);
		updated.shadowMapIndex = (shadowIt != rc_uidToShadowLayer.end())
			? static_cast<int32_t>(shadowIt->second) : -1;

		rc_lightingCache->UpdateSunLight(updated, it->second);
	}
	else if (std::holds_alternative<SpotLightStruct>(light))
	{
		auto it = rc_uidToSSBOIdx.find(lightUID);
		if (it == rc_uidToSSBOIdx.end()) return;

		SpotLightStruct updated = std::get<SpotLightStruct>(light);
		auto shadowIt = rc_uidToShadowLayer.find(lightUID);
		updated.shadowMapIndex = (shadowIt != rc_uidToShadowLayer.end())
			? static_cast<int32_t>(shadowIt->second) : -1;

		rc_lightingCache->UpdateSpotLight(updated, it->second);
	}
	else if (std::holds_alternative<AreaLightStruct>(light))
	{
		auto it = rc_uidToSSBOIdx.find(lightUID);
		if (it == rc_uidToSSBOIdx.end()) return;

		AreaLightStruct updated = std::get<AreaLightStruct>(light);
		auto shadowIt = rc_uidToShadowLayer.find(lightUID);
		updated.shadowMapIndex = (shadowIt != rc_uidToShadowLayer.end())
			? static_cast<int32_t>(shadowIt->second) : -1;

		rc_lightingCache->UpdateAreaLight(updated, it->second);
	}
}

uint32_t RenderCache::GetShadowIndex(int lightUID) const
{
	auto it = rc_uidToShadowLayer.find(lightUID);
	return (it != rc_uidToShadowLayer.end()) ? it->second : 0;
}

LightingCache* RenderCache::GetLightingCache()
{
	return rc_lightingCache.get();
}

const LightingCache* RenderCache::GetLightingCache() const
{
	return rc_lightingCache.get();
}

// ---------------------------------------------------------------------------
// Shared camera UBO / debug overlay geometry
// ---------------------------------------------------------------------------

void RenderCache::UpdateCamera(const glm::mat4& proj, const glm::mat4& view)
{
	rc_cameraGPU->Update(proj, view);
}

void RenderCache::UpdateDebugDraw(uint32_t frameIndex, const DebugDrawList& list)
{
	rc_debugCache->Update(frameIndex, list);
}

void RenderCache::UpdateGizmoDraw(uint32_t frameIndex, const GizmoDrawList& list)
{
	rc_gizmoCache->Update(frameIndex, list);
}

// ---------------------------------------------------------------------------
// Attachment configuration
// ---------------------------------------------------------------------------

RenderCache::AttachmentConfig RenderCache::ConfigFor(const AttachmentName name)
{
	// Common usage for color attachments:
	//   COLOR_ATTACHMENT - written by fragment shader
	//   SAMPLED          - read by subsequent passes (deferred shading, post-FX)
	//   TRANSFER_SRC     - screenshot capture, debug readback
	constexpr vk::ImageUsageFlags kColorAttachmentUsage =
		vk::ImageUsageFlagBits::eColorAttachment |
		vk::ImageUsageFlagBits::eSampled |
		vk::ImageUsageFlagBits::eTransferSrc;

	// Depth attachment usage:
	//   DEPTH_STENCIL_ATTACHMENT - written by depth test
	//   SAMPLED                  - read by SSAO, SSR, etc.
	constexpr vk::ImageUsageFlags kDepthAttachmentUsage =
		vk::ImageUsageFlagBits::eDepthStencilAttachment |
		vk::ImageUsageFlagBits::eSampled |
		vk::ImageUsageFlagBits::eTransferSrc;

	constexpr auto e2D = Image::ImageType::e2D;
	constexpr auto eDS = Image::ImageType::eDepthStencil;

	switch (name)
	{
	// --- G-Buffer ---
	case AttachmentName::Position:
		return { vk::Format::eR16G16B16A16Sfloat, kColorAttachmentUsage, e2D };
	case AttachmentName::Normal:
		return { vk::Format::eR16G16B16A16Sfloat, kColorAttachmentUsage, e2D };
	case AttachmentName::Albedo:
		return { vk::Format::eR8G8B8A8Srgb, kColorAttachmentUsage, e2D };
	case AttachmentName::MetallicRoughness:
		return { vk::Format::eR8G8B8A8Unorm, kColorAttachmentUsage, e2D };
	case AttachmentName::EmissionColor:
		return { vk::Format::eR16G16B16A16Sfloat, kColorAttachmentUsage, e2D };
	case AttachmentName::EmissionStrength:
		return { vk::Format::eR32Sfloat, kColorAttachmentUsage, e2D };
	case AttachmentName::Depth:
		return { vk::Format::eD32Sfloat, kDepthAttachmentUsage, eDS };

	// --- Post-FX ---
	case AttachmentName::HDRColor:
		// STORAGE added for compute shader write (PBR lighting pass)
		return { vk::Format::eR16G16B16A16Sfloat,
		         kColorAttachmentUsage | vk::ImageUsageFlagBits::eStorage, e2D };
	case AttachmentName::SSAO:
		return { vk::Format::eR8Unorm,
		         kColorAttachmentUsage | vk::ImageUsageFlagBits::eStorage, e2D };
	case AttachmentName::SSR:
		return { vk::Format::eR16G16B16A16Sfloat, kColorAttachmentUsage, e2D };

	// --- Shadow (logical resources, not backed by GetAttachment) ---
	// ShadowDepth is a per-light bundle (LightGPU::shadowDepthMap); ShadowIntensity
	// is the 2D array from GetShadowIntensityArray(). They are graph/pipeline
	// identities only, resolved by their owning pass — never a single attachment.
	case AttachmentName::ShadowDepth:
	case AttachmentName::ShadowIntensity:
		throw std::invalid_argument(
			"RenderCache::ConfigFor: ShadowDepth/ShadowIntensity are logical "
			"resources resolved by their owning pass, not via GetAttachment");

	// --- ID ---
	case AttachmentName::IDBuffer:
		return { vk::Format::eR32Uint, kColorAttachmentUsage, e2D };

	// --- Selection ---
	case AttachmentName::SelectionOutline:
		return { vk::Format::eR8Unorm,
		         kColorAttachmentUsage | vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst, e2D };

	// --- Composite ---
	case AttachmentName::ComposedOutput:
		return { vk::Format::eR16G16B16A16Sfloat,
		         kColorAttachmentUsage | vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst, e2D };

	// --- Anti-Aliasing ---
	case AttachmentName::FXAAOutput:
		return { vk::Format::eR16G16B16A16Sfloat,
		         kColorAttachmentUsage | vk::ImageUsageFlagBits::eStorage, e2D };
	case AttachmentName::FXAAOffsets:
		return { vk::Format::eR16G16Sfloat,
		         vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc, e2D };

	// --- Overlay ---
	// The overlay engine's output: the scene tail copied in (STORAGE write by
	// the copy pass, then LOAD_OP_LOAD color writes by the overlay rasters),
	// sampled by nothing but read back by the screenshot path, and transferred
	// out to the swapchain - hence storage + color attachment + transfer src,
	// with transfer dst so a copy into it never needs a new image.
	case AttachmentName::OverlayOutput:
		return { vk::Format::eR16G16B16A16Sfloat,
		         kColorAttachmentUsage | vk::ImageUsageFlagBits::eStorage |
		             vk::ImageUsageFlagBits::eTransferDst, e2D };

	// A sentinel, never a real attachment; falls through to the throw below.
	case AttachmentName::Count:
		break;
	}

	throw std::invalid_argument("RenderCache::ConfigFor: unknown attachment name");
}

// ---------------------------------------------------------------------------
// String conversion
// ---------------------------------------------------------------------------

const char* AttachmentNameToString(const AttachmentName name)
{
	switch (name)
	{
	case AttachmentName::Position:          return "Position";
	case AttachmentName::Normal:            return "Normal";
	case AttachmentName::Albedo:            return "Albedo";
	case AttachmentName::MetallicRoughness: return "MetallicRoughness";
	case AttachmentName::Depth:             return "Depth";
	case AttachmentName::EmissionColor:     return "EmissionColor";
	case AttachmentName::EmissionStrength:  return "EmissionStrength";
	case AttachmentName::HDRColor:          return "HDRColor";
	case AttachmentName::SSAO:              return "SSAO";
	case AttachmentName::SSR:               return "SSR";
	case AttachmentName::ShadowDepth:       return "ShadowDepth";
	case AttachmentName::ShadowIntensity:   return "ShadowIntensity";
	case AttachmentName::IDBuffer:          return "IDBuffer";
	case AttachmentName::SelectionOutline:  return "SelectionOutline";
	case AttachmentName::ComposedOutput:    return "ComposedOutput";
	case AttachmentName::FXAAOutput:        return "FXAAOutput";
	case AttachmentName::FXAAOffsets:       return "FXAAOffsets";
	case AttachmentName::OverlayOutput:     return "OverlayOutput";

	// A sentinel, never a real attachment; reported as unknown below.
	case AttachmentName::Count:
		break;
	}
	return "Unknown";
}

} // namespace neurus
