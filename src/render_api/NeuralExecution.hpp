#pragma once

#include <cstdint>
#include <array>
#include <span>
#include <string>
#include <vector>

namespace neurus::render
{

/// Vulkan-free execution boundary for CPU or exported CUDA image buffers.
/// The renderer owns Vulkan submissions and exported handle lifetimes.
class NeuralExecution
{
public:
	virtual ~NeuralExecution() = default;

	virtual std::vector<std::uint8_t> RunNeuralImage(
		const std::string& source, std::span<const std::uint8_t> rgba16f,
		std::uint32_t width, std::uint32_t height) = 0;

	/// Whether the Vulkan physical device has a matching CUDA runtime device.
	virtual bool SupportsCuda(const std::array<std::uint8_t, 16>& uuid) = 0;
	/// Handles refer to dedicated Vulkan allocations owned by the renderer pass.
	virtual void RunNeuralImageCuda(const std::string& source,
		std::uint64_t inputHandle, std::uint64_t inputAllocationSize,
		std::uint64_t outputHandle, std::uint64_t outputAllocationSize,
		std::uint32_t width, std::uint32_t height,
		const std::array<std::uint8_t, 16>& uuid) = 0;
};

}  // namespace neurus::render
