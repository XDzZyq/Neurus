/**
 * @file TestVulkanShared.hpp
 * @brief Shared test fixture base class for GPU-dependent tests.
 *
 * Consolidates ~60 lines of duplicated Vulkan bootstrap (Instance → PhysicalDevice
 * → Device → SharedQueue → CommandPool → CommandBuffers) from 6 test files into
 * one reusable base class, plus common helpers (BeginCmd, EndSubmitWait, ResolveAssetPath).
 */

#pragma once

#include <gtest/gtest.h>

#include <vulkan/vulkan_raii.hpp>

#include "core/RenderConfig.hpp"
#include "editor/Editor.hpp"
#include "render/Barrier.hpp"
#include "render/RenderCache.hpp"
#include "render_api/RenderFrameSnapshot.hpp"
#include "render/SharedQueue.hpp"
#include "render/UploadManager.hpp"
#include "render/passes/GeometryPass.hpp"
#include "render/render_graph/RenderGraph.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/data/render_graph/PortSource.hpp"
#include "scene/Camera.hpp"
#include "render_api/RenderContext.hpp"
#include "render/render_graph/PassBindings.hpp"
#include "render/render_graph/PassResources.hpp"
#include "render/buffers/Buffer.hpp"
#include "scene/Scene.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "neurus_bridge/VulkanInterop.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <span>
#include <stdexcept>
#include <utility>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>

namespace neurus::test {

/**
 * @brief Builds the image bindings for one standalone pass in a test.
 *
 * Mirrors the graph's binding rules from the pass's declared ports, so a direct
 * pass test writes the same descriptors production writes.
 *
 * @param ports  Ports the pass declares.
 * @param pass   Pass whose SelfManagedBindings() applies.
 */
inline std::vector<neurus::GraphImageBinding> BuildTestImageBindings(
	const neurus::CPUPorts& ports, const neurus::Pass& pass)
{
	std::vector<neurus::GraphImageBinding> bindings;
	const auto selfManaged = pass.SelfManagedBindings();
	for (const auto& input : ports.Inputs())
		if (neurus::IsSamplerPortType(input.type))
			neurus::AppendImageBinding(bindings, input.name, input.direction, input.type,
			                           input.binding, selfManaged);
	for (const auto& output : ports.Outputs())
		neurus::AppendImageBinding(bindings, output.name, output.direction, output.type,
		                           output.binding, selfManaged);
	return bindings;
}

/**
 * @brief Optional secondary device with transfer-buffer external-memory export.
 *
 * Capability-gated: Create() returns false when the physical device lacks
 * transfer-buffer export, the platform handle type, synchronization2, or (when
 * requested) timeline semaphores. The created queue is dedicated to this
 * device and borrows it; destruction order is queue then device.
 */
struct ExportableDevice
{
	bool Create(const vk::raii::PhysicalDevice& physicalDevice,
	            const uint32_t queueFamily,
	            const bool requireTimelineSemaphore = false)
	{
		const neurus::bridge::VulkanInteropPlan plan =
			neurus::bridge::QueryVulkanInterop(
				static_cast<VkPhysicalDevice>(*physicalDevice));
		if (!plan.externalMemory || plan.externalHandleType == 0)
			return false;

		std::vector<std::string> extensionNames = plan.deviceExtensions;
		std::vector<const char*> extensions;
		extensions.reserve(extensionNames.size());
		for (const std::string& name : extensionNames)
			extensions.push_back(name.c_str());

		const auto syncFeatures = physicalDevice.getFeatures2<
			vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceSynchronization2Features>();
		if (!syncFeatures.get<vk::PhysicalDeviceSynchronization2Features>().synchronization2)
			return false;
		if (requireTimelineSemaphore)
		{
			const auto timelineFeatures = physicalDevice.getFeatures2<
				vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceTimelineSemaphoreFeatures>();
			if (!timelineFeatures.get<vk::PhysicalDeviceTimelineSemaphoreFeatures>().timelineSemaphore)
				return false;
		}

		// Mirror the feature set the shared fixture enables so a DeferredRenderer
		// built on this secondary device can create its graphics pipelines.
		const auto multiviewFeatures = physicalDevice.getFeatures2<
			vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceMultiviewFeatures>();
		if (!multiviewFeatures.get<vk::PhysicalDeviceMultiviewFeatures>().multiview)
			return false;
		const auto dynamicRenderingFeatures = physicalDevice.getFeatures2<
			vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceDynamicRenderingFeatures>();
		if (!dynamicRenderingFeatures.get<vk::PhysicalDeviceDynamicRenderingFeatures>().dynamicRendering)
			return false;
		const auto demoteFeatures = physicalDevice.getFeatures2<
			vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceShaderDemoteToHelperInvocationFeatures>();
		if (!demoteFeatures.get<vk::PhysicalDeviceShaderDemoteToHelperInvocationFeatures>()
		         .shaderDemoteToHelperInvocation)
			return false;
		const vk::PhysicalDeviceFeatures supported = physicalDevice.getFeatures();
		vk::PhysicalDeviceFeatures features;
		features.fillModeNonSolid = supported.fillModeNonSolid;
		features.largePoints = supported.largePoints;

		float priority = 1.0f;
		vk::DeviceQueueCreateInfo queueInfo({}, queueFamily, 1, &priority);
		vk::PhysicalDeviceDescriptorIndexingFeatures descriptorIndexing;
		descriptorIndexing.descriptorBindingPartiallyBound = VK_TRUE;
		vk::PhysicalDeviceTimelineSemaphoreFeatures timeline;
		timeline.timelineSemaphore = requireTimelineSemaphore ? VK_TRUE : VK_FALSE;
		descriptorIndexing.pNext = &timeline;
		vk::PhysicalDeviceSynchronization2Features sync2;
		sync2.synchronization2 = VK_TRUE;
		timeline.pNext = &sync2;
		vk::PhysicalDeviceShaderDemoteToHelperInvocationFeatures demote;
		demote.shaderDemoteToHelperInvocation = VK_TRUE;
		sync2.pNext = &demote;
		vk::PhysicalDeviceDynamicRenderingFeatures dynamicRendering;
		dynamicRendering.dynamicRendering = VK_TRUE;
		demote.pNext = &dynamicRendering;
		vk::PhysicalDeviceMultiviewFeatures multiview;
		multiview.multiview = VK_TRUE;
		dynamicRendering.pNext = &multiview;
		vk::DeviceCreateInfo createInfo;
		createInfo.queueCreateInfoCount = 1;
		createInfo.pQueueCreateInfos = &queueInfo;
		createInfo.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
		createInfo.ppEnabledExtensionNames = extensions.empty() ? nullptr : extensions.data();
		createInfo.pEnabledFeatures = &features;
		createInfo.pNext = &descriptorIndexing;
		try
		{
			device = std::make_unique<vk::raii::Device>(physicalDevice, createInfo);
			queue = std::make_unique<neurus::SharedQueue>(
				*device, device->getQueue(queueFamily, 0), queueFamily);
		}
		catch (...)
		{
			device.reset();
			queue.reset();
			return false;
		}
		return true;
	}

	template<typename T>
	std::vector<T> Readback(const vk::raii::PhysicalDevice& physicalDevice,
	                        const uint32_t queueFamily,
	                        const neurus::Buffer& buffer,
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
		queue->SubmitAndWait(vk::SubmitInfo({}, {}, *commands[0]));

		std::vector<T> result(elementCount);
		void* mapped = memory.mapMemory(0, byteSize);
		std::memcpy(result.data(), mapped, static_cast<std::size_t>(byteSize));
		memory.unmapMemory();
		return result;
	}

	std::unique_ptr<vk::raii::Device> device;
	std::unique_ptr<neurus::SharedQueue> queue;
};

} // namespace neurus::test

// ---------------------------------------------------------------------------
// Test vertex structure (matches BufferLayout: pos(3) + normal(3) + uv(2))
// ---------------------------------------------------------------------------

/**
 * @brief Simple vertex with position, normal, and UV coordinates.
 *
 * Layout: posX/Y/Z (3 float), nrmX/Y/Z (3 float), uvX/uvY (2 float) = 32 bytes.
 */
struct TestVertex
{
	float posX, posY, posZ;
	float nrmX, nrmY, nrmZ;
	float uvX,  uvY;
};

// ---------------------------------------------------------------------------
// Shared GPU test fixture — override SetUp/TearDown for non-standard setups
// ---------------------------------------------------------------------------

/**
 * @brief Base test fixture for GPU-dependent Neurus tests.
 *
 * SetUp creates:
 *   - vk::Instance (with surface + win32-surface extensions, debug-utils in Debug)
 *   - Enumerates PhysicalDevices, picks discrete GPU when available
 *   - Finds a graphics queue family
 *   - Creates a Device, then the SharedQueue wrapper around that family's queue
 *   - Creates CommandPool + CommandBuffers (one-shot, reset-capable)
 *
 * TearDown calls m_device->waitIdle().
 *
 * Inheriting test fixtures SHOULD call VulkanTestShared::SetUp() in their
 * own SetUp when they want the standard bootstrap, and
 * VulkanTestShared::TearDown() in their TearDown.
 */
class VulkanTestShared : public ::testing::Test
{
protected:
	void SetUp() override;
	void TearDown() override;

	// --- Vulkan availability ---
	bool HasVulkan() const { return m_hasVulkan; }

	// --- Physical device accessor (most common operation) ---
	vk::raii::PhysicalDevice& PhysicalDevice()
	{
		return m_physicalDevices[m_selectedPdIndex];
	}

	// --- Command buffer helpers ---
	vk::raii::CommandBuffer& BeginCmd();
	void EndSubmitWait(vk::raii::CommandBuffer& cmd);

	// --- Asset path resolution ---
	/**
	 * @brief Resolve an asset path relative to the project root.
	 *
	 * CTest runs from build/debug/Debug/ (MSVC) or build/debug/ (single-config).
	 * This tries multiple relative paths, falling back to the first candidate.
	 */
	static std::string ResolveAssetPath(const char* assetRelative);

	// --- Shared test helpers ---

	/**
	 * @brief Computes CameraUBOData from a Camera object.
	 */
	static neurus::CameraUBOData ComputeCameraUBO(neurus::Camera& cam);

	/**
	 * @brief Creates a default camera UBO (60° FOV, looking at origin from (0,0,2)).
	 * @param width  Render target width (for aspect ratio).
	 * @param height Render target height (for aspect ratio).
	 */
	neurus::CameraUBOData MakeTestCamera(uint32_t width, uint32_t height);

	/**
	 * @brief Creates a test Camera object with 60° FOV, positioned at (0,-2,0)
	 *        looking at origin. Ready to register via scene.UseCamera().
	 * @param width  Render target width (for aspect ratio).
	 * @param height Render target height (for aspect ratio).
	 * @return Non-null shared_ptr to a configured Camera.
	 */
	std::shared_ptr<neurus::Camera> CreateTestCamera(uint32_t width, uint32_t height);

	/**
	 * @brief Creates a test triangle in the XY plane facing +Z.
	 * @return Pair of (vertices, indices).
	 */
	static std::pair<std::vector<TestVertex>, std::vector<uint32_t>> TestTriangle();

	/**
	 * @brief Reads back HDRColor RGBA16F attachment into float array.
	 *
	 * Transitions HDRColor from GENERAL to TRANSFER_SRC_OPTIMAL, copies to
	 * a staging buffer, converts half-floats to floats.
	 *
	 * @param device       Logical device.
	 * @param pd           Physical device (for memory queries).
	 * @param queue        Graphics queue.
	 * @param qfi          Queue family index.
	 * @param am           Attachment manager containing HDRColor attachment.
	 * @param renderWidth  Render target width.
	 * @param renderHeight Render target height.
	 * @return Vector of RGBA float values (pixelCount * 4).
	 */
	static std::vector<float> ReadbackHdrOutput(
		const vk::raii::Device& device,
		const vk::raii::PhysicalDevice& pd,
		neurus::SharedQueue& queue,
		uint32_t qfi,
		neurus::RenderCache& am,
		uint32_t renderWidth,
		uint32_t renderHeight);

	// --- Shared utility helpers ---

	/**
	 * @brief Converts an IEEE 754 half-float (16-bit) to a 32-bit float.
	 */
	static float HalfToFloat(uint16_t half);

	/**
	 * @brief Find a memory type matching the given type bits and property flags.
	 * @param pd Physical device to query.
	 * @param typeBits Bitmask of allowed memory types.
	 * @param required Required memory property flags.
	 * @return Index of the first matching memory type.
	 * @throws std::runtime_error if no suitable memory type is found.
	 */
	static uint32_t FindMemoryType(const vk::raii::PhysicalDevice& pd,
	                               uint32_t typeBits,
	                               vk::MemoryPropertyFlags required)
	{
		auto memProps = pd.getMemoryProperties();
		for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
		{
			if ((typeBits & (1u << i)) &&
			    (memProps.memoryTypes[i].propertyFlags & required) == required)
			{
				return i;
			}
		}
		throw std::runtime_error("No suitable memory type found");
	}

	/**
	 * @brief Transition G-Buffer attachments to renderable layouts.
	 *
	 * Transitions Position, Normal, Albedo, MetallicRoughness to
	 * eColorAttachmentOptimal and Depth to eDepthStencilAttachmentOptimal.
	 *
	 * @param am      RenderCache owning the G-Buffer attachments.
	 * @param fixture Test fixture providing BeginCmd/EndSubmitWait.
	 */
	static void TransitionGbufferToColorAttachment(
		neurus::RenderCache& am,
		vk::Extent2D extent,
		VulkanTestShared& fixture)
	{
		auto& cmd = fixture.BeginCmd();

		const std::array<neurus::AttachmentName, 4> colorAtts = {
			neurus::AttachmentName::Position,
			neurus::AttachmentName::Normal,
			neurus::AttachmentName::Albedo,
			neurus::AttachmentName::MetallicRoughness,
		};

		for (const auto& att : colorAtts)
		{
			neurus::Barrier::Transition(*cmd,
				am.GetAttachment(att, extent),
				neurus::ImageState::ColorAttachment);
		}

		neurus::Barrier::Transition(*cmd,
			am.GetAttachment(neurus::AttachmentName::Depth, extent),
			neurus::ImageState::DepthAttachment);

		fixture.EndSubmitWait(cmd);
	}

	/**
	 * @brief Publishes a whole frame - the RenderContext snapshot and the camera UBO.
	 *
	 * One call that does everything DeferredRenderer::recordFrame() and the
	 * Editor's frame producer do before a pass records: it pushes the camera into
	 * the RenderCache UBO, builds the owned snapshot with the SAME producer
	 * production uses - neurus::Editor::BuildSnapshot() - and publishes it on @p
	 * ctx. A fixture driving a pass directly stands in for the frame driver, and
	 * this is the single seam that keeps it honest: the snapshot a test validates
	 * a pass against is the very one production builds, read through
	 * RenderContext::Frame() exactly as a pass reads it.
	 *
	 * The debug list is published as given; the gate (r_debug_draw) belongs to
	 * the caller, exactly as it does in production.
	 *
	 * @warning @p out is caller-owned storage that must outlive @p ctx -
	 *          `RenderContext::snapshot` borrows it, it does not own it.
	 *
	 * @warning Call it **before the first pass records**, where recordFrame()
	 *          puts the camera publication, not merely before the pass that reads
	 *          the camera. ShadowDepthPass skips its whole sun cascade when the
	 *          camera is null, and a later publication cannot retroactively fill a
	 *          shadow map that was never rendered.
	 *
	 * @param cache     Receives the camera UBO update.
	 * @param ctx       Receives the snapshot pointer.
	 * @param out       Caller-owned snapshot storage; must outlive @p ctx.
	 * @param scene     The frame's scene, or null.
	 * @param config    The render settings, or null to use the built-in defaults.
	 * @param debugDraw The debug overlay to publish, or null.
	 * @param gizmoDraw The gizmo overlay to publish, or null.
	 */
	static void PublishFrame(neurus::RenderCache& cache,
	                         neurus::RenderContext& ctx,
	                         neurus::RenderFrameSnapshot& out,
	                         const neurus::Scene* scene,
	                         const neurus::RenderConfig* config = nullptr,
	                         const neurus::DebugDrawList* debugDraw = nullptr,
	                         const neurus::GizmoDrawList* gizmoDraw = nullptr)
	{
		const neurus::Camera* camera = scene ? scene->GetActiveCamera() : nullptr;

		if (camera)
			cache.UpdateCamera(camera->GetProjectionMatrix(), camera->GetViewMatrix());

		// Same default a null config resolves to via RenderFrameSnapshot::Settings():
		// DefaultRenderConfig(), not a second literal.
		neurus::Editor::BuildSnapshot(scene,
		                              config ? *config : neurus::DefaultRenderConfig(),
		                              camera,
		                              debugDraw,
		                              gizmoDraw,
		                              out);

		ctx.snapshot = &out;
	}

	/**
	 * @brief Builds a direct-pass frame with the default scene resource mapping
	 *        and writes the descriptors the graph would write.
	 *
	 * Every pass test used to drive a pass straight against RenderCache and the
	 * pass looked its images up by AttachmentName. Production hands a pass a
	 * PassResources table and writes its descriptors from the compiled binding
	 * plan; this helper does both for the default document, so a pass test stays
	 * a pass test and still exercises the production write path.
	 *
	 * @param pass   Pass to record.
	 * @param cmd    Command buffer in recording state.
	 * @param cache  Cache that owns the images.
	 * @param ctx    Per-frame context (extent and frame index are used).
	 */
	static neurus::PassStats RecordPass(neurus::Pass& pass,
	                                    vk::CommandBuffer cmd,
	                                    neurus::RenderCache& cache,
	                                    const neurus::RenderContext& ctx)
	{
		const vk::Extent2D extent{ctx.width, ctx.height};
		neurus::PassResources resources;

		const auto input = [&](const char* port, const neurus::AttachmentName name)
		{
			resources.SetInput(port, &cache.GetAttachment(name, extent));
		};
		const auto output = [&](const char* port, const neurus::AttachmentName name)
		{
			resources.SetOutput(port, &cache.GetAttachment(name, extent));
		};

		input("gPosition",          neurus::AttachmentName::Position);
		input("gNormal",            neurus::AttachmentName::Normal);
		input("gAlbedo",            neurus::AttachmentName::Albedo);
		input("gAlpha",             neurus::AttachmentName::Albedo);
		input("gMetallicRoughness", neurus::AttachmentName::MetallicRoughness);
		input("gEmissionColor", neurus::AttachmentName::EmissionColor);
		input("gEmissionStrength", neurus::AttachmentName::EmissionStrength);
		input("gHDRColor",          neurus::AttachmentName::HDRColor);
		input("gInput",             neurus::AttachmentName::ComposedOutput);
		input("U_AO",               neurus::AttachmentName::SSAO);

		output("gPosition",          neurus::AttachmentName::Position);
		output("gNormal",            neurus::AttachmentName::Normal);
		output("gAlbedo",            neurus::AttachmentName::Albedo);
		output("gMetallicRoughness", neurus::AttachmentName::MetallicRoughness);
		output("gEmissionColor", neurus::AttachmentName::EmissionColor);
		output("gEmissionStrength", neurus::AttachmentName::EmissionStrength);
		output("gObjectID",          neurus::AttachmentName::IDBuffer);
		output("depth",              neurus::AttachmentName::Depth);
		output("outputSSAO",         neurus::AttachmentName::SSAO);
		output("outputImage",        neurus::AttachmentName::HDRColor);
		output("outputComposed",     neurus::AttachmentName::ComposedOutput);
		output("outputFXAA",         neurus::AttachmentName::FXAAOutput);

		neurus::Image& intensity = cache.GetShadowIntensityArray(extent);
		resources.SetInput("U_ShadowArray", &intensity);
		resources.SetOutput("outputShadow", &intensity);

		// The built-in catalog already derives the pass's ports from its shaders.
		// Overlay-only passes are absent; they carry no ports and write no bindings.
		static const neurus::BuiltInRenderData catalog;
		static const neurus::CPUPorts noPorts;
		const neurus::CPUPorts* declared = catalog.Ports().FindPassPorts(pass.GetIO().name);
		const neurus::CPUPorts& ports = declared ? *declared : noPorts;
		const std::vector<neurus::GraphImageBinding> bindings =
			neurus::test::BuildTestImageBindings(ports, pass);
		std::vector<neurus::GraphBufferPortBinding> bufferBindings;
		// Standalone pass tests supply provider resources explicitly. Production
		// only resolves these through the node's actual incoming data edges.
		const auto bindDataImage = [&](const neurus::RenderGraph::DataBody& source,
		                              const char* portName, const char* outputPort)
		{
			const auto* declared = ports.Find(portName, neurus::PortDirection::Input);
			if (!declared)
				return;
			const auto resolved = source.ResolveOutput(outputPort, cache, ctx);
			if (!resolved.valid() || !resolved.IsImage())
				return;
			resources.SetInputImageDescriptor(declared->name, resolved.image, resolved.descriptorType);
			if (resolved.trackedImage)
				resources.SetInput(declared->name, resolved.trackedImage);
		};
		const neurus::RenderGraph::DataBody environmentSource{"Environment"};
		bindDataImage(environmentSource, "U_Irradiance", "irradiance");
		bindDataImage(environmentSource, "U_Prefiltered", "prefiltered");
		const neurus::RenderGraph::DataBody areaLutSource{"AreaLightLUT"};
		bindDataImage(areaLutSource, "U_LTC1", "ltc1");
		bindDataImage(areaLutSource, "U_LTC2", "ltc2");

		const neurus::RenderGraph::DataBody cameraSource{"Camera"};
		const auto camera = cameraSource.ResolveOutput("camera", cache, ctx);
		if (camera.valid() && camera.IsBuffer())
		{
			for (const auto& port : ports.Inputs())
			{
				if (port.type != "CameraUBO") continue;
				resources.SetInputBuffer(port.name, camera.buffer, camera.trackedBuffer);
				bufferBindings.push_back({port.name, port.binding,
				                          vk::DescriptorType::eUniformBuffer, port.optional});
			}
		}
		const auto bindDataBuffer = [&](const neurus::RenderGraph::DataBody& source,
		                                const char* portName, const char* outputPort,
		                                vk::DescriptorType type)
		{
			const auto* declared = ports.Find(portName, neurus::PortDirection::Input);
			if (!declared)
				return;
			const auto resolved = source.ResolveOutput(outputPort, cache, ctx);
			if (!resolved.valid() || !resolved.IsBuffer())
				return;
			resources.SetInputBuffer(declared->name, resolved.buffer, resolved.trackedBuffer);
			bufferBindings.push_back({declared->name, declared->binding, type, declared->optional});
		};
		const neurus::RenderGraph::DataBody lightingSource{"LightingData"};
		bindDataBuffer(lightingSource, "LightBuffer", "pointLights",
		               vk::DescriptorType::eStorageBuffer);
		bindDataBuffer(lightingSource, "SunLightBuffer", "sunLights",
		               vk::DescriptorType::eStorageBuffer);
		bindDataBuffer(lightingSource, "SpotLightBuffer", "spotLights",
		               vk::DescriptorType::eStorageBuffer);
		bindDataBuffer(lightingSource, "AreaLightBuffer", "areaLights",
		               vk::DescriptorType::eStorageBuffer);
		neurus::WritePassBindings(pass, cache, ctx, resources, bindings, bufferBindings);

		neurus::PassFrame frame{cache, ctx, std::move(resources), ctx.frameIndex};
		pass.PrepareGraphFrame(frame);

		std::vector<neurus::GraphImageAccess> images;
		std::vector<neurus::GraphBufferAccess> buffers;
		const std::vector<neurus::GraphPortAccessOverride> overrides =
			pass.GraphPortAccessOverrides();
		for (const neurus::CPUPort& port : ports.Inputs())
		{
			neurus::AppendPortImageAccess(port.name, port.direction, port.type,
			                              frame.resources.Input(port.name), overrides,
			                              neurus::GraphAccessPhase::Pass, images);
			if (!neurus::IsBufferPortType(port.type))
				continue;
			const auto* tracked = frame.resources.InputBufferResource(port.name);
			if (!tracked)
				continue;
			neurus::GraphBufferAccess access;
			access.buffer = const_cast<neurus::Buffer*>(tracked);
			access.usage = neurus::GraphBufferUsage::ShaderRead;
			access.phase = neurus::GraphAccessPhase::Pass;
			access.timing = neurus::GraphAccessTiming::Before;
			buffers.push_back(access);
		}
		for (const neurus::CPUPort& port : ports.Outputs())
		{
			neurus::AppendPortImageAccess(port.name, port.direction, port.type,
			                              frame.resources.Output(port.name), overrides,
			                              neurus::GraphAccessPhase::Pass, images);
		}
		pass.CollectGraphAccesses(frame, images, buffers);

		neurus::GraphNodeAccess access;
		access.images = std::move(images);
		access.buffers = std::move(buffers);
		neurus::GroupGraphAccessesByPhase(access);
		const neurus::GraphBarrierPlan plan =
			neurus::PlanGraphBarriers(std::span<const neurus::GraphNodeAccess>(&access, 1));
		neurus::EmitGraphPhaseOps(cmd, plan.nodes[0].passBefore);
		const neurus::PassStats stats = pass.Record(cmd, frame);
		neurus::EmitGraphPhaseOps(cmd, plan.nodes[0].passAfter);
		neurus::CommitGraphBarrierPlan(plan);
		return stats;
	}

	/**
	 * @brief The shadow settings every shadow reference image was baked with.
	 *
	 * These are **not** RenderConfig's declared defaults (`0.02f` / FixedEMA). They
	 * are the two values ShadowIntensityPass used to fall back to when no config was
	 * published, and every shadow reference PNG on disk encodes that fallback. A
	 * test that drives the pass directly publishes no config unless it says so, so
	 * without this it would silently render at the declared defaults instead and
	 * report a mismatch that is really a change of input.
	 *
	 * Publishing explicitly is the point: it puts the test on the same footing as
	 * production, where the Editor's frame producer always copies `m_config` into
	 * the snapshot, and it stops a pass's null-config fallback from being
	 * load-bearing for a reference image. A suite that wants different settings
	 * sets them on the returned value.
	 *
	 * Returned by value: pass it to PublishFrame(), which copies it into the
	 * snapshot the pass reads.
	 */
	static neurus::RenderConfig ShadowReferenceConfig()
	{
		neurus::RenderConfig config{};
		config.r_shadow_bias   = 0.0005f;
		config.r_sampling_mode = 1u;  // ShadowAlphaMode::MovingAvg
		return config;
	}

	/**
	 * @brief Pre-register all meshes in the scene into the RenderCache.
	 *
	 * Skips meshes already cached. Uses UploadManager for GPU-resident
	 * buffer construction.
	 */
	static void EnsureMeshesUploaded(
		neurus::RenderCache& cache,
		const neurus::Scene& scene,
		const vk::raii::Device& device,
		const vk::raii::PhysicalDevice& pd,
		neurus::SharedQueue& queue,
		uint32_t qfi)
	{
		neurus::UploadManager upload(device, pd, queue, qfi);
		for (const auto& [id, mesh] : scene.mesh_list)
		{
			if (!mesh || !mesh->o_mesh) continue;
			if (cache.GetMeshGPU(id)) continue;
			auto meshGPU = upload.UploadMesh(*mesh);
			cache.UseMeshGPU(id, std::move(meshGPU));
		}
	}

	/**
	 * @brief Pre-register all shadow-casting lights in the scene into the RenderCache.
	 *
	 * Skips lights already cached or without shadow enabled. Uses
	 * UploadManager for shadow depth map construction.
	 */
	static void EnsureLightShadowsUploaded(
		neurus::RenderCache& cache,
		const neurus::Scene& scene,
		const vk::raii::Device& device,
		const vk::raii::PhysicalDevice& pd,
		neurus::SharedQueue& queue,
		uint32_t qfi)
	{
		neurus::UploadManager upload(device, pd, queue, qfi);
		for (const auto& [uid, light] : scene.light_list)
		{
			if (!light || !light->use_shadow) continue;
			if (cache.GetLightGPU(uid)) continue;
			auto lightGPU = upload.UploadLight(*light);
			cache.UseLightGPU(uid, std::move(lightGPU));
		}
	}

	// --- Vulkan state (destructor order: reverse declaration) ---
	bool m_hasVulkan = false;
	vk::raii::Context m_context;
	std::unique_ptr<vk::raii::Instance> m_instance;
	vk::raii::PhysicalDevices m_physicalDevices = nullptr;
	uint32_t m_selectedPdIndex = 0;
	std::unique_ptr<vk::raii::Device> m_device;
	// Pooled materials may own texture samplers. Release them before the device.
	neurus::ResourceManager m_resources;
	uint32_t m_graphicsQueueFamily = 0;

	/**
	 * @brief The shared wrapper every queue-taking collaborator is handed.
	 *
	 * A pointer so the wrapper's lifetime starts after the device it borrows
	 * exists; declared after m_device so it is destroyed before it.
	 */
	std::unique_ptr<neurus::SharedQueue> m_queue;
	std::unique_ptr<vk::raii::CommandPool> m_commandPool;
	vk::raii::CommandBuffers m_commandBuffers = nullptr;

	/// @brief Reusable upload manager for CPU→GPU struct conversion.
	std::unique_ptr<neurus::UploadManager> m_uploadManager;
};
