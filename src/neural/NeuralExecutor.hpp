/**
 * @file NeuralExecutor.hpp
 * @brief Python-free neural execution component composed from a Python runtime.
 *
 * Resolves a Bridge backend selection and forwards `NeuralPassRequest`s to the
 * `neurus.render.neural.runtime` Python helper through `script::PythonRuntime`.
 * This header is Python-free and only depends on CPU contracts.
 */

#pragma once

#include <mutex>
#include <optional>
#include <string>

#include "neurus_bridge/Backend.hpp"
#include "neurus_bridge/ExternalMemory.hpp"
#include "render_api/NeuralPassExecutor.hpp"
#include "script/PythonRuntime.hpp"

namespace neurus::neural
{

class NeuralExecutor
{
public:
	explicit NeuralExecutor(script::PythonRuntime& runtime);
	~NeuralExecutor();

	NeuralExecutor(const NeuralExecutor&) = delete;
	NeuralExecutor& operator=(const NeuralExecutor&) = delete;

	/**
	 * @brief Resolve an executable backend selection for @p preference.
	 *
	 * Falls back to CPU when the Python runtime is not ready or the forced
	 * backend is unavailable. Never throws; failures are logged and yield CPU.
	 */
	bridge::BackendSelection ResolveBackend(bridge::BackendPreference preference,
	                                        const bridge::DeviceUUID& deviceUUID);

	/// @return True when @p preference can execute on the device; never throws.
	bool IsAvailable(bridge::BackendPreference preference, const bridge::DeviceUUID& deviceUUID);

	/**
	 * @brief Execute one ordered multi-port external-memory neural request.
	 * @throws std::invalid_argument for malformed requests.
	 * @throws std::runtime_error when the runtime is not ready or Python fails.
	 */
	void RunNeuralPass(const render::NeuralPassRequest& request);

	/**
	 * @brief Synchronizes the cached/current backend selection through Bridge.
	 *
	 * A CPU selection is a no-op. Synchronization failures are logged and
	 * swallowed so renderer control paths never terminate on a failed probe.
	 */
	void Synchronize();

	/// @brief Build renderer-facing callbacks bound to this executor.
	render::NeuralPassExecutor MakeHooks();

	/// @brief Forget the cached backend selection probe.
	void InvalidateBackendCache();

private:
	struct SelectionCache
	{
		bridge::BackendPreference preference = bridge::BackendPreference::Automatic;
		bridge::DeviceUUID deviceUUID{};
		bool runtimeReady = false;
		bridge::BackendSelection selection{};
	};

	/// Asks torch how many CUDA devices it can consume, once per runtime state.
	/// This is the only Python-side capability probe: backend resolution itself
	/// is performed by Neurus-Bridge's stateless service.
	int TorchCUDADeviceCount();

	script::PythonRuntime& m_runtime;
	mutable std::mutex m_cacheMutex;
	std::optional<SelectionCache> m_cache;
	bool m_torchCUDACountCached = false;
	int m_torchCUDADeviceCount = 0;
};

}  // namespace neurus::neural
