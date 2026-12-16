#pragma once

#include "neurus_bridge/Backend.hpp"
#include "neurus_bridge/ExternalMemory.hpp"

#include <cstdint>
#include <functional>
#include <string_view>

namespace neurus::render
{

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
	bridge::DeviceUuid deviceUuid{};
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
	std::function<bridge::BackendSelection(bridge::BackendPreference, const bridge::DeviceUuid&)> resolveBackend;
	std::function<bool(bridge::BackendPreference, const bridge::DeviceUuid&)> isAvailable;
	std::function<void(const NeuralImageRequest&)> run;

	explicit operator bool() const
	{
		return static_cast<bool>(resolveBackend) && static_cast<bool>(run);
	}
};

} // namespace neurus::render
