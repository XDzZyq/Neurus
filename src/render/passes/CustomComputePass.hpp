#pragma once

#include "render/passes/ComputePass.hpp"

#include <array>
#include <memory>
#include <string>
#include <vector>

namespace neurus {

class ShaderGPU;

/// Executes an authored compute shader with graph-bound sampled inputs and storage outputs.
class CustomComputePass final : public ComputePass
{
public:
	CustomComputePass(const vk::raii::Device& device,
	                  const vk::raii::PhysicalDevice& physicalDevice,
	                  uint32_t numSets,
	                  std::shared_ptr<const ShaderGPU> shader);

	PassStats Record(vk::CommandBuffer cmdBuf, const PassFrame& frame) override;
	PassIO GetIO() const override;
	std::vector<const ShaderGPU*> GetShaders() const override;

private:
	void BuildPipeline(const vk::raii::Device& device, const std::string& debugName) override;

	std::shared_ptr<const ShaderGPU> m_shader;
	std::vector<std::string> m_inputs;
	std::vector<std::string> m_outputs;
	std::array<uint32_t, 2> m_localSize;
	std::array<uint32_t, 2> m_maxGroupCount;
};

} // namespace neurus
