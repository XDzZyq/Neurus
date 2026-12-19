#include <gtest/gtest.h>

#include "shared/TestVulkanShared.hpp"

#include "render/buffers/CPUBuffer.hpp"
#include "render/buffers/InteropBuffer.hpp"
#include "render/buffers/StagingBuffer.hpp"
#include "render/buffers/GPUBuffer.hpp"
#include "render/buffers/UniformBuffer.hpp"
#include "neurus_bridge/VulkanInterop.hpp"

#include <array>
#include <cstring>
#include <memory>
#include <vector>

using namespace neurus;

/**
 * @brief Test struct for UniformBuffer - 16 bytes (4 floats).
 */
struct TestUBOData
{
	float a, b, c, d;
};

/**
 * @brief Tests for Buffer class hierarchy: StagingBuffer, GPUBuffer, UniformBuffer.
 *
 * Covers construction, Map/Unmap, Upload, GetDescriptorInfo, and move semantics.
 *
 * @note Requires a Vulkan 1.4-capable GPU. Skipped in CI without GPU.
 */
class BufferTest : public VulkanTestShared
{
protected:
	void SetUp() override
	{
		VulkanTestShared::SetUp();
	}

	void TearDown() override
	{
		VulkanTestShared::TearDown();
	}
};

// ===========================================================================
// StagingBuffer tests
// ===========================================================================

TEST_F(BufferTest, StagingBuffer_Create_Succeeds)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	constexpr vk::DeviceSize kSize = 256;

	ASSERT_NO_THROW({
		StagingBuffer buf(*m_device,
		                  PhysicalDevice(),
		                  kSize);
		EXPECT_EQ(buf.size(), kSize);
		EXPECT_NE(buf.buffer(), vk::Buffer{});
	});
}

TEST_F(BufferTest, StagingBuffer_MapWriteThenRead)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	constexpr vk::DeviceSize kSize = 32;
	std::array<uint8_t, kSize> data;
	for (size_t i = 0; i < kSize; ++i)
	{
		data[i] = static_cast<uint8_t>(~i);
	}

	StagingBuffer buf(*m_device,
	                  PhysicalDevice(),
	                  kSize);

	// Direct Map + write
	void* mapped = buf.Map();
	ASSERT_NE(mapped, nullptr);
	std::memcpy(mapped, data.data(), kSize);
	buf.Unmap();

	// Map again + read-back
	mapped = buf.Map();
	ASSERT_NE(mapped, nullptr);
	for (size_t i = 0; i < kSize; ++i)
	{
		EXPECT_EQ(static_cast<const uint8_t*>(mapped)[i], data[i])
			<< "Byte mismatch at offset " << i;
	}
	buf.Unmap();
}

TEST_F(BufferTest, StagingBuffer_Upload_DataRoundtrips)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	constexpr vk::DeviceSize kSize = 64;
	std::array<uint8_t, kSize> srcData;
	for (size_t i = 0; i < kSize; ++i)
	{
		srcData[i] = static_cast<uint8_t>(i * 7);
	}

	StagingBuffer buf(*m_device,
	                  PhysicalDevice(),
	                  kSize);

	// Upload via Upload (Map + memcpy + Unmap internally)
	ASSERT_NO_THROW(buf.Upload(srcData.data(), kSize));

	// Read back via Map
	void* mapped = buf.Map();
	ASSERT_NE(mapped, nullptr);

	int cmp = std::memcmp(mapped, srcData.data(), kSize);
	EXPECT_EQ(cmp, 0) << "Data mismatch after upload + map read-back";

	buf.Unmap();
}

// ===========================================================================
// GPUBuffer tests
// ===========================================================================

TEST_F(BufferTest, GPUBuffer_CreateDeviceLocal_Succeeds)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	constexpr vk::DeviceSize kSize = 1024;

	ASSERT_NO_THROW({
		GPUBuffer buf(*m_device,
		              PhysicalDevice(),
		              *m_queue,
		              m_graphicsQueueFamily,
		              kSize,
		              vk::BufferUsageFlagBits::eVertexBuffer);
		EXPECT_EQ(buf.size(), kSize);
		EXPECT_NE(buf.buffer(), vk::Buffer{});
	});
}

TEST_F(BufferTest, GPUBuffer_Upload_DataRoundtrips)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	constexpr vk::DeviceSize kSize = 64;
	std::array<uint8_t, kSize> srcData;
	for (size_t i = 0; i < kSize; ++i)
	{
		srcData[i] = static_cast<uint8_t>(i * 7);
	}

	GPUBuffer buf(*m_device,
	              PhysicalDevice(),
	              *m_queue,
	              m_graphicsQueueFamily,
	              kSize,
	              vk::BufferUsageFlagBits::eStorageBuffer);

	// Upload via staging-backed Map/Unmap
	ASSERT_NO_THROW(buf.Upload(srcData.data(), kSize));

	// After Upload, the staging buffer still holds the source data.
	// Map() returns the staging pointer, so we can verify the upload data
	// passed through staging correctly.
	void* mapped = buf.Map();
	ASSERT_NE(mapped, nullptr);

	int cmp = std::memcmp(mapped, srcData.data(), kSize);
	EXPECT_EQ(cmp, 0) << "Data mismatch after staging-backed upload";

	buf.Unmap();
}

// ===========================================================================
// UniformBuffer tests
// ===========================================================================

TEST_F(BufferTest, UniformBuffer_Create_Succeeds)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	ASSERT_NO_THROW({
		UniformBuffer<TestUBOData> ubo(*m_device,
		                               PhysicalDevice());
		EXPECT_EQ(ubo.size(), sizeof(TestUBOData));
		EXPECT_NE(ubo.buffer(), vk::Buffer{});
	});
}

TEST_F(BufferTest, UniformBuffer_Upload_DataRoundtrips)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	TestUBOData data = { 1.0f, 2.0f, 3.0f, 4.0f };

	UniformBuffer<TestUBOData> ubo(*m_device,
	                               PhysicalDevice());

	// Upload the struct via type-safe Upload
	ASSERT_NO_THROW(ubo.Upload(data));

	// Read back via Map
	void* mapped = ubo.Map();
	ASSERT_NE(mapped, nullptr);

	const auto* readback = static_cast<const TestUBOData*>(mapped);
	EXPECT_EQ(readback->a, data.a);
	EXPECT_EQ(readback->b, data.b);
	EXPECT_EQ(readback->c, data.c);
	EXPECT_EQ(readback->d, data.d);

	ubo.Unmap();
}

// ===========================================================================
// GetDescriptorInfo tests
// ===========================================================================

TEST_F(BufferTest, GetDescriptorInfo_ReturnsValidInfo)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	// --- Test on GPUBuffer ---
	{
		constexpr vk::DeviceSize kSize = 128;

		GPUBuffer buf(*m_device,
		              PhysicalDevice(),
		              *m_queue,
		              m_graphicsQueueFamily,
		              kSize,
		              vk::BufferUsageFlagBits::eUniformBuffer);

		vk::DescriptorBufferInfo info = buf.GetDescriptorInfo();

		EXPECT_NE(info.buffer, vk::Buffer{});
		EXPECT_EQ(info.offset, 0u);
		EXPECT_EQ(info.range, kSize);

		// With explicit offset and range
		vk::DescriptorBufferInfo partialInfo = buf.GetDescriptorInfo(16, 32);
		EXPECT_EQ(partialInfo.offset, 16u);
		EXPECT_EQ(partialInfo.range, 32u);
	}

	// --- Test on UniformBuffer ---
	{
		UniformBuffer<TestUBOData> ubo(*m_device,
		                               PhysicalDevice());

		vk::DescriptorBufferInfo info = ubo.GetDescriptorInfo();

		EXPECT_NE(info.buffer, vk::Buffer{});
		EXPECT_EQ(info.offset, 0u);
		EXPECT_EQ(info.range, sizeof(TestUBOData));
	}
}

// ===========================================================================
// Move semantics tests
// ===========================================================================

TEST_F(BufferTest, MoveConstructor_TransfersOwnership)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	constexpr vk::DeviceSize kSize = 64;

	GPUBuffer bufA(*m_device,
	               PhysicalDevice(),
	               *m_queue,
	               m_graphicsQueueFamily,
	               kSize,
	               vk::BufferUsageFlagBits::eUniformBuffer);

	vk::Buffer origHandle = bufA.buffer();

	// Move-construct
	GPUBuffer bufB(std::move(bufA));

	// bufB should now own the resource
	EXPECT_EQ(bufB.size(), kSize);
	EXPECT_EQ(bufB.buffer(), origHandle);
}

TEST_F(BufferTest, MoveAssignment_TransfersOwnership)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	constexpr vk::DeviceSize kSize = 64;

	GPUBuffer bufA(*m_device,
	               PhysicalDevice(),
	               *m_queue,
	               m_graphicsQueueFamily,
	               kSize,
	               vk::BufferUsageFlagBits::eUniformBuffer);

	vk::Buffer origHandle = bufA.buffer();

	// Move-assign
	GPUBuffer bufB(*m_device,
	               PhysicalDevice(),
	               *m_queue,
	               m_graphicsQueueFamily,
	               32,  // different size
	               vk::BufferUsageFlagBits::eStorageBuffer);

	bufB = std::move(bufA);

	EXPECT_EQ(bufB.size(), kSize);
	EXPECT_EQ(bufB.buffer(), origHandle);
}

// ===========================================================================
// buffer() accessor test
// ===========================================================================

TEST_F(BufferTest, BufferAccessor_ReturnsValidHandle)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	constexpr vk::DeviceSize kSize = 16;

	GPUBuffer buf(*m_device,
	              PhysicalDevice(),
	              *m_queue,
	              m_graphicsQueueFamily,
	              kSize,
	              vk::BufferUsageFlagBits::eUniformBuffer);

	EXPECT_NE(buf.buffer(), vk::Buffer{});
	EXPECT_EQ(buf.size(), kSize);
}

// ===========================================================================
// External storage views
// ===========================================================================

namespace {

struct ExportableDeviceContext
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

	std::unique_ptr<vk::raii::Device> device;
	std::unique_ptr<SharedQueue> bufferQueue;
	vk::ExternalMemoryHandleTypeFlagBits handleType{};
};

} // anonymous namespace

TEST_F(BufferTest, VulkanInteropPlanReportsConsistentStorageCapability)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	const bridge::VulkanInteropPlan plan = bridge::QueryVulkanInterop(
		static_cast<VkPhysicalDevice>(*PhysicalDevice()));
	if (plan.storageBufferExternalMemory)
		EXPECT_TRUE(plan.externalMemory);
	if (!plan.externalMemory)
	{
		EXPECT_EQ(plan.backend, bridge::Backend::CPU);
		EXPECT_TRUE(plan.deviceExtensions.empty());
		EXPECT_EQ(plan.externalHandleType,
		          static_cast<VkExternalMemoryHandleTypeFlagBits>(0));
		return;
	}
	EXPECT_EQ(plan.backend, bridge::Backend::CUDA);
	EXPECT_FALSE(plan.deviceExtensions.empty());
	EXPECT_NE(plan.externalHandleType,
	          static_cast<VkExternalMemoryHandleTypeFlagBits>(0));
}

TEST_F(BufferTest, CPUBuffer_HostVisibleStorageExposesHostPointerView)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	constexpr vk::DeviceSize kSize = 256;
	CPUBuffer buf(*m_device, PhysicalDevice(), kSize,
	              vk::BufferUsageFlagBits::eStorageBuffer |
	                  vk::BufferUsageFlagBits::eTransferSrc |
	                  vk::BufferUsageFlagBits::eTransferDst,
	              "HostStorage");
	const auto view = buf.ExternalMemory();
	ASSERT_TRUE(view.has_value());
	EXPECT_EQ(view->kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_EQ(view->nativeHandle,
	          static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(buf.Data())));
	EXPECT_EQ(view->nativeHandle,
	          static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(buf.Map())));
	EXPECT_GE(view->allocationSize, static_cast<std::uint64_t>(kSize));

	const std::uint64_t generation = buf.ExternalGeneration();
	EXPECT_NE(generation, 0u);
	buf.Write(nullptr, 0);
	EXPECT_EQ(buf.ExternalGeneration(), generation);
	EXPECT_EQ(buf.ExternalMemory()->nativeHandle, view->nativeHandle);

	CPUBuffer recreated(*m_device, PhysicalDevice(), kSize,
	                    vk::BufferUsageFlagBits::eStorageBuffer, "HostStorage2");
	EXPECT_NE(recreated.ExternalGeneration(), generation);
}

TEST_F(BufferTest, GPUBuffer_DeviceLocalHasNoExternalView)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	GPUBuffer buf(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily, 64,
	              vk::BufferUsageFlagBits::eStorageBuffer, "LocalStorage");
	EXPECT_FALSE(buf.ExternalMemory().has_value());
	EXPECT_EQ(buf.ExternalGeneration(), 0u);
}

TEST_F(BufferTest, ExportableGPUBuffer_ExposesOpaqueHandleAndGeneration)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	ExportableDeviceContext context;
	if (!context.Create(PhysicalDevice(), m_graphicsQueueFamily))
	{
		GTEST_SKIP() << "Vulkan storage-buffer external-memory export is unsupported.";
	}

	constexpr vk::DeviceSize kSize = 256;
	const vk::BufferUsageFlags usage = vk::BufferUsageFlags(
		vk::BufferUsageFlagBits::eStorageBuffer) |
		vk::BufferUsageFlagBits::eTransferSrc |
		vk::BufferUsageFlagBits::eTransferDst;
	GPUBuffer buf(*context.device, PhysicalDevice(), *context.bufferQueue,
	              m_graphicsQueueFamily, kSize, usage, "ExportStorage",
	              context.handleType);
	const auto view = buf.ExternalMemory();
	ASSERT_TRUE(view.has_value());
	EXPECT_EQ(view->kind, bridge::ExternalMemoryKind::OpaqueHandle);
	EXPECT_NE(view->nativeHandle, 0u);
	EXPECT_GE(view->allocationSize, static_cast<std::uint64_t>(kSize));

	const std::uint64_t generation = buf.ExternalGeneration();
	EXPECT_NE(generation, 0u);
	EXPECT_EQ(buf.ExternalMemory()->nativeHandle, view->nativeHandle);
	EXPECT_EQ(buf.ExternalGeneration(), generation);

	GPUBuffer recreation(*context.device, PhysicalDevice(), *context.bufferQueue,
	                     m_graphicsQueueFamily, kSize, usage, "ExportStorage2",
	                     context.handleType);
	EXPECT_NE(recreation.ExternalGeneration(), generation);
	ASSERT_TRUE(recreation.ExternalMemory().has_value());
	EXPECT_EQ(recreation.ExternalMemory()->kind, bridge::ExternalMemoryKind::OpaqueHandle);
}

TEST_F(BufferTest, ExportableInteropBuffer_AcceptsUsageAndExposesView)
{
	if (!m_hasVulkan)
	{
		GTEST_SKIP() << "No Vulkan-capable GPU found.";
	}

	ExportableDeviceContext context;
	if (!context.Create(PhysicalDevice(), m_graphicsQueueFamily))
	{
		GTEST_SKIP() << "Vulkan storage-buffer external-memory export is unsupported.";
	}

	constexpr vk::DeviceSize kSize = 128;
	InteropBuffer buf(*context.device, PhysicalDevice(), kSize, context.handleType,
	                  "InteropStorage",
	                  vk::BufferUsageFlagBits::eStorageBuffer |
	                      vk::BufferUsageFlagBits::eTransferSrc |
	                      vk::BufferUsageFlagBits::eTransferDst);
	EXPECT_EQ(buf.GetDescriptorInfo().range, kSize);
	EXPECT_GE(buf.AllocationSize(), kSize);
	const auto view = buf.ExternalMemory();
	ASSERT_TRUE(view.has_value());
	EXPECT_EQ(view->kind, bridge::ExternalMemoryKind::OpaqueHandle);
	EXPECT_NE(view->nativeHandle, 0u);
	EXPECT_EQ(buf.ExportHandle(), view->nativeHandle);
	EXPECT_GE(view->allocationSize, static_cast<std::uint64_t>(kSize));
	const std::uint64_t generation = buf.ExternalGeneration();
	EXPECT_NE(generation, 0u);

	InteropBuffer recreation(*context.device, PhysicalDevice(), kSize, context.handleType,
	                         "InteropStorage2");
	EXPECT_NE(recreation.ExternalGeneration(), generation);
	ASSERT_TRUE(recreation.ExternalMemory().has_value());
	EXPECT_EQ(recreation.ExternalMemory()->kind, bridge::ExternalMemoryKind::OpaqueHandle);
}
