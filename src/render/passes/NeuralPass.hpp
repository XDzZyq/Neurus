#pragma once

#include "Pass.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "render_api/NeuralPassExecutor.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace neurus {

class ShaderGPU;

/// Python neural graph node exchanging manifest-declared images and cameras
/// through RenderCache's external-memory buffer pool. The pass owns no GPU
/// allocations. The renderer submits RecordRead, waits for completion, runs the
/// selected backend on the pooled buffers, then records RecordWrite before
/// downstream passes.
class NeuralPass final : public Pass
{
public:
	NeuralPass(std::shared_ptr<const ShaderGPU> shader,
	           vk::ExternalMemoryHandleTypeFlagBits externalMemoryHandleType = {},
	           std::string keyPrefix = "NeuralPass");
	~NeuralPass() override = default;

	PassIO GetIO() const override { return {"NeuralPass", {}, {}}; }
	PassStats Record(vk::CommandBuffer, const PassFrame&) override;

	/// @brief Neural ports carry no Vulkan descriptor set bindings.
	std::vector<uint32_t> SelfManagedBindings() const override { return {0}; }

	/// @brief Acquires and validates external buffers and records pending views.
	///
	/// Runs on the render thread during graph resource planning before any
	/// command buffer records. No GPU barriers or copies are staged here.
	void PrepareGraphFrame(const PassFrame& frame) override;

	std::vector<GraphPortAccessOverride> GraphPortAccessOverrides() const override;
	void CollectGraphAccesses(const PassFrame& frame,
	                          std::vector<GraphImageAccess>& images,
	                          std::vector<GraphBufferAccess>& buffers) const override;

	/// @brief Records every image input's readback copy using prepared state.
	void RecordRead(vk::CommandBuffer cmd);
	void UseExternalMemory(bool enabled);
	bool UsesExternalMemory() const { return m_useExternalMemory; }

	/// @brief Request input bindings in manifest order, refreshed per frame.
	const std::vector<render::NeuralInputBinding>& InputBindings() const { return m_inputBindings; }

	/// @brief Request image output bindings in manifest order, refreshed per frame.
	const std::vector<render::NeuralOutputBinding>& OutputBindings() const { return m_outputBindings; }

	/// @brief Marks every prepared output buffer ready for RecordWrite.
	void MarkOutputReady();

	/// @brief Records every image output's write-back copy using prepared state.
	void RecordWrite(vk::CommandBuffer cmd);

	/// @brief Drops pending split-submission state after an aborted frame.
	void Cancel();

	const std::string& Source() const;

private:
	struct ImagePortState
	{
		Image* image = nullptr;
		RenderCache::ExternalBufferLease buffer;
		std::string key;
		vk::Extent2D extent{0, 0};
		vk::DeviceSize size = 0;
		bridge::TensorSpec tensor;
		vk::Format vkFormat = vk::Format::eUndefined;
		uint32_t channels = 0;
		uint32_t bytesPerPixel = 0;
		bridge::DType storageDType = bridge::DType::Float32;
	};

	struct BufferPortState
	{
		Buffer* buffer = nullptr;
		bridge::ExternalMemoryView view;
		std::uint64_t generation = 0;
		vk::DeviceSize logicalSize = 0;
		bridge::TensorSpec tensor;
	};

	struct InputPortRecord
	{
		const NeuralPortSpec* spec = nullptr;
		ImagePortState image;
		BufferPortState buffer;
	};

	struct OutputPortRecord
	{
		const NeuralPortSpec* spec = nullptr;
		ImagePortState image;
	};

	void ClearPendingState();
	void PrepareImagePort(ImagePortState& state,
	                      const NeuralPortSpec& spec,
	                      Image* image,
	                      const PassFrame& frame,
	                      bool hostVisible,
	                      vk::ExternalMemoryHandleTypeFlagBits handleType,
	                      std::optional<vk::Extent2D>& sharedExtent,
	                      bool output);
	void PrepareBufferPort(BufferPortState& state,
	                       const NeuralPortSpec& spec,
	                       const PassFrame& frame,
	                       bool useExternalMemory);

	std::shared_ptr<const ShaderGPU> m_shader;
	const NeuralManifest* m_manifest = nullptr;
	vk::ExternalMemoryHandleTypeFlagBits m_externalMemoryHandleType = {};
	std::vector<InputPortRecord> m_inputPorts;
	std::vector<OutputPortRecord> m_outputPorts;
	std::vector<render::NeuralInputBinding> m_inputBindings;
	std::vector<render::NeuralOutputBinding> m_outputBindings;
	bool m_outputReady = false;
	bool m_useExternalMemory = false;
	bool m_externalExecutionLogged = false;
	bool m_externalBuffersLogged = false;
	vk::DeviceSize m_loggedExternalSize = 0;
};

} // namespace neurus
