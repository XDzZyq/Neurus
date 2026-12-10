#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace neurus::render
{

/// CPU staging boundary for a neural image pass. The caller owns Vulkan work;
/// implementations receive and return tightly packed RGBA16F pixels.
class NeuralExecution
{
public:
	virtual ~NeuralExecution() = default;

	virtual std::vector<std::uint8_t> RunNeuralImage(
		const std::string& source, std::span<const std::uint8_t> rgba16f,
		std::uint32_t width, std::uint32_t height) = 0;
};

}  // namespace neurus::render
