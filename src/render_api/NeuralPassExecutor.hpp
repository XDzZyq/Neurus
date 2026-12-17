#pragma once

#include "neurus_bridge/Backend.hpp"
#include "neurus_bridge/ExternalMemory.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>

namespace neurus::render
{

/**
 * @brief Raw camera matrices copied from the shared CameraUBO.
 *
 * Both arrays hold the sixteen floats in the column-major layout uploaded to
 * the GPU, so their bytes match CameraUBOData.viewProj and view.
 */
struct NeuralCamera
{
	std::array<float, 16> viewProj{}; // raw column-major CameraUBOData.viewProj bytes
	std::array<float, 16> view{};     // raw column-major CameraUBOData.view bytes
};

/**
 * @brief One neural pass invocation over external-memory buffers.
 *
 * The renderer resolves the backend once per frame and fills @c selection with
 * the same selection that will be passed to the executor, so the implementation
 * never re-selects a different backend during execution.
 */
struct NeuralImageRequest
{
	std::string_view source;
	bridge::ExternalMemoryView input;
	bridge::ExternalMemoryView output;
	std::uint32_t width = 0;
	std::uint32_t height = 0;
	bridge::BackendSelection selection;
	bridge::BackendPreference preference = bridge::BackendPreference::Automatic;
	bridge::DeviceUUID deviceUUID{};
	std::optional<NeuralCamera> camera;
};

/**
 * @brief Renderer-owned neural execution callbacks.
 *
 * Application wires this to the neural executor; the renderer never includes
 * script or neural headers. An empty callback set leaves the renderer on its
 * CPU pass-through fallback.
 */
struct NeuralPassExecutor
{
	std::function<bridge::BackendSelection(bridge::BackendPreference, const bridge::DeviceUUID&)> resolveBackend;
	std::function<bool(bridge::BackendPreference, const bridge::DeviceUUID&)> isAvailable;
	std::function<void(const NeuralImageRequest&)> run;

	explicit operator bool() const
	{
		return static_cast<bool>(resolveBackend) && static_cast<bool>(run);
	}
};

} // namespace neurus::render
