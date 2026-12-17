#pragma once

#include "Pass.hpp"
#include "neurus_bridge/ExternalMemory.hpp"
#include "render_api/NeuralPassExecutor.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace neurus {

/// Python neural graph node exchanging RGBA16F images through RenderCache's
/// external-memory buffer pool. The pass owns no GPU allocations. The renderer
/// submits RecordRead, waits for completion, runs the selected backend on the
/// pooled buffers, then records RecordWrite before downstream passes.
class NeuralPass final : public Pass
{
public:
	NeuralPass(std::string source,
	           vk::ExternalMemoryHandleTypeFlagBits externalMemoryHandleType = {});
	~NeuralPass() override = default;

	PassIO GetIO() const override { return {"NeuralPass", {}, {}}; }
	PassStats Record(vk::CommandBuffer, const PassFrame&) override;
	void RecordRead(vk::CommandBuffer cmd, const PassFrame& frame);
	void UseExternalMemory(bool enabled);
	bool UsesExternalMemory() const { return m_useExternalMemory; }
	bridge::ExternalMemoryView InputView() const;
	bridge::ExternalMemoryView OutputView() const;

	/// @brief Marks the pooled output buffer as ready for RecordWrite.
	///
	/// Host-visible outputs are marked HostWrite here so the following
	/// HostWrite -> TransferSrc barrier sources Host/HostWrite. Device-external
	/// outputs keep their tracked state.
	void MarkOutputReady();

	/// @brief CPU fallback: copies the host-visible input buffer to the output
	///        buffer, marks it HostWrite and marks the output ready.
	void PassThroughInput();

	void RecordWrite(vk::CommandBuffer cmd);

	/// @brief Drops pending split-submission state after an aborted frame.
	void Cancel();

	const std::string& Source() const { return m_source; }
	uint32_t Width() const { return m_width; }
	uint32_t Height() const { return m_height; }
	const std::optional<render::NeuralCamera>& CameraData() const { return m_camera; }

private:
	static constexpr const char* kInputKey = "NeuralPass::Input";
	static constexpr const char* kOutputKey = "NeuralPass::Output";

	void ClearPendingState();

	std::string m_source;
	vk::ExternalMemoryHandleTypeFlagBits m_externalMemoryHandleType = {};
	Image* m_outputImage = nullptr;
	RenderCache* m_pendingCache = nullptr;
	std::optional<render::NeuralCamera> m_camera;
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
