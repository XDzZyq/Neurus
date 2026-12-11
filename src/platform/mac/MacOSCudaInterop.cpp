#include "platform/PlatformCudaInterop.hpp"

#include <stdexcept>

namespace neurus::platform {

bool EnableCudaMemoryExport(const vk::raii::PhysicalDevice&, std::vector<const char*>&)
{
	return false;
}

vk::ExternalMemoryHandleTypeFlagBits CudaMemoryHandleType() { return {}; }
std::uint64_t ExportCudaMemoryHandle(const vk::raii::Device&, vk::DeviceMemory)
{
	throw std::runtime_error("CUDA memory export is unavailable on this platform");
}
void CloseCudaMemoryHandle(std::uint64_t) {}

} // namespace neurus::platform
