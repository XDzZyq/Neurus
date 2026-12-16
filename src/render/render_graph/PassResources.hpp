/**
 * @file PassResources.hpp
 * @brief The image and buffer resources one graph node binds for one frame.
 *
 * Resolved by RenderGraph::Execute from the node's connected input sockets and
 * its own output resources. A pass reads them by port name, so it never names
 * an AttachmentName and never looks a resource up by renderer internals.
 */

#pragma once

#include <vulkan/vulkan.hpp>

#include <string>
#include <string_view>
#include <unordered_map>

namespace neurus {

class Image;

/**
 * @brief Port-name to image or buffer view for one node execution.
 *
 * Non-owning: resource owners retain the images and buffers for the frame.
 */
class PassResources
{
public:
	void SetInput(std::string name, Image* image);
	void SetOutput(std::string name, Image* image);
	void SetInputBuffer(std::string name, vk::DescriptorBufferInfo buffer);

	/// @brief Input image for a port, or nullptr when the port is unconnected.
	Image* Input(std::string_view port) const;

	/// @brief Output image for a port, or nullptr when the port is not a resource.
	Image* Output(std::string_view port) const;

	/// @brief Buffer descriptor supplied by the connected resource node, or nullptr.
	const vk::DescriptorBufferInfo* InputBuffer(std::string_view port) const;

private:
	std::unordered_map<std::string, Image*> m_inputs;
	std::unordered_map<std::string, Image*> m_outputs;
	std::unordered_map<std::string, vk::DescriptorBufferInfo> m_inputBuffers;
};

} // namespace neurus
