#include "GPUBuffer.hpp"

#include "neurus_bridge/ExternalBuffer.hpp"
#include "render/Barrier.hpp"
#include "render/SharedQueue.hpp"
#include "core/Log.hpp"

#include <stdexcept>
#include <cstring>
#include <utility>

namespace neurus {

// ---------------------------------------------------------------------------
// Constructor
// ---------------------------------------------------------------------------

GPUBuffer::GPUBuffer(const vk::raii::Device& device,
                     const vk::raii::PhysicalDevice& physicalDevice,
                     SharedQueue& queue,
                     uint32_t queueFamilyIndex,
                     vk::DeviceSize size,
                     vk::BufferUsageFlags usageFlags,
                     const char* debugName,
                     vk::ExternalMemoryHandleTypeFlagBits externalHandleType)
	: b_queue(&queue)
	, b_queueFamilyIndex(queueFamilyIndex)
{
	createBuffer(device, physicalDevice,
	             size,
	             usageFlags | vk::BufferUsageFlagBits::eTransferDst,
	             vk::MemoryPropertyFlagBits::eDeviceLocal,
	             debugName,
	             externalHandleType);
	if (externalHandleType != vk::ExternalMemoryHandleTypeFlagBits{})
	{
		b_external = std::make_unique<bridge::ExternalBuffer>(
			static_cast<VkDevice>(**b_device),
			static_cast<VkDeviceMemory>(**b_memory),
			static_cast<std::uint64_t>(b_allocationSize),
			static_cast<VkExternalMemoryHandleTypeFlagBits>(externalHandleType));
		// Fail the allocation here, before any caller publishes the buffer, if
		// the driver cannot export the handle type.
		(void)b_external->Handle();
	}
	b_staging = std::make_unique<StagingBuffer>(*b_device,
		                                        *b_physicalDevice,
		                                        b_size,
		                                        b_debugName.empty() ? nullptr
		                                                            : (b_debugName + "_Staging").c_str());

	NEURUS_LOG("[GPUBuffer::Map] created staging buffer, size=" << b_size);
}

GPUBuffer::~GPUBuffer() = default;

GPUBuffer::GPUBuffer(GPUBuffer&& other) noexcept = default;

GPUBuffer& GPUBuffer::operator=(GPUBuffer&& other) noexcept = default;

std::optional<bridge::ExternalMemoryView> GPUBuffer::ExternalMemory() const
{
	if (!b_external)
		return std::nullopt;
	return b_external->View();
}

std::uint64_t GPUBuffer::ExternalGeneration() const
{
	return b_external ? b_generation : 0;
}

// ---------------------------------------------------------------------------
// Upload (Map + memcpy + Unmap)
// ---------------------------------------------------------------------------

void GPUBuffer::Upload(const void* data, vk::DeviceSize size)
{
	if (size > b_size)
	{
		throw std::runtime_error("GPUBuffer::Upload: data size exceeds buffer capacity.");
	}

	void* mapped = Map();
	std::memcpy(mapped, data, static_cast<size_t>(size));
	Unmap();
}

// ---------------------------------------------------------------------------
// Map — lazily creates staging buffer, returns writable pointer
// ---------------------------------------------------------------------------

void* GPUBuffer::Map()
{
	return b_staging->Map();
}

// ---------------------------------------------------------------------------
// Unmap — copies staging buffer to device-local via vkCmdCopyBuffer
// ---------------------------------------------------------------------------

void GPUBuffer::Unmap()
{
	b_staging->Unmap();

	auto& cmd = b_staging->BeginStaging(b_queueFamilyIndex);

	// --- Transition device-local buffer: ready to receive transfer write ---
	Barrier::Transition(cmd, *this, BufferState::TransferDst);

	vk::BufferCopy copyRegion(0, 0, b_size);
	cmd.copyBuffer(b_staging->buffer(), this->buffer(), copyRegion);

	// --- Release barrier: make transfer writes available to subsequent
	//     graphics queue usage. The destination must not be ALL_COMMANDS (invalid
	//     for transfer-only command pools per VUID-vkCmdPipelineBarrier2-dstStageMask-09676).
	{
		vk::BufferMemoryBarrier2 barrier(
			vk::PipelineStageFlagBits2::eTransfer,
			vk::AccessFlagBits2::eTransferWrite,
			vk::PipelineStageFlagBits2::eBottomOfPipe,
			vk::AccessFlagBits2::eNone,
			0, 0,
			this->buffer(), 0, b_size);
		vk::DependencyInfo depInfo;
		depInfo.setBufferMemoryBarriers(barrier);
		cmd.pipelineBarrier2(depInfo);
	}
	// The buffer stays in TransferDst logically: the graphics queue transitions
	// it to ShaderRead/ShaderWrite on first use.
	b_state = BufferState::TransferDst;

	b_staging->EndStaging(*b_queue);
}

} // namespace neurus
