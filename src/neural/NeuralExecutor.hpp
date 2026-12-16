/**
 * @file NeuralExecutor.hpp
 * @brief Python-free neural execution component composed from a Python runtime.
 *
 * Resolves a Bridge backend selection and forwards `NeuralImageRequest`s to the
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
	                                        const bridge::DeviceUuid& deviceUuid);

	/// @return True when @p preference can execute on the device; never throws.
	bool IsAvailable(bridge::BackendPreference preference, const bridge::DeviceUuid& deviceUuid);

	/**
	 * @brief Execute one external-memory neural image request.
	 * @throws std::invalid_argument for malformed requests.
	 * @throws std::runtime_error when the runtime is not ready or Python fails.
	 */
	void RunNeuralImage(const render::NeuralImageRequest& request);

	/// @brief Build renderer-facing callbacks bound to this executor.
	render::NeuralPassExecutor MakeHooks();

	/// @brief Forget the cached backend selection probe.
	void InvalidateBackendCache();

private:
	struct SelectionCache
	{
		bridge::BackendPreference preference = bridge::BackendPreference::Automatic;
		bridge::DeviceUuid deviceUuid{};
		bool runtimeReady = false;
		std::string probe;
	};

	/// Calls `select_backend`; empty for unavailable/not-ready, nullopt on error.
	std::optional<std::string> ProbeBackend(bridge::BackendPreference preference,
	                                        const bridge::DeviceUuid& deviceUuid);
	bridge::BackendSelection ParseSelection(const std::string& probe,
	                                        const bridge::DeviceUuid& deviceUuid) const;

	script::PythonRuntime& m_runtime;
	mutable std::mutex m_cacheMutex;
	std::optional<SelectionCache> m_cache;
};

}  // namespace neurus::neural
