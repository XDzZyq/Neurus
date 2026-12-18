#pragma once

#include "Pass.hpp"
#include "neurus_bridge/ExternalMemory.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace neurus {

class ShaderGPU;

/// Python neural graph node exchanging RGBA16F images through RenderCache's
/// external-memory buffer pool. The pass owns no GPU allocations. The renderer
/// submits RecordRead, waits for completion, runs the selected backend on the
/// pooled buffers, then records RecordWrite before downstream passes.
class NeuralPass final : public Pass
{
public:
	NeuralPass(std::shared_ptr<const ShaderGPU> shader,
	           vk::ExternalMemoryHandleTypeFlagBits externalMemoryHandleType = {},
	           std::string keyPrefix = "NeuralPass");
	~NeuralPass() override = default;

	PassIO GetIO() const override { return {"NeuralPass", {}, {}}; }
	PassStats Record(vk::CommandBuffer, const PassFrame&) override;

	/// @brief Acquires and validates external buffers and records pending views.
	///
	/// Runs on the render thread during graph resource planning before any
	/// command buffer records. No GPU barriers or copies are staged here.
	void PrepareGraphFrame(const PassFrame& frame) override;

	std::vector<GraphPortAccessOverride> GraphPortAccessOverrides() const override;
	void CollectGraphAccesses(const PassFrame& frame,
	                          std::vector<GraphImageAccess>& images,
	                          std::vector<GraphBufferAccess>& buffers) const override;

	/// @brief Records the image-to-buffer readback copy using prepared state.
	void RecordRead(vk::CommandBuffer cmd);
	void UseExternalMemory(bool enabled);
	bool UsesExternalMemory() const { return m_useExternalMemory; }
	bridge::ExternalMemoryView InputView() const;
	bridge::ExternalMemoryView OutputView() const;

	/// @brief Marks the pooled output buffer as ready for RecordWrite.
	void MarkOutputReady();

	/// @brief CPU fallback: copies the host-visible input buffer to the output
	///        buffer and marks the output ready.
	void PassThroughInput();

	/// @brief Records the buffer-to-image write copy using prepared state.
	void RecordWrite(vk::CommandBuffer cmd);

	/// @brief Drops pending split-submission state after an aborted frame.
	void Cancel();

	const std::string& Source() const;
	uint32_t Width() const { return m_width; }
	uint32_t Height() const { return m_height; }

private:
	void ClearPendingState();

	std::shared_ptr<const ShaderGPU> m_shader;
	vk::ExternalMemoryHandleTypeFlagBits m_externalMemoryHandleType = {};
	std::string m_inputKey;
	std::string m_outputKey;
	Image* m_inputImage = nullptr;
	Image* m_outputImage = nullptr;
	RenderCache::ExternalBufferLease m_inputBuffer;
	RenderCache::ExternalBufferLease m_outputBuffer;
	vk::DeviceSize m_pendingSize = 0;
	uint32_t m_width = 0;
	uint32_t m_height = 0;
	bool m_outputReady = false;
	bool m_useExternalMemory = false;
	bool m_externalExecutionLogged = false;
	bool m_externalBuffersLogged = false;
	vk::DeviceSize m_loggedExternalSize = 0;
};

} // namespace neurus
