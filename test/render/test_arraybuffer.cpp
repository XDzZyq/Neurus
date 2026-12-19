#include "shared/TestVulkanShared.hpp"

#include "render/buffers/ArrayBuffer.hpp"
#include "neurus_bridge/VulkanInterop.hpp"

#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace neurus;

// ===========================================================================
// Simple test struct (POD, trivially copyable, 24 bytes)
// ===========================================================================

struct alignas(8) TestElement
{
	float x, y, z;   // 12 bytes
	int32_t id;       // 4 bytes
	float value;      // 4 bytes
	float _pad;       // 4 bytes → 24 bytes total
};
static_assert(sizeof(TestElement) == 24, "TestElement must be 24 bytes");

inline bool operator==(const TestElement& a, const TestElement& b)
{
	return a.x == b.x && a.y == b.y && a.z == b.z &&
	       a.id == b.id && a.value == b.value;
}

// ===========================================================================
// GPU test fixture
// ===========================================================================

class ArrayBufferGPUTest : public VulkanTestShared
{
protected:
	/**
	 * @brief Reads back elements from a device-local GPUBuffer into a host vector.
	 *
	 * Creates a host-visible staging buffer, copies device→staging via
	 * vkCmdCopyBuffer, then memcpys to the returned vector.
	 */
	template<typename T>
	std::vector<T> Readback(const GPUBuffer& gpuBuf, uint32_t elementCount)
	{
		const vk::DeviceSize byteSize = static_cast<vk::DeviceSize>(elementCount) * sizeof(T);

		// --- Create host-visible staging buffer ---
		vk::BufferCreateInfo stageCI({}, byteSize, vk::BufferUsageFlagBits::eTransferDst);
		vk::raii::Buffer stageBuf(*m_device, stageCI);

		auto memReqs = stageBuf.getMemoryRequirements();
		uint32_t memTypeIdx = FindMemoryType(PhysicalDevice(), memReqs.memoryTypeBits,
		                                     vk::MemoryPropertyFlagBits::eHostVisible |
		                                     vk::MemoryPropertyFlagBits::eHostCoherent);
		vk::MemoryAllocateInfo allocInfo(memReqs.size, memTypeIdx);
		vk::raii::DeviceMemory stageMem(*m_device, allocInfo);
		stageBuf.bindMemory(*stageMem, 0);

		// --- Copy device-local → staging ---
		{
			auto& cmd = BeginCmd();
			vk::BufferCopy copyRegion(0, 0, byteSize);
			cmd.copyBuffer(gpuBuf.buffer(), *stageBuf, copyRegion);
			EndSubmitWait(cmd);
		}

		// --- Read back to host ---
		std::vector<T> result(elementCount);
		void* mapped = stageMem.mapMemory(0, byteSize);
		std::memcpy(result.data(), mapped, static_cast<size_t>(byteSize));
		stageMem.unmapMemory();

		return result;
	}
};

// ---------------------------------------------------------------------------
// Construction & initial state
// ---------------------------------------------------------------------------

TEST_F(ArrayBufferGPUTest, DefaultConstruction_ZeroSizeAndCapacity)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer,
	                             "TestArray");

	EXPECT_EQ(buf.size(), 0u);
	EXPECT_EQ(buf.capacity(), 0u);
	EXPECT_TRUE(buf.empty());
	EXPECT_EQ(buf.gpuBuffer(), nullptr);
	EXPECT_EQ(buf.buffer(), vk::Buffer{});
}

// ---------------------------------------------------------------------------
// Resize
// ---------------------------------------------------------------------------

TEST_F(ArrayBufferGPUTest, Resize_FirstAlloc_CreatesBuffer)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	buf.Resize(4);

	EXPECT_EQ(buf.size(), 0u);       // size tracks logical count, not capacity
	EXPECT_EQ(buf.capacity(), 4u);
	EXPECT_FALSE(buf.empty());
	EXPECT_NE(buf.gpuBuffer(), nullptr);
	EXPECT_NE(buf.buffer(), vk::Buffer{});
}

TEST_F(ArrayBufferGPUTest, Resize_Grow_PreservesData)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	// Upload 2 elements, then grow to 4
	std::vector<TestElement> initial = {
		{  1.0f,  2.0f,  3.0f, 10, 0.5f, 0.0f },
		{ -1.0f, -2.0f, -3.0f, 20, 0.8f, 0.0f },
	};
	buf.Upload(initial);
	EXPECT_EQ(buf.size(), 2u);
	EXPECT_EQ(buf.capacity(), 2u);

	buf.Resize(4);
	EXPECT_EQ(buf.size(), 2u);       // size preserved
	EXPECT_EQ(buf.capacity(), 4u);   // capacity grown

	// Read back and verify first 2 elements
	auto result = Readback<TestElement>(*buf.gpuBuffer(), 4);
	EXPECT_EQ(result[0], initial[0]);
	EXPECT_EQ(result[1], initial[1]);
}

TEST_F(ArrayBufferGPUTest, Resize_Shrink_TruncatesSize)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	std::vector<TestElement> initial = {
		{ 1.0f, 0.0f, 0.0f, 1, 0.1f, 0.0f },
		{ 2.0f, 0.0f, 0.0f, 2, 0.2f, 0.0f },
		{ 3.0f, 0.0f, 0.0f, 3, 0.3f, 0.0f },
		{ 4.0f, 0.0f, 0.0f, 4, 0.4f, 0.0f },
	};
	buf.Upload(initial);
	EXPECT_EQ(buf.size(), 4u);

	buf.Resize(2);
	EXPECT_EQ(buf.size(), 2u);       // truncated
	EXPECT_EQ(buf.capacity(), 2u);

	auto result = Readback<TestElement>(*buf.gpuBuffer(), 2);
	EXPECT_EQ(result[0], initial[0]);
	EXPECT_EQ(result[1], initial[1]);
}

TEST_F(ArrayBufferGPUTest, Resize_ToZero_ReleasesBuffer)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	buf.Resize(8);
	EXPECT_NE(buf.gpuBuffer(), nullptr);

	buf.Resize(0);
	EXPECT_EQ(buf.size(), 0u);
	EXPECT_EQ(buf.capacity(), 0u);
	EXPECT_TRUE(buf.empty());
	EXPECT_EQ(buf.gpuBuffer(), nullptr);
}

TEST_F(ArrayBufferGPUTest, Resize_SameCapacity_IsNoop)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	buf.Resize(4);
	auto* ptrBefore = buf.gpuBuffer();
	EXPECT_EQ(buf.capacity(), 4u);

	buf.Resize(4);
	auto* ptrAfter = buf.gpuBuffer();

	EXPECT_EQ(buf.capacity(), 4u);
	EXPECT_EQ(ptrBefore, ptrAfter);  // same underlying pointer — no reallocation
}

// ---------------------------------------------------------------------------
// Upload
// ---------------------------------------------------------------------------

TEST_F(ArrayBufferGPUTest, Upload_Initial_PopulatesData)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	std::vector<TestElement> data = {
		{  5.0f,  6.0f,  7.0f, 100, 0.99f, 0.0f },
		{ -5.0f, -6.0f, -7.0f, 200, 0.11f, 0.0f },
	};
	buf.Upload(data);

	EXPECT_EQ(buf.size(), 2u);
	EXPECT_EQ(buf.capacity(), 2u);

	auto result = Readback<TestElement>(*buf.gpuBuffer(), 2);
	EXPECT_EQ(result[0], data[0]);
	EXPECT_EQ(result[1], data[1]);
}

TEST_F(ArrayBufferGPUTest, Upload_ResizesAutomatically_WhenCapacityTooSmall)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	// Start with a small buffer
	buf.Resize(1);
	EXPECT_EQ(buf.capacity(), 1u);

	std::vector<TestElement> data = {
		{ 10.0f, 20.0f, 30.0f, 1, 0.1f, 0.0f },
		{ 40.0f, 50.0f, 60.0f, 2, 0.2f, 0.0f },
		{ 70.0f, 80.0f, 90.0f, 3, 0.3f, 0.0f },
	};
	buf.Upload(data);

	EXPECT_EQ(buf.size(), 3u);
	EXPECT_GE(buf.capacity(), 3u);

	auto result = Readback<TestElement>(*buf.gpuBuffer(), 3);
	EXPECT_EQ(result[0], data[0]);
	EXPECT_EQ(result[1], data[1]);
	EXPECT_EQ(result[2], data[2]);
}

TEST_F(ArrayBufferGPUTest, Upload_EmptyVector_SetsSizeToZero)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	buf.Resize(4);
	EXPECT_EQ(buf.capacity(), 4u);

	std::vector<TestElement> empty;
	buf.Upload(empty);

	EXPECT_EQ(buf.size(), 0u);
	// Capacity doesn't shrink on empty upload — only Resize(0) releases
}

// ---------------------------------------------------------------------------
// Update (single element)
// ---------------------------------------------------------------------------

TEST_F(ArrayBufferGPUTest, Update_SingleElement_ModifiesCorrectSlot)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	std::vector<TestElement> data = {
		{ 1.0f, 1.0f, 1.0f, 10, 0.5f, 0.0f },
		{ 2.0f, 2.0f, 2.0f, 20, 0.5f, 0.0f },
		{ 3.0f, 3.0f, 3.0f, 30, 0.5f, 0.0f },
	};
	buf.Upload(data);

	// Update element at index 1
	TestElement replacement = { 99.0f, 99.0f, 99.0f, 999, 0.99f, 0.0f };
	buf.Update(replacement, 1);

	auto result = Readback<TestElement>(*buf.gpuBuffer(), 3);
	EXPECT_EQ(result[0], data[0]);        // unchanged
	EXPECT_EQ(result[1], replacement);    // updated
	EXPECT_EQ(result[2], data[2]);        // unchanged
}

TEST_F(ArrayBufferGPUTest, Update_AtZero_ModifiesFirstElement)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	std::vector<TestElement> data = {
		{ 1.0f, 0.0f, 0.0f, 1, 0.1f, 0.0f },
		{ 2.0f, 0.0f, 0.0f, 2, 0.2f, 0.0f },
	};
	buf.Upload(data);

	TestElement replacement = { -1.0f, -1.0f, -1.0f, -1, -0.1f, 0.0f };
	buf.Update(replacement, 0);

	auto result = Readback<TestElement>(*buf.gpuBuffer(), 2);
	EXPECT_EQ(result[0], replacement);
	EXPECT_EQ(result[1], data[1]);
}

TEST_F(ArrayBufferGPUTest, Update_AtLastIndex_ModifiesLastElement)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	std::vector<TestElement> data = {
		{ 1.0f, 0.0f, 0.0f, 1, 0.1f, 0.0f },
		{ 2.0f, 0.0f, 0.0f, 2, 0.2f, 0.0f },
	};
	buf.Upload(data);

	TestElement replacement = { 99.0f, 88.0f, 77.0f, 999, 0.99f, 0.0f };
	buf.Update(replacement, 1);

	auto result = Readback<TestElement>(*buf.gpuBuffer(), 2);
	EXPECT_EQ(result[0], data[0]);
	EXPECT_EQ(result[1], replacement);
}

// ---------------------------------------------------------------------------
// Update — error cases (CPU-only)
// ---------------------------------------------------------------------------

TEST_F(ArrayBufferGPUTest, Update_BeforeAnyAllocation_Throws)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	TestElement elem{};
	EXPECT_THROW(buf.Update(elem, 0), std::out_of_range);
}

TEST_F(ArrayBufferGPUTest, Update_OutOfBounds_Throws)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	std::vector<TestElement> data = { { 1.0f, 0.0f, 0.0f, 1, 0.1f, 0.0f } };
	buf.Upload(data);
	EXPECT_EQ(buf.size(), 1u);

	TestElement elem{};
	EXPECT_THROW(buf.Update(elem, 1), std::out_of_range);  // index == size()
	EXPECT_THROW(buf.Update(elem, 100), std::out_of_range);
}

// ---------------------------------------------------------------------------
// Move semantics
// ---------------------------------------------------------------------------

TEST_F(ArrayBufferGPUTest, MoveConstructor_TransfersOwnership)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> src(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	std::vector<TestElement> data = {
		{ 1.0f, 2.0f, 3.0f, 42, 0.42f, 0.0f },
	};
	src.Upload(data);
	EXPECT_EQ(src.size(), 1u);
	EXPECT_NE(src.gpuBuffer(), nullptr);

	ArrayBuffer<TestElement> dst(std::move(src));

	// dst owns the buffer
	EXPECT_EQ(dst.size(), 1u);
	EXPECT_NE(dst.gpuBuffer(), nullptr);

	// src is in moved-from state (unique_ptr == nullptr)
	EXPECT_EQ(src.gpuBuffer(), nullptr);
	EXPECT_TRUE(src.empty());

	// dst data is intact
	auto result = Readback<TestElement>(*dst.gpuBuffer(), 1);
	EXPECT_EQ(result[0], data[0]);
}

// ---------------------------------------------------------------------------
// Resize after Update — verify data survives
// ---------------------------------------------------------------------------

TEST_F(ArrayBufferGPUTest, ResizeAfterUpdate_PreservesUpdatedData)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);

	std::vector<TestElement> data = {
		{ 1.0f, 1.0f, 1.0f, 1, 0.1f, 0.0f },
		{ 2.0f, 2.0f, 2.0f, 2, 0.2f, 0.0f },
	};
	buf.Upload(data);

	TestElement updated = { 42.0f, 42.0f, 42.0f, 42, 0.42f, 0.0f };
	buf.Update(updated, 0);

	// Grow: the updated element should be preserved
	buf.Resize(4);

	auto result = Readback<TestElement>(*buf.gpuBuffer(), 4);
	EXPECT_EQ(result[0], updated);   // updated value preserved through resize
	EXPECT_EQ(result[1], data[1]);   // unchanged element preserved
}

// ===========================================================================
// Storage-buffer modes
// ===========================================================================

namespace {

struct ExportableArrayContext
{
	bool Create(const vk::raii::PhysicalDevice& physicalDevice, const uint32_t queueFamily)
	{
		const bridge::VulkanInteropPlan plan = bridge::QueryVulkanInterop(
			static_cast<VkPhysicalDevice>(*physicalDevice));
		if (!plan.storageBufferExternalMemory || plan.externalHandleType == 0)
			return false;

		std::vector<std::string> extensionNames = plan.deviceExtensions;
		std::vector<const char*> extensions;
		extensions.reserve(extensionNames.size());
		for (const std::string& name : extensionNames)
			extensions.push_back(name.c_str());

		const auto supportedFeatures = physicalDevice.getFeatures2<
			vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceSynchronization2Features>();
		if (!supportedFeatures.get<vk::PhysicalDeviceSynchronization2Features>().synchronization2)
			return false;

		float priority = 1.0f;
		vk::DeviceQueueCreateInfo queueInfo({}, queueFamily, 1, &priority);
		vk::PhysicalDeviceSynchronization2Features sync2;
		sync2.synchronization2 = VK_TRUE;
		vk::DeviceCreateInfo createInfo;
		createInfo.queueCreateInfoCount = 1;
		createInfo.pQueueCreateInfos = &queueInfo;
		createInfo.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
		createInfo.ppEnabledExtensionNames = extensions.empty() ? nullptr : extensions.data();
		createInfo.pNext = &sync2;

		device = std::make_unique<vk::raii::Device>(physicalDevice, createInfo);
		bufferQueue = std::make_unique<SharedQueue>(
			*device, device->getQueue(queueFamily, 0), queueFamily);
		handleType = static_cast<vk::ExternalMemoryHandleTypeFlagBits>(plan.externalHandleType);
		return true;
	}

	template<typename T>
	std::vector<T> Readback(const vk::raii::PhysicalDevice& physicalDevice,
	                        const uint32_t queueFamily,
	                        const Buffer& buffer,
	                        const uint32_t elementCount) const
	{
		const vk::DeviceSize byteSize =
			static_cast<vk::DeviceSize>(elementCount) * sizeof(T);
		vk::raii::Buffer staging(*device,
			vk::BufferCreateInfo({}, byteSize, vk::BufferUsageFlagBits::eTransferDst));
		const auto requirements = staging.getMemoryRequirements();
		const auto memoryProperties = physicalDevice.getMemoryProperties();
		const auto requiredFlags = vk::MemoryPropertyFlagBits::eHostVisible |
			vk::MemoryPropertyFlagBits::eHostCoherent;
		uint32_t memoryType = UINT32_MAX;
		for (uint32_t index = 0; index < memoryProperties.memoryTypeCount; ++index)
		{
			if ((requirements.memoryTypeBits & (1u << index)) != 0 &&
			    (memoryProperties.memoryTypes[index].propertyFlags & requiredFlags) ==
			        requiredFlags)
			{
				memoryType = index;
				break;
			}
		}
		if (memoryType == UINT32_MAX)
			throw std::runtime_error("No host-visible coherent memory type found");
		vk::raii::DeviceMemory memory(*device,
			vk::MemoryAllocateInfo(requirements.size, memoryType));
		staging.bindMemory(*memory, 0);

		vk::CommandPoolCreateInfo poolInfo(
			vk::CommandPoolCreateFlagBits::eTransient, queueFamily);
		vk::raii::CommandPool pool(*device, poolInfo);
		vk::raii::CommandBuffers commands(*device,
			vk::CommandBufferAllocateInfo(*pool, vk::CommandBufferLevel::ePrimary, 1));
		commands[0].begin(vk::CommandBufferBeginInfo(
			vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
		commands[0].copyBuffer(buffer.buffer(), *staging, vk::BufferCopy(0, 0, byteSize));
		commands[0].end();
		bufferQueue->SubmitAndWait(vk::SubmitInfo({}, {}, *commands[0]));

		std::vector<T> result(elementCount);
		void* mapped = memory.mapMemory(0, byteSize);
		std::memcpy(result.data(), mapped, static_cast<std::size_t>(byteSize));
		memory.unmapMemory();
		return result;
	}

	std::unique_ptr<vk::raii::Device> device;
	std::unique_ptr<SharedQueue> bufferQueue;
	vk::ExternalMemoryHandleTypeFlagBits handleType{};
};

const TestElement* HostElements(const Buffer& buffer)
{
	const auto view = buffer.ExternalMemory();
	if (!view || view->kind != bridge::ExternalMemoryKind::HostPointer)
		return nullptr;
	return reinterpret_cast<const TestElement*>(
		static_cast<std::uintptr_t>(view->nativeHandle));
}

void ExpectElements(const std::vector<TestElement>& actual,
                    const std::vector<TestElement>& expected)
{
	ASSERT_EQ(actual.size(), expected.size());
	for (std::size_t index = 0; index < expected.size(); ++index)
		EXPECT_EQ(actual[index], expected[index]) << "element " << index;
}

} // anonymous namespace

TEST_F(ArrayBufferGPUTest, HostVisibleExternal_UploadUpdateResizeAndRelease)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer,
	                             "HostVisibleArray");
	EXPECT_EQ(buf.StorageMode(), StorageBufferMode::DeviceLocal);
	buf.SetStorageMode(StorageBufferMode::HostVisibleExternal);
	EXPECT_EQ(buf.StorageMode(), StorageBufferMode::HostVisibleExternal);
	EXPECT_TRUE(buf.empty());
	EXPECT_FALSE(buf.ExternalMemory().has_value());
	EXPECT_EQ(buf.ExternalGeneration(), 0u);
	EXPECT_EQ(buf.BufferResource(), nullptr);

	const std::vector<TestElement> data = {
		{ 1.0f, 2.0f, 3.0f, 10, 0.5f, 0.0f },
		{ -1.0f, -2.0f, -3.0f, 20, 0.8f, 0.0f },
	};
	buf.Upload(data);
	EXPECT_EQ(buf.size(), 2u);
	EXPECT_EQ(buf.capacity(), 2u);
	EXPECT_EQ(buf.gpuBuffer(), nullptr);
	ASSERT_NE(buf.BufferResource(), nullptr);

	const auto view = buf.ExternalMemory();
	ASSERT_TRUE(view.has_value());
	EXPECT_EQ(view->kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_NE(view->nativeHandle, 0u);
	const vk::DeviceSize logicalBytes = 2u * sizeof(TestElement);
	EXPECT_EQ(buf.BufferResource()->GetDescriptorInfo().range, logicalBytes);
	EXPECT_GE(view->allocationSize, static_cast<std::uint64_t>(logicalBytes));
	EXPECT_EQ(view->nativeHandle,
	          static_cast<std::uint64_t>(
	              reinterpret_cast<std::uintptr_t>(buf.BufferResource()->Map())));
	const std::uint64_t generation = buf.ExternalGeneration();
	EXPECT_NE(generation, 0u);
	const auto* host = HostElements(*buf.BufferResource());
	ASSERT_NE(host, nullptr);
	EXPECT_EQ(host[0], data[0]);
	EXPECT_EQ(host[1], data[1]);

	const TestElement replacement = { 9.0f, 8.0f, 7.0f, 99, 0.25f, 0.0f };
	buf.Update(replacement, 1);
	EXPECT_EQ(buf.ExternalGeneration(), generation);
	EXPECT_EQ(buf.ExternalMemory()->nativeHandle, view->nativeHandle);
	EXPECT_EQ(HostElements(*buf.BufferResource())[1], replacement);

	buf.Resize(4);
	EXPECT_EQ(buf.size(), 2u);
	EXPECT_EQ(buf.capacity(), 4u);
	const std::uint64_t grownGeneration = buf.ExternalGeneration();
	EXPECT_NE(grownGeneration, generation);
	const auto grownView = buf.ExternalMemory();
	ASSERT_TRUE(grownView.has_value());
	EXPECT_EQ(grownView->kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_GE(grownView->allocationSize,
	          static_cast<std::uint64_t>(4u * sizeof(TestElement)));
	EXPECT_NE(grownView->nativeHandle, view->nativeHandle);
	// Buffer descriptor info covers the whole backing allocation (capacity),
	// while size() remains the logical element count (2).
	EXPECT_EQ(buf.BufferResource()->GetDescriptorInfo().range,
	          static_cast<vk::DeviceSize>(4u * sizeof(TestElement)));
	const auto* grownHost = HostElements(*buf.BufferResource());
	ASSERT_NE(grownHost, nullptr);
	EXPECT_EQ(grownHost[0], data[0]);
	EXPECT_EQ(grownHost[1], replacement);

	buf.Resize(0);
	EXPECT_TRUE(buf.empty());
	EXPECT_EQ(buf.size(), 0u);
	EXPECT_EQ(buf.capacity(), 0u);
	EXPECT_EQ(buf.BufferResource(), nullptr);
	EXPECT_FALSE(buf.ExternalMemory().has_value());
	EXPECT_EQ(buf.ExternalGeneration(), 0u);
	EXPECT_EQ(buf.StorageMode(), StorageBufferMode::HostVisibleExternal);
}

TEST_F(ArrayBufferGPUTest, DeviceExportable_UploadUpdateAndModeSwitch)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ExportableArrayContext context;
	if (!context.Create(PhysicalDevice(), m_graphicsQueueFamily))
		GTEST_SKIP() << "Vulkan storage-buffer external-memory export is unsupported.";

	ArrayBuffer<TestElement> buf(*context.device, PhysicalDevice(), *context.bufferQueue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer,
	                             "ExportArray");
	EXPECT_EQ(buf.StorageMode(), StorageBufferMode::DeviceLocal);
	EXPECT_FALSE(buf.ExternalMemory().has_value());
	buf.SetStorageMode(StorageBufferMode::DeviceExportable);
	EXPECT_EQ(buf.StorageMode(), StorageBufferMode::DeviceExportable);
	EXPECT_TRUE(buf.empty());
	EXPECT_EQ(buf.ExternalGeneration(), 0u);

	const std::vector<TestElement> data = {
		{ 4.0f, 5.0f, 6.0f, 30, 0.4f, 0.0f },
		{ -4.0f, -5.0f, -6.0f, 40, 0.6f, 0.0f },
	};
	buf.Upload(data);
	EXPECT_EQ(buf.size(), 2u);
	EXPECT_EQ(buf.capacity(), 2u);
	ASSERT_NE(buf.gpuBuffer(), nullptr);
	const auto exportView = buf.ExternalMemory();
	ASSERT_TRUE(exportView.has_value());
	EXPECT_EQ(exportView->kind, bridge::ExternalMemoryKind::OpaqueHandle);
	EXPECT_NE(exportView->nativeHandle, 0u);
	const vk::DeviceSize logicalBytes = 2u * sizeof(TestElement);
	EXPECT_EQ(buf.BufferResource()->GetDescriptorInfo().range, logicalBytes);
	EXPECT_GE(exportView->allocationSize, static_cast<std::uint64_t>(logicalBytes));
	const std::uint64_t exportGeneration = buf.ExternalGeneration();
	EXPECT_NE(exportGeneration, 0u);
	ExpectElements(context.Readback<TestElement>(PhysicalDevice(), m_graphicsQueueFamily,
	                                             *buf.BufferResource(), 2),
	               data);

	const TestElement replacement = { 11.0f, 12.0f, 13.0f, 77, 0.75f, 0.0f };
	buf.Update(replacement, 1);
	EXPECT_EQ(buf.ExternalGeneration(), exportGeneration);
	EXPECT_EQ(buf.ExternalMemory()->nativeHandle, exportView->nativeHandle);
	std::vector<TestElement> updated = data;
	updated[1] = replacement;
	ExpectElements(context.Readback<TestElement>(PhysicalDevice(), m_graphicsQueueFamily,
	                                             *buf.BufferResource(), 2),
	               updated);

	buf.SetStorageMode(StorageBufferMode::HostVisibleExternal);
	EXPECT_EQ(buf.StorageMode(), StorageBufferMode::HostVisibleExternal);
	EXPECT_EQ(buf.capacity(), 2u);
	EXPECT_EQ(buf.size(), 2u);
	EXPECT_EQ(buf.gpuBuffer(), nullptr);
	const auto hostView = buf.ExternalMemory();
	ASSERT_TRUE(hostView.has_value());
	EXPECT_EQ(hostView->kind, bridge::ExternalMemoryKind::HostPointer);
	const std::uint64_t hostGeneration = buf.ExternalGeneration();
	EXPECT_NE(hostGeneration, exportGeneration);
	const auto* host = HostElements(*buf.BufferResource());
	ASSERT_NE(host, nullptr);
	EXPECT_EQ(host[0], updated[0]);
	EXPECT_EQ(host[1], updated[1]);
	buf.Update(replacement, 0);
	EXPECT_EQ(buf.ExternalGeneration(), hostGeneration);
	EXPECT_EQ(HostElements(*buf.BufferResource())[0], replacement);

	buf.SetStorageMode(StorageBufferMode::DeviceExportable);
	EXPECT_EQ(buf.StorageMode(), StorageBufferMode::DeviceExportable);
	EXPECT_EQ(buf.capacity(), 2u);
	EXPECT_EQ(buf.size(), 2u);
	ASSERT_NE(buf.gpuBuffer(), nullptr);
	const auto reexportView = buf.ExternalMemory();
	ASSERT_TRUE(reexportView.has_value());
	EXPECT_EQ(reexportView->kind, bridge::ExternalMemoryKind::OpaqueHandle);
	EXPECT_NE(buf.ExternalGeneration(), hostGeneration);
	ExpectElements(context.Readback<TestElement>(PhysicalDevice(), m_graphicsQueueFamily,
	                                             *buf.BufferResource(), 2),
	               (std::vector<TestElement>{replacement, updated[1]}));
}

TEST_F(ArrayBufferGPUTest, DeviceExportable_ResolvesHandleTypeFromCapability)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	const bridge::VulkanInteropPlan plan = bridge::QueryVulkanInterop(
		static_cast<VkPhysicalDevice>(*PhysicalDevice()));
	ArrayBuffer<TestElement> buf(*m_device, PhysicalDevice(), *m_queue,
	                             m_graphicsQueueFamily,
	                             vk::BufferUsageFlagBits::eStorageBuffer);
	if (!plan.storageBufferExternalMemory || plan.externalHandleType == 0)
	{
		EXPECT_THROW(buf.SetStorageMode(StorageBufferMode::DeviceExportable),
		             std::invalid_argument);
		EXPECT_EQ(buf.StorageMode(), StorageBufferMode::DeviceLocal);
		EXPECT_TRUE(buf.empty());
		return;
	}
	EXPECT_NO_THROW(buf.SetStorageMode(StorageBufferMode::DeviceExportable));
	EXPECT_EQ(buf.StorageMode(), StorageBufferMode::DeviceExportable);
	EXPECT_TRUE(buf.empty());
	// Writing a non-empty array on this device would require the extension to be
	// enabled; capability resolution itself must not allocate.
	EXPECT_EQ(buf.ExternalGeneration(), 0u);
	EXPECT_FALSE(buf.ExternalMemory().has_value());
}
