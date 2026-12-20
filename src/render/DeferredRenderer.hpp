/**
 * @file DeferredRenderer.hpp
 * @brief Deferred rendering pipeline - GeometryPass → LightingPass → composite to swapchain.
 *
 * DeferredRenderer owns the full deferred pipeline and all scene GPU resources:
 *   - Swapchain management (reuses neurus::Swapchain)
 *   - RenderCache (G-Buffer, HDRColor, overlay output)
 *   - GeometryPass (writes mesh geometry to G-Buffer MRT)
 *   - LightingPass (compute PBR lighting from G-Buffer into HDRColor)
 *   - Camera UBO data, mesh vertex/index buffers, light SSBO
 *   - OverlayEngine (selection outline, debug overlay, gizmo) - a separate graph
 *     over the scene graph's tail image
 *   - Blit of the overlay output to the swapchain image for presentation
 *
 * Progressive accumulation: DrawFrame() draws at most r_sampling_count scene
 * frames after every restart, then stops. What is left to do is published by
 * NextWork() so the render thread can wait for the right thing: another sample,
 * a redraw of the overlays only, or nothing at all.
 *
 * Construction creates all Vulkan resources. DrawFrame() is the per-frame entry
 * point, driven either by a QTimer in single-threaded mode or by RenderThread
 * once the renderer runs on its own thread.
 *
 * Implements IFrameRenderer, the interface RenderThread sequences; it is also
 * the single-threaded render::RenderRequestSink the Editor posts to directly.
 *
 * Non-copyable, non-movable (holds references to borrowed Vulkan objects).
 */

#pragma once

#include "FramesInFlight.hpp"
#include "GPUProfiler.hpp"
#include "IFrameRenderer.hpp"
#include "render_api/ProfilingData.hpp"
#include "render_api/NeuralPassExecutor.hpp"
#include "neurus_bridge/VulkanInterop.hpp"
#include "RenderCache.hpp"
#include "TimelineSemaphore.hpp"
#include "passes/Pass.hpp"
#include "core/RenderConfig.hpp"
#include "render_api/RenderContext.hpp"
#include "OutputTarget.hpp"
#include "render_graph/GraphUploader.hpp"
#include "render_graph/RenderGraph.hpp"

#include <vulkan/vulkan_raii.hpp>

#include <glm/glm.hpp>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace neurus {

// --- Forward declarations ---
class BuiltInRenderData;
class RenderCache;
class VertexBuffer;
class IndexBuffer;
class GPUBuffer;
class Camera;
class Scene;
class Mesh;
class Image;
class Environment;
class GeometryPass;
class LightingPass;
class SSAOPass;
class ShadowDepthPass;
class ShadowIntensityPass;
class ComposePass;
class FXAAPass;
class OverlayEngine;
class PassFactory;
struct CameraUBOData;
class UploadManager;
class RenderRequestProcessor;
class Screenshot;
class SharedQueue;

/**
 * @brief Deferred renderer orchestrating GeometryPass → LightingPass → composite.
 */
class DeferredRenderer : public IFrameRenderer
{
public:
	/**
	 * @brief Creates the full deferred pipeline.
	 *
	 * @param device           Logical device (borrowed, must outlive this object).
	 * @param physicalDevice   Physical device (borrowed).
	 * @param graphicsQueue    Serialised graphics queue (borrowed, must outlive
	 *                         this object) for submits, presents and readbacks.
	 * @param queueFamilyIndex Queue family for command pool creation.
	 * @param surface          Presentation surface (borrowed, must outlive swapchain).
	 * @param width            Initial window width.
	 * @param height           Initial window height.
	 * @param renderDefaults   Shared CPU defaults, or null for a local provider.
	 */
	DeferredRenderer(const vk::raii::Device& device,
	                 const vk::raii::PhysicalDevice& physicalDevice,
	                 SharedQueue& graphicsQueue,
	                 uint32_t queueFamilyIndex,
	                 const vk::raii::SurfaceKHR& surface,
	                 uint32_t width,
	                 uint32_t height,
	                 std::shared_ptr<const BuiltInRenderData> renderDefaults = {},
	                 bool swapchainMaintenanceEnabled = false,
	                 bridge::VulkanInteropPlan vulkanInterop = {});

	/**
	 * @brief Creates the pipeline for a windowless (headless) renderer.
	 *
	 * Identical to the surface constructor except that nothing is acquired or
	 * presented: frames are recorded and submitted, and the last image of a
	 * frame is the OverlayOutput attachment, which a capture reads back. No
	 * VK_KHR_swapchain extension and no surface are required.
	 *
	 * @param extent Initial render extent in pixels.
	 * @param renderDefaults Shared CPU defaults, or null for a local provider.
	 */
	DeferredRenderer(const vk::raii::Device& device,
	                 const vk::raii::PhysicalDevice& physicalDevice,
	                 SharedQueue& graphicsQueue,
	                 uint32_t queueFamilyIndex,
	                 vk::Extent2D extent,
	                 std::shared_ptr<const BuiltInRenderData> renderDefaults = {},
	                 bridge::VulkanInteropPlan vulkanInterop = {});

	~DeferredRenderer();

	// --- Non-copyable, non-movable ---
	DeferredRenderer(const DeferredRenderer&) = delete;
	DeferredRenderer& operator=(const DeferredRenderer&) = delete;
	DeferredRenderer(DeferredRenderer&&) = delete;
	DeferredRenderer& operator=(DeferredRenderer&&) = delete;

	/**
	 * @brief Draws one frame: acquire, record, submit, present.
	 *
	 * Performs exactly NextWork(): a Sample frame runs the scene graph and then
	 * the overlay graph, an Overlay frame runs the overlay graph only, an Idle
	 * frame returns without acquiring a swapchain image at all. Fills in the
	 * render-specific fields of @p ctx from the swapchain and handles swapchain
	 * recreation on VK_ERROR_OUT_OF_DATE_KHR. Safe to call repeatedly
	 * (fence-guarded, kMaxFramesInFlight frames in flight).
	 *
	 * @param ctx RenderContext with the scene set.
	 * @return The latest frame profile (owned by the renderer; valid until the
	 *         next DrawFrame call).
	 */
	const FrameProfile& DrawFrame(const RenderContext& ctx) override;

	/**
	 * @brief What the next DrawFrame() will do.
	 *
	 * Order, and why:
	 * - Retry when the last DrawFrame drew nothing (no camera, a failed acquire,
	 *   a swapchain that went out of date). The caller must wait for a new frame
	 *   rather than spin, and must not treat the frame it holds as drawn.
	 * - Sample while fewer than N scene frames have been accumulated since the
	 *   last restart, where N = max(1, RenderConfig::r_sampling_count) as read on
	 *   the last sample frame. A change to it always arrives with a restart, so
	 *   the cached value is never stale by the time it is compared.
	 * - Overlay when accumulation has converged but an overlay-only change is
	 *   pending: redraw the overlays over the converged scene image.
	 * - Idle otherwise: nothing to draw until a request or control arrives.
	 */
	FrameWork NextWork() const override;

	/**
	 * @brief Blocks until the frame slot about to be reused is free on the GPU.
	 *
	 * Extracted from the top of DrawFrame so RenderThread can gate control
	 * messages and request drains on the same fence wait a draw would do. The
	 * fence is reset only on the submit path in DrawFrame, never here, so a
	 * caller may wait, skip the frame, and wait again without deadlocking.
	 *
	 * A successful wait also releases the scene tables that slot's frame held:
	 * the fence signaling is the only proof the GPU is done reading them.
	 *
	 * @return False on timeout (a hung GPU); nothing may touch GPU resources then.
	 */
	bool WaitForFrameSlot() override;

	/** @brief Blocks until the graphics queue completes its work. */
	void WaitIdle() override;

	/** @brief Returns the graphics queue. */
	SharedQueue& GetGraphicsQueue() const { return *r_graphicsQueue; }

	/** @brief Returns the graphics queue family index. */
	uint32_t GetGraphicsQueueFamily() const { return r_queueFamilyIndex; }

	/** @brief Returns the current output extent. */
	vk::Extent2D GetExtent() const override { return r_target ? r_target->Extent() : vk::Extent2D{800, 600}; }

	/**
	 * @brief Returns the last presented swapchain image, or null before presentation.
	 *
	 * Presentation owns this image until the swapchain acquires it again.
	 * Use CaptureScreenshot for readback of the composited frame.
	 *
	 * @return vk::Image handle, or VK_NULL_HANDLE when the current swapchain
	 *         has no successfully presented frame.
	 */
	vk::Image GetLastSwapchainImage() const;

	/** @brief Returns the current swapchain image format. */
	vk::Format GetSwapchainFormat() const;

	/**
	 * @brief Returns a reference to the RenderCache for external access.
	 */
	RenderCache& GetRenderCache() { return *r_renderCache; }

	const vk::raii::Device& GetDevice() const { return r_device; }

	/**
	 * @brief The frame timeline value the GPU has completed.
	 *
	 * Every frame submit signals the next value of the render timeline, so this
	 * counter is a high-water mark of finished frames: a frame whose value is at
	 * or below it may be overwritten by the CPU. A plain counter read, not a
	 * wait - safe to call from any thread, and the only progress query a
	 * non-render thread needs.
	 *
	 * @return The highest frame value the GPU has signalled so far (0 before
	 *         the first submitted frame).
	 */
	uint64_t CompletedFrameValue() const { return r_renderTimeline.Value(); }

	/**
	 * @brief Reads a single pixel from the IDBuffer attachment and returns the object ID.
	 *
	 * The readback is its own submission through the shared queue and waits that
	 * submission before mapping the result, so the IDBuffer from the most recent
	 * frame is what gets read without idling the device. The readback restores
	 * the image to the state it entered in, within the same submission.
	 *
	 * @param x Pixel x-coordinate (0 = left edge).
	 * @param y Pixel y-coordinate (0 = top edge, Vulkan convention).
	 * @return Object ID at the pixel (0 = background / no object), or 0 on OOB/failure.
	 *         Also 0 when no ID buffer exists at the current extent or it has
	 *         never been drawn into - a pick is a query, it never creates one.
	 */
	uint32_t ReadIDBufferPixel(uint32_t x, uint32_t y) override;

	/**
	 * @brief Queue a live preview or apply a settled viewport size.
	 *
	 * @param width  New window width in pixels.
	 * @param height New window height in pixels.
	 * @param phase Mouse drags may grow the scene allocation before settling.
	 */
	void HandleResize(uint32_t width, uint32_t height, ResizePhase phase = ResizePhase::Settled) override;

	/**
	 * @brief Handles viewport recreation by rebuilding the swapchain with a new surface.
	 *
	 * Rebuilds all dependent resources (attachments, semaphores, command buffers).
	 *
	 * @param newSurface New presentation surface.
	 */
	void HandleSurfaceChange(const vk::raii::SurfaceKHR& newSurface) override;

	/**
	 * @brief Resets shadow accumulation, so the next frame overwrites (alpha = 1).
	 */
	void ResetShadowAccumulation();

	/**
	 * @brief Post one GPU request for the renderer to execute at the next drain.
	 *
	 * The only entry point the Editor uses to drive the renderer's GPU state:
	 * upload a mesh, allocate a light's shadow maps, regenerate IBL, rewrite the
	 * lighting SSBOs, warm a pipeline, drop the outgoing scene, reset
	 * accumulation. Requests are executed FIFO by the next DrawFrame, after its
	 * fence wait (see RenderRequests.hpp). Returns at once; nothing blocks the
	 * caller, and a caller with no frame to draw simply leaves the request queued.
	 *
	 * @param request  The request; moved into the queue, never copied.
	 */
	void Post(render::RenderRequest&& request) override;

	/**
	 * @brief Write the last presented image, or every attachment, to disk.
	 *
	 * Owns a Screenshot built in the constructor from the same device, physical
	 * device, queue and family the renderer draws with; the Screenshot's own
	 * capture methods do the GPU sync (a blocking submit per readback) internally.
	 *
	 * @param allAttachments  Capture every attachment when true, or the composited viewport when false.
	 * @param directory       Destination root, created on demand.
	 */
	void CaptureScreenshot(bool allAttachments,
	                       const std::filesystem::path& directory) override;

	/**
	 * @brief Sets the upload service the request executor uses (non-owning).
	 *
	 * Called by the Application once the UploadManager exists. The executor is
	 * built in this object's constructor, before the UploadManager, so it starts
	 * without one and a mesh/light/environment request posted before this call
	 * is logged once and skipped.
	 *
	 * @param uploader  Upload service, borrowed; must outlive this renderer.
	 */
	void SetUploadManager(UploadManager* uploader);

	/// @brief Renderer-owned neural execution callbacks; supplied by ApplicationCore.
	void SetNeuralExecutor(render::NeuralPassExecutor executor);
	void HandleNeuralBackend(NeuralBackend backend) override;

private:
	/**
	 * @brief Records one frame's work into a command buffer.
	 *
	 * Rebuilds the scene graph when the pipeline signature changes, then records
	 * exactly @p work: Sample runs the scene graph followed by the overlay graph,
	 * Overlay runs the overlay graph only. Both end with the OverlayOutput ->
	 * swapchain blit, because the scene image is never presented directly.
	 *
	 * @param cmdBuf     Command buffer to record into.
	 * @param imageIndex Output image index being rendered into.
	 * @param extent     Extent of this frame, from the acquired target image.
	 * @param editorCtx  Render context (scene set; width/height/frameIndex blank).
	 * @param work       Sample or Overlay - never Idle/Retry, which draw nothing.
	 */
	void recordFrame(const vk::raii::CommandBuffer& cmdBuf, uint32_t imageIndex,
	                 vk::Extent2D extent, const RenderContext& editorCtx, FrameWork work);

	/** @brief Rebuilds sync objects and command buffers after a target resize. */
	void recreateTarget();
	void resizeOutput(uint32_t width, uint32_t height);
	void resizeScene(vk::Extent2D viewport);
	void recordPresentBlit(const vk::raii::CommandBuffer& cmdBuf, uint32_t imageIndex, vk::Extent2D extent);
	vk::Extent2D sceneCapacity(vk::Extent2D viewport) const;

	/**
	 * @brief Common pipeline construction shared by both constructors.
	 *
	 * Requires r_target to be set; allocates the passes, the graph, command
	 * buffers and the sync objects the target needs.
	 */
	void InitializePipeline(std::shared_ptr<const BuiltInRenderData> renderDefaults);

	/** @brief Shared member initialisation; the public constructors delegate. */
	DeferredRenderer(const vk::raii::Device& device,
	                 const vk::raii::PhysicalDevice& physicalDevice,
	                 SharedQueue& graphicsQueue,
	                 uint32_t queueFamilyIndex,
	                 bridge::VulkanInteropPlan vulkanInterop);

	/**
	 * @brief Waits every in-flight frame fence, so no recorded frame is still
	 *        reading the resources a handler is about to replace or free.
	 *
	 * A drain that observes every fence also releases the scene tables those
	 * frames held - the fences are the proof the GPU is done with them.
	 *
	 * On a failed wait (timeout, device loss) it logs the result and falls back
	 * to an idle queue: the caller must be able to release what it replaces, and
	 * a fence that never signals cannot prove the GPU is done.
	 */
	void DrainInFlightFrames();

	/**
	 * @brief Resolves the neural backend selection eagerly from the current preference.
	 *
	 * @param evictedSynchronize Optional callback used instead of the current
	 *        executor's hooks when replacing/removing an executor (the accelerator
	 *        being torn down belongs to the old callbacks).
	 */
	void ResolveNeuralBackend(std::function<void()> evictedSynchronize = {});

	/** @brief Creates the command pool (static helper for init-list use). */
	static vk::raii::CommandPool createCommandPool(const vk::raii::Device& device,
	                                               uint32_t queueFamilyIndex);

	// --- Borrowed objects ---
	const vk::raii::Device& r_device;
	const vk::raii::PhysicalDevice& r_physicalDevice;
	SharedQueue* r_graphicsQueue = nullptr;
	render::NeuralPassExecutor r_neuralExecutor;
	bridge::VulkanInteropPlan r_vulkanInterop;
	NeuralBackend r_neuralBackend = NeuralBackend::Automatic;
	bridge::BackendSelection r_neuralSelection{bridge::Backend::CPU, 0, {}};
	bridge::DeviceUUID r_neuralDeviceUUID{};
	/// @brief Latches the CUDA storage-export fallback log so its reason is
	///        reported once while the preference keeps resolving to CUDA.
	bool r_loggedCudaStorageFallback = false;
	StorageBufferMode r_lightingStorageMode = StorageBufferMode::DeviceLocal;
	vk::ExternalMemoryHandleTypeFlagBits r_externalMemoryHandleType{};
	uint32_t r_queueFamilyIndex;

	// --- Output target (swapchain or headless) ---
	std::unique_ptr<OutputTarget> r_target;

	// --- Deferred pipeline ---
	std::unique_ptr<RenderCache> r_renderCache;
	// Screenshot capture service; declared right after r_renderCache so it is
	// destroyed BEFORE the cache it reads during an all-attachments capture.
	std::unique_ptr<Screenshot> r_screenshot;
	// --- Polymorphic pass container (owning) ---
	std::unique_ptr<PassFactory> r_passFactory;

	// Retains and maps the published CPU document onto the passes above.
	std::unique_ptr<GraphUploader> r_graphUploader;

	// --- Cached raw pointers for zero-cost access (non-owning) ---

	// --- Overlay graph (owned) ---
	// Selection outline, debug overlay and gizmo, in their own RenderGraph over
	// the scene graph's tail image. Separate so an overlay-only change redraws
	// over the converged image without re-running a single scene pass; see
	// OverlayEngine.hpp for the graph shape.
	std::unique_ptr<OverlayEngine> r_overlayEngine;

	// --- RenderGraph (the active pipeline) ---
	// Compile-once-per-document DAG holding the whole deferred pipeline; recordFrame
	// dispatches it and compiles it only when the document or its shaders change.
	RenderGraph r_mainGraph;

	struct GraphCompileKey
	{
		std::uint64_t documentHash;
		std::uint64_t shaderGeneration;
		bool operator==(const GraphCompileKey&) const = default;
	};
	std::optional<GraphCompileKey> r_lastGraphCompile;

	/// @brief Builds the scene graph and stores the verdict in LastGraphReport().
	void CompileDocument();

public:
	/// @brief Last compile verdict, including the diagnostics the caller reports.
	struct GraphCompileReport
	{
		bool                         compiled = false;
		std::uint64_t                graphHash = 0;
		size_t                       scenePasses = 0;
		std::vector<GraphDiagnostic> diagnostics;
	};

	/// @brief Last compile verdict, for tests and the command layer.
	const GraphCompileReport& LastGraphReport() const { return r_graphReport; }

	/// @brief Number of passes in the live scene graph.
	size_t ScenePassCount() const { return r_mainGraph.PassCount(); }

private:
	GraphCompileReport r_graphReport;

	// --- Command pool ---
	vk::raii::CommandPool r_commandPool;

	// --- Command buffers (one per swapchain image, reused each frame) ---
	std::vector<vk::raii::CommandBuffer> r_commandBuffers;

	// --- Synchronization ---
	/**
	 * @brief Frames in flight, as declared in FramesInFlight.hpp.
	 *
	 * An alias, not a second constant: the frame data pool and the per-frame
	 * descriptor sets must agree with this class on one number. The reason it
	 * is 1 lives with the constant.
	 */
	static constexpr uint32_t kMaxFramesInFlight = neurus::kMaxFramesInFlight;
	/// Deadlock guard, not a frame budget: a Debug build with validation layers
	/// spends ~600 ms per frame here, so a short timeout would fire routinely.
	/// Only a genuinely hung GPU should trip this.
	static constexpr uint64_t kFenceTimeoutNs = 5'000'000'000;

	/**
	 * @brief GPU timeline signalled once per submitted frame.
	 *
	 * Every submit signals `++r_nextFrameValue`, so CompletedFrameValue() is a
	 * monotonic high-water mark of finished frames - readable from the main
	 * thread without touching a fence the render thread owns. Never recreated
	 * with the swapchain: the values must keep climbing across a resize.
	 */
	TimelineSemaphore r_renderTimeline;
	/// @brief The last value handed to a frame submit (0 = none submitted yet).
	///
	/// Pre-incremented before the submit, so this names the value the frame *is
	/// about to* signal - it says nothing about the GPU having finished it. A
	/// submit that fails after the increment leaves a gap, which is harmless:
	/// later frames signal larger values and the counter only ever moves
	/// forward, so a skipped value is never waited for.
	uint64_t r_nextFrameValue = 0;

	std::vector<vk::raii::Fence> r_inFlightFences;
	std::vector<vk::raii::Semaphore> r_imageAvailableSemaphores;
	std::vector<vk::raii::Semaphore> r_renderFinishedSemaphores;
	uint32_t r_currentFrame = 0;
	uint32_t r_targetGeneration = 0;
	vk::Extent2D r_sceneExtent{};
	std::optional<vk::Extent2D> r_pendingPreview;
	ResizePhase r_resizePhase = ResizePhase::Settled;
	bool r_swapchainMaintenanceEnabled = false;
	uint32_t r_maxImageExtent = 0;

	/**
	 * @brief The scene tables one submitted frame drew with.
	 *
	 * A request may replace or drop a table entry while the GPU still reads the
	 * geometry it displaced, so each frame keeps the tables it recorded against
	 * until its fence is seen signalled. Empty means nothing is held.
	 */
	struct HeldTables
	{
		std::shared_ptr<const MeshTable>        meshes;
		std::shared_ptr<const EnvironmentTable> environments;
	};

	/// @brief Per-slot held tables. Declared after r_renderCache so they are
	///        destroyed before it: each frame's tables are a borrowed view of the
	///        cache's, so they are released first, while the device the entries
	///        came from is still alive. ~DeferredRenderer waits the queue idle
	///        before any member dies, so no submitted frame is still reading
	///        them by then.
	std::array<HeldTables, kMaxFramesInFlight> r_heldTables;

	// --- Last presented image; invalidated whenever the target is rebuilt ---
	std::optional<uint32_t> r_lastImageIndex;

	// --- Temporal accumulation state ---
	uint32_t r_haltonIndex = 0;
	uint32_t r_iteration = 0;

	/// @brief Scene frames to accumulate after a restart; max(1, r_sampling_count).
	///
	/// Refreshed on every sample frame, which is the only place it is compared
	/// against r_iteration and the only place a change can matter: a new
	/// r_sampling_count always arrives with an accumulation restart, so the next
	/// comparison uses the fresh value.
	uint32_t r_samplingCount = 64;

	/// @brief An overlay-only redraw is pending (a render::RedrawOverlaysRequest arrived).
	bool r_overlaysDirty = false;

	/// @brief The last DrawFrame drew nothing (no camera, failed acquire).
	///        NextWork() reports Retry while set, so the caller waits for a new
	///        frame instead of redrawing a stale one.
	bool r_drewNothing = false;

	// --- Per-frame profiling (always on; RenderGraph drives GPU sections) ---
	// r_profiler owns the GPU timestamp query pool and per-pass sections;
	// RenderGraph::Execute brackets each pass with BeginPass/EndPass and folds
	// PassStats into r_frameProfile. DrawFrame calls Resolve() after the frame
	// slot's fence signals and back-fills the resolved GPU ms into r_frameProfile
	// once recordFrame has repopulated the pass list (1-2 frame lag by design).
	GPUProfiler r_profiler;
	FrameProfile r_frameProfile;
	/// @brief Timeline waits from the parallel scene graph for this frame's submit.
	std::vector<RenderGraph::CompletionWait> r_graphCompletionWaits;
	bool r_gpuResolved = false; ///< Last Resolve() produced fresh GPU sections.

	/// @brief Latches the "no active camera" report so it is logged once, not
	///        once per frame, while the unrenderable scene is on screen.
	bool r_reportedNoCamera = false;

	// --- Editor-posted GPU requests (drained at the top of DrawFrame) ---
	// The processor owns the queue and the executor. It borrows the cache and
	// the geometry pass, both declared before it, so it is destroyed first.
	std::unique_ptr<RenderRequestProcessor> r_requests;

};

} // namespace neurus
