#include "platform/PlatformCudaInterop.hpp"

#include <Windows.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace neurus::platform {

bool EnableCudaMemoryExport(const vk::raii::PhysicalDevice& physicalDevice,
	                        std::vector<const char*>& extensions)
{
	const auto available = physicalDevice.enumerateDeviceExtensionProperties();
	const bool hasWin32 = std::any_of(available.begin(), available.end(), [](const auto& ext) {
		return std::strcmp(ext.extensionName, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) == 0;
	});
	if (!hasWin32) return false;
	const vk::PhysicalDeviceExternalBufferInfo info(
		{}, vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst,
		vk::ExternalMemoryHandleTypeFlagBits::eOpaqueWin32);
	const auto properties = physicalDevice.getExternalBufferProperties(info);
	if (!(properties.externalMemoryProperties.externalMemoryFeatures &
	      vk::ExternalMemoryFeatureFlagBits::eExportable))
		return false;
	extensions.push_back(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
	return true;
}

vk::ExternalMemoryHandleTypeFlagBits CudaMemoryHandleType()
{
	return vk::ExternalMemoryHandleTypeFlagBits::eOpaqueWin32;
}

std::uint64_t ExportCudaMemoryHandle(const vk::raii::Device& device,
	                                vk::DeviceMemory memory)
{
	const auto rawDevice = static_cast<VkDevice>(*device);
	const auto getHandle = reinterpret_cast<PFN_vkGetMemoryWin32HandleKHR>(
		vkGetDeviceProcAddr(rawDevice, "vkGetMemoryWin32HandleKHR"));
	if (!getHandle) throw std::runtime_error("Vulkan Win32 memory export is unavailable");
	VkMemoryGetWin32HandleInfoKHR info{};
	info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR;
	info.memory = static_cast<VkDeviceMemory>(memory);
	info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
	HANDLE handle = nullptr;
	if (getHandle(rawDevice, &info, &handle) != VK_SUCCESS || !handle)
		throw std::runtime_error("Vulkan memory handle export failed");
	DWORD handleFlags = 0;
	if (!GetHandleInformation(handle, &handleFlags))
	{
		CloseHandle(handle);
		throw std::runtime_error("Vulkan returned an invalid Win32 memory handle");
	}
	return reinterpret_cast<std::uint64_t>(handle);
}

void CloseCudaMemoryHandle(std::uint64_t handle)
{
	if (!handle) return;
	HANDLE native = reinterpret_cast<HANDLE>(handle);
	DWORD flags = 0;
	if (GetHandleInformation(native, &flags))
		CloseHandle(native);
}

} // namespace neurus::platform
