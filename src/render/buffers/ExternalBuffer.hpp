#pragma once

#include "Buffer.hpp"

#include <cstdint>

namespace neurus {

/// Dedicated device-local transfer buffer shared with a CUDA consumer.
class ExternalBuffer final : public Buffer
{
public:
	ExternalBuffer(const vk::raii::Device& device,
	               const vk::raii::PhysicalDevice& physicalDevice,
	               vk::DeviceSize size, const char* debugName);
	~ExternalBuffer() override;

	std::uint64_t ExportHandle() const;
	vk::DeviceSize AllocationSize() const { return b_allocationSize; }
	void Upload(const void*, vk::DeviceSize) override;
	void* Map() override;
	void Unmap() override;

private:
	mutable std::uint64_t m_exportedHandle = 0;
};

} // namespace neurus
