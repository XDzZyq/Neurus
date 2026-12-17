/**
 * @file GPUProfiler.hpp
 * @brief Section-based GPU timestamp profiler owned by the RenderGraph.
 *
 * The profiler brackets each frame and each pass with GPU timestamp queries:
 *   BeginFrame → WriteFrameBegin → (BeginPass/EndPass)* → EndFrame → Resolve
 *
 * BeginFrame() clears the current slot's section list and marks the frame's
 * query reset + begin timestamp pending. WriteFrameBegin(cmd) is idempotent
 * within a frame and records the slot reset and frame-begin timestamp into
 * whichever command buffer is submitted first; parallel node submissions wait
 * on that pre-command buffer's timeline so the reset precedes every pass query.
 * The RenderGraph either drives BeginPass/EndPass sequentially around every
 * pass->Record(), or reserves sections deterministically on the main thread
 * with ReservePass() and records the timestamps concurrently from per-node
 * command buffers with WritePassBegin()/WritePassEnd(). DeferredRenderer drives
 * BeginFrame/EndFrame and calls Resolve() once the frame slot's fence has
 * signaled.
 *
 * Query layout per frame slot (queriesPerFrame = 2 + 2 * kMaxPasses):
 *   slotBase + 0            frame begin (eTopOfPipe)
 *   slotBase + 1            frame end   (eBottomOfPipe)
 *   slotBase + 2 + 2*i + 0  pass i begin
 *   slotBase + 2 + 2*i + 1  pass i end
 *
 * The profiler owns its own slot cursor (advanced in EndFrame), which stays in
 * lockstep with the renderer's frame-in-flight index because BeginFrame/
 * EndFrame are called exactly once per successfully recorded frame. Resolve()
 * reads the slot about to be reused this frame (its fence has already
 * signaled), giving results a 1-2 frame lag by design. A per-slot "written"
 * guard skips never-recorded slots so the first reads never touch an
 * uninitialized query (VUID-vkGetQueryPoolResults-None-09401).
 *
 * Opt-in: the pool is only created when the device reports
 * `timestampComputeAndGraphics` and the graphics queue family supports
 * timestamps. When unavailable every method is a safe no-op and Resolve()
 * returns false.
 */

#pragma once

#include <vulkan/vulkan_raii.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace neurus {

class GPUProfiler
{
public:
	/** @brief Upper bound on instrumented passes per frame slot. */
	static constexpr uint32_t kMaxPasses = 64;

	/** @brief Reserved-pass index returned when a section cannot be reserved. */
	static constexpr uint32_t kInvalidSection = UINT32_MAX;

	/** @brief One resolved pass timing (name + GPU ms), returned by Sections(). */
	struct SectionTime
	{
		std::string name;
		double      gpuMs = 0.0;
	};

	GPUProfiler() = default;
	~GPUProfiler() = default;

	GPUProfiler(const GPUProfiler&)            = delete;
	GPUProfiler& operator=(const GPUProfiler&) = delete;
	GPUProfiler(GPUProfiler&&) noexcept = default;
	GPUProfiler& operator=(GPUProfiler&&) noexcept = default;

	/**
	 * @brief Creates the timestamp query pool.
	 *
	 * Safe to call once at renderer construction; leaves Available() == false
	 * when the device or graphics queue family does not support timestamps.
	 */
	void Initialize(const vk::raii::Device& device,
	                const vk::raii::PhysicalDevice& physicalDevice,
	                uint32_t graphicsQueueFamily,
	                uint32_t maxFramesInFlight);

	/** @brief True when the device supports GPU timestamp queries. */
	bool Available() const { return m_available; }

	/**
	 * @brief Begins a frame: clears the current slot's section list and marks
	 *        the query reset + frame-begin timestamp pending; records no
	 *        commands.
	 */
	void BeginFrame();

	/**
	 * @brief Writes the pending query reset and frame-begin timestamp into @p cmd.
	 *
	 * Idempotent within a frame: only the first call records the commands.
	 */
	void WriteFrameBegin(vk::CommandBuffer cmd);

	/** @brief Opens a pass section and writes its begin timestamp (sequential). */
	void BeginPass(vk::CommandBuffer cmd, std::string_view name);

	/** @brief Closes the current pass section and writes its end timestamp (sequential). */
	void EndPass(vk::CommandBuffer cmd);

	/**
	 * @brief Reserves a pass section for the current frame slot.
	 *
	 * Main-thread only. Returns the reserved section index used by
	 * WritePassBegin()/WritePassEnd(), or kInvalidSection on overflow or when
	 * profiling is unavailable.
	 */
	uint32_t ReservePass(std::string_view name);

	/** @brief Writes a reserved section's begin timestamp (thread-safe). */
	void WritePassBegin(vk::CommandBuffer cmd, uint32_t section) const;

	/** @brief Writes a reserved section's end timestamp (thread-safe). */
	void WritePassEnd(vk::CommandBuffer cmd, uint32_t section) const;

	/**
	 * @brief Ends a frame: writes the frame-end timestamp and advances the
	 *        internal slot cursor to the next frame-in-flight.
	 */
	void EndFrame(vk::CommandBuffer cmd);

	/**
	 * @brief Reads back the slot about to be reused this frame.
	 *
	 * Must be called after that slot's fence has signaled (before BeginFrame).
	 * Populates Sections() and FrameGPUMs() on success.
	 *
	 * @return false when results are not ready (startup / skipped slot) so the
	 *         caller keeps the previous profile.
	 */
	bool Resolve();

	/** @brief Per-pass GPU timings from the last successful Resolve(). */
	const std::vector<SectionTime>& Sections() const { return m_resolved; }

	/** @brief Total GPU frame time (ms) from the last successful Resolve(). */
	double FrameGPUMs() const { return m_resolvedFrameMs; }

private:
	/** @brief One instrumented pass: its two query slots within the pool. */
	struct Section
	{
		std::string name;
		uint32_t    beginQuery = 0;
		uint32_t    endQuery   = 0;
	};

	static uint32_t QueriesPerFrame() { return 2 + 2 * kMaxPasses; }
	uint32_t SlotBase(uint32_t slot) const { return slot * QueriesPerFrame(); }

	std::unique_ptr<vk::raii::QueryPool> m_pool;
	bool     m_available = false;
	double   m_timestampPeriodNs = 1.0;
	uint32_t m_maxFramesInFlight = 2;

	uint32_t m_currentSlot = 0; ///< Slot used by the frame currently recording.
	bool     m_frameBeginPending = false;
	uint32_t m_activeSection = kInvalidSection; ///< Active sequential section.

	std::vector<std::vector<Section>> m_slotSections; ///< Per-slot open/closed sections.
	std::vector<uint8_t>              m_written;       ///< Per-slot: recorded at least once.

	// --- Resolve output (last successful readback) ---
	std::vector<SectionTime> m_resolved;
	double                   m_resolvedFrameMs = 0.0;
	mutable std::vector<uint64_t> m_results;           ///< Scratch readback buffer.
};

} // namespace neurus
