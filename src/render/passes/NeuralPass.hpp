#pragma once

#include "Pass.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "render_api/NeuralPassExecutor.hpp"
#include "neurus_bridge/Backend.hpp"
#include "neurus_bridge/ExternalBuffer.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace neurus {

class ShaderGPU;

/// Python neural graph node exchanging manifest-declared images, buffers and
/// cameras through Bridge-owned transport buffers pooled by RenderCache. The
/// pass owns no Vulkan allocations; it holds shared Bridge buffer leases while
/// a frame is in flight. The graph owns image transitions and submission
/// waits, the Bridge owns transport-buffer barriers and copies, and the
/// renderer submits RecordRead, waits for completion, runs the selected backend
/// on the pooled buffers, then records RecordWrite before downstream passes.
class NeuralPass final : public Pass
{
public:
	NeuralPass(std::shared_ptr<const ShaderGPU> shader,
	           std::string keyPrefix = "NeuralPass");
	~NeuralPass() override = default;

	/// @brief Copies the backend selection used to acquire transport buffers.
	void SetNeuralBackend(const bridge::BackendSelection& selection);

	PassIO GetIO() const override { return {"NeuralPass", {}, {}}; }
	PassStats Record(vk::CommandBuffer, const PassFrame&) override;

	/// @brief Neural ports carry no Vulkan descriptor set bindings.
	std::vector<uint32_t> SelfManagedBindings() const override { return {0}; }

	/// @brief Acquires and validates pooled transport buffers and records pending views.
	///
	/// Runs on the render thread during graph resource planning before any
	/// command buffer records. No GPU barriers or copies are staged here.
	void PrepareGraphFrame(const PassFrame& frame) override;

	std::vector<GraphPortAccessOverride> GraphPortAccessOverrides() const override;
	void CollectGraphAccesses(const PassFrame& frame,
	                          std::vector<GraphImageAccess>& images,
	                          std::vector<GraphBufferAccess>& buffers) const override;

	/// @brief Records every image input readback and buffer input copy using prepared state.
	void RecordRead(vk::CommandBuffer cmd);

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
		std::shared_ptr<bridge::ExternalBuffer> buffer;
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
		Buffer* source = nullptr;
		vk::DescriptorBufferInfo descriptor{};
		vk::DeviceSize logicalSize = 0;
		std::shared_ptr<bridge::ExternalBuffer> buffer;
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
	                      std::optional<vk::Extent2D>& sharedExtent,
	                      bool output);
	void PrepareBufferPort(BufferPortState& state,
	                       const NeuralPortSpec& spec,
	                       const PassFrame& frame);

	std::shared_ptr<const ShaderGPU> m_shader;
	const NeuralManifest* m_manifest = nullptr;
	std::string m_keyPrefix;
	bridge::BackendSelection m_selection{bridge::Backend::CPU, 0, {}};
	std::vector<InputPortRecord> m_inputPorts;
	std::vector<OutputPortRecord> m_outputPorts;
	std::vector<render::NeuralInputBinding> m_inputBindings;
	std::vector<render::NeuralOutputBinding> m_outputBindings;
	bool m_outputReady = false;
};

} // namespace neurus
