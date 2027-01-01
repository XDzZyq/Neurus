/**
 * @file PassBindings.hpp
 * @brief Builds and writes the descriptor bindings a graph node owns.
 *
 * The graph builds its plan from runtime sockets. Both the plan and the
 * descriptor writes use the same socket binding rules.
 */

#pragma once

#include "../passes/Pass.hpp"
#include "asset/data/render_graph/CPUPorts.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace neurus {

/**
 * @brief One image descriptor in a node's compiled binding plan.
 */
struct GraphImageBinding
{
	std::string       port;
	PortDirection     direction = PortDirection::Input;
	uint32_t          binding = 0;
	vk::DescriptorType type = vk::DescriptorType::eCombinedImageSampler;
	vk::ImageLayout   layout = vk::ImageLayout::eShaderReadOnlyOptimal;
};

/** @brief One connected buffer input in a node's compiled binding plan. */
struct GraphBufferPortBinding
{
	std::string port;
	uint32_t binding = 0;
	vk::DescriptorType type = vk::DescriptorType::eUniformBuffer;
	bool optional = false; ///< Skip the descriptor when the provider is unavailable.
};

/// Appends the graph-managed image descriptor for a single port, when applicable.
void AppendImageBinding(std::vector<GraphImageBinding>& bindings, std::string_view name,
                        PortDirection direction, std::string_view type, uint32_t binding,
                        std::span<const uint32_t> selfManaged);

/// @brief Vulkan descriptor type for a buffer port type, or nullopt when not a buffer port.
std::optional<vk::DescriptorType> BufferPortDescriptorTypeOf(std::string_view type);

/**
 * @brief Writes image and buffer descriptors into the pass's set.
 *
 * @param pass       Pass whose set is written.
 * @param cache      Resource cache for pass-owned buffer collection.
 * @param ctx        Per-frame context (frame index).
 * @param resources  Resolved image and buffer resources for this node.
 * @param bindings   Compiled image bindings.
 * @param bufferBindings Compiled buffer input bindings.
 */
void WritePassBindings(Pass& pass,
                       RenderCache& cache,
                       const RenderContext& ctx,
                       const PassResources& resources,
                       std::span<const GraphImageBinding> bindings,
                       std::span<const GraphBufferPortBinding> bufferBindings = {});

} // namespace neurus
