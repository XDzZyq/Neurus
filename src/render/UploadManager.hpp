#pragma once

#include "asset/ResourceRef.hpp"

#include <vulkan/vulkan_raii.hpp>

#include "resources/LightingCache.hpp"

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <variant>
#include <vector>

namespace neurus {

struct LightSnapshot;
namespace render { struct UploadShaderRequest; }
class ShaderGPU;

// Forward declarations
class IBLPass;
class Mesh;              // scene/Mesh.hpp
class MeshData;          // asset/data/MeshData.hpp
class ImageData;         // asset/data/ImageData.hpp
class Environment;       // scene/Environment.hpp
class Light;             // scene/Light.hpp
class Scene;             // scene/Scene.hpp
class SharedQueue;        // render/SharedQueue.hpp
class BufferLayout;      // render/buffers/BufferLayout.hpp
class RenderCache;       // render/RenderCache.hpp
struct MeshGPU;          // render/resources/MeshGPU.hpp
struct EnvironmentGPU;   // render/resources/EnvironmentGPU.hpp
struct LightGPU;         // render/resources/LightGPU.hpp
struct Pipeline;         // render/Pipeline.hpp
enum LightType : int;    // scene/Light.hpp

	/**
	 * @brief CPU-to-GPU upload service.
	 *
	 * Owns its own command pool and IBLPass. Uploads run synchronously on the
	 * calling (render) thread, through the graphics queue family.
	 * Stateless — each Upload*() method performs one-shot construction and
	 * returns the GPU resource by value.
	 *
	 * @param device               Logical device.
	 * @param physicalDevice       Physical device (for buffer memory queries).
	 * @param transferQueue        Upload queue for staging copies and IBL dispatches,
	 *                             shared with every other submitter; it is the
	 *                             graphics queue, whose family always supports
	 *                             transfer and compute.
	 * @param transferQueueFamily  Family index of @p transferQueue.
	 */
	class UploadManager
	{
	public:
		UploadManager(const vk::raii::Device& device,
		              const vk::raii::PhysicalDevice& physicalDevice,
		              SharedQueue& transferQueue,
		              uint32_t transferQueueFamily);
	/**
	 * @brief Validates an owned shader upload and creates its GPU modules.
	 * @param request Compiled stage bytes and parsed interface metadata.
	 * @throws std::invalid_argument for incomplete stages or incompatible graphics interfaces.
	 */
	std::shared_ptr<const ShaderGPU> UploadShader(const render::UploadShaderRequest& request);

	/**
	 * @brief Uploads a shader using a borrowed device, without creating an upload service.
	 * @param device Device owning the resulting modules.
	 * @param request Compiled stage bytes and parsed interface metadata.
	 * @throws std::invalid_argument for incomplete stages or incompatible graphics interfaces.
	 */
	static std::shared_ptr<const ShaderGPU> UploadShader(const vk::raii::Device& device,
	                                                   const render::UploadShaderRequest& request);
	~UploadManager();

	// Non-copyable
	UploadManager(const UploadManager&) = delete;
	UploadManager& operator=(const UploadManager&) = delete;

	// Non-movable (owns IBLPass internally via unique_ptr)
	UploadManager(UploadManager&&) = delete;
	UploadManager& operator=(UploadManager&&) = delete;

	/** @brief Upload mesh geometry to GPU. Returns device-local buffers by value. */
	MeshGPU UploadMesh(const Mesh& mesh);

	/**
	 * @brief Upload raw CPU mesh geometry to GPU.
	 *
	 * The geometry half of UploadMesh(), for callers that hold a MeshData
	 * without a Mesh.
	 *
	 * @param meshData CPU-side mesh (14-float interleaved vertices + uint32 indices).
	 * @return Device-local MeshGPU, or an empty MeshGPU if the data is empty.
	 */
	MeshGPU UploadMeshData(const MeshData& meshData);

	/** @brief Upload environment map to GPU. Generates diffuse + specular cubemaps. */
	EnvironmentGPU UploadEnvironment(const Environment& env);

	/**
	 * @brief Upload an equirect to GPU and generate its IBL cubemaps.
	 *
	 * The Scene-free half of UploadEnvironment(), for the request executor,
	 * which holds no Environment. A null or invalid @p equirect selects the
	 * pink-purple procedural fallback, exactly as a missing source file does.
	 * The convolution dispatches run on this manager's upload queue, which is
	 * the graphics queue family and therefore always supports compute (see
	 * VulkanContext::findTransferQueueFamily).
	 *
	 * @param equirect Equirectangular source, or null for the fallback.
	 * @return Diffuse + specular cubemap EnvironmentGPU.
	 */
	EnvironmentGPU UploadEnvironment(std::shared_ptr<const ImageData> equirect);

	/** @brief Upload light shadow resources to GPU. Creates shadow depth map. */
	LightGPU UploadLight(const Light& light);

	/**
	 * @brief Allocate a light's shadow maps from its uid and type alone.
	 *
	 * The data UploadLight(const Light&) actually reads: the uid names the
	 * images and the type sizes them. For the request executor, which holds no
	 * Light. A SUNLIGHT gets a 2D depth map and no colour map; point/spot lights
	 * get a depth cubemap plus a colour cubemap.
	 *
	 * @param uid   Light UID (names the GPU images).
	 * @param type  Light type (sizes and shapes the shadow maps).
	 * @return Constructed LightGPU, or an empty LightGPU for NONELIGHT.
	 */
	LightGPU UploadLight(int uid, LightType type);

	/**
	 * @brief Convert a map of lights to GPU structs (variant-based).
	 *
	 * Pure CPU conversion - no GPU operations, and no member state, so static:
	 * renderer callers may use it without an UploadManager. Each struct gets
	 * shadowMapIndex = -1; the caller assigns real shadow indices.
	 *
	 * @param lights  Map of light UID to shared pointers to Light objects.
	 * @return Map: light UID -> variant<PointLightStruct, SunLightStruct, AreaLightStruct, SpotLightStruct>.
	 */
	static std::unordered_map<int, std::variant<PointLightStruct, SunLightStruct, AreaLightStruct, SpotLightStruct>>
	UploadLighting(const std::unordered_map<int, ResourceRef<Light>>& lights);

	/**
	 * @brief Convert a single light to its GPU struct (variant-based).
	 *
	 * Pure CPU conversion - no GPU operations and no member state, so static.
	 * Returns the appropriate GPU struct with shadowMapIndex = -1, or a default
	 * struct for NONELIGHT.
	 *
	 * @param light  The light to convert.
	 * @return variant<PointLightStruct, SunLightStruct, AreaLightStruct, SpotLightStruct>.
	 */
	static std::variant<PointLightStruct, SunLightStruct, AreaLightStruct, SpotLightStruct>
	UploadLighting(const Light& light);

	/** @brief Converts an owned scene-light snapshot to the renderer's GPU layout. */
	static std::variant<PointLightStruct, SunLightStruct, AreaLightStruct, SpotLightStruct>
	UploadLighting(const LightSnapshot& light);

	/**
	 * @brief Creates a LightingCache (light SSBO storage) using the transfer queue.
	 *
	 * @param device          Logical device.
	 * @param physicalDevice  Physical device (for buffer memory queries).
	 * @return Fully constructed LightingCache.
	 */
	std::unique_ptr<LightingCache> CreateLightingCache(const vk::raii::Device& device,
	                                               const vk::raii::PhysicalDevice& physicalDevice);


private:
	const vk::raii::Device* um_device = nullptr;
	const vk::raii::PhysicalDevice* um_physicalDevice = nullptr;
	vk::raii::CommandPool um_commandPool{ nullptr };
	SharedQueue* um_transferQueue = nullptr;
	uint32_t um_transferQueueFamily = 0;

	/** @brief Internal IBL pass for environment map generation on upload. */
	std::unique_ptr<class IBLPass> um_iblPass;
};

} // namespace neurus
