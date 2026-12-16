#include "InteropBuffer.hpp"

#include "neurus_bridge/ExternalBuffer.hpp"

#include <stdexcept>

namespace neurus {

InteropBuffer::InteropBuffer(const vk::raii::Device& device,
                             const vk::raii::PhysicalDevice& physicalDevice,
                             vk::DeviceSize size,
                             vk::ExternalMemoryHandleTypeFlagBits handleType,
                             const char* debugName)
{
	if (handleType == vk::ExternalMemoryHandleTypeFlagBits{})
		throw std::invalid_argument("InteropBuffer requires an external memory handle type");
	createBuffer(device, physicalDevice, size,
	             vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst,
	             vk::MemoryPropertyFlagBits::eDeviceLocal, debugName, handleType);
	b_external = std::make_unique<bridge::ExternalBuffer>(
		static_cast<VkDevice>(**b_device), static_cast<VkDeviceMemory>(**b_memory),
		static_cast<std::uint64_t>(b_allocationSize), static_cast<VkExternalMemoryHandleTypeFlagBits>(handleType));
}

InteropBuffer::~InteropBuffer() = default;

std::uint64_t InteropBuffer::ExportHandle() const
{
	return b_external->Handle();
}

bridge::ExternalMemoryView InteropBuffer::View() const
{
	bridge::ExternalMemoryView view = b_external->View();
	view.kind = bridge::ExternalMemoryKind::OpaqueHandle;
	return view;
}

void InteropBuffer::Upload(const void*, vk::DeviceSize)
{
	throw std::logic_error("InteropBuffer is GPU-only");
}

void* InteropBuffer::Map()
{
	throw std::logic_error("InteropBuffer is GPU-only");
}

void InteropBuffer::Unmap()
{
	throw std::logic_error("InteropBuffer is GPU-only");
}

} // namespace neurus
