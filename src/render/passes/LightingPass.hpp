/**
 * @file LightingPass.hpp
 * @brief PBR lighting pass - compute shader reading the G-Buffer and
 *        evaluating the Cook-Torrance GGX BRDF per light with IBL support.
 *
 * Reads the G-Buffer attachments and evaluates direct PBR lighting plus IBL
 * ambient into a single HDR colour attachment, dispatched at 16x16 thread
 * groups.
 *
 * @note Descriptor set layout: 12 bindings (G-Buffer, storage output, light
 *       SSBOs, SSAO, IBL cubemaps, shadow array).
 */

#pragma once

#include "render/resources/ShaderGPU.hpp"

#include "passes/ComputePass.hpp"
#include "../DescriptorManager.hpp"
#include "../buffers/GPUBuffer.hpp"

#include <glm/glm.hpp>
#include <vulkan/vulkan_raii.hpp>

#include <memory>
#include <unordered_map>

namespace neurus {

// --- Forward declarations ---
class RenderCache;
class PipelineBuilder;

// ---------------------------------------------------------------------------
// LightingPass
// ---------------------------------------------------------------------------

/**
 * @brief PBR lighting compute pass.
 *
 * Reads the G-Buffer (Position, Normal, Albedo, MetallicRoughness) as combined
 * image samplers, dispatches the PBR lighting compute shader, and writes HDR
 * colour to the output image. Light SSBOs live in the cache, not here.
 *
 * Non-copyable, movable.
 */
class LightingPass : public ComputePass
{
public:
	/**
	 * @brief Constructs the lighting pass and creates all GPU resources.
	 *
	 * @param device            Logical device (retained reference).
	 * @param physicalDevice    Physical device (for sampler creation).
	 * @param numSets           Number of descriptor sets to allocate (one per
	 *                          in-flight frame). Must match kMaxFramesInFlight
	 *                          in the renderer.
	 *
	 * @throws std::runtime_error if shader or pipeline creation fails.
	 */
	LightingPass(RenderCache& cache, const vk::raii::Device& device,
	             const vk::raii::PhysicalDevice& physicalDevice,
	             uint32_t numSets);

	~LightingPass() override;

	LightingPass(LightingPass&&) noexcept = default;
	LightingPass& operator=(LightingPass&&) noexcept = default;

	/// @brief Maximum number of shadow-casting lights (sampler2DArray layers).
	static constexpr uint32_t MAX_SHADOW_LIGHTS = 4;

	// -------------------------------------------------------------------
	// Recording
	// -------------------------------------------------------------------

	/**
	 * @brief Records the PBR lighting compute dispatch into a command buffer.
	 *
	 * Reads the graph-managed G-Buffer, SSAO, shadow-intensity and environment
	 * inputs and writes HDRColor, pushes light counts and camera data, and
	 * dispatches ceil(w/16) x ceil(h/16) groups. Barrier and fallback-clear
	 * state transitions are owned by RenderGraph.
	 *
	 * @param cmdBuf          Command buffer in recording state.
	 * @param ctx             Per-frame context (camera position, view matrix,
	 *                        invProjView, render extent, frame index).
	 */
	PassStats Record(vk::CommandBuffer cmdBuf, const PassFrame& frame) override;

	/// Declares the G-Buffer, SSAO and ShadowIntensity reads and the HDRColor
	/// write. IBL, LTC and light storage buffers arrive through data nodes.
	PassIO GetIO() const override;

	/// @brief The PBR lighting compute shader.
	std::vector<const ShaderGPU*> GetShaders() const override;

	/// @brief Marks the environment, SSAO and shadow-array inputs as sampled
	///        reads with fallback clears when their image is still undefined.
	std::vector<GraphPortAccessOverride> GraphPortAccessOverrides() const override;

public:
	/// @brief Constructs from a selected uploaded shader.
	LightingPass(const vk::raii::Device& device,
	             const vk::raii::PhysicalDevice& physicalDevice,
	             uint32_t numSets,
	             std::shared_ptr<const ShaderGPU> shader);

private:

	/** @brief Creates the compute pipeline from the self-loaded shader. */
	void BuildPipeline(const vk::raii::Device& device,
	                   const std::string& debugName) override;

	// (Pipelines inherited from Pass - p_pipelines[0])

	// --- Self-loaded compute shader (via ShaderLibrary) ---
	std::shared_ptr<const ShaderGPU> p_shader;
};
} // namespace neurus
