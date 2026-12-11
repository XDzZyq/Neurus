#pragma once

#include <vulkan/vulkan_raii.hpp>

#include <cstdint>
#include <vector>

namespace neurus::platform {

/// Add optional device extensions when this physical device can export a
/// dedicated transfer buffer for CUDA. Returns false on unsupported platforms.
bool EnableCudaMemoryExport(const vk::raii::PhysicalDevice& physicalDevice,
	                        std::vector<const char*>& extensions);

vk::ExternalMemoryHandleTypeFlagBits CudaMemoryHandleType();
std::uint64_t ExportCudaMemoryHandle(const vk::raii::Device& device,
	                                vk::DeviceMemory memory);
void CloseCudaMemoryHandle(std::uint64_t handle);

} // namespace neurus::platform
