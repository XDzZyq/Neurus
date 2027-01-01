#pragma once

#include "neurus_bridge/Backend.hpp"
#include "neurus_bridge/ExternalMemory.hpp"
#include "neurus_bridge/TensorSpec.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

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

/// @brief Kind of one declared neural pass input binding.
enum class NeuralBindingKind
{
	Image,
	Camera,
	Buffer,
};

/// @brief One declared neural input port in manifest order.
struct NeuralInputBinding
{
	std::string_view name;
	NeuralBindingKind kind = NeuralBindingKind::Image;
	bridge::ExternalMemoryView view;
	bridge::TensorSpec tensor;
	std::string_view modelDType;
	NeuralCamera camera;
};

/// @brief One declared neural image output port in manifest order.
struct NeuralOutputBinding
{
	std::string_view name;
	bridge::ExternalMemoryView view;
	bridge::TensorSpec tensor;
	std::string_view modelDType;
};

/**
 * @brief One neural pass invocation over ordered external-memory ports.
 *
 * The renderer resolves the backend once per frame and fills @c selection with
 * the same selection that will be passed to the executor, so the implementation
 * never re-selects a different backend during execution.
 */
struct NeuralPassRequest
{
	std::string_view source;
	std::vector<NeuralInputBinding> inputs;
	std::vector<NeuralOutputBinding> outputs;
	bridge::BackendSelection selection;
	bridge::BackendPreference preference = bridge::BackendPreference::Automatic;
	bridge::DeviceUUID deviceUUID{};
};

/**
 * @brief Renderer-owned neural execution callbacks.
 *
 * Application wires this to the neural executor; the renderer never includes
 * script or neural headers. An empty callback set leaves the renderer without
 * a neural execution backend.
 */
struct NeuralPassExecutor
{
	std::function<bridge::BackendSelection(bridge::BackendPreference, const bridge::DeviceUUID&)> resolveBackend;
	std::function<bool(bridge::BackendPreference, const bridge::DeviceUUID&)> isAvailable;
	std::function<void(const NeuralPassRequest&)> run;
	std::function<void()> synchronize;
	/// Synchronizes the backend selection evicted by the last resolve, if any.
	std::function<void()> synchronizePrevious;

	explicit operator bool() const
	{
		return static_cast<bool>(resolveBackend) && static_cast<bool>(run);
	}
};

} // namespace neurus::render
