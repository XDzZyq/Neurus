#include "ExternalBuffer.hpp"

#include "platform/PlatformCudaInterop.hpp"

#include <stdexcept>

namespace neurus {

ExternalBuffer::ExternalBuffer(const vk::raii::Device& device,
                               const vk::raii::PhysicalDevice& physicalDevice,
                               vk::DeviceSize size, const char* debugName)
{
	createBuffer(device, physicalDevice, size,
	             vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst,
	             vk::MemoryPropertyFlagBits::eDeviceLocal, debugName,
	             platform::CudaMemoryHandleType());
}

ExternalBuffer::~ExternalBuffer()
{
	platform::CloseCudaMemoryHandle(m_exportedHandle);
}

std::uint64_t ExternalBuffer::ExportHandle() const
{
	if (!m_exportedHandle)
		m_exportedHandle = platform::ExportCudaMemoryHandle(*b_device, **b_memory);
	return m_exportedHandle;
}

void ExternalBuffer::Upload(const void*, vk::DeviceSize)
{
	throw std::logic_error("ExternalBuffer is GPU-only");
}

void* ExternalBuffer::Map()
{
	throw std::logic_error("ExternalBuffer is GPU-only");
}

void ExternalBuffer::Unmap()
{
	throw std::logic_error("ExternalBuffer is GPU-only");
}

} // namespace neurus
