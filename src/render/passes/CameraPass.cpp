#include "CameraPass.hpp"

namespace neurus {

PassIO CameraPass::GetIO() const
{
	PassIO io;
	io.name = "Camera";
	return io;
}

std::string_view CameraPass::GraphBufferOutputType(const std::string_view port) const
{
	return port == "camera" ? "CameraUBO" : std::string_view{};
}

vk::DescriptorBufferInfo CameraPass::GraphOutputBuffer(const std::string_view port, const RenderCache& cache) const
{
	const auto& camera = cache.GetCameraGPU();
	return port == "camera" && camera.IsValid() ? camera.GetDescriptorInfo() : vk::DescriptorBufferInfo{};
}

} // namespace neurus
