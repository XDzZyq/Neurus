#pragma once

#include "neurus_bridge/ExternalMemory.hpp"

#include <vulkan/vulkan_raii.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace neurus {

/**
 * @brief Memory/storage strategy for a data-node storage buffer.
 *
 * DeviceLocal is the default GPU-only allocation. DeviceExportable is a
 * device-local allocation exported through Neurus-Bridge for accelerator
 * zero-copy access. HostVisibleExternal is a permanently mapped coherent
 * allocation exposed as a host pointer.
 */
enum class StorageBufferMode
{
	DeviceLocal,
	DeviceExportable,
	HostVisibleExternal,
};

/**
 * @brief Queries the platform's default exportable storage-buffer handle type.
 *
 * Returns a zero flag value when the physical device cannot export storage
 * buffers or when no platform external-memory handle is available.
 */
vk::ExternalMemoryHandleTypeFlagBits DefaultStorageBufferExternalHandleType(
	const vk::raii::PhysicalDevice& physicalDevice);

/**
 * @brief Logical state of a GPU buffer for barrier tracking.
 *
 * Models the pipeline stage + access mask the buffer's contents are in.
 */
enum class BufferState
{
	Undefined,   // Initial: no valid data, any access allowed
	HostWrite,   // CPU has written data (after Upload / Map+Unmap)
	HostRead,    // CPU can read data (after transfer→host barrier)
	TransferSrc, // GPU transfer source (before vkCmdCopyBufferToImage)
	TransferDst, // GPU transfer destination (after vkCmdCopyImageToBuffer)
	ShaderRead,  // Shader can read (uniform buffer, SSBO read)
	ShaderWrite, // Shader can write (SSBO write)
	General,     // All pipeline stages can read/write (after staging→device copy)
};

/**
 * @brief Virtual base class for all GPU buffer types.
 *
 * Encapsulates common buffer lifecycle: creation, memory allocation,
 * binding, debug naming, and descriptor info. Derived classes implement
 * the data transfer strategy (Map/Unmap/Upload) appropriate for their
 * memory domain.
 *
 * @note Non-copyable, movable. The owning device must outlive this buffer.
 */
class Buffer
{
	friend class Barrier;

public:
	virtual ~Buffer() = default;

	// Non-copyable — owns GPU resources
	Buffer(const Buffer&) = delete;
	Buffer& operator=(const Buffer&) = delete;

	// Movable
	Buffer(Buffer&&) noexcept;
	Buffer& operator=(Buffer&&) noexcept;

	// --- Virtual interface: data transfer strategy ---

	/**
	 * @brief Uploads host data to the buffer.
	 * @param data Pointer to source data on the host.
	 * @param size Number of bytes to upload (must not exceed buffer size).
	 */
	virtual void Upload(const void* data, vk::DeviceSize size) = 0;

	/**
	 * @brief Maps buffer memory for direct host access.
	 *
	 * Only valid for host-visible memory.
	 *
	 * @return Mapped pointer to buffer memory.
	 */
	virtual void* Map() = 0;

	/**
	 * @brief Unmaps previously mapped buffer memory.
	 *
	 * After unmap, the mapped pointer becomes invalid.
	 */
	virtual void Unmap() = 0;

	// --- External-memory view (acceleration interop) ---

	/**
	 * @brief Returns the external-memory view for this allocation, if any.
	 *
	 * Host-visible allocations expose a HostPointer mapped address; exportable
	 * device-local allocations expose an OpaqueHandle. Allocations without an
	 * external view return std::nullopt.
	 */
	virtual std::optional<bridge::ExternalMemoryView> ExternalMemory() const
	{
		return std::nullopt;
	}

	/**
	 * @brief Allocation generation for the external view.
	 *
	 * Stable across in-place updates and changes when the backing allocation is
	 * recreated. Returns 0 when the buffer has no external view.
	 */
	virtual std::uint64_t ExternalGeneration() const { return 0; }

	// --- Common non-virtual accessors ---

	/**
	 * @brief Returns a VkDescriptorBufferInfo for descriptor writes.
	 *
	 * @param offset Byte offset into the buffer (default: 0).
	 * @param range  Byte range, or VK_WHOLE_SIZE for the full buffer (default).
	 * @return Descriptor buffer info referencing this buffer.
	 */
	vk::DescriptorBufferInfo GetDescriptorInfo(
		vk::DeviceSize offset = 0,
		vk::DeviceSize range = VK_WHOLE_SIZE) const;

	/** @brief Returns the underlying vk::Buffer handle. */
	vk::Buffer buffer() const { return *b_buffer; }

	/** @brief Returns the buffer size in bytes. */
	vk::DeviceSize size() const { return b_size; }

	/** @brief Returns the current logical buffer state (for barrier tracking). */
	BufferState State() const { return b_state; }

	/**
	 * @brief Marks the buffer as host-written for barrier tracking.
	 *
	 * Call after writing directly into a mapped host-visible allocation outside
	 * CPUBuffer::Write() - for example after an accelerator writes a shared
	 * mapping or a CPU pass copies into it. The next barrier then sources
	 * Host/HostWrite instead of the state a previous GPU frame left behind.
	 */
	void MarkHostWrite() { b_state = BufferState::HostWrite; }

protected:
	/**
	 * @brief Default constructor for move operations (derived classes only).
	 */
	Buffer() = default;

	/**
	 * @brief Creates the underlying VkBuffer, allocates and binds device
	 *        memory, and optionally sets debug names.
	 *
	 * Called by derived-class constructors; throws std::runtime_error on failure.
	 *
	 * @param device          Borrowed logical device (must outlive this buffer).
	 * @param physicalDevice  Borrowed physical device for memory type queries.
	 * @param size            Buffer size in bytes.
	 * @param usageFlags      Vulkan buffer usage flags.
	 * @param memoryProperties Desired memory property flags.
	 * @param debugName       Optional debug name (set via VK_EXT_debug_utils in Debug).
	 */
	void createBuffer(const vk::raii::Device& device,
	                  const vk::raii::PhysicalDevice& physicalDevice,
	                  vk::DeviceSize size,
	                  vk::BufferUsageFlags usageFlags,
	                  vk::MemoryPropertyFlags memoryProperties,
	                  const char* debugName = nullptr,
	                  vk::ExternalMemoryHandleTypeFlagBits externalHandleType = {});

	// --- Borrowed references (must outlive this object) ---
	const vk::raii::Device* b_device = nullptr;
	const vk::raii::PhysicalDevice* b_physicalDevice = nullptr;

	std::unique_ptr<vk::raii::DeviceMemory> b_memory;
	std::unique_ptr<vk::raii::Buffer> b_buffer;
	vk::DeviceSize b_size = 0;
	vk::DeviceSize b_allocationSize = 0;
	vk::BufferUsageFlags b_usageFlags;
	vk::MemoryPropertyFlags b_memoryProperties;
	std::string b_debugName;
	std::uint64_t b_generation = 0;

	BufferState b_state = BufferState::Undefined;
};

} // namespace neurus
