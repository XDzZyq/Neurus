#pragma once

#include "Buffer.hpp"
#include "neurus_bridge/ExternalMemory.hpp"

#include <vulkan/vulkan_raii.hpp>

#include <cstdint>
#include <memory>

namespace neurus::bridge
{
class ExternalBuffer;
}

namespace neurus {

/// Dedicated device-local transfer buffer exported through Neurus-Bridge.
class InteropBuffer final : public Buffer
{
public:
	InteropBuffer(const vk::raii::Device& device,
	              const vk::raii::PhysicalDevice& physicalDevice,
	              vk::DeviceSize size,
	              vk::ExternalMemoryHandleTypeFlagBits handleType,
	              const char* debugName,
	              vk::BufferUsageFlags usageFlags =
	                  vk::BufferUsageFlagBits::eTransferSrc |
	                  vk::BufferUsageFlagBits::eTransferDst);
	~InteropBuffer() override;

	std::uint64_t ExportHandle() const;
	bridge::ExternalMemoryView View() const;
	std::optional<bridge::ExternalMemoryView> ExternalMemory() const override
	{
		return View();
	}
	std::uint64_t ExternalGeneration() const override { return b_generation; }
	vk::DeviceSize AllocationSize() const { return b_allocationSize; }
	void Upload(const void*, vk::DeviceSize) override;
	void* Map() override;
	void Unmap() override;

private:
	std::unique_ptr<bridge::ExternalBuffer> b_external;
};

} // namespace neurus
