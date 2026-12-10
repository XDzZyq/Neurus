#pragma once

#include "Pass.hpp"

#include <memory>
#include <string>
#include <vector>

namespace neurus {

class Image;
class StagingBuffer;

/// CPU staging implementation of a Python neural render-graph node.
/// The renderer submits RecordRead, waits for that submit, calls Python,
/// then records RecordWrite before downstream passes.
class NeuralPass final : public Pass
{
public:
	NeuralPass(const vk::raii::Device& device,
	           const vk::raii::PhysicalDevice& physicalDevice,
	           std::string source);
	~NeuralPass() override;

	PassIO GetIO() const override { return {"NeuralPass", {}, {}}; }
	PassStats Record(vk::CommandBuffer, const PassFrame&) override;
	void RecordRead(vk::CommandBuffer cmd, const PassFrame& frame);
	std::vector<uint8_t> ReadbackBytes();
	void StageOutput(const std::vector<uint8_t>& bytes);
	void RecordWrite(vk::CommandBuffer cmd);
	const std::string& Source() const { return m_source; }
	uint32_t Width() const { return m_width; }
	uint32_t Height() const { return m_height; }

private:
	const vk::raii::Device& m_device;
	const vk::raii::PhysicalDevice& m_physicalDevice;
	std::string m_source;
	std::unique_ptr<StagingBuffer> m_readback;
	std::unique_ptr<StagingBuffer> m_upload;
	Image* m_output = nullptr;
	uint32_t m_width = 0;
	uint32_t m_height = 0;
	bool m_outputReady = false;
};

} // namespace neurus
