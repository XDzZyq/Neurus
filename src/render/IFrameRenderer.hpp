/**
 * @file IFrameRenderer.hpp
 * @brief What the render thread needs from a renderer, and nothing more.
 *
 * RenderThread drives a renderer through this interface rather than through
 * DeferredRenderer directly, so its loop - the ordering of fence waits, control
 * messages, requests and draws - can be tested headless against a fake.
 *
 * Every method here is called from ONE thread at a time: the render thread once
 * it is running, or the main thread while no render thread exists. None of them
 * is thread-safe on its own; RenderThread is what serialises them.
 *
 * Call-order contract RenderThread honours, and an implementation may rely on:
 * HandleResize, HandleSurfaceChange, ReadIDBufferPixel and CaptureScreenshot are
 * only called after WaitForFrameSlot() returned true, i.e. when the GPU no
 * longer uses anything the previous frame submitted. Post() is the exception: it
 * may arrive at any time, from any thread.
 */

#pragma once

#include "RenderControl.hpp"
#include "render_api/ProfilingData.hpp"
#include "render_api/RenderRequestSink.hpp"

#include <vulkan/vulkan_raii.hpp>

#include <cstdint>
#include <filesystem>

namespace neurus {

struct RenderContext;

/**
 * @brief What the next DrawFrame() would do, so the render thread knows how to
 *        wait for its frame.
 */
enum class FrameWork
{
	Sample,   ///< Accumulation not converged: scene + overlays. Reuse the last frame if none is new.
	Overlay,  ///< Converged, overlays stale: overlays only, over the converged scene image.
	Idle,     ///< Converged, nothing stale: draw nothing until a request or control arrives.
	Retry,    ///< The last DrawFrame drew nothing (no camera, acquire failed): wait for a new frame.
};

/**
 * @brief Renderer operations the render thread sequences.
 *
 * Post() (inherited) is the one method that may be called from another thread
 * concurrently with the rest: implementations back it with a thread-safe queue.
 * Requests are executed by DrawFrame, after its own fence wait and before it
 * draws, so there is no separate drain for the caller to sequence.
 */
class IFrameRenderer : public render::RenderRequestSink
{
public:
	~IFrameRenderer() override = default;

	/**
	 * @brief Block until the frame slot about to be reused is free on the GPU.
	 * @return False on timeout (a hung GPU); nothing may touch GPU resources then.
	 */
	virtual bool WaitForFrameSlot() = 0;

	/**
	 * @brief Draw one frame: acquire, record, submit, present.
	 * @param ctx  Context whose snapshot points at the frame to draw.
	 * @return The latest profile, valid until the next call.
	 *
	 * Every request posted before the call executes first, FIFO, in one batch:
	 * this is the only place requests run, and it runs them after its own fence
	 * wait so no recorded frame still reads what a handler replaces.
	 */
	virtual const FrameProfile& DrawFrame(const RenderContext& ctx) = 0;

	/**
	 * @brief The work the next DrawFrame() performs, given the requests and
	 *        controls handled so far.
	 *
	 * Accumulation runs r_sampling_count scene frames after every restart
	 * (any request other than render::RedrawOverlaysRequest, a resize, a surface change),
	 * then stops. DrawFrame() performs exactly this work.
	 */
	virtual FrameWork NextWork() const = 0;

	/** @brief Change neural execution on the render thread and restart scene sampling. */
	virtual void HandleNeuralBackend(NeuralBackend backend) = 0;

	/** @brief Preview the new projection in retained attachments, or settle at native resolution. */
	virtual void HandleResize(uint32_t width, uint32_t height, ResizePhase phase = ResizePhase::Settled) = 0;

	/** @brief Rebuild the swapchain on a new surface the caller keeps alive. */
	virtual void HandleSurfaceChange(const vk::raii::SurfaceKHR& newSurface) = 0;

	/**
	 * @brief Read the object id under one pixel of the ID buffer.
	 * @return The id, or 0 for background, out of bounds or failure.
	 */
	virtual uint32_t ReadIDBufferPixel(uint32_t x, uint32_t y) = 0;

	/** @brief Current swapchain extent in physical pixels. */
	virtual vk::Extent2D GetExtent() const = 0;

	/**
	 * @brief Write the last presented image, or every attachment, to disk.
	 * @param allAttachments  Capture every attachment when true, or the composited viewport when false.
	 * @param directory       Destination root, created on demand. Carried as a
	 *                        value so this layer stays Qt-free (only the
	 *                        Application knows the executable directory).
	 */
	virtual void CaptureScreenshot(bool allAttachments,
	                               const std::filesystem::path& directory) = 0;

	/** @brief Idle the graphics queue; called once on shutdown. */
	virtual void WaitIdle() = 0;

protected:
	IFrameRenderer() = default;
};

} // namespace neurus
