#pragma once

#include "Pass.hpp"
#include "neurus_bridge/ExternalMemory.hpp"

#include <memory>
#include <string>
#include <vector>

namespace neurus {

class Image;
class StagingBuffer;
class InteropBuffer;

/// Python neural graph node with accelerator shared-memory export and CPU fallback.
/// The renderer submits RecordRead, waits for completion, calls Python, then
/// records RecordWrite before downstream passes.
class NeuralPass final : public Pass
{
public:
	NeuralPass(const vk::raii::Device& device,
	           const vk::raii::PhysicalDevice& physicalDevice,
	           std::string source,
	           vk::ExternalMemoryHandleTypeFlagBits externalMemoryHandleType = {});
	~NeuralPass() override;

	PassIO GetIO() const override { return {"NeuralPass", {}, {}}; }
	PassStats Record(vk::CommandBuffer, const PassFrame&) override;
	void RecordRead(vk::CommandBuffer cmd, const PassFrame& frame);
	void UseExternalMemory(bool enabled) { m_useExternalMemory = enabled; }
	bool UsesExternalMemory() const { return m_useExternalMemory; }
	bridge::ExternalMemoryView InputView() const;
	bridge::ExternalMemoryView OutputView() const;
	void StageExternalOutput();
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
	std::unique_ptr<InteropBuffer> m_externalInput;
	std::unique_ptr<InteropBuffer> m_externalOutput;
	Image* m_output = nullptr;
	uint32_t m_width = 0;
	uint32_t m_height = 0;
	vk::ExternalMemoryHandleTypeFlagBits m_externalMemoryHandleType = {};
	bool m_outputReady = false;
	bool m_useExternalMemory = false;
	bool m_externalExecutionLogged = false;
};

} // namespace neurus
