/**
 * @file RenderControl.hpp
 * @brief Control messages the main thread sends the render thread.
 *
 * Distinct from render::RenderRequest on purpose. A render::RenderRequest is Editor-owned GPU
 * state (uploads, resets) that the Editor posts and never waits for. A control
 * message is application plumbing - window size, surface, picking, screenshots -
 * that RenderThread executes itself between frames, after the frame slot's
 * fence, and some of which the caller waits on through a promise.
 *
 * Every alternative is a value; the variant is move-only because some carry a
 * std::promise. A message that is never executed (posted after the thread
 * stopped, or still pending when it stops) is destroyed, which breaks its
 * promise, so a waiting caller sees std::future_error instead of hanging.
 */

#pragma once

#include "neurus_bridge/Backend.hpp"

#include <vulkan/vulkan_raii.hpp>

#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <variant>

namespace neurus {

enum class ResizePhase { Settled, Preview, MouseDrag };

using NeuralBackend = bridge::BackendPreference;

struct NeuralBackendControl
{
	NeuralBackend backend = NeuralBackend::Automatic;
};

/// @brief Requested size in physical pixels. Surface capabilities determine the final extent.
struct ResizeControl
{
	uint32_t width  = 0;
	uint32_t height = 0;
	ResizePhase phase = ResizePhase::Settled;
};

/**
 * @brief Rebuild the swapchain on a new surface.
 *
 * The surface stays owned by the UI side. The caller must keep it, and the old
 * one, alive until @c done is satisfied: the old swapchain still refers to the
 * old surface until then.
 */
struct SurfaceChangeControl
{
	const vk::raii::SurfaceKHR* surface = nullptr;
	std::promise<void>          done;
};

/**
 * @brief Read the object id under a viewport position.
 *
 * Coordinates are normalised to [0, 1] over the viewport, so the caller never
 * needs the swapchain extent; the render thread maps them onto its own extent.
 */
struct PickControl
{
	float                  u = 0.0f;
	float                  v = 0.0f;
	std::promise<uint32_t> objectId;
};

/**
 * @brief Write the last presented image, or every attachment, to disk.
 *
 * The directory is carried here as a value because only the Application knows
 * where the executable lives; the renderer must stay Qt-free and must not
 * resolve paths against the process working directory.
 */
struct ScreenshotControl
{
	bool                  allAttachments = false;
	std::filesystem::path directory;  ///< Destination root (created on demand).
};

/**
 * @brief Write a screenshot and wake the caller when the capture is complete.
 *
 * The synchronous variant of @ref ScreenshotControl, used by a command that must
 * report the files it wrote. The promise carries true once the renderer returned;
 * the caller still checks the directory because a capture can fail without
 * throwing (the renderer logs the reason).
 */
struct SyncScreenshotControl
{
	bool                  allAttachments = false;
	std::filesystem::path directory;  ///< Destination root (created on demand).
	std::shared_ptr<std::promise<bool>> done;
};

using RenderControl = std::variant<ResizeControl,
                                   NeuralBackendControl,
                                   SurfaceChangeControl,
                                   PickControl,
                                   ScreenshotControl,
                                   SyncScreenshotControl>;

} // namespace neurus
