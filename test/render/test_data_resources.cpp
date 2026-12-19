/**
 * @file test_data_resources.cpp
 * @brief Data-node provider resolution and pre-resolved descriptor writes.
 */

#include <gtest/gtest.h>

#include "shared/TestVulkanShared.hpp"

#include "render/DescriptorManager.hpp"
#include "render/Image.hpp"
#include "render/RenderCache.hpp"
#include "render/Texture.hpp"
#include "render/buffers/Buffer.hpp"
#include "render/buffers/GPUBuffer.hpp"
#include "render/passes/Pass.hpp"
#include "render/render_graph/DataResources.hpp"
#include "render/render_graph/PassBindings.hpp"
#include "render/render_graph/PassResources.hpp"
#include "render/render_graph/RenderGraph.hpp"
#include "render/resources/EnvironmentGPU.hpp"
#include "render/resources/LightingCache.hpp"
#include "render_api/RenderContext.hpp"
#include "render_api/RenderFrameSnapshot.hpp"
#include "asset/data/render_graph/CPUPorts.hpp"
#include "asset/data/render_graph/DataKinds.hpp"
#include "neurus_bridge/VulkanInterop.hpp"

#include <glm/glm.hpp>

#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace neurus;

namespace {

vk::SamplerCreateInfo TestSamplerInfo()
{
	return vk::SamplerCreateInfo(
		{},
		vk::Filter::eLinear,
		vk::Filter::eLinear,
		vk::SamplerMipmapMode::eNearest,
		vk::SamplerAddressMode::eClampToEdge,
		vk::SamplerAddressMode::eClampToEdge,
		vk::SamplerAddressMode::eClampToEdge,
		0.0f,
		VK_FALSE,
		0.0f,
		VK_FALSE,
		vk::CompareOp::eNever,
		0.0f,
		0.0f,
		vk::BorderColor::eFloatOpaqueBlack,
		VK_FALSE);
}

Texture MakeCubeTexture(const vk::raii::Device& device,
                        const vk::raii::PhysicalDevice& physicalDevice,
                        const char* debugName)
{
	auto image = std::make_unique<Image>(
		device, physicalDevice,
		vk::Extent2D{1, 1},
		vk::Format::eR8G8B8A8Unorm,
		vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
		1, Image::ImageType::eCube, debugName);
	return Texture::FromImage(std::move(image),
	                          vk::raii::Sampler(device, TestSamplerInfo()));
}

class DataImageBindingPass : public Pass
{
public:
	DataImageBindingPass(DescriptorSetLayout& layout, DescriptorPool& pool,
	                     vk::Sampler passSampler)
		: m_passSampler(passSampler)
	{
		auto sets = pool.Allocate(layout, 1);
		if (!sets.empty())
			m_set = std::make_unique<DescriptorSet>(std::move(sets.front()));
	}

	DescriptorSet* GraphDescriptorSet(uint32_t) override { return m_set.get(); }

	vk::Sampler GraphSampler() const override
	{
		++m_samplerCalls;
		return m_passSampler;
	}

	mutable int m_samplerCalls = 0;

private:
	std::unique_ptr<DescriptorSet> m_set;
	vk::Sampler m_passSampler{};
};

class CapturePass : public Pass
{
public:
	PassStats Record(vk::CommandBuffer, const PassFrame& frame) override
	{
		recorded = true;
		image = frame.resources.Input("U_Irradiance");
		if (const auto* descriptor = frame.resources.InputImageDescriptor("U_Irradiance"))
		{
			hasImageDescriptor = true;
			dataSampler = descriptor->info.sampler;
			dataView = descriptor->info.imageView;
		}
		if (const auto* buffer = frame.resources.InputBuffer("LightBuffer"))
		{
			hasBuffer = true;
			bufferInfo = *buffer;
		}
		bufferResource = frame.resources.InputBufferResource("LightBuffer");
		const auto externalView =
			frame.resources.InputBufferExternalView("LightBuffer");
		hasExternalView = externalView.has_value();
		if (externalView)
			externalBufferView = *externalView;
		externalGeneration =
			frame.resources.InputBufferExternalGeneration("LightBuffer");
		return {};
	}

	bool recorded = false;
	Image* image = nullptr;
	bool hasImageDescriptor = false;
	vk::Sampler dataSampler{};
	vk::ImageView dataView{};
	bool hasBuffer = false;
	vk::DescriptorBufferInfo bufferInfo{};
	const Buffer* bufferResource = nullptr;
	bool hasExternalView = false;
	bridge::ExternalMemoryView externalBufferView{};
	std::uint64_t externalGeneration = 0;
};

class DataResourcesTest : public VulkanTestShared
{
protected:
	void SetUp() override
	{
		VulkanTestShared::SetUp();
		if (!HasVulkan())
			return;
		m_cache = std::make_unique<RenderCache>(*m_device, PhysicalDevice());
	}

	void TearDown() override
	{
		m_cache.reset();
		VulkanTestShared::TearDown();
	}

	std::unique_ptr<RenderCache> m_cache;
};

} // anonymous namespace

TEST(DataResources, DeclaresProviderOutputTypes)
{
	const auto expectOutput = [](const char* kind, const char* port, const char* type)
	{
		const auto* info = FindDataKind(kind);
		ASSERT_NE(info, nullptr) << kind;
		const auto* output = info->ports.Find(port, PortDirection::Output);
		ASSERT_NE(output, nullptr) << kind << "." << port;
		EXPECT_EQ(output->type, type);
	};

	expectOutput("Environment", "irradiance", "samplerCube");
	expectOutput("Environment", "prefiltered", "samplerCube");
	expectOutput("AreaLightLUT", "ltc1", "sampler2D");
	expectOutput("AreaLightLUT", "ltc2", "sampler2D");
	expectOutput("LightingData", "pointLights", "StorageBuffer");
	expectOutput("LightingData", "sunLights", "StorageBuffer");
	expectOutput("LightingData", "spotLights", "StorageBuffer");
	expectOutput("LightingData", "areaLights", "StorageBuffer");

	const auto* camera = FindDataKind("Camera");
	ASSERT_NE(camera, nullptr);
	ASSERT_EQ(camera->ports.Outputs().size(), 1u);
	EXPECT_EQ(camera->ports.Outputs()[0].name, "camera");
	EXPECT_EQ(camera->ports.Outputs()[0].type, "CameraUBO");
}

TEST(DataResources, BufferPortTypesMapToDescriptors)
{
	EXPECT_TRUE(IsBufferPortType("CameraUBO"));
	EXPECT_TRUE(IsBufferPortType("UniformBuffer"));
	EXPECT_TRUE(IsBufferPortType("StorageBuffer"));
	EXPECT_FALSE(IsBufferPortType("sampler2D"));
	EXPECT_FALSE(IsBufferPortType("logical"));

	EXPECT_EQ(BufferPortDescriptorFor("UniformBuffer"), BufferPortDescriptor::UniformBuffer);
	EXPECT_EQ(BufferPortDescriptorFor("StorageBuffer"), BufferPortDescriptor::StorageBuffer);
	EXPECT_FALSE(BufferPortDescriptorFor("sampler2D").has_value());

	const auto uniform = BufferPortDescriptorTypeOf("UniformBuffer");
	ASSERT_TRUE(uniform.has_value());
	EXPECT_EQ(*uniform, vk::DescriptorType::eUniformBuffer);
	const auto storage = BufferPortDescriptorTypeOf("StorageBuffer");
	ASSERT_TRUE(storage.has_value());
	EXPECT_EQ(*storage, vk::DescriptorType::eStorageBuffer);
	EXPECT_FALSE(BufferPortDescriptorTypeOf("sampler2D").has_value());
}

TEST_F(DataResourcesTest, CameraResolvesUniformBufferDescriptor)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	RenderContext ctx;
	const RenderGraph::DataBody body{"Camera"};
	EXPECT_FALSE(body.ResolveOutput("camera", *m_cache, ctx).valid());

	m_cache->UpdateCamera(glm::mat4(1.0f), glm::mat4(1.0f));
	const DataOutputResolution resolved = body.ResolveOutput("camera", *m_cache, ctx);
	ASSERT_TRUE(resolved.valid());
	EXPECT_TRUE(resolved.IsBuffer());
	EXPECT_FALSE(resolved.IsImage());
	EXPECT_EQ(resolved.descriptorType, vk::DescriptorType::eUniformBuffer);
	const vk::DescriptorBufferInfo expected = m_cache->GetCameraGPU().GetDescriptorInfo();
	EXPECT_EQ(resolved.buffer.buffer, expected.buffer);
	EXPECT_EQ(resolved.buffer.offset, expected.offset);
	EXPECT_EQ(resolved.buffer.range, expected.range);
	EXPECT_EQ(resolved.trackedBuffer, nullptr);
	EXPECT_EQ(resolved.trackedImage, nullptr);
}

TEST_F(DataResourcesTest, EnvironmentFallsBackToRenderCacheCube)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	RenderContext ctx;
	const RenderGraph::DataBody body{"Environment"};
	Texture& fallback = m_cache->GetFallbackEnvironmentCube();
	for (const char* port : {"irradiance", "prefiltered"})
	{
		SCOPED_TRACE(port);
		const DataOutputResolution resolved = body.ResolveOutput(port, *m_cache, ctx);
		ASSERT_TRUE(resolved.valid());
		EXPECT_TRUE(resolved.IsImage());
		EXPECT_FALSE(resolved.IsBuffer());
		EXPECT_EQ(resolved.descriptorType, vk::DescriptorType::eCombinedImageSampler);
		EXPECT_EQ(resolved.image.imageLayout, vk::ImageLayout::eShaderReadOnlyOptimal);
		EXPECT_EQ(static_cast<VkSampler>(resolved.image.sampler),
		          static_cast<VkSampler>(*fallback.GetSampler()));
		EXPECT_EQ(static_cast<VkImageView>(resolved.image.imageView),
		          static_cast<VkImageView>(*fallback.GetImage()->ImageViewHandle()));
		EXPECT_EQ(resolved.trackedImage, fallback.GetImage());
		EXPECT_EQ(resolved.trackedImage->State(), ImageState::Undefined);
		EXPECT_EQ(resolved.trackedBuffer, nullptr);
	}
}

TEST_F(DataResourcesTest, EnvironmentResolvesSnapshotTextures)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	EnvironmentGPU environment;
	environment.diffuseTexture = std::make_unique<Texture>(
		MakeCubeTexture(*m_device, PhysicalDevice(), "TestIrradiance"));
	environment.specularTexture = std::make_unique<Texture>(
		MakeCubeTexture(*m_device, PhysicalDevice(), "TestPrefiltered"));
	constexpr int kEnvironmentId = 23;
	m_cache->UseEnvironmentGPU(kEnvironmentId, std::move(environment));

	RenderFrameSnapshot snapshot;
	snapshot.hasEnvironment = true;
	snapshot.environmentId = kEnvironmentId;
	RenderContext ctx;
	ctx.snapshot = &snapshot;

	const EnvironmentGPU* cached = m_cache->GetEnvironmentGPU(kEnvironmentId);
	ASSERT_NE(cached, nullptr);
	const RenderGraph::DataBody body{"Environment"};

	const DataOutputResolution irradiance = body.ResolveOutput("irradiance", *m_cache, ctx);
	ASSERT_TRUE(irradiance.valid());
	EXPECT_EQ(irradiance.trackedImage, cached->diffuseTexture->GetImage());
	EXPECT_EQ(static_cast<VkSampler>(irradiance.image.sampler),
	          static_cast<VkSampler>(*cached->diffuseTexture->GetSampler()));

	const DataOutputResolution prefiltered = body.ResolveOutput("prefiltered", *m_cache, ctx);
	ASSERT_TRUE(prefiltered.valid());
	EXPECT_EQ(prefiltered.trackedImage, cached->specularTexture->GetImage());
	EXPECT_EQ(static_cast<VkSampler>(prefiltered.image.sampler),
	          static_cast<VkSampler>(*cached->specularTexture->GetSampler()));
}

TEST_F(DataResourcesTest, AreaLightLutResolvesCacheTablesOrInvalid)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	RenderContext ctx;
	const RenderGraph::DataBody body{"AreaLightLUT"};
	EXPECT_FALSE(body.ResolveOutput("ltc1", *m_cache, ctx).valid());
	EXPECT_FALSE(body.ResolveOutput("ltc2", *m_cache, ctx).valid());

	auto lightingCache = std::make_unique<LightingCache>(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
	LightingCache* lighting = lightingCache.get();
	m_cache->SetLightingCache(std::move(lightingCache));

	const DataOutputResolution ltc1 = body.ResolveOutput("ltc1", *m_cache, ctx);
	ASSERT_TRUE(ltc1.valid());
	EXPECT_TRUE(ltc1.IsImage());
	EXPECT_EQ(ltc1.descriptorType, vk::DescriptorType::eCombinedImageSampler);
	EXPECT_EQ(ltc1.image.imageLayout, vk::ImageLayout::eShaderReadOnlyOptimal);
	EXPECT_EQ(ltc1.trackedImage, lighting->GetLTC(1).GetImage());
	EXPECT_EQ(static_cast<VkSampler>(ltc1.image.sampler),
	          static_cast<VkSampler>(*lighting->GetLTC(1).GetSampler()));

	const DataOutputResolution ltc2 = body.ResolveOutput("ltc2", *m_cache, ctx);
	ASSERT_TRUE(ltc2.valid());
	EXPECT_EQ(ltc2.trackedImage, lighting->GetLTC(2).GetImage());
	EXPECT_EQ(static_cast<VkSampler>(ltc2.image.sampler),
	          static_cast<VkSampler>(*lighting->GetLTC(2).GetSampler()));
}

TEST_F(DataResourcesTest, LightingDataResolvesStorageBuffers)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	RenderContext ctx;
	const RenderGraph::DataBody body{"LightingData"};
	EXPECT_FALSE(body.ResolveOutput("pointLights", *m_cache, ctx).valid());

	auto lightingCache = std::make_unique<LightingCache>(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
	LightingCache* lighting = lightingCache.get();
	m_cache->SetLightingCache(std::move(lightingCache));

	const std::vector<PointLightStruct> lights(1);
	lighting->UpdatePointLights(lights);
	const GPUBuffer* pointSSBO = lighting->GetPointLightSSBO();
	ASSERT_NE(pointSSBO, nullptr);
	EXPECT_EQ(pointSSBO->State(), BufferState::TransferDst);

	const DataOutputResolution resolved = body.ResolveOutput("pointLights", *m_cache, ctx);
	ASSERT_TRUE(resolved.valid());
	EXPECT_TRUE(resolved.IsBuffer());
	EXPECT_FALSE(resolved.IsImage());
	EXPECT_EQ(resolved.descriptorType, vk::DescriptorType::eStorageBuffer);
	EXPECT_EQ(resolved.buffer.buffer, pointSSBO->buffer());
	EXPECT_EQ(resolved.trackedBuffer, static_cast<const Buffer*>(pointSSBO));
	EXPECT_EQ(resolved.trackedImage, nullptr);
	EXPECT_FALSE(body.ResolveOutput("sunLights", *m_cache, ctx).valid());
}

TEST_F(DataResourcesTest, DataImageDescriptorIsWrittenWithoutPassSampler)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	Image providerImage(*m_device, PhysicalDevice(), vk::Extent2D{1, 1},
	                    vk::Format::eR8G8B8A8Unorm,
	                    vk::ImageUsageFlagBits::eSampled
	                        | vk::ImageUsageFlagBits::eTransferDst,
	                    1, Image::ImageType::e2D, "DataProviderImage");
	vk::raii::Sampler providerSampler(*m_device, TestSamplerInfo());
	vk::raii::Sampler passSampler(*m_device, TestSamplerInfo());

	DescriptorSetLayout layout = BuildLayout()
		.AddBinding(8, vk::DescriptorType::eCombinedImageSampler,
		            vk::ShaderStageFlagBits::eFragment)
		.Build(*m_device);
	const std::vector<const DescriptorSetLayout*> layouts = {&layout};
	DescriptorPool pool(*m_device, 1, DescriptorPool::CalculatePoolSizes(layouts, 1));
	DataImageBindingPass pass(layout, pool, *passSampler);

	PassResources resources;
	const vk::DescriptorImageInfo providerInfo(
		*providerSampler, *providerImage.ImageViewHandle(),
		vk::ImageLayout::eShaderReadOnlyOptimal);
	resources.SetInputImageDescriptor("U_Irradiance", providerInfo,
	                                  vk::DescriptorType::eCombinedImageSampler);
	// Also supply an ordinary input image: if the provider descriptor lookup
	// regresses, WritePassBindings falls into the pass-sampler path instead of
	// skipping the binding, so the zero-call assertion catches it.
	resources.SetInput("U_Irradiance", &providerImage);
	const DataInputImageDescriptor* stored = resources.InputImageDescriptor("U_Irradiance");
	ASSERT_NE(stored, nullptr);
	EXPECT_EQ(static_cast<VkSampler>(stored->info.sampler),
	          static_cast<VkSampler>(*providerSampler));
	EXPECT_EQ(static_cast<VkImageView>(stored->info.imageView),
	          static_cast<VkImageView>(*providerImage.ImageViewHandle()));
	EXPECT_EQ(stored->type, vk::DescriptorType::eCombinedImageSampler);

	const std::vector<GraphImageBinding> bindings = {{
		"U_Irradiance", PortDirection::Input, 8,
		vk::DescriptorType::eCombinedImageSampler,
		vk::ImageLayout::eShaderReadOnlyOptimal,
	}};
	RenderContext ctx;
	ctx.frameIndex = 0;
	WritePassBindings(pass, *m_cache, ctx, resources, bindings);

	EXPECT_EQ(pass.m_samplerCalls, 0);
}

TEST_F(DataResourcesTest, GraphExecuteResolvesEnvironmentDataNodeAndFallback)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	CPUPorts inputs;
	inputs.ports = {{"U_Irradiance", PortDirection::Input, "samplerCube", 8, 0}};
	CapturePass pass;
	RenderGraph graph;
	auto* data = graph.AddDataSource("Environment", "env");
	auto* node = graph.AddPass(&pass, inputs, {}, "capture");
	ASSERT_TRUE(graph.Connect(data, "irradiance", node, "U_Irradiance"));
	ASSERT_NO_THROW(graph.Compile());

	RenderContext ctx;
	GPUProfiler profiler;
	FrameProfile profile;
	auto& cmd = BeginCmd();
	graph.Execute(*cmd, *m_cache, ctx, profiler, profile);
	EndSubmitWait(cmd);

	Texture& fallback = m_cache->GetFallbackEnvironmentCube();
	EXPECT_TRUE(pass.recorded);
	EXPECT_EQ(pass.image, fallback.GetImage());
	EXPECT_TRUE(pass.hasImageDescriptor);
	EXPECT_EQ(static_cast<VkSampler>(pass.dataSampler),
	          static_cast<VkSampler>(*fallback.GetSampler()));
	EXPECT_EQ(static_cast<VkImageView>(pass.dataView),
	          static_cast<VkImageView>(*fallback.GetImage()->ImageViewHandle()));
}

TEST_F(DataResourcesTest, GraphExecuteResolvesLightingDataStorageBuffer)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto lightingCache = std::make_unique<LightingCache>(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
	LightingCache* lighting = lightingCache.get();
	m_cache->SetLightingCache(std::move(lightingCache));
	const std::vector<PointLightStruct> lights(1);
	lighting->UpdatePointLights(lights);
	const GPUBuffer* pointSSBO = lighting->GetPointLightSSBO();
	ASSERT_NE(pointSSBO, nullptr);
	EXPECT_EQ(pointSSBO->State(), BufferState::TransferDst);

	CPUPorts inputs;
	inputs.ports = {{"LightBuffer", PortDirection::Input, "StorageBuffer", 5, 0}};
	CapturePass pass;
	RenderGraph graph;
	auto* data = graph.AddDataSource("LightingData", "lights");
	auto* node = graph.AddPass(&pass, inputs, {}, "capture");
	ASSERT_TRUE(graph.Connect(data, "pointLights", node, "LightBuffer"));
	ASSERT_NO_THROW(graph.Compile());

	RenderContext ctx;
	GPUProfiler profiler;
	FrameProfile profile;
	auto& cmd = BeginCmd();
	graph.Execute(*cmd, *m_cache, ctx, profiler, profile);
	EndSubmitWait(cmd);

	EXPECT_TRUE(pass.recorded);
	EXPECT_TRUE(pass.hasBuffer);
	EXPECT_EQ(pass.bufferInfo.buffer, pointSSBO->buffer());
	EXPECT_EQ(pass.bufferResource, static_cast<const Buffer*>(pointSSBO));
	EXPECT_FALSE(pass.hasExternalView);
	EXPECT_EQ(pass.externalGeneration, 0u);
	EXPECT_EQ(pointSSBO->State(), BufferState::ShaderRead);
	const GraphBarrierPlan& plan = graph.LastBarrierPlan();
	ASSERT_EQ(plan.nodes.size(), 1u);
	ASSERT_EQ(plan.nodes[0].passBefore.buffers.size(), 1u);
	EXPECT_EQ(plan.nodes[0].passBefore.buffers[0].buffer, static_cast<const Buffer*>(pointSSBO));
	EXPECT_EQ(plan.nodes[0].passBefore.buffers[0].before, BufferState::TransferDst);
	EXPECT_EQ(plan.nodes[0].passBefore.buffers[0].after, BufferState::ShaderRead);
}

TEST_F(DataResourcesTest, GraphExecuteRetainsLightingDataExternalViewAndGeneration)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto lightingCache = std::make_unique<LightingCache>(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
	LightingCache* lighting = lightingCache.get();
	m_cache->SetLightingCache(std::move(lightingCache));
	m_cache->SetLightingStorageMode(StorageBufferMode::HostVisibleExternal);
	const std::vector<PointLightStruct> lights(1);
	lighting->UpdatePointLights(lights);
	const Buffer* pointBuffer = lighting->GetPointLightBuffer();
	ASSERT_NE(pointBuffer, nullptr);
	const auto expectedView = pointBuffer->ExternalMemory();
	ASSERT_TRUE(expectedView.has_value());
	const std::uint64_t expectedGeneration = pointBuffer->ExternalGeneration();
	ASSERT_NE(expectedGeneration, 0u);

	CPUPorts inputs;
	inputs.ports = {{"LightBuffer", PortDirection::Input, "StorageBuffer", 5, 0}};
	CapturePass pass;
	RenderGraph graph;
	auto* data = graph.AddDataSource("LightingData", "lights");
	auto* node = graph.AddPass(&pass, inputs, {}, "capture");
	ASSERT_TRUE(graph.Connect(data, "pointLights", node, "LightBuffer"));
	ASSERT_NO_THROW(graph.Compile());

	RenderContext ctx;
	GPUProfiler profiler;
	FrameProfile profile;
	auto& cmd = BeginCmd();
	graph.Execute(*cmd, *m_cache, ctx, profiler, profile);
	EndSubmitWait(cmd);

	ASSERT_TRUE(pass.recorded);
	EXPECT_EQ(pass.bufferResource, pointBuffer);
	EXPECT_TRUE(pass.hasExternalView);
	EXPECT_EQ(pass.externalBufferView.kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_EQ(pass.externalBufferView.nativeHandle, expectedView->nativeHandle);
	EXPECT_EQ(pass.externalBufferView.allocationSize, expectedView->allocationSize);
	EXPECT_EQ(pass.externalGeneration, expectedGeneration);
}

TEST_F(DataResourcesTest, GraphExecuteRejectsUnavailableDataOutput)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	CPUPorts inputs;
	inputs.ports = {{"U_LTC1", PortDirection::Input, "sampler2D", 13, 0}};
	CapturePass pass;
	RenderGraph graph;
	auto* data = graph.AddDataSource("AreaLightLUT", "lut");
	auto* node = graph.AddPass(&pass, inputs, {}, "capture");
	ASSERT_TRUE(graph.Connect(data, "ltc1", node, "U_LTC1"));
	ASSERT_NO_THROW(graph.Compile());

	RenderContext ctx;
	GPUProfiler profiler;
	FrameProfile profile;
	bool threw = false;
	std::string message;
	auto& cmd = BeginCmd();
	try
	{
		graph.Execute(*cmd, *m_cache, ctx, profiler, profile);
	}
	catch (const std::runtime_error& error)
	{
		threw = true;
		message = error.what();
	}
	EndSubmitWait(cmd);
	EXPECT_TRUE(threw) << "expected unavailable data output to throw";
	if (threw)
		EXPECT_NE(message.find("data output 'lut.ltc1' is unavailable"),
		          std::string::npos) << message;
}

// ===========================================================================
// LightingData tracked buffers and external views
// ===========================================================================

TEST_F(DataResourcesTest, LightingDataResolvesTrackedBufferViewsAcrossModes)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto lightingCache = std::make_unique<LightingCache>(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
	LightingCache* lighting = lightingCache.get();
	m_cache->SetLightingCache(std::move(lightingCache));

	std::vector<PointLightStruct> points(4);
	points[0].power = 3.0f;
	points[0].radius = 4.0f;
	points[1].power = 7.0f;
	points[1].radius = 8.0f;
	points[2].power = 9.0f;
	points[2].radius = 10.0f;
	points[3].power = 13.0f;
	points[3].radius = 14.0f;
	lighting->UpdatePointLights(points);
	// Shrink the logical light count while retaining the 4-element capacity.
	points.resize(2);
	lighting->UpdatePointLights(points);
	EXPECT_EQ(lighting->GetPointLightCount(), 2u);
	EXPECT_EQ(lighting->GetPointLightCapacity(), 4u);
	PointLightStruct updated = points[1];
	updated.power = 11.0f;
	lighting->UpdatePointLight(updated, 1);

	RenderContext ctx;
	const RenderGraph::DataBody body{"LightingData"};
	const vk::DeviceSize logicalBytes = 2u * sizeof(PointLightStruct);
	const vk::DeviceSize capacityBytes = 4u * sizeof(PointLightStruct);

	DataOutputResolution resolved = body.ResolveOutput("pointLights", *m_cache, ctx);
	ASSERT_TRUE(resolved.valid());
	ASSERT_NE(resolved.trackedBuffer, nullptr);
	EXPECT_EQ(resolved.descriptorType, vk::DescriptorType::eStorageBuffer);
	EXPECT_EQ(resolved.buffer.range, logicalBytes);
	EXPECT_GE(resolved.trackedBuffer->size(), capacityBytes);
	EXPECT_FALSE(resolved.trackedBuffer->ExternalMemory().has_value());
	EXPECT_EQ(resolved.trackedBuffer->ExternalGeneration(), 0u);
	EXPECT_FALSE(resolved.externalBufferView.has_value());
	EXPECT_EQ(resolved.externalBufferGeneration, 0u);

	lighting->SetStorageMode(StorageBufferMode::HostVisibleExternal);
	EXPECT_EQ(lighting->StorageMode(), StorageBufferMode::HostVisibleExternal);
	resolved = body.ResolveOutput("pointLights", *m_cache, ctx);
	ASSERT_TRUE(resolved.valid());
	ASSERT_NE(resolved.trackedBuffer, nullptr);
	EXPECT_EQ(resolved.buffer.range, logicalBytes);
	EXPECT_GE(resolved.trackedBuffer->size(), capacityBytes);
	const auto hostView = resolved.trackedBuffer->ExternalMemory();
	ASSERT_TRUE(hostView.has_value());
	EXPECT_EQ(hostView->kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_NE(hostView->nativeHandle, 0u);
	EXPECT_GE(hostView->allocationSize, static_cast<std::uint64_t>(capacityBytes));
	const std::uint64_t hostGeneration = resolved.trackedBuffer->ExternalGeneration();
	EXPECT_NE(hostGeneration, 0u);
	EXPECT_EQ(resolved.externalBufferGeneration, hostGeneration);
	ASSERT_TRUE(resolved.externalBufferView.has_value());
	EXPECT_EQ(resolved.externalBufferView->nativeHandle, hostView->nativeHandle);
	EXPECT_EQ(resolved.externalBufferView->allocationSize, hostView->allocationSize);
	const auto* hostLights = reinterpret_cast<const PointLightStruct*>(
		static_cast<std::uintptr_t>(hostView->nativeHandle));
	ASSERT_NE(hostLights, nullptr);
	EXPECT_FLOAT_EQ(hostLights[0].power, 3.0f);
	EXPECT_FLOAT_EQ(hostLights[1].power, 11.0f);
	EXPECT_FLOAT_EQ(hostLights[1].radius, 8.0f);

	lighting->SetStorageMode(StorageBufferMode::DeviceLocal);
	resolved = body.ResolveOutput("pointLights", *m_cache, ctx);
	ASSERT_TRUE(resolved.valid());
	ASSERT_NE(resolved.trackedBuffer, nullptr);
	EXPECT_EQ(resolved.buffer.range, logicalBytes);
	EXPECT_GE(resolved.trackedBuffer->size(), capacityBytes);
	EXPECT_FALSE(resolved.trackedBuffer->ExternalMemory().has_value());
	EXPECT_EQ(resolved.trackedBuffer->ExternalGeneration(), 0u);
	EXPECT_FALSE(resolved.externalBufferView.has_value());
	EXPECT_EQ(resolved.externalBufferGeneration, 0u);
	EXPECT_EQ(lighting->GetPointLightCount(), 2u);

	// Zero logical lights while capacity is retained must resolve unavailable.
	lighting->UpdatePointLights({});
	EXPECT_EQ(lighting->GetPointLightCount(), 0u);
	EXPECT_EQ(lighting->GetPointLightCapacity(), 4u);
	const DataOutputResolution empty = body.ResolveOutput("pointLights", *m_cache, ctx);
	EXPECT_FALSE(empty.valid());
	EXPECT_EQ(empty.trackedBuffer, nullptr);
}

TEST_F(DataResourcesTest, EmptyLightingDataHasNoTrackedExternalBuffer)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto lightingCache = std::make_unique<LightingCache>(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
	LightingCache* lighting = lightingCache.get();
	m_cache->SetLightingCache(std::move(lightingCache));
	lighting->SetStorageMode(StorageBufferMode::HostVisibleExternal);

	RenderContext ctx;
	const RenderGraph::DataBody body{"LightingData"};
	EXPECT_FALSE(body.ResolveOutput("pointLights", *m_cache, ctx).valid());
	EXPECT_EQ(lighting->GetPointLightBuffer(), nullptr);
	EXPECT_EQ(lighting->GetPointLightCapacity(), 0u);

	lighting->UpdatePointLights({});
	EXPECT_EQ(lighting->GetPointLightBuffer(), nullptr);
	EXPECT_EQ(lighting->GetPointLightCapacity(), 0u);
	EXPECT_FALSE(body.ResolveOutput("pointLights", *m_cache, ctx).valid());

	lighting->SetStorageMode(StorageBufferMode::DeviceLocal);
	EXPECT_EQ(lighting->GetPointLightBuffer(), nullptr);
	EXPECT_FALSE(body.ResolveOutput("pointLights", *m_cache, ctx).valid());
}

namespace {

struct ExportableDataDevice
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
		queue = std::make_unique<SharedQueue>(
			*device, device->getQueue(queueFamily, 0), queueFamily);
		handleType = static_cast<vk::ExternalMemoryHandleTypeFlagBits>(plan.externalHandleType);
		return true;
	}

	std::unique_ptr<vk::raii::Device> device;
	std::unique_ptr<SharedQueue> queue;
	vk::ExternalMemoryHandleTypeFlagBits handleType{};
};

} // anonymous namespace

TEST_F(DataResourcesTest, LightingDataDeviceExportableResolvesOpaqueHandleView)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	ExportableDataDevice exportDevice;
	if (!exportDevice.Create(PhysicalDevice(), m_graphicsQueueFamily))
		GTEST_SKIP() << "Vulkan storage-buffer external-memory export is unsupported.";

	auto cache = std::make_unique<RenderCache>(
		*exportDevice.device, PhysicalDevice(), std::shared_ptr<const BuiltInRenderData>{},
		exportDevice.handleType);
	auto lightingCache = std::make_unique<LightingCache>(
		*exportDevice.device, PhysicalDevice(), *exportDevice.queue, m_graphicsQueueFamily);
	LightingCache* lighting = lightingCache.get();
	cache->SetLightingCache(std::move(lightingCache));

	std::vector<SunLightStruct> suns(2);
	suns[0].power = 5.0f;
	suns[1].power = 9.0f;
	lighting->UpdateSunLights(suns);
	cache->SetLightingStorageMode(StorageBufferMode::DeviceExportable);
	EXPECT_EQ(lighting->StorageMode(), StorageBufferMode::DeviceExportable);

	RenderContext ctx;
	const RenderGraph::DataBody body{"LightingData"};
	const DataOutputResolution resolved = body.ResolveOutput("sunLights", *cache, ctx);
	ASSERT_TRUE(resolved.valid());
	ASSERT_NE(resolved.trackedBuffer, nullptr);
	const vk::DeviceSize logicalBytes = 2u * sizeof(SunLightStruct);
	EXPECT_EQ(resolved.buffer.range, logicalBytes);
	const auto view = resolved.trackedBuffer->ExternalMemory();
	ASSERT_TRUE(view.has_value());
	EXPECT_EQ(view->kind, bridge::ExternalMemoryKind::OpaqueHandle);
	EXPECT_NE(view->nativeHandle, 0u);
	EXPECT_GE(view->allocationSize, static_cast<std::uint64_t>(logicalBytes));
	const std::uint64_t generation = resolved.trackedBuffer->ExternalGeneration();
	EXPECT_NE(generation, 0u);
	EXPECT_EQ(resolved.externalBufferGeneration, generation);
	ASSERT_TRUE(resolved.externalBufferView.has_value());
	EXPECT_EQ(resolved.externalBufferView->kind, bridge::ExternalMemoryKind::OpaqueHandle);
	EXPECT_EQ(resolved.externalBufferView->nativeHandle, view->nativeHandle);
	EXPECT_EQ(resolved.externalBufferView->allocationSize, view->allocationSize);
	EXPECT_EQ(lighting->GetSunLightCount(), 2u);
}
