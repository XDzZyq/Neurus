/**
 * @file DataResources.hpp
 * @brief Resolves data-node outputs to descriptors and tracked resources.
 *
 * Data nodes are compile-time provider endpoints whose concrete resources are
 * owned outside the frame graph. Resolving an output yields the descriptor the
 * consumer writes plus the tracked image or buffer that participates in graph
 * access planning (null when the provider returns an untracked handle).
 */

#pragma once

#include "../Image.hpp"
#include "../buffers/Buffer.hpp"

#include <vulkan/vulkan.hpp>

#include <string_view>

namespace neurus {

class RenderCache;
struct RenderContext;

/**
 * @brief One resolved data-node output.
 *
 * A valid resolution is either a buffer descriptor or an image descriptor.
 */
struct DataOutputResolution
{
	vk::DescriptorType descriptorType = vk::DescriptorType::eCombinedImageSampler;
	vk::DescriptorBufferInfo buffer{};
	vk::DescriptorImageInfo image{};
	Image* trackedImage = nullptr;
	Buffer* trackedBuffer = nullptr;

	/// @brief True when the resolution carries a usable descriptor of its kind.
	bool valid() const;

	/// @brief True when @c descriptorType names a uniform or storage buffer.
	bool IsBuffer() const;

	/// @brief True when @c descriptorType names an image or combined sampler.
	bool IsImage() const;
};

/**
 * @brief Resolves one data-kind output port for the current frame.
 *
 * @param kind   Data node kind, such as "Environment".
 * @param port   Declared output port name.
 * @param cache  Resource cache owning the providers and fallback resources.
 * @param ctx    Per-frame context carrying the published environment id.
 * @return The resolved descriptor and tracked resource, or an invalid result
 *         when the provider is unavailable.
 */
DataOutputResolution ResolveDataOutput(std::string_view kind,
                                       std::string_view port,
                                       RenderCache& cache,
                                       const RenderContext& ctx);

} // namespace neurus
