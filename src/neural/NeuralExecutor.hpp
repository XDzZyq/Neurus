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
	 * @brief Synchronizes the active/pending backend selection through Bridge.
	 *
	 * After a failed selection switch the previous active selection remains
	 * pending while the cache holds the rejected candidate. When the pending
	 * previous selection differs from the cached candidate, only the active
	 * previous selection is synchronized; the differing marker persists until
	 * the renderer commits or reverts the candidate, and the rejected candidate
	 * is neither synchronized nor allowed to clear the active pool. When the
	 * previous and cached selections match, they are synchronized once and the
	 * marker is cleared after success. With no pending previous selection, the
	 * cached selection is synchronized (CPU is a no-op). Failures propagate so
	 * the renderer can retain the previous pool and selection instead of freeing
	 * memory an unsynchronized accelerator imports.
	 */
	void Synchronize();

	/**
	 * @brief Synchronizes the backend selection evicted by the last resolve.
	 *
	 * Records the previously cached selection in ResolveBackend() before it is
	 * replaced, so a renderer switching transport buffers synchronizes the old
	 * accelerator (for example CUDA on a CUDA -> CPU switch) rather than the new
	 * selection. Failures propagate; the pending selection is cleared only after
	 * a successful synchronization, and the renderer commits the candidate only
	 * after this call succeeds.
	 */
	void SynchronizePreviousSelection();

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
	std::optional<bridge::BackendSelection> m_previousSelection;
	bool m_torchCUDACountCached = false;
	int m_torchCUDADeviceCount = 0;
};

}  // namespace neurus::neural
