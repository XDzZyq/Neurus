/**
 * @file ScriptEngine.hpp
 * @brief Embedded CPython runtime owned by the Application layer.
 *
 * `ScriptEngine` initializes an isolated CPython interpreter (see
 * `ScriptEngineImpl.hpp`), executes snippets on the main thread, and tears the
 * interpreter down. It is PIMPL-based: no Python or pybind11 header is ever
 * exposed through this interface, so the Script layer stays just another
 * consumer of `neurus_editor`/`neurus_core`/`neurus_scene`.
 *
 * @note Lifecycle and document scripting are main-thread only. Inference may
 *       run on the render thread. Construction does not initialize Python;
 *       call `Initialize()` explicitly.
 */

#pragma once

#include <cstdint>
#include <array>
#include <memory>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

#include "neurus_bridge/NeuralExecution.hpp"
#include "script/ScriptConsole.hpp"
#include "script/ScriptContext.hpp"
#include "script/ScriptPolicy.hpp"

namespace neurus
{

class IEventQueue;

/**
 * @brief One module the embedded interpreter has imported.
 *
 * Reported by @ref ScriptEngine::LoadedModules, which is the data behind
 * `script info` and the startup preload report.
 */
struct ScriptModuleInfo
{
	std::string name;                ///< Dotted module name.
	std::string origin;              ///< Source path, or a built-in marker such as "built-in".
	double      loadSeconds = 0.0;   ///< Measured top-level import time; 0 when untracked.
	bool        projectLocal = false;  ///< True when the origin lives under a reload root.
	bool        cached = false;        ///< True when no fresh top-level execution was measured.
};

/**
 * @brief Outcome of preloading one package before the first frame.
 *
 * A failure is data, never an exception: the caller reports it and startup
 * continues, so a missing optional package cannot keep the editor closed.
 */
struct ScriptPreloadResult
{
	std::string package;             ///< Package name as requested.
	bool        ok = false;          ///< False when the import raised.
	double      loadSeconds = 0.0;   ///< Measured import time; 0 when already loaded.
	bool        cached = false;      ///< True when the package was already in sys.modules.
	std::string error;               ///< Readable traceback when @ref ok is false.
};

/** @brief Validated installed Python contribution to invoke in one script run. */
struct ScriptEntryRequest
{
	std::string nameSpace;
	std::string version;
	std::string contribution;
	std::string entry;
	std::string pythonRoot;
	std::string resourceRoot;
	std::string projectRoot;
	std::string source;
	nlohmann::json config = nlohmann::json::object();
	std::vector<std::string> argv;
	bool command = false;
	/// Declared providers in dependency-first order; never inferred from Python imports.
	std::vector<std::pair<std::string, std::string>> providerRoots;
	std::vector<std::pair<std::string, std::vector<std::string>>> providerDependencies;
};

/** @brief JSON-compatible Python result; output and errors remain in the console. */
struct ScriptEntryResult
{
	bool ok = false;
	bool help = false;
	nlohmann::json value = nullptr;
};

/** @brief Declared installed unittest suite resolved by the host catalog. */
struct ScriptTestRequest
{
	std::string nameSpace;
	std::string pythonRoot;
	std::string testsPath;
	std::string pattern;
	std::vector<std::pair<std::string, std::string>> providerRoots;
	std::vector<std::pair<std::string, std::vector<std::string>>> providerDependencies;
};

/**
 * @brief Outcome of the most recent run.
 *
 * `NotReady` also covers the state before the first run: the engine has not
 * executed anything yet.
 */
enum class ScriptRunStatus
{
	Ok,               ///< The run completed without a Python exception.
	ScriptError,      ///< Ordinary Python exception (or a host-side failure).
	SandboxViolation, ///< The policy refused an operation during the run.
	Timeout,          ///< The wall-clock watchdog interrupted the run.
	NotReady          ///< No interpreter, or no run yet.
};

/**
 * @brief Owns the embedded CPython interpreter and executes Python code.
 */
class ScriptEngine : public bridge::NeuralExecution
{
public:
	using PluginPackageMounted = std::function<void(const std::string& nameSpace,
	                                               const std::string& pythonRoot)>;
	ScriptEngine();
	~ScriptEngine();

	ScriptEngine(const ScriptEngine&) = delete;
	ScriptEngine& operator=(const ScriptEngine&) = delete;

	/**
	 * @brief Attach the event queue scripted mutations are dispatched to.
	 *
	 * Without a queue every setter raises, so the engine is attached before
	 * `Initialize()` in the application and before the first run in a test.
	 *
	 * @param queue Borrowed editor queue; must outlive the engine.
	 */
	void SetEventQueue(IEventQueue* queue);
	/** @brief Notify the application when embedded Python mounts a provider package. */
	void SetPluginPackageMounted(PluginPackageMounted callback);

	/**
	 * @brief Initialize CPython in isolated mode.
	 * @param envPath Managed virtual environment to attach on top of the base
	 *                interpreter, or empty for the isolated base only.
	 * @return true when the interpreter is ready; false after logging the
	 *         failure via `NEURUS_ERR`.
	 */
	bool Initialize(const std::string& envPath = {});

	/// @brief Finalize the interpreter. Idempotent; safe from the destructor.
	void Shutdown();

	/// Execute one tightly packed RGBA16F image through the authored NeuralPass.
	/// The pass declares `image` and `outputImage` as H x W x 4 float16 tensors.
	/// May be called on the render thread while the interpreter is alive.
	std::vector<std::uint8_t> RunNeuralImage(
		const std::string& source, std::span<const std::uint8_t> rgba16f,
		std::uint32_t width, std::uint32_t height) override;
	bool SupportsBackend(bridge::BackendPreference preference,
		const std::array<std::uint8_t, 16>& uuid) override;
	void RunNeuralImageExternal(const std::string& source,
		const bridge::ExternalMemoryView& input, const bridge::ExternalMemoryView& output,
		std::uint32_t width, std::uint32_t height,
		bridge::BackendPreference preference,
		const std::array<std::uint8_t, 16>& uuid) override;

	/// @brief True between a successful `Initialize()` and `Shutdown()`.
	bool IsReady() const;

	/// @return Python runtime version, or an empty string before initialization.
	std::string PythonVersion() const;

	/// @return Managed environment path requested at initialization, or empty.
	std::string EnvironmentPath() const;

	/**
	 * @brief Import packages now, before the first frame, and report the cost.
	 *
	 * Each package is imported through the engine's recording finder, so a
	 * second call reports `cached`; a failure is returned instead of thrown and
	 * never aborts the host. This is the primary answer to a heavy first
	 * import: the cost is paid once at startup instead of on the first script.
	 *
	 * @param packages Package names, in order.
	 * @return One result per package, in the same order.
	 */
	std::vector<ScriptPreloadResult> Preload(const std::vector<std::string>& packages);

	/**
	 * @brief Report the modules resident in the interpreter, in load order.
	 *
	 * Tracked imports carry their measured time and origin; modules that were
	 * already resident carry an origin from `__spec__`/`__file__` and zero
	 * seconds. The list is bounded so `script info` stays small.
	 */
	std::vector<ScriptModuleInfo> LoadedModules() const;

	/**
	 * @brief Set the directories whose modules may be hot-reloaded before a run.
	 *
	 * Modules outside these roots (site-packages, the standard library) are
	 * never reloaded. Paths are normalized once; an empty list disables reload.
	 *
	 * @param roots Directories, typically the project directory.
	 */
	void SetReloadRoots(std::vector<std::string> roots);

	/// @return The normalized reload roots currently configured.
	std::vector<std::string> ReloadRoots() const;

	/**
	 * @brief Evaluate one Python expression and return its `repr`.
	 *
	 * Runs through the same capture and run-boundary path as @ref RunString, so
	 * side effects are one undo entry and captured output lands in the console.
	 *
	 * @param expression Python expression source.
	 * @param ctx Read-only view for this run (borrowed, may be null).
	 * @param policy Restrictions for this run; null and Trusted both run
	 *               unrestricted.
	 * @return The expression result as `repr`, or an empty string when the
	 *         evaluation raised or the engine is not ready.
	 */
	std::string EvalString(const std::string& expression, const ScriptContext* ctx = nullptr,
	                       const ScriptPolicy* policy = nullptr);

	/**
	 * @brief Execute a Python snippet and report whether it raised.
	 *
	 * Same capture and run-boundary path as RunString, but the host can tell a
	 * Python exception from ordinary stderr output.
	 *
	 * @param code UTF-8 Python source.
	 * @param ctx Read-only view for this run (borrowed, may be null).
	 * @param policy Restrictions for this run; null and Trusted both run
	 *               unrestricted.
	 * @return True when the snippet completed without a Python exception.
	 */
	bool RunStringChecked(const std::string& code, const ScriptContext* ctx = nullptr,
	                      const ScriptPolicy* policy = nullptr);

	/**
	 * @brief Execute a Python file and report whether it raised.
	 * @param path Filesystem path to a UTF-8 Python source file.
	 * @param ctx Read-only view for this run (borrowed, may be null).
	 * @param policy Restrictions for this run; null and Trusted both run
	 *               unrestricted.
	 * @return False when the file cannot be read or the script raised.
	 */
	bool RunFileChecked(const std::string& path, const ScriptContext* ctx = nullptr,
	                    const ScriptPolicy* policy = nullptr);

	/** @brief Invoke an installed callable under the ordinary script run boundary. */
	ScriptEntryResult InvokeEntry(const ScriptEntryRequest& request,
	                              const ScriptContext* ctx = nullptr,
	                              const ScriptPolicy* policy = nullptr);

	/** @brief Run declared plugin tests inside the ordinary script scope. */
	ScriptEntryResult RunPluginTests(const ScriptTestRequest& request,
	                                const ScriptContext* ctx = nullptr,
	                                const ScriptPolicy* policy = nullptr);

	/**
	 * @brief Evaluate one expression and report failure explicitly.
	 * @param expression Python expression source.
	 * @param ctx Read-only view for this run (borrowed, may be null).
	 * @param policy Restrictions for this run; null and Trusted both run
	 *               unrestricted.
	 * @return The expression result as `repr`, or std::nullopt when it raised.
	 */
	std::optional<std::string> EvalStringChecked(const std::string& expression,
	                                             const ScriptContext* ctx = nullptr,
	                                             const ScriptPolicy* policy = nullptr);

	/**
	 * @brief Execute a Python snippet on the main thread.
	 * @param code UTF-8 Python source.
	 * @param ctx Read-only view for this run (borrowed, may be null).
	 * @param policy Restrictions for this run; null and Trusted both run
	 *               unrestricted.
	 * @note `stdout`/`stderr` are captured into the console buffer; a Python
	 *       error is buffered and logged but never propagates to the host.
	 */
	void RunString(const std::string& code, const ScriptContext* ctx = nullptr,
	               const ScriptPolicy* policy = nullptr);

	/**
	 * @brief Execute a Python file on the main thread.
	 * @param path Filesystem path to a UTF-8 Python source file.
	 * @param ctx Read-only view for this run (borrowed, may be null).
	 * @param policy Restrictions for this run; null and Trusted both run
	 *               unrestricted.
	 * @note Reads the file, then runs it under the same capture/error path as
	 *       `RunString`; a missing file or Python error is logged but never
	 *       propagates to the host.
	 */
	void RunFile(const std::string& path, const ScriptContext* ctx = nullptr,
	             const ScriptPolicy* policy = nullptr);

	/// @return Outcome of the most recent run (NotReady before the first one).
	ScriptRunStatus LastRunStatus() const;

	/// @return Human-readable detail for the last run, empty on success.
	std::string LastRunMessage() const;

	/// @return The policy the last run executed under.
	ScriptPolicy LastPolicy() const;

	/**
	 * @brief Queue a snippet to run at the next `ExecutePending()`.
	 * @param code UTF-8 Python source.
	 * @note This overload runs trusted; use the policy overload to restrict it.
	 */
	void Submit(const std::string& code);

	/**
	 * @brief Queue a snippet under a policy for the next `ExecutePending()`.
	 * @param code UTF-8 Python source.
	 * @param policy Restrictions applied when the run executes.
	 */
	void Submit(const std::string& code, const ScriptPolicy& policy);

	/**
	 * @brief Queue a Python file to run at the next `ExecutePending()`.
	 * @param path Filesystem path to a UTF-8 Python source file.
	 * @note This overload runs trusted; use the policy overload to restrict it.
	 */
	void SubmitFile(const std::string& path);

	/**
	 * @brief Queue a Python file under a policy for the next `ExecutePending()`.
	 * @param path Filesystem path to a UTF-8 Python source file.
	 * @param policy Restrictions applied when the run executes.
	 */
	void SubmitFile(const std::string& path, const ScriptPolicy& policy);

	/**
	 * @brief Run every queued script in submission order, then clear the queue.
	 *
	 * The caller generates @p ctx fresh for the batch (borrowed only for the
	 * call). Each queued script runs through the same capture/error path as
	 * `RunString`; a script that submits another run is executed on the next
	 * `ExecutePending()`.
	 *
	 * @param ctx Read-only view for these runs.
	 */
	void ExecutePending(const ScriptContext& ctx);

	/**
	 * @brief The engine's console buffer (captured output, errors, results).
	 * @return A reference to the buffer owned by the PIMPL body; its lifetime
	 *         matches the engine.
	 */
	ScriptConsoleBuffer& Console();

private:
	struct Impl;  ///< Python/pybind11-owning body; defined in ScriptEngineImpl.hpp
	std::unique_ptr<Impl> sc_impl;
};

}  // namespace neurus
