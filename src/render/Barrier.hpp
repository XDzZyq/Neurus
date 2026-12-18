#pragma once

#include "Image.hpp"
#include "buffers/Buffer.hpp"

#include <vulkan/vulkan_raii.hpp>

namespace neurus {

/**
 * @brief Maps an ImageState to its corresponding Vulkan layout, stage, and access flags.
 */
struct VulkanImageState
{
	vk::ImageLayout layout;
	vk::PipelineStageFlags2 stage;
	vk::AccessFlags2 access;
};

/**
 * @brief Centralized barrier management for image layout transitions.
 *
 * All image layout transitions should go through Barrier::Transition();
 * never use raw vk::ImageMemoryBarrier or vk::ImageMemoryBarrier2 directly
 * for Image objects.
 */
class Barrier
{
public:
	/**
	 * @brief Converts a logical ImageState to its Vulkan counterparts.
	 *
	 * @param state  The logical image state.
	 * @return VulkanImageState with layout, stage, and access.
	 */
	static VulkanImageState ToVulkanImageState(ImageState state);

	/**
	 * @brief Records a pipeline barrier transitioning an Image to a new state.
	 *
	 * Uses the image's current state as the source and @p after as the
	 * destination, then updates the image's state to @p after.
	 *
	 * @param cmd    Command buffer handle (raw VkCommandBuffer).
	 * @param image  Image to transition (its state is read and updated).
	 * @param after  Target logical state.
	 */
	static void Transition(VkCommandBuffer cmd,
	                       Image& image,
	                       ImageState after);

	/**
	 * @brief Convenience overload for vk::raii::CommandBuffer.
	 */
	static void Transition(const vk::raii::CommandBuffer& cmd,
	                       Image& image,
	                       ImageState after)
	{
		Transition(*cmd, image, after);
	}

	/**
	 * @brief Records a pipeline barrier transitioning an Image, with explicit subresource range.
	 *
	 * Same as Transition(cmd, image, after) but uses @p subresourceRange
	 * instead of the image's default subresource range - useful for per-mip
	 * or per-face transitions (e.g. during mipmap generation).
	 *
	 * @note This does NOT update the image's state - callers manage state
	 *       manually for partial transitions.
	 *
	 * @param cmd               Command buffer handle (raw VkCommandBuffer).
	 * @param image             Image to transition.
	 * @param after             Target logical state.
	 * @param subresourceRange  Subresource range for the barrier.
	 */
	static void Transition(VkCommandBuffer cmd,
	                       Image& image,
	                       ImageState after,
	                       const vk::ImageSubresourceRange& subresourceRange);

	/**
	 * @brief Convenience overload for vk::raii::CommandBuffer.
	 */
	static void Transition(const vk::raii::CommandBuffer& cmd,
	                       Image& image,
	                       ImageState after,
	                       const vk::ImageSubresourceRange& subresourceRange)
	{
		Transition(*cmd, image, after, subresourceRange);
	}

	/**
	 * @brief Records a pipeline barrier for a raw vk::Image with explicit before/after states.
	 *
	 * For images not wrapped in neurus::Image (e.g. swapchain images): the
	 * same state-to-layout mapping, without tracking state.
	 *
	 * @param cmd               Command buffer handle (raw VkCommandBuffer).
	 * @param image             Raw Vulkan image handle.
	 * @param before            Source logical state.
	 * @param after             Target logical state.
	 * @param subresourceRange  Subresource range for the barrier.
	 */
	static void Transition(VkCommandBuffer cmd,
	                       vk::Image image,
	                       ImageState before,
	                       ImageState after,
	                       const vk::ImageSubresourceRange& subresourceRange);

	/**
	 * @brief Convenience overload for vk::raii::CommandBuffer.
	 */
	static void Transition(const vk::raii::CommandBuffer& cmd,
	                       vk::Image image,
	                       ImageState before,
	                       ImageState after,
	                       const vk::ImageSubresourceRange& subresourceRange)
	{
		Transition(*cmd, image, before, after, subresourceRange);
	}

	/**
	 * @brief Records a pipeline barrier for an Image with explicit before/after states.
	 *
	 * Unlike the tracking overloads, this does not read or update the image's
	 * tracked state. Graph execution uses these explicit transitions and commits
	 * the final states with Barrier::SetState().
	 *
	 * @param cmd    Command buffer handle (raw VkCommandBuffer).
	 * @param image  Image to transition.
	 * @param before Source logical state.
	 * @param after  Target logical state.
	 */
	static void Transition(VkCommandBuffer cmd,
	                       const Image& image,
	                       ImageState before,
	                       ImageState after);

	/**
	 * @brief Convenience overload for vk::raii::CommandBuffer.
	 */
	static void Transition(const vk::raii::CommandBuffer& cmd,
	                       const Image& image,
	                       ImageState before,
	                       ImageState after)
	{
		Transition(*cmd, image, before, after);
	}

	/**
	 * @brief Sets an Image's tracked state without recording a barrier.
	 *
	 * Intended for committing the final state of a graph barrier plan after
	 * execution emitted the planned transitions.
	 *
	 * @param image Image whose tracked state is updated.
	 * @param state State to record.
	 */
	static void SetState(Image& image, ImageState state);

	/**
	 * @brief Records a release barrier after a transfer-queue image upload.
	 *
	 * Makes transfer writes available to subsequent graphics usage without a
	 * graphics-stage dstStageMask, which is invalid on transfer-only command
	 * pools (VUID-vkCmdPipelineBarrier2-dstStageMask-09676). The layout becomes
	 * ShaderReadOnlyOptimal; the consuming pass re-transitions on first use.
	 *
	 * @param cmd               Command buffer (raw VkCommandBuffer).
	 * @param image             Raw Vulkan image handle.
	 * @param before            Source logical state (TransferDst or TransferSrc).
	 * @param subresourceRange  Subresource range for the barrier.
	 */
	static void ReleaseToRead(VkCommandBuffer cmd,
	                          vk::Image image,
	                          ImageState before,
	                          const vk::ImageSubresourceRange& subresourceRange);

	/**
	 * @brief Convenience overload for vk::raii::CommandBuffer.
	 */
	static void ReleaseToRead(const vk::raii::CommandBuffer& cmd,
	                          vk::Image image,
	                          ImageState before,
	                          const vk::ImageSubresourceRange& subresourceRange)
	{
		ReleaseToRead(*cmd, image, before, subresourceRange);
	}

	// --- Buffer barriers (state-tracked) ---

	/**
	 * @brief Records a buffer memory barrier, tracking state.
	 *
	 * Reads the buffer's current state as the source, maps @p after to its
	 * Vulkan stage and access flags, then updates the buffer's state to
	 * @p after.
	 *
	 * @param cmd    Command buffer (raw VkCommandBuffer).
	 * @param buffer Buffer to transition.
	 * @param after  Target logical buffer state.
	 */
	static void Transition(VkCommandBuffer cmd,
	                       Buffer& buffer,
	                       BufferState after);

	static void Transition(const vk::raii::CommandBuffer& cmd,
	                       Buffer& buffer,
	                       BufferState after)
	{
		Transition(*cmd, buffer, after);
	}

	// --- Buffer barriers (explicit state) ---

	/**
	 * @brief Records a buffer memory barrier with explicit before/after states.
	 *
	 * Unlike the tracking overloads, this does not read or update the buffer's
	 * tracked state. Graph execution uses these explicit transitions and commits
	 * the final states with Barrier::SetState().
	 *
	 * @param cmd    Command buffer (raw VkCommandBuffer).
	 * @param buffer Buffer to transition.
	 * @param before Source logical state.
	 * @param after  Target logical state.
	 */
	static void Transition(VkCommandBuffer cmd,
	                       const Buffer& buffer,
	                       BufferState before,
	                       BufferState after);

	/**
	 * @brief Convenience overload for vk::raii::CommandBuffer.
	 */
	static void Transition(const vk::raii::CommandBuffer& cmd,
	                       const Buffer& buffer,
	                       BufferState before,
	                       BufferState after)
	{
		Transition(*cmd, buffer, before, after);
	}

	/**
	 * @brief Sets a Buffer's tracked state without recording a barrier.
	 *
	 * Intended for committing the final state of a graph barrier plan after
	 * execution emitted the planned transitions.
	 *
	 * @param buffer Buffer whose tracked state is updated.
	 * @param state  State to record.
	 */
	static void SetState(Buffer& buffer, BufferState state);
};

} // namespace neurus
