/**
 * @file DeferredRenderer.cpp
 * @brief Deferred rendering pipeline implementation.
 */

#include "DeferredRenderer.hpp"

#include "targets/OffscreenTarget.hpp"
#include "targets/SwapchainTarget.hpp"

#include "Barrier.hpp"
#include "Image.hpp"
#include "RenderCache.hpp"
#include "render_api/RenderContext.hpp"
#include "render_api/RenderFrameSnapshot.hpp"
#include "Swapchain.hpp"

#include "resources/LightingCache.hpp"
#include "resources/PipelineCache.hpp"

#include "requests/RenderRequestProcessor.hpp"
#include "Screenshot.hpp"
#include "SharedQueue.hpp"
#include "UploadManager.hpp"
#include "shader/BuiltInRenderData.hpp"

#include "overlay/OverlayEngine.hpp"

#include "passes/GeometryPass.hpp"
#include "passes/LightingPass.hpp"
#include "passes/SSAOPass.hpp"
#include "passes/ShadowDepthPass.hpp"
#include "passes/ShadowIntensityPass.hpp"
#include "passes/ComposePass.hpp"
#include "passes/FXAAPass.hpp"

#include "render_graph/PassFactory.hpp"
#include "render_graph/GraphUploader.hpp"
#include "render_graph/ResourceTag.hpp"


#include "render/HaltonSequence.hpp"

#include "scene/Light.hpp"
#include "scene/Scene.hpp"

#include "core/Log.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace neurus {

namespace {

const char* StorageBufferModeName(const StorageBufferMode mode)
{
	switch (mode)
	{
	case StorageBufferMode::DeviceLocal: return "device-local";
	case StorageBufferMode::DeviceExportable: return "device-exportable";
	case StorageBufferMode::HostVisibleExternal: return "host-visible-external";
	}
	return "unknown";
}

} // namespace

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

DeferredRenderer::DeferredRenderer(const vk::raii::Device& device,
                                   const vk::raii::PhysicalDevice& physicalDevice,
                                   SharedQueue& graphicsQueue,
                                   uint32_t queueFamilyIndex,
                                   bridge::VulkanInteropPlan vulkanInterop)
	: r_device(device)
	, r_physicalDevice(physicalDevice)
	, r_graphicsQueue(&graphicsQueue)
	, r_vulkanInterop(std::move(vulkanInterop))
	, r_queueFamilyIndex(queueFamilyIndex)
	, r_commandPool(createCommandPool(device, queueFamilyIndex))
	, r_renderTimeline(device, "DeferredRenderer::RenderTimeline")
{
}

DeferredRenderer::DeferredRenderer(const vk::raii::Device& device,
                                    const vk::raii::PhysicalDevice& physicalDevice,
                                    SharedQueue& graphicsQueue,
                                    uint32_t queueFamilyIndex,
                                    const vk::raii::SurfaceKHR& surface,
                                    uint32_t width,
                                    uint32_t height,
                                    std::shared_ptr<const BuiltInRenderData> renderDefaults,
                                    bool swapchainMaintenanceEnabled,
                                    bridge::VulkanInteropPlan vulkanInterop)
	: DeferredRenderer(device, physicalDevice, graphicsQueue, queueFamilyIndex, std::move(vulkanInterop))
{
	// --- 1. Window output target ---
	// The swapchain validates that the surface grants TRANSFER_DST, which the
	// final HDR composite blit needs.
	r_swapchainMaintenanceEnabled = swapchainMaintenanceEnabled;
	r_target = std::make_unique<SwapchainTarget>(
		physicalDevice, device, graphicsQueue, surface, width, height, r_swapchainMaintenanceEnabled);
	InitializePipeline(std::move(renderDefaults));
}

DeferredRenderer::DeferredRenderer(const vk::raii::Device& device,
                                    const vk::raii::PhysicalDevice& physicalDevice,
                                    SharedQueue& graphicsQueue,
                                    uint32_t queueFamilyIndex,
                                    vk::Extent2D extent,
                                    std::shared_ptr<const BuiltInRenderData> renderDefaults,
                                    bridge::VulkanInteropPlan vulkanInterop)
	: DeferredRenderer(device, physicalDevice, graphicsQueue, queueFamilyIndex, std::move(vulkanInterop))
{
	// --- 1. Headless output target ---
	// No surface, no acquire, no present: the last image of a frame is the
	// OverlayOutput attachment.
	r_target = std::make_unique<OffscreenTarget>(extent);
	InitializePipeline(std::move(renderDefaults));
}

void DeferredRenderer::InitializePipeline(std::shared_ptr<const BuiltInRenderData> renderDefaults)
{
	if (!renderDefaults)
	{
		renderDefaults = std::make_shared<const BuiltInRenderData>();
	}

	// The body below used to live in the constructor. These aliases keep it
	// reading exactly as before now that both constructors share it.
	const vk::raii::Device& device = r_device;
	const vk::raii::PhysicalDevice& physicalDevice = r_physicalDevice;
	SharedQueue& graphicsQueue = *r_graphicsQueue;
	const uint32_t queueFamilyIndex = r_queueFamilyIndex;

	const vk::Extent2D extent = r_target->Extent();
	if (r_target->Presents())
		r_maxImageExtent = physicalDevice.getProperties().limits.maxImageDimension2D;
	r_sceneExtent = extent;

	// Device UUID is resolved once: neural backend selection and every neural
	// pass request carry the same identifier.
	{
		const auto properties = physicalDevice.getProperties2<
			vk::PhysicalDeviceProperties2, vk::PhysicalDeviceIDProperties>();
		const auto& rawUUID = properties.get<vk::PhysicalDeviceIDProperties>().deviceUUID;
		std::copy(rawUUID.begin(), rawUUID.end(), r_neuralDeviceUUID.begin());
	}

	// --- 0. Create the optional GPU timestamp query pool (no-op if unsupported) ---
	r_profiler.Initialize(device, physicalDevice, queueFamilyIndex, kMaxFramesInFlight);

	const auto externalHandleType = r_vulkanInterop.externalMemory
		? static_cast<vk::ExternalMemoryHandleTypeFlagBits>(r_vulkanInterop.externalHandleType)
		: vk::ExternalMemoryHandleTypeFlagBits{};
	r_externalMemoryHandleType = externalHandleType;

	// --- 2. Create G-Buffer attachment cache (lazy creation on first access) ---
	r_renderCache = std::make_unique<RenderCache>(
		device, physicalDevice, renderDefaults, externalHandleType);

	// --- 2b. Create the screenshot capture service ---
	// Same Vulkan handles the renderer draws with; its capture methods sync the
	// GPU themselves. Built after r_renderCache (an all-attachments capture reads
	// it) and destroyed before it, per the member declaration order.
	r_screenshot = std::make_unique<Screenshot>(
		r_device, r_physicalDevice, graphicsQueue, r_queueFamilyIndex);

	// --- 3. Wire the pass factory and graph uploader ---
	r_passFactory = std::make_unique<PassFactory>(
		device, physicalDevice, kMaxFramesInFlight, graphicsQueue, queueFamilyIndex, *r_renderCache,
		externalHandleType);

	NEURUS_LOG("[DeferredRenderer] Scene pass cache ready; GPU passes are created on demand");

	// The cache retains the CPU defaults for the uploader's borrowed port catalog.
	// Prepare them here on the caller thread before rendering starts.
	r_graphUploader = std::make_unique<GraphUploader>(
		*r_passFactory, renderDefaults->Ports(), renderDefaults->Graph());

	// --- 4. Build the overlay graph (selection outline, debug overlay, gizmo) ---
	// Separate from the scene graph so overlays can be redrawn over a converged
	// scene image without re-running a single scene pass. The scene graph tells
	// it which image to draw over once the Editor's document is compiled.
	r_overlayEngine = std::make_unique<OverlayEngine>(
		device, physicalDevice, kMaxFramesInFlight);
	NEURUS_LOG("[DeferredRenderer] OverlayEngine created ("
	           << r_overlayEngine->PassCount() << " overlay passes)");

	// A null document selects the cached built-in topology. Explicit documents
	// replace it through requests; GPU passes are instantiated during compilation.

	// --- 9. Allocate command buffers (one per output image, reused) ---
	uint32_t imageCount = r_target->ImageCount();

	vk::CommandBufferAllocateInfo cmdBufAlloc(*r_commandPool, vk::CommandBufferLevel::ePrimary, imageCount);
	r_commandBuffers = vk::raii::CommandBuffers(device, cmdBufAlloc);

	// --- Set debug names for command buffers ---
#ifdef _DEBUG
	for (uint32_t i = 0; i < imageCount; ++i)
	{
		char nameBuf[32];
		snprintf(nameBuf, sizeof(nameBuf), "DeferredRenderer::FrameCmd[%u]", i);
		const vk::DebugUtilsObjectNameInfoEXT nameInfo(
			vk::ObjectType::eCommandBuffer,
			reinterpret_cast<uint64_t>(static_cast<VkCommandBuffer>(*r_commandBuffers[i])),
			nameBuf);
		device.setDebugUtilsObjectNameEXT(nameInfo);
		NEURUS_LOG("[DeferredRenderer] CmdBuf[" << i << "] handle=0x"
		          << std::hex << reinterpret_cast<uint64_t>(
		                 static_cast<VkCommandBuffer>(*r_commandBuffers[i]))
		          << std::dec << " name='" << nameBuf << "'");
	}
#endif

	// --- 10. Create sync objects ---
	for (uint32_t i = 0; i < kMaxFramesInFlight; ++i)
	{
		r_inFlightFences.emplace_back(device, vk::FenceCreateInfo(vk::FenceCreateFlagBits::eSignaled));
		if (r_target->Presents())
		{
			r_imageAvailableSemaphores.emplace_back(device, vk::SemaphoreCreateInfo());
		}
	}
	if (r_target->Presents())
	{
		for (uint32_t i = 0; i < imageCount; ++i)
		{
			r_renderFinishedSemaphores.emplace_back(device, vk::SemaphoreCreateInfo());
		}
	}

	NEURUS_LOG("[DeferredRenderer] " << extent.width << "x" << extent.height
	          << " outputImages=" << imageCount
	          << " presents=" << (r_target->Presents() ? "yes" : "no"));

	// --- Request processor ---
	// Built last: it borrows the geometry pass and the cache, both live by now.
	// The UploadManager does not exist yet (the Application creates it after the
	// renderer), so it starts without one; SetUploadManager() wires it in before
	// the first scene upload. Its frame drain is this object's fence wait, so a
	// destroying handler never idles the device. The two state callbacks are the
	// accumulation iteration and the overlays-stale flag this renderer owns; the
	// processor applies them in the same order the old per-frame drain did.
	r_requests = std::make_unique<RenderRequestProcessor>(
		[this] { DrainInFlightFrames(); }, *r_renderCache, nullptr,
		[this] { r_iteration = 0; }, [this] { r_overlaysDirty = true; },
		[this](const render::CompileRenderGraphRequest& request)
		{
			ResolveNeuralBackend();
			r_graphUploader->SetPending(request);
		}, [this] { return r_passFactory->Geometry(); });
}

DeferredRenderer::~DeferredRenderer()
{
	WaitIdle();
	// vk::raii destructors clean up automatically in reverse declaration order;
	// r_passFactory destroys all passes before RenderCache. WaitIdle() is what makes
	// the held tables safe to release: with the queue idle no submitted frame is
	// still reading the meshes and environments they kept alive, and they are
	// destroyed first (declared after r_renderCache) so nothing outlives the
	// cache they came from.
}

// ---------------------------------------------------------------------------
// Static helpers
// ---------------------------------------------------------------------------

vk::raii::CommandPool DeferredRenderer::createCommandPool(const vk::raii::Device& device,
                                                           uint32_t queueFamilyIndex)
{
	vk::CommandPoolCreateInfo poolCI(vk::CommandPoolCreateFlagBits::eResetCommandBuffer, queueFamilyIndex);
	return vk::raii::CommandPool(device, poolCI);
}

// ---------------------------------------------------------------------------
// NextWork / DrawFrame - main render loop entry point
// ---------------------------------------------------------------------------

bool DeferredRenderer::WaitForFrameSlot()
{
	auto& fence = r_inFlightFences[r_currentFrame];
	// The fence is reset only on DrawFrame's submit path, never here, so a
	// return after a successful wait leaves it signaled and the next wait does
	// not deadlock. A timeout means a hung GPU: the caller must not touch GPU
	// resources, so it skips the frame and the requests stay queued.
	const bool signaled =
		r_device.waitForFences(*fence, VK_TRUE, kFenceTimeoutNs) == vk::Result::eSuccess;

	// The slot's fence signaling is the only proof that the frame recorded
	// against these tables has finished reading them, so releasing is tied to
	// it: a timeout proves nothing about the GPU and keeps them held.
	if (signaled)
		r_heldTables[r_currentFrame] = {};

	return signaled;
}

void DeferredRenderer::DrainInFlightFrames()
{
	// Every fence, because a handler replaces or frees a resource any recorded
	// frame may still read - not just the slot the next frame would reuse. The
	// fences are created signaled, so a slot never submitted waits trivially.
	std::vector<vk::Fence> fences;
	fences.reserve(r_inFlightFences.size());
	for (const auto& fence : r_inFlightFences)
		fences.push_back(*fence);

	vk::Result result = vk::Result::eSuccess;
	try
	{
		result = r_device.waitForFences(fences, VK_TRUE, kFenceTimeoutNs);
	}
	catch (const std::exception& e)
	{
		// A device-loss wait throws instead of returning; the fallback below is
		// the only thing that can still make the caller's release safe.
		NEURUS_ERR("[DeferredRenderer] Frame fence drain threw (" << e.what()
		          << ") - falling back to an idle queue");
		r_graphicsQueue->WaitIdle();
		return;
	}

	if (result != vk::Result::eSuccess)
	{
		// The fences did not prove the GPU is done, but the caller is about to
		// destroy what a recorded frame may be reading: idle the queue so the
		// release is safe even though the drain failed.
		NEURUS_ERR("[DeferredRenderer] Frame fence drain returned "
		          << vk::to_string(result) << " - falling back to an idle queue");
		r_graphicsQueue->WaitIdle();
		return;
	}

	// Every slot's fence signaled - a slot never submitted was created signaled,
	// so it waits trivially - and no recorded frame can still be reading the
	// tables it drew with.
	for (HeldTables& held : r_heldTables)
		held = {};
}

FrameWork DeferredRenderer::NextWork() const
{
	// A frame that drew nothing must not be treated as drawn: the caller has to
	// wait for a new one (another sample would either draw the same nothing or
	// reuse a snapshot the failed pass never consumed).
	if (r_drewNothing)
		return FrameWork::Retry;

	if (r_resizePhase != ResizePhase::Settled)
		return r_pendingPreview ? FrameWork::Sample : FrameWork::Idle;

	// Accumulation not converged: sample. This also covers iteration 0, which is
	// what guarantees an Overlay frame never precedes a sample after a restart -
	// the image it would draw over only exists because a sample produced it.
	if (r_iteration < r_samplingCount)
		return FrameWork::Sample;

	if (r_overlaysDirty)
		return FrameWork::Overlay;

	return FrameWork::Idle;
}

void DeferredRenderer::ResolveNeuralBackend(std::function<void()> evictedSynchronize)
{
	// TODO: route the backend preference through an Editor render request so
	// the user can configure it later; resolve eagerly when requests arrive.
	bridge::BackendSelection selection{bridge::Backend::CPU, 0, r_neuralDeviceUUID};
	if (r_neuralExecutor.resolveBackend)
	{
		const bridge::BackendSelection resolved =
			r_neuralExecutor.resolveBackend(r_neuralBackend, r_neuralDeviceUUID);
		const bool storageExportAvailable =
			r_vulkanInterop.externalMemory &&
			r_vulkanInterop.storageBufferExternalMemory &&
			r_externalMemoryHandleType != vk::ExternalMemoryHandleTypeFlagBits{};
		if (resolved.backend == bridge::Backend::CUDA)
		{
			if (storageExportAvailable)
			{
				selection = resolved;
				r_loggedCudaStorageFallback = false;
			}
			else if (!r_loggedCudaStorageFallback)
			{
				r_loggedCudaStorageFallback = true;
				if (!r_vulkanInterop.externalMemory)
					NEURUS_LOG("[DeferredRenderer] CUDA neural backend rejected: "
					           "external memory is disabled - falling back to CPU");
				else if (!r_vulkanInterop.storageBufferExternalMemory)
					NEURUS_LOG("[DeferredRenderer] CUDA neural backend rejected: storage "
					           "buffer external memory export is unsupported - falling back to CPU");
				else
					NEURUS_LOG("[DeferredRenderer] CUDA neural backend rejected: no "
					           "external memory handle type is available - falling back to CPU");
			}
		}
		else
		{
			r_loggedCudaStorageFallback = false;
		}
	}

	// No neural executor means no storage consumer: keep the device-local default.
	const bool hasNeuralExecutor =
		static_cast<bool>(r_neuralExecutor.resolveBackend) ||
		static_cast<bool>(r_neuralExecutor.run);
	const StorageBufferMode targetMode =
		!hasNeuralExecutor
		    ? StorageBufferMode::DeviceLocal
		    : (selection.backend == bridge::Backend::CUDA
		           ? StorageBufferMode::DeviceExportable
		           : StorageBufferMode::HostVisibleExternal);

	if (targetMode != r_lightingStorageMode)
	{
		DrainInFlightFrames();
		std::function<void()> synchronize = std::move(evictedSynchronize);
		if (!synchronize)
		{
			if (r_neuralExecutor.synchronizePrevious)
				synchronize = r_neuralExecutor.synchronizePrevious;
			else if (r_neuralExecutor.synchronize)
				synchronize = r_neuralExecutor.synchronize;
		}
		bool synchronized = true;
		if (synchronize)
		{
			try
			{
				synchronize();
			}
			catch (const std::exception& error)
			{
				NEURUS_ERR("[DeferredRenderer] Neural backend synchronization before storage "
				           "mode switch failed: " << error.what());
				synchronized = false;
			}
			catch (...)
			{
				NEURUS_ERR("[DeferredRenderer] Neural backend synchronization before storage "
				           "mode switch failed");
				synchronized = false;
			}
		}

		if (synchronized)
		{
			try
			{
				r_renderCache->SetLightingStorageMode(targetMode);
				r_lightingStorageMode = targetMode;
				NEURUS_LOG("[DeferredRenderer] Lighting storage mode switched to "
				           << StorageBufferModeName(targetMode));
			}
			catch (const std::exception& error)
			{
				NEURUS_ERR("[DeferredRenderer] Lighting storage mode switch to "
				           << StorageBufferModeName(targetMode) << " failed: " << error.what());
				if (targetMode == StorageBufferMode::DeviceExportable)
				{
					// Exportable device storage is unusable on this allocation; fall
					// back to CPU execution with host-visible storage.
					selection = bridge::BackendSelection{
						bridge::Backend::CPU, 0, r_neuralDeviceUUID};
					try
					{
						r_renderCache->SetLightingStorageMode(
							StorageBufferMode::HostVisibleExternal);
						r_lightingStorageMode = StorageBufferMode::HostVisibleExternal;
					}
					catch (const std::exception& fallbackError)
					{
						NEURUS_ERR("[DeferredRenderer] Lighting storage fallback failed: "
						           << fallbackError.what());
					}
				}
			}
		}
		else
		{
			// The accelerator could not be synchronized; keep the previous
			// selection and storage mode rather than freeing live handles.
			selection = r_neuralSelection;
		}
	}
	r_neuralSelection = selection;
}

void DeferredRenderer::SetNeuralExecutor(render::NeuralPassExecutor executor)
{
	std::function<void()> evictedSynchronize;
	if (r_neuralSelection.backend == bridge::Backend::CUDA)
	{
		if (r_neuralExecutor.synchronize)
			evictedSynchronize = r_neuralExecutor.synchronize;
		else if (r_neuralExecutor.synchronizePrevious)
			evictedSynchronize = r_neuralExecutor.synchronizePrevious;
	}
	r_neuralExecutor = std::move(executor);
	ResolveNeuralBackend(std::move(evictedSynchronize));
}

void DeferredRenderer::HandleNeuralBackend(NeuralBackend backend)
{
	const bool changed = r_neuralBackend != backend;
	r_neuralBackend = backend;
	ResolveNeuralBackend();
	if (changed)
		r_iteration = 0;
}

const FrameProfile& DeferredRenderer::DrawFrame(const RenderContext& ctx)
{
	// --- Wait for this frame slot's fence ---
	// Extracted into WaitForFrameSlot() so the render thread can gate its own
	// drains on the same wait. On TIMEOUT return WITHOUT draining: requests stay
	// queued for the next frame, when the GPU is idle again.
	if (!WaitForFrameSlot())
	{
		r_drewNothing = true;
		return r_frameProfile;  // Timeout - requests stay queued for the next frame
	}

	auto& fence = r_inFlightFences[r_currentFrame];
	const bool presents = r_target->Presents();
	// A headless target acquires nothing, so it owns no acquire semaphore.
	const vk::raii::Semaphore* imageAvailable =
		presents ? &r_imageAvailableSemaphores[r_currentFrame] : nullptr;

	// --- Drain Editor-posted GPU requests ---
	// Placed after the fence wait and before swapchain acquire. The handlers that
	// replace or free a resource drain every in-flight frame fence themselves
	// (DrainInFlightFrames), so no recorded frame still references what they
	// release - that does not depend on how many frames are in flight. A mesh or
	// environment entry that is replaced or removed is the exception that needs
	// no drain: their tables are refcounted and this frame holds the table it
	// recorded against (r_heldTables) until its fence, so a replacement frees
	// nothing still in use. The in-place rewrites do depend on the frame count:
	// the camera, light and SSAO UBO/SSBO writes touch memory a recorded frame
	// may read, so they rely on the slot fence wait above - safe only while
	// kMaxFramesInFlight is 1.
	// Uploads and screenshots wait their own submits, so nothing else can be
	// running against the resource being replaced.
	//
	// This is the ONLY drain, on both paths. On the render thread the loop hands
	// the frame's requests over with Post() before it calls DrawFrame, so they
	// are already queued here; the single-threaded (QTimer) path has nobody but
	// itself to queue them. Draining anywhere else would let a request run
	// outside a frame, against resources this wait has not proved free.
	//
	// The drain runs before the no-camera early-out below, so a camera-less
	// session still executes its queued requests instead of queueing forever.
	r_requests->Drain();
	if (r_pendingPreview)
	{
		auto size = *r_pendingPreview;
		if (!r_target->ScalesToSurface())
		{
			resizeOutput(size.width, size.height);
			size = r_target->Extent();
		}
		if (r_resizePhase == ResizePhase::MouseDrag)
			resizeScene(size);
	}

	// What this call performs, decided after the drain: a request handled above
	// may have restarted accumulation or marked the overlays stale.
	FrameWork work = NextWork();

	// Retry means the previous DrawFrame drew nothing; it says nothing about
	// which work to perform. What it was going to do never advanced - iteration
	// and the overlay flag are only written by a frame that drew - so dropping
	// the latch and asking again yields exactly the interrupted work.
	if (work == FrameWork::Retry)
	{
		r_drewNothing = false;
		work = NextWork();
	}

	// --- Idle: nothing to draw, so nothing to acquire ---
	// Acquiring an image would burn a present slot (and, with a real swapchain,
	// block) to draw exactly what is already on screen. Deliberately before the
	// camera check: an idle frame draws nothing, so it cannot have failed to
	// draw, and flagging it would make NextWork() report Retry on every idle
	// frame of a camera-less session.
	if (work == FrameWork::Idle)
	{
		return r_frameProfile;
	}

	// --- Precondition: we must have a camera to look through ---
	// The frame carries the camera the Editor chose, and every pass that needs a
	// viewing camera reads it from the same snapshot, so they cannot disagree. A
	// frame with no camera is one nobody published a camera into (a scene-mutation
	// path that broke the contract, or an unpublished frame), so name it once and
	// skip the frame.
	if (!ctx.Frame().HasCamera())
	{
		if (!r_reportedNoCamera)
		{
			r_reportedNoCamera = true;
			NEURUS_ERR("[DeferredRenderer] No camera to render through - skipping frames "
			           "until one exists");
		}
		r_drewNothing = true;
		return r_frameProfile;
	}
	r_reportedNoCamera = false;

	// Compile changed documents on Sample frames. Overlay frames reuse the
	// topology and attachments that produced the converged scene image.
	if (work == FrameWork::Sample)
	{
		const GraphCompileKey key{r_graphUploader->DocumentHash(), r_renderCache->ShaderGeneration()};
		if (!r_lastGraphCompile || *r_lastGraphCompile != key)
		{
			DrainInFlightFrames();
			CompileDocument();
			r_lastGraphCompile = key;
		}
	}

	// --- Profiling: read back this slot's GPU timestamps (fence signaled) ---
	// Resolve() reads the slot about to be reused; the resolved GPU ms are
	// back-filled into r_frameProfile after recordFrame repopulates the pass
	// list below (GPU data lags the CPU/counter data by 1-2 frames, by design).
	r_gpuResolved = r_profiler.Resolve();

	// --- Acquire next swapchain image ---
	uint32_t imageIndex = 0;
	bool skipFrame = false;
	try
	{
		const std::optional<uint32_t> acquired = r_target->Acquire(imageAvailable);
		if (acquired)
		{
			imageIndex = *acquired;
		}
		else
		{
			// Out of date (the swapchain was already rebuilt) or surface lost
			// (nothing acquired, no semaphore signalled). Either way there is
			// no image to submit or present this frame.
			skipFrame = true;
		}
	}
	catch (const vk::OutOfDateKHRError&)
	{
		NEURUS_ERR("AcquireNextImage: swapchain out of date");
		skipFrame = true;
	}
	catch (const std::exception& e)
	{
		NEURUS_ERR("AcquireNextImage failed: " << e.what());
		skipFrame = true;
	}

	// --- Handle target recreation (out-of-date acquire or external resize) ---
	if (r_target->Generation() != r_targetGeneration)
	{
		recreateTarget();
		skipFrame = true;
	}

	if (skipFrame)
	{
		// Nothing was acquired, so nothing was drawn: NextWork() must report Retry
		// rather than let the caller believe this frame consumed its work.
		r_drewNothing = true;
		return r_frameProfile;
	}

	// --- Record and submit (reuse pre-allocated command buffer) ---
	vk::CommandBuffer cmdBufRaw = *r_commandBuffers[imageIndex];

	recordFrame(r_commandBuffers[imageIndex], imageIndex, r_sceneExtent, ctx, work);

	// --- Profiling: back-fill resolved GPU ms now that passes are repopulated ---
	// recordFrame just rewrote r_frameProfile.passes with gpuMs=0; match the
	// resolved sections to passes by index (the size guard covers a rare
	// rebuild-in-flight case).
	if (r_gpuResolved)
	{
		const auto& sections = r_profiler.Sections();
		const size_t n = std::min(sections.size(), r_frameProfile.passes.size());
		for (size_t i = 0; i < n; ++i)
			r_frameProfile.passes[i].gpuMs = sections[i].gpuMs;
		r_frameProfile.gpuTotalMs = r_profiler.FrameGPUMs();
		r_frameProfile.gpuReady = true;
	}

	// --- Frame timeline signal ---
	// Each submit signals the next render-timeline value, so the GPU's progress
	// is one counter the main thread can read (CompletedFrameValue()) instead of
	// a fence it would have to own. On a presenting target the binary semaphores
	// stay in the same submission: the timeline rides alongside the present
	// chain, it does not replace it. VkTimelineSemaphoreSubmitInfo carries one
	// value per semaphore slot, and 0 is the only legal value for a binary
	// semaphore's slot - only the timeline entry carries a real value.
	const uint64_t frameValue = ++r_nextFrameValue;
	vk::Semaphore signalSemaphores[2];
	uint64_t signalValues[2];
	uint32_t signalCount = 0;
	if (presents)
	{
		signalSemaphores[signalCount] = *r_renderFinishedSemaphores[imageIndex];
		signalValues[signalCount] = 0;
		++signalCount;
	}
	signalSemaphores[signalCount] = r_renderTimeline.Handle();
	signalValues[signalCount] = frameValue;
	++signalCount;

	// --- Wait semaphores: acquire image (presents) + parallel scene graph completion ---
	std::vector<vk::Semaphore> waitSemaphores;
	std::vector<vk::PipelineStageFlags> waitStages;
	std::vector<uint64_t> waitValues;
	const size_t waitReserve = (presents ? 1u : 0u) + r_graphCompletionWaits.size();
	waitSemaphores.reserve(waitReserve);
	waitStages.reserve(waitReserve);
	waitValues.reserve(waitReserve);
	if (presents)
	{
		// The swapchain image's first use is a layout transition + blit at the
		// transfer stage, not a color-attachment write, so the acquire semaphore
		// must be waited on before transfer as well: waiting only at
		// eColorAttachmentOutput lets the blit overwrite an image the presentation
		// engine is still reading.
		waitSemaphores.push_back(*imageAvailable);
		waitStages.push_back(vk::PipelineStageFlags(
			vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eTransfer));
		waitValues.push_back(0);
	}
	for (const RenderGraph::CompletionWait& wait : r_graphCompletionWaits)
	{
		waitSemaphores.push_back(wait.semaphore);
		waitStages.push_back(vk::PipelineStageFlags(vk::PipelineStageFlagBits::eAllCommands));
		waitValues.push_back(wait.value);
	}
	const uint32_t waitCount = static_cast<uint32_t>(waitSemaphores.size());
	const vk::TimelineSemaphoreSubmitInfo timelineInfo(
		waitCount, waitCount ? waitValues.data() : nullptr, signalCount, signalValues);
	const vk::SubmitInfo submitInfo(
		waitCount,
		waitCount ? waitSemaphores.data() : nullptr,
		waitCount ? waitStages.data() : nullptr,
		1, &cmdBufRaw,
		signalCount, signalSemaphores,
		&timelineInfo);
	r_device.resetFences(*fence);
	r_graphicsQueue->Submit(submitInfo, *fence);
	r_graphCompletionWaits.clear();

	// The tables this frame recorded against are now the GPU's to read: hold
	// them until this slot's fence is seen signalled, so a request that replaces
	// or drops an entry while the frame is in flight cannot free geometry it is
	// still drawing. This runs after the submit and before r_currentFrame
	// advances, and the slot's table is empty here - the fence wait at the top of
	// this call is what released the previous frame's.
	r_heldTables[r_currentFrame] = { r_renderCache->Meshes(), r_renderCache->Environments() };

	// --- Present (window target only) ---
	bool presentFailed = false;
	if (presents)
	{
		try
		{
			r_target->Present(r_renderFinishedSemaphores[imageIndex], imageIndex);
		}
		catch (const std::exception& e)
		{
			NEURUS_ERR("Present failed: " << e.what());
			presentFailed = true;
		}

		// --- Handle target recreation after present ---
		if (r_target->Generation() != r_targetGeneration)
		{
			recreateTarget();
			presentFailed = true;
		}
	}

	if (presentFailed)
	{
		// Drawn but not put on screen. Treat it like any other failed frame: the
		// work is reported as Retry, and because the pending-work flags are only
		// cleared below, the retry redraws the same thing (an Overlay frame
		// redraws the overlays; a Sample frame samples the next iteration).
		r_drewNothing = true;
		return r_frameProfile;
	}

	// --- Drawn and presented: this frame consumed its work ---
	if (presents)
		r_lastImageIndex = imageIndex;
	r_pendingPreview.reset();
	r_drewNothing = false;
	r_overlaysDirty = false;
	r_currentFrame = (r_currentFrame + 1) % kMaxFramesInFlight;
	return r_frameProfile;
}

void DeferredRenderer::ResetShadowAccumulation()
{
	r_iteration = 0;
}

void DeferredRenderer::Post(render::RenderRequest&& request)
{
	r_requests->Post(std::move(request));
	// The processor's queue is the only handoff: DrawFrame drains it after its
	// own fence wait, so there is nothing to wake. RenderThread does not post
	// into it at the moment of the Editor's call either - it attaches the request
	// to the next published frame and posts it just before drawing that frame, so
	// the request executes with the snapshot of the tick that posted it.
}

void DeferredRenderer::CaptureScreenshot(bool allAttachments,
                                          const std::filesystem::path& directory)
{
	// Mirrors the capture the Application used to drive: an all-attachments dump
	// reads the whole render cache, a plain screenshot uses the overlay output
	// that supplied the last present. The Screenshot methods sync the GPU themselves
	// and log the saved path (or the reason they failed) as they go.
	if (allAttachments)
	{
		const int count =
			r_screenshot->TakeScreenshotAllAttachments(*r_renderCache, r_sceneExtent, 1024, directory);
		// Screenshot already reported the count and the destination directory.
		(void)count;
	}
	else if (r_target->Presents())
	{
		const auto output = OverlayEngine::OutputAttachment();
		if (!r_lastImageIndex || !r_renderCache->HasAttachment(output))
			throw std::runtime_error("[DeferredRenderer] No frame has been presented yet - nothing to capture");
		Image& image = r_renderCache->GetAttachment(output, r_sceneExtent);
		if (!r_screenshot->TakeScreenshot(image, GetSwapchainFormat(),
		                                  GetExtent(), directory))
		{
			throw std::runtime_error("[DeferredRenderer] Failed to capture the composited viewport");
		}
	}
	else
	{
		// Headless: the frame's last image is OverlayOutput, written by the overlay
		// graph. A capture before any drawn frame is a loud failure, never a black
		// PNG (GetAttachment would otherwise create an empty image and read it).
		const AttachmentName output = OverlayEngine::OutputAttachment();
		if (!r_renderCache->HasAttachment(output))
		{
			NEURUS_ERR("[DeferredRenderer] No frame has been drawn yet - nothing to capture");
			return;
		}
		Image& image = r_renderCache->GetAttachment(output, GetExtent());
		if (image.State() == ImageState::Undefined)
		{
			NEURUS_ERR("[DeferredRenderer] Output image has never been written - nothing to capture");
			return;
		}

		std::error_code ec;
		std::filesystem::create_directories(directory, ec);
		const std::filesystem::path path =
			directory / (Screenshot::timestampedFilename("headless", "") + ".png");
		if (!Screenshot::CaptureAttachment(r_device, r_physicalDevice, *r_graphicsQueue,
		                                   r_queueFamilyIndex, image, path.string()))
		{
			NEURUS_ERR("[DeferredRenderer] Headless screenshot failed; see the [Screenshot] log line above.");
		}
	}
}

void DeferredRenderer::SetUploadManager(UploadManager* uploader)
{
	r_requests->SetUploadManager(uploader);
}

void DeferredRenderer::CompileDocument()
{
	GraphUploadResult upload = r_graphUploader->Compile(*r_renderCache);

	const std::uint64_t graphHash = r_graphUploader->DocumentHash();

	r_graphReport = {};
	r_graphReport.graphHash = graphHash;

	if (!upload.graph)
	{
		r_graphReport.diagnostics = upload.errors;
		for (const GraphDiagnostic& diagnostic : upload.errors)
		{
			NEURUS_ERR("[RenderGraph] "
			          << (diagnostic.node.empty() ? std::string("<graph>") : diagnostic.node)
			          << (diagnostic.port.empty() ? std::string{} : "." + diagnostic.port)
			          << ": " << diagnostic.message);
		}
		return;
	}

	r_mainGraph = std::move(*upload.graph);

	r_overlayEngine->SetSceneOutputs(upload.color, upload.depth, upload.objectId);

	r_graphReport.compiled    = true;
	r_graphReport.scenePasses = r_mainGraph.PassCount();

	NEURUS_LOG("[RenderGraph] compiled " << r_mainGraph.PassCount()
	           << " passes, color=" << upload.color
	           << ", hash=" << std::hex << graphHash << std::dec);
}

void DeferredRenderer::WaitIdle()
{
	// Rare event (shutdown, tests), so holding the queue lock across the wait is
	// accepted. On a device with a separate transfer queue that queue is idle
	// here too: every upload waits its own submit before returning.
	r_graphicsQueue->WaitIdle();
}

uint32_t DeferredRenderer::ReadIDBufferPixel(uint32_t x, uint32_t y)
{
	const vk::Extent2D extent = GetExtent();

	if (x >= extent.width || y >= extent.height)
	{
		return 0;
	}

	// A pick is a query, never a producer: it must not create the ID buffer, nor
	// stand in for the geometry pass that writes it. Creating it here (the cache
	// creates lazily on GetAttachment) handed the pick an image no pass had drawn
	// into, and reading that recorded a transition back to UNDEFINED on restore
	// (VUID-VkImageMemoryBarrier2-newLayout-01198) - once per pick, for as
	// long as the renderer stayed idle. This happens for real: a pick that lands
	// right after a resize, before a frame has drawn at the new extent, has no
	// ID buffer to read because the resize dropped the screen-space attachments.
	// The honest answer is "background", i.e. object 0.
	if (!r_overlayEngine->HasObjectId() || !r_renderCache->HasAttachment(AttachmentName::IDBuffer))
	{
		NEURUS_LOG("[DeferredRenderer] ReadIDBufferPixel: no IDBuffer at "
		           << extent.width << "x" << extent.height
		           << " (no frame drawn yet) - returning background");
		return 0;
	}

	const Image& idBuffer = r_renderCache->GetAttachment(AttachmentName::IDBuffer);

	// Stale extent or never written: same answer, for the same reason.
	if (idBuffer.Extent() != r_sceneExtent || idBuffer.State() == ImageState::Undefined ||
	    (!r_lastImageIndex && r_target->Presents()))
	{
		NEURUS_LOG("[DeferredRenderer] ReadIDBufferPixel: IDBuffer holds no "
		           << "content (extent " << idBuffer.Extent().width << "x"
		           << idBuffer.Extent().height << ", state "
		           << static_cast<int>(idBuffer.State()) << ") - returning background");
		return 0;
	}

	// The image is left in its original state on return.
	if (extent != r_sceneExtent)
	{
		x = static_cast<uint32_t>(((2ull * x + 1) * r_sceneExtent.width) / (2ull * extent.width));
		y = static_cast<uint32_t>(((2ull * y + 1) * r_sceneExtent.height) / (2ull * extent.height));
	}
	auto bytes = idBuffer.PickPixel(r_device, r_physicalDevice,
	                                 *r_graphicsQueue, r_queueFamilyIndex,
	                                 x, y);

	if (bytes.size() < sizeof(uint32_t))
	{
		return 0;
	}

	uint32_t objectID;
	std::memcpy(&objectID, bytes.data(), sizeof(objectID));
	return objectID;
}

void DeferredRenderer::HandleResize(uint32_t width, uint32_t height, ResizePhase phase)
{
	const bool wasActive = r_resizePhase != ResizePhase::Settled;
	r_resizePhase = r_target->Presents() ? phase : ResizePhase::Settled;
	r_drewNothing = false;
	if (r_resizePhase != ResizePhase::Settled)
	{
		r_pendingPreview = vk::Extent2D{width, height};
		r_iteration = 0;
		return;
	}

	r_pendingPreview.reset();
	const uint32_t generation = r_targetGeneration;
	resizeOutput(width, height);
	if (wasActive && generation == r_targetGeneration)
		resizeScene(r_target->Extent());  // Release also trims padding when the swapchain already fits.
}

void DeferredRenderer::resizeOutput(uint32_t width, uint32_t height)
{
	const uint32_t oldGen = r_target->Generation();
	r_target->Recreate(width, height);
	if (r_target->Generation() != oldGen)
		recreateTarget();
}

void DeferredRenderer::HandleSurfaceChange(const vk::raii::SurfaceKHR& newSurface)
{
	// A headless target has no surface to replace. RenderThread delivers a
	// handler exception through its promise, so this is a clear failure rather
	// than a silent no-op.
	if (!r_target->Presents())
	{
		throw std::logic_error(
			"DeferredRenderer::HandleSurfaceChange: the headless target has no surface");
	}

	// The old swapchain's images must not be in use while it is destroyed, and
	// this is a rare event (a window/monitor move), so holding the queue lock
	// across the wait is accepted. A separate transfer queue is idle here
	// because every upload waits its own submit.
	r_graphicsQueue->WaitIdle();

	// Preserve current extent to pass to the new swapchain
	const uint32_t width = r_target->Extent().width;
	const uint32_t height = r_target->Extent().height;

	// Destroy the old target (which held a reference to the old surface)
	r_target.reset();
	r_pendingPreview.reset();
	r_resizePhase = ResizePhase::Settled;

	r_target = std::make_unique<SwapchainTarget>(
		r_physicalDevice, r_device, *r_graphicsQueue, newSurface, width, height, r_swapchainMaintenanceEnabled);

	recreateTarget();

	NEURUS_LOG("[DeferredRenderer] Surface changed - swapchain rebuilt "
	           << r_target->Extent().width << "x" << r_target->Extent().height);
}

// ---------------------------------------------------------------------------
// Output target recreation
// ---------------------------------------------------------------------------

vk::Extent2D DeferredRenderer::sceneCapacity(vk::Extent2D viewport) const
{
	if (r_resizePhase != ResizePhase::MouseDrag)
		return viewport;

	// Shrinking and reversing a drag reuse the high-water mark until release.
	const auto grow = [this](uint32_t size, uint32_t capacity) {
		constexpr uint32_t kDragPadding = 64;
		if (size <= capacity)
			return capacity;
		size = std::min(size, r_maxImageExtent);
		return size + std::min(kDragPadding, r_maxImageExtent - size);
	};
	return {grow(viewport.width, r_sceneExtent.width), grow(viewport.height, r_sceneExtent.height)};
}

void DeferredRenderer::resizeScene(vk::Extent2D viewport)
{
	// Clear screen-space attachments (G-Buffer + shadow intensities).
	// Shadow cubemaps survive resize.  Attachments are re-created lazily
	// on first GetAttachment() call in the next frame.
	const vk::Extent2D capacity = sceneCapacity(viewport);
	if (capacity != r_sceneExtent)
		r_renderCache->CleanScreenSpace();
	r_sceneExtent = capacity;

	// Resizing can change the camera projection even when the old images fit.
	// Start a new history for the new view.
	r_iteration = 0;
}

void DeferredRenderer::recreateTarget()
{
	// New swapchain images start undefined; none is a valid capture source yet.
	r_lastImageIndex.reset();
	// Finish submissions using the old per-image resources. Preview keeps the
	// scene attachments live across swapchain generations.
	r_graphicsQueue->WaitIdle();

	const uint32_t newImageCount = r_target->ImageCount();
	if (r_resizePhase == ResizePhase::Settled)
		resizeScene(r_target->Extent());

	// Rebuild render-finished semaphores (one per presented image)
	r_renderFinishedSemaphores.clear();
	if (r_target->Presents())
	{
		for (uint32_t i = 0; i < newImageCount; ++i)
		{
			r_renderFinishedSemaphores.emplace_back(r_device, vk::SemaphoreCreateInfo());
		}
	}

	// Rebuild command buffers if image count changed (the count may differ
	// across surfaces/drivers).
	if (r_commandBuffers.size() != newImageCount)
	{
		r_commandBuffers.clear();
		vk::CommandBufferAllocateInfo cmdBufAlloc(
			*r_commandPool, vk::CommandBufferLevel::ePrimary, newImageCount);
		r_commandBuffers = vk::raii::CommandBuffers(r_device, cmdBufAlloc);

#ifdef _DEBUG
		for (uint32_t i = 0; i < newImageCount; ++i)
		{
			char nameBuf[32];
			snprintf(nameBuf, sizeof(nameBuf), "DeferredRenderer::FrameCmd[%u]", i);
			const vk::DebugUtilsObjectNameInfoEXT nameInfo(
				vk::ObjectType::eCommandBuffer,
				reinterpret_cast<uint64_t>(static_cast<VkCommandBuffer>(*r_commandBuffers[i])),
				nameBuf);
			r_device.setDebugUtilsObjectNameEXT(nameInfo);
			NEURUS_LOG("[DeferredRenderer] CmdBuf[" << i << "] handle=0x"
			          << std::hex << reinterpret_cast<uint64_t>(
			                 static_cast<VkCommandBuffer>(*r_commandBuffers[i]))
			          << std::dec << " name='" << nameBuf << "'");
		}
#endif
	}

	r_targetGeneration = r_target->Generation();
}

// ---------------------------------------------------------------------------
// Frame recording
// ---------------------------------------------------------------------------

void DeferredRenderer::recordFrame(const vk::raii::CommandBuffer& cmdBuf, uint32_t imageIndex,
                                   vk::Extent2D extent, const RenderContext& editorCtx, const FrameWork work)
{
	r_graphCompletionWaits.clear();

	if (work != FrameWork::Sample && work != FrameWork::Overlay)
	{
		throw std::logic_error(
			"DeferredRenderer::recordFrame called with work that draws nothing");
	}

	// An Overlay frame draws over the image a Sample frame produced. At iteration
	// 0 no sample has run since the last restart, so there is nothing to draw
	// over: NextWork() never asks for it, but recordFrame is also reachable
	// directly, so the invariant is checked here rather than assumed.
	if (work == FrameWork::Overlay && r_iteration == 0)
	{
		throw std::logic_error(
			"DeferredRenderer::recordFrame: Overlay frame before any Sample frame");
	}

	cmdBuf.reset();
	vk::CommandBufferBeginInfo beginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit);
	cmdBuf.begin(beginInfo);

	// --- Build per-frame render context ---
	// Fill the render-specific fields into a copy of the caller's context.
	RenderContext ctx = editorCtx;
	ctx.width = extent.width;
	ctx.height = extent.height;
	ctx.frameIndex = r_currentFrame;

	if (work == FrameWork::Sample)
	{
		// --- Refresh the sampling budget ---
		// Read on every sample frame, the only place it is compared against
		// r_iteration. A new value always arrives with an accumulation restart, so
		// this read is what makes the cached copy authoritative for the run.
		r_samplingCount = static_cast<uint32_t>(
			std::max(1, ctx.Frame().Settings().r_sampling_count));

		// --- Temporal shadow accumulation: compute 3D random jitter direction ---
		{
			float x = 2.0f * HaltonSequence::Halton2(r_haltonIndex) - 1.0f;
			float y = 2.0f * HaltonSequence::Halton3(r_haltonIndex) - 1.0f;
			float z = 2.0f * HaltonSequence::Halton5(r_haltonIndex) - 1.0f;
			ctx.planeJitter = glm::vec2(x, y);
			float len = std::sqrt(x * x + y * y + z * z);
			ctx.jitter = (len > 1e-6f) ? glm::vec3(x / len, y / len, z / len) : glm::vec3(0.0f, 0.0f, 1.0f);
		}

		ctx.iteration = r_iteration;

		// Advance the temporal counters for the next sample. An Overlay frame
		// draws no accumulation sample, so it must not touch either counter.
		r_iteration++;
		r_haltonIndex++;
	}
	else
	{
		// Overlay: no jitter, no accumulation sample. iteration is reported so the
		// passes that read it (and the profile) see how converged the image is;
		// jitter stays zero, which is what the unused field means.
		ctx.iteration = r_iteration;
	}

	// --- Per-frame cache updates: one writer, before any pass records ---
	// Both resources live in RenderCache because more than one pass reads them,
	// and a pass that wrote them would make the result depend on pass order.
	// This is the one place that defines what the GPU believes the camera is;
	// DrawFrame's precondition has already proved the frame carries one.
	const RenderFrameSnapshot& frame = ctx.Frame();
	r_renderCache->UpdateCamera(frame.camera.projection, frame.camera.view);

	if (frame.HasDebugDraw())
	{
		// Revision-gated: an unchanged list copies nothing.
		r_renderCache->UpdateDebugDraw(ctx.frameIndex, frame.debugDraw);
	}

	// Unconditional: production always published a gizmo list (empty when nothing
	// is armed), and GizmoCache::Update tolerates an empty list - it writes zero
	// counts, which is what makes a finished gesture's guide vanish.
	r_renderCache->UpdateGizmoDraw(ctx.frameIndex, frame.gizmoDraw);

	// --- Pipeline ---
	// Sample: Geometry -> Shadows -> SSAO -> Lighting -> Compose -> [FXAA], then
	//         the overlay graph over that image.
	// Overlay: the overlay graph alone, over the image the last sample produced.

	// --- Profiling: bracket the whole pipeline with GPU frame timestamps ---
	// One BeginFrame/EndFrame pair covers both graphs, so the overlay passes are
	// timed by the same query pool and land after the scene passes in query and
	// profile order (OverlayEngine appends them to r_frameProfile). GPU per-pass
	// ms are back-filled in DrawFrame after Resolve().
	r_profiler.BeginFrame();
	if (work == FrameWork::Sample && r_mainGraph.PassCount() > 0)
	{
		RenderGraph::NeuralExecution neuralExecution;
		neuralExecution.device = &r_device;
		neuralExecution.queue = r_graphicsQueue;
		neuralExecution.timeoutNs = kFenceTimeoutNs;
		neuralExecution.preference = r_neuralBackend;
		neuralExecution.selection = r_neuralSelection;
		neuralExecution.executor = &r_neuralExecutor;
		const RenderGraph::ParallelExecution parallelExecution{
			&r_device, r_graphicsQueue, r_queueFamilyIndex, nullptr};
		RenderGraph::ExecutionResult execution = r_mainGraph.Execute(
			cmdBuf, *r_renderCache, ctx, r_profiler, r_frameProfile,
			&neuralExecution, &parallelExecution);
		r_graphCompletionWaits = std::move(execution.waits);
	}
	else
		r_frameProfile = FrameProfile{};  // Overlay-only, or no document yet.
	r_profiler.WriteFrameBegin(cmdBuf);
	r_overlayEngine->Execute(cmdBuf, *r_renderCache, ctx, r_profiler, r_frameProfile);

	if (r_target->Presents())
		recordPresentBlit(cmdBuf, imageIndex, extent);

	// --- Profiling: write the GPU frame-end timestamp (covers the final blit) ---
	// EndFrame also advances the profiler's slot cursor, keeping it in lockstep
	// with r_currentFrame.
	r_profiler.EndFrame(cmdBuf);

	// --- End command buffer ---
	cmdBuf.end();

	// --- Profiling: finalize CPU-side aggregate fields ---
	// The graphs populated passes[], cpuRecordMs, drawCalls, dispatches and
	// passCount (the scene graph's from r_mainGraph, the overlay passes appended by
	// OverlayEngine); only gpuTimingAvailable is renderer-owned.
	r_frameProfile.gpuTimingAvailable = r_profiler.Available();
}

void DeferredRenderer::recordPresentBlit(const vk::raii::CommandBuffer& cmdBuf, uint32_t imageIndex, vk::Extent2D extent)
{
	auto& blitSource = r_renderCache->GetAttachment(OverlayEngine::OutputAttachment(), extent);
	const vk::Image overlayImage = *blitSource.ImageHandle();
	const vk::Image swapchainImage = r_target->Image(imageIndex);

	// Barrier 1: Blit source -> TRANSFER_SRC_OPTIMAL.
	//
	// The transition is issued here, by the consumer, not left to whichever pass
	// wrote the image last. A producer that pre-transitions its output to the
	// state it guesses the next consumer wants makes the following consumer's
	// own barrier a no-op: its src scope becomes the guessed access (TransferRead),
	// which names no writes, so the real producer writes are never made visible.
	//
	// Barrier 2: Swapchain image UNDEFINED -> TRANSFER_DST_OPTIMAL
	Barrier::Transition(cmdBuf, blitSource, ImageState::TransferSrc);
	{
		Barrier::Transition(*cmdBuf, swapchainImage,
			ImageState::Undefined, ImageState::TransferDst,
			vk::ImageSubresourceRange(vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1));
	}

	// --- Blit the final image into the swapchain image ---
	{
		vk::ImageBlit blitRegion;
		blitRegion.srcSubresource = vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, 0, 1);
		blitRegion.srcOffsets[0] = vk::Offset3D(0, 0, 0);
		blitRegion.srcOffsets[1] = vk::Offset3D(static_cast<int32_t>(extent.width),
		                                         static_cast<int32_t>(extent.height), 1);
		blitRegion.dstSubresource = vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, 0, 1);
		blitRegion.dstOffsets[0] = vk::Offset3D(0, 0, 0);
		const vk::Extent2D output = r_target->Extent();
		blitRegion.dstOffsets[1] = vk::Offset3D(static_cast<int32_t>(output.width),
		                                         static_cast<int32_t>(output.height), 1);

		cmdBuf.blitImage(overlayImage,
		                 vk::ImageLayout::eTransferSrcOptimal,
		                 swapchainImage,
		                 vk::ImageLayout::eTransferDstOptimal,
		                 blitRegion,
		                 vk::Filter::eLinear);
	}

	// --- Transition swapchain image to PRESENT_SRC_KHR ---
	Barrier::Transition(*cmdBuf, swapchainImage,
		ImageState::TransferDst, ImageState::Present,
		vk::ImageSubresourceRange(vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1));
}

// ---------------------------------------------------------------------------
// Swapchain accessors
// ---------------------------------------------------------------------------

vk::Image DeferredRenderer::GetLastSwapchainImage() const
{
	if (!r_target || !r_lastImageIndex || *r_lastImageIndex >= r_target->ImageCount())
	{
		return vk::Image{};
	}
	return r_target->Image(*r_lastImageIndex);
}

vk::Format DeferredRenderer::GetSwapchainFormat() const
{
	if (!r_target)
	{
		return vk::Format::eUndefined;
	}
	return r_target->Format();
}

} // namespace neurus
