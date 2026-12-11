/**
 * @file ScriptEngineImpl.hpp
 * @brief PIMPL body of `neurus::ScriptEngine`.
 *
 * Includes `<pybind11/embed.h>` and `<Python.h>` and therefore must only be
 * included by `ScriptEngine.cpp` - never by another layer or translation unit
 * (design section 4.1). All interpreter lifecycle and execution logic lives
 * here so the Python dependency is confined to one translation unit.
 */

#pragma once

// pybind11 first: it configures the Python headers before including them.
#include <pybind11/embed.h>

#include <Python.h>

#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>
#include <utility>

#include "core/Log.hpp"
#include "editor/events/IEventQueue.hpp"
#include "editor/events/ScriptEvents.hpp"
#include "platform/PlatformProcess.hpp"
#include "script/ScriptDispatch.hpp"
#include "script/ScriptEngine.hpp"
#include "script/ScriptImports.hpp"
#include "script/ScriptSandbox.hpp"
#include "script/bindings/Bindings.hpp"
#include "script/ScriptView.hpp"
#include "script/neurus_python_config.hpp"

namespace neurus
{

namespace script
{
/**
 * @brief Module-registration anchor defined in `bindings/Module.cpp` (later
 *        task). Declared here so the engine can force the embedded-module
 *        translation unit to stay linked out of the static archive.
 */
void ForceLinkBindings();
}  // namespace script

/**
 * @brief Out-of-line definition of the `ScriptEngine` PIMPL.
 */
struct ScriptEngine::Impl
{
	/**
	 * @brief Initialize CPython in isolated mode against the base interpreter.
	 * @param envPath Managed virtual environment to attach, or empty.
	 * @return true when the interpreter is ready.
	 */
	bool Init(const std::string& envPath)
	{
		if (sc_ready)
		{
			return true;
		}

		auto statusText = [](const PyStatus& status) -> const char*
		{
			return status.err_msg != nullptr ? status.err_msg : "(no message)";
		};

		PyConfig config;
		PyConfig_InitIsolatedConfig(&config);
		// Isolated mode (`-I`) still processes `site`/`.pth` when requested, so
		// the managed environment can be layered on top of the base.
		config.site_import = 1;

		PyStatus status = PyConfig_SetBytesString(&config, &config.home, NEURUS_PYTHON_HOME);
		if (PyStatus_Exception(status))
		{
			PyConfig_Clear(&config);
			NEURUS_ERR("ScriptEngine: failed to set Python home '" << NEURUS_PYTHON_HOME
			          << "': " << statusText(status));
			return false;
		}

		// The embedded `neurus` module registers itself from a static
		// initializer in `bindings/Module.cpp`. Referencing its anchor pins the
		// translation unit into the link so the registrar is present; it must
		// run before the interpreter, because pybind11 refuses to append a
		// module once Python is initialized.
		script::ForceLinkBindings();

		status = Py_InitializeFromConfig(&config);
		PyConfig_Clear(&config);
		if (PyStatus_Exception(status))
		{
			NEURUS_ERR("ScriptEngine: Py_InitializeFromConfig failed: " << statusText(status));
			return false;
		}

		// An explicit path wins; otherwise the build-time default environment
		// (the uv-managed lib/.venv) is attached, or skipped when it is absent.
		sc_envPath = envPath.empty() ? std::string(NEURUS_PYTHON_ENV) : envPath;
		AttachEnvironment(sc_envPath);

		// Keep the module handle: the views were registered once and resolve
		// through the engine's ScriptView.
		try
		{
			sc_neuru = pybind11::module_::import("neurus");
			// The native modules are also package roots for Neurus-owned Python
			// contracts shipped beside the executable. Torch loads only when the
			// author imports neurus.render.neural.
			const auto pythonRoot = CurrentExecutablePath().parent_path() / "res" /
			                        "python" / "neurus";
			sc_neuru.attr("__path__") = pybind11::make_tuple(pythonRoot.string());
			pybind11::object render = sc_neuru.attr("render");
			render.attr("__path__") =
				pybind11::make_tuple((pythonRoot / "render").string());
		}
		catch (const pybind11::error_already_set& e)
		{
			NEURUS_ERR("ScriptEngine: embedded 'neurus' module is unavailable: " << e.what());
			return false;
		}

		// Create the interpreter's view instances once. They hold a pointer to
		// the engine-owned view, whose address is stable for the interpreter's
		// lifetime; only the document it exposes changes per run.
		script::InstallNeurusViews(sc_neuru, &sc_view);

		// Install the import recorder after the embedded module is ready: every
		// import from here on (including a preload) is timed, and the recorder's
		// finder wraps the loaders without replacing the import system.
		sc_imports.Install();

		// Install the in-process guardrail once, after the module exists. A
		// failure does not disable the engine: trusted runs keep working and a
		// sandboxed run is refused rather than silently running unrestricted.
		sc_sandbox = std::make_unique<ScriptSandbox>();
		if (!sc_sandbox->Install())
		{
			NEURUS_ERR("ScriptEngine: the script sandbox is unavailable; "
			           "sandboxed runs will be refused");
		}

		sc_ready = true;
		// The renderer runs inference on its own thread. The initialization
		// thread must relinquish the GIL before that thread can enter Python.
		sc_mainThreadState = PyEval_SaveThread();
		return true;
	}

	/// @brief Finalize CPython exactly once. Safe to call repeatedly.
	void Shutdown()
	{
		std::lock_guard neuralLock(sc_neuralMutex);
		if (!sc_ready)
		{
			return;
		}

		sc_ready = false;
		// Finalization must run on the thread that initialized CPython, after
		// the render thread has stopped calling RunNeuralImage().
		PyEval_RestoreThread(sc_mainThreadState);
		sc_mainThreadState = nullptr;
		sc_neuralExecutor = pybind11::object();
		sc_neuralSource.clear();
		sc_neuralDevice = -1;
		// Drop the sandbox first: its helper dict holds Python objects and a
		// watchdog thread, neither of which may outlive the interpreter.
		if (sc_sandbox)
		{
			sc_sandbox->Reset();
			sc_sandbox.reset();
		}
		// Then drop the recorder's helper namespace and every pybind11
		// reference: their destructors decref, which must not happen after the
		// interpreter is gone.
		sc_imports.Release();
		// Drop the module handle before finalizing: its destructor decrefs, which
		// must not happen after the interpreter is gone.
		sc_neuru = pybind11::module_();
		// Never invoked from a finalizer/atexit path, and guarded above so a
		// second call is a no-op (design section 8).
		Py_FinalizeEx();
	}

	std::vector<std::uint8_t> RunNeuralImage(
		const std::string& source, std::span<const std::uint8_t> rgba16f,
		std::uint32_t width, std::uint32_t height)
	{
		std::lock_guard neuralLock(sc_neuralMutex);
		if (!sc_ready)
			throw std::runtime_error("NeuralPass: Python is not initialized");
		if (source.empty())
			throw std::invalid_argument("NeuralPass: Python source is empty");
		if (width == 0 || height == 0 ||
		    static_cast<std::size_t>(width) > std::numeric_limits<std::size_t>::max() / 8 / height)
			throw std::invalid_argument("NeuralPass: invalid image dimensions");
		const std::size_t expectedBytes = static_cast<std::size_t>(width) * height * 8;
		if (rgba16f.size() != expectedBytes)
			throw std::invalid_argument("NeuralPass: input byte count does not match RGBA16F extent");

		pybind11::gil_scoped_acquire gil;
		try
		{
			namespace py = pybind11;
			if (!sc_neuralExecutor || sc_neuralSource != source || sc_neuralDevice != -1)
			{
				py::module_ neural = py::module_::import("neurus.render.neural");
				py::dict globals;
				globals["__name__"] = "__neurus_neural_pass__";
				py::exec(source, globals, globals);
				py::object model = globals["NeuralPass"]();
				model.attr("eval")();
				py::object executor = neural.attr("PassExecutor")(model);
				sc_neuralExecutor = std::move(executor);
				sc_neuralSource = source;
				sc_neuralDevice = -1;
			}

			// Bridge storage is the DLPack producer consumed by PassExecutor.
			// Bytearray owns one CPU staging copy for the duration of this call.
			py::module_ torch = py::module_::import("torch");
			py::object bridge = sc_neuralExecutor.attr("bridge");
			py::object inputBuffer = bridge.attr("allocate")(
				py::make_tuple(height, width, 4), "float16");
			py::object inputTensor = torch.attr("from_dlpack")(inputBuffer);
			py::bytearray inputBytes(reinterpret_cast<const char*>(rgba16f.data()), expectedBytes);
			py::object byteTensor = torch.attr("frombuffer")(
				inputBytes, py::arg("dtype") = torch.attr("uint8"));
			inputTensor.attr("view")(torch.attr("uint8")).attr("reshape")(-1).attr("copy_")(byteTensor);

			py::dict outputs = sc_neuralExecutor.attr("execute")(py::arg("image") = inputBuffer)
				.cast<py::dict>();
			if (outputs.size() != 1 || !outputs.contains("outputImage"))
				throw std::runtime_error("NeuralPass: expected only the outputImage port");
			py::object outputTensor = torch.attr("from_dlpack")(outputs["outputImage"]);
			py::tuple outputShape = outputTensor.attr("shape").cast<py::tuple>();
			if (outputShape.size() != 3 || outputShape[0].cast<std::uint32_t>() != height ||
			    outputShape[1].cast<std::uint32_t>() != width ||
			    outputShape[2].cast<std::uint32_t>() != 4 ||
			    !outputTensor.attr("dtype").is(torch.attr("float16")))
				throw std::runtime_error("NeuralPass: outputImage must be H x W x 4 float16");
			// The bridge owns contiguous output storage while outputTensor lives.
			// ctypes copies it into Python bytes without requiring NumPy.
			py::module_ ctypes = py::module_::import("ctypes");
			py::bytes outputBytes = ctypes.attr("string_at")(
				outputTensor.attr("data_ptr")(), expectedBytes).cast<py::bytes>();
			std::string bytes = static_cast<std::string>(outputBytes);
			if (bytes.size() != expectedBytes)
				throw std::runtime_error("NeuralPass: output byte count does not match RGBA16F extent");
			return {bytes.begin(), bytes.end()};
		}
		catch (const pybind11::error_already_set& error)
		{
			throw std::runtime_error(std::string("NeuralPass: ") + error.what());
		}
	}

	bool SupportsCuda(const std::array<std::uint8_t, 16>& uuid)
	{
		if (!sc_ready) return false;
		std::lock_guard neuralLock(sc_neuralMutex);
		pybind11::gil_scoped_acquire gil;
		try
		{
			namespace py = pybind11;
			py::module_ bridge = py::module_::import("neurus_bridge");
			if (!bridge.attr("cuda_backend").cast<bool>()) return false;
			py::module_ torch = py::module_::import("torch");
			if (!torch.attr("cuda").attr("is_available")().cast<bool>()) return false;
			return bridge.attr("cuda_device_for_uuid")(
				py::bytes(reinterpret_cast<const char*>(uuid.data()), uuid.size())).cast<int>() >= 0;
		}
		catch (const pybind11::error_already_set&)
		{
			return false;
		}
	}

	void RunNeuralImageCuda(const std::string& source,
		std::uint64_t inputHandle, std::uint64_t inputAllocationSize,
		std::uint64_t outputHandle, std::uint64_t outputAllocationSize,
		std::uint32_t width, std::uint32_t height,
		const std::array<std::uint8_t, 16>& uuid)
	{
		std::lock_guard neuralLock(sc_neuralMutex);
		if (!sc_ready || source.empty() || !width || !height)
			throw std::invalid_argument("NeuralPass CUDA execution is not ready");
		pybind11::gil_scoped_acquire gil;
		try
		{
			namespace py = pybind11;
			py::module_ bridge = py::module_::import("neurus_bridge");
			py::module_ torch = py::module_::import("torch");
			const int cudaDevice = bridge.attr("cuda_device_for_uuid")(
				py::bytes(reinterpret_cast<const char*>(uuid.data()), uuid.size())).cast<int>();
			if (cudaDevice < 0) throw std::runtime_error("Vulkan device has no matching CUDA device");
			py::object device = torch.attr("device")("cuda", cudaDevice);
			if (!sc_neuralExecutor || sc_neuralSource != source || sc_neuralDevice != cudaDevice)
			{
				py::module_ neural = py::module_::import("neurus.render.neural");
				py::dict globals;
				globals["__name__"] = "__neurus_neural_pass__";
				py::exec(source, globals, globals);
				py::object model = globals["NeuralPass"]();
				model.attr("to")(device);
				model.attr("eval")();
				sc_neuralExecutor = neural.attr("PassExecutor")(model);
				sc_neuralSource = source;
				sc_neuralDevice = cudaDevice;
			}
			const py::tuple shape = py::make_tuple(height, width, 4);
			py::object input = bridge.attr("import_cuda_memory")(
				inputHandle, inputAllocationSize, shape, "float16", cudaDevice);
			py::object output = bridge.attr("import_cuda_memory")(
				outputHandle, outputAllocationSize, shape, "float16", cudaDevice);
			try
			{
				py::dict outputPorts;
				outputPorts["outputImage"] = output;
				sc_neuralExecutor.attr("execute_into")(
					py::arg("outputs") = outputPorts,
					py::arg("image") = input);
				torch.attr("cuda").attr("synchronize")(device);
			}
			catch (...)
			{
				// Drain queued CUDA work before Vulkan reuses either allocation.
				torch.attr("cuda").attr("synchronize")(device);
				throw;
			}
		}
		catch (const pybind11::error_already_set& error)
		{
			throw std::runtime_error(std::string("NeuralPass CUDA: ") + error.what());
		}
	}

	/// @brief True between a successful `Init()` and `Shutdown()`.
	bool IsReady() const
	{
		return sc_ready;
	}

	/// @return Python runtime version, or empty before initialization.
	std::string PythonVersion() const
	{
		if (!sc_ready)
			return {};
		std::string version(Py_GetVersion());
		const std::size_t newline = version.find('\n');
		if (newline != std::string::npos)
			version.resize(newline);
		return version;
	}

	/// @return Managed environment path requested at initialization.
	std::string EnvironmentPath() const
	{
		return sc_envPath;
	}

	/**
	 * @brief Import packages now, reporting per package instead of throwing.
	 * @param packages Package names, in order.
	 */
	std::vector<ScriptPreloadResult> Preload(const std::vector<std::string>& packages)
	{
		if (!sc_ready)
			throw std::runtime_error("ScriptEngine: preload before initialization");
		pybind11::gil_scoped_acquire gil;
		std::vector<ScriptPreloadResult> results;
		results.reserve(packages.size());
		for (const std::string& package : packages)
		{
			ScriptPreloadResult result = sc_imports.Preload(package);
			if (!result.ok)
			{
				// Startup continues on failure, but the reason must not vanish.
				NEURUS_ERR("[ScriptEngine] preload '" << package << "' failed: "
				          << result.error);
			}
			results.push_back(std::move(result));
		}
		return results;
	}

	/// @brief Report the modules resident in the interpreter, in load order.
	std::vector<ScriptModuleInfo> LoadedModules()
	{
		if (!sc_ready)
			return {};
		pybind11::gil_scoped_acquire gil;
		return sc_imports.LoadedModules();
	}

	/// @brief Replace the directories whose modules may be hot-reloaded.
	void SetReloadRoots(const std::vector<std::string>& roots)
	{
		if (sc_ready)
		{
			pybind11::gil_scoped_acquire gil;
			sc_imports.SetReloadRoots(roots);
			return;
		}
		sc_imports.SetReloadRoots(roots);
	}

	/// @return The normalized reload roots currently configured.
	std::vector<std::string> ReloadRoots() const
	{
		return sc_imports.ReloadRoots();
	}

	/**
	 * @brief Evaluate one expression, buffer its repr and return it.
	 *
	 * Shares the run boundary, context, policy and stream capture with
	 * RunSource so an expression with side effects is one undo entry and its
	 * prints are visible.
	 */
	std::optional<std::string> EvalStringChecked(const std::string& expression,
	                                             const ScriptContext* ctx,
	                                             const ScriptPolicy* policy)
	{
		if (!sc_ready)
		{
			NEURUS_ERR("scripting not initialized");
			RecordNotReady(policy);
			return std::nullopt;
		}

		std::optional<std::string> result;
		// Declared before the GIL scope so its destructor runs after the GIL is
		// released, including when an unexpected exception skips the return.
		WatchdogJoin joinGuard(sc_sandbox.get());
		{
			pybind11::gil_scoped_acquire gil;
			ContextScope scope(sc_current, ctx);
			RunScope runScope(sc_dispatch.EventQueue());

			try
			{
				sc_lastPolicy = PolicyOrDefault(policy);
				runScope.Start({});
				// Built while the run is still trusted: the redirect imports
				// `types`, which the policy may not allow it to read.
				StreamRedirect redirect(sc_console);
				SandboxScope sandboxScope(sc_sandbox.get(), policy,
				                          sc_memoryLimitUnsupportedLogged);

				if (sandboxScope.ApplyFailed())
				{
					sc_lastStatus = ScriptRunStatus::ScriptError;
					sc_lastMessage = "The sandbox policy could not be applied.";
				}
				else if (!PrepareRun({}))
				{
					sc_lastStatus = ScriptRunStatus::ScriptError;
					sc_lastMessage = "A changed project module could not be reloaded.";
				}
				else
				{
					pybind11::object value =
						pybind11::eval(expression, pybind11::globals(), pybind11::globals());
					result = pybind11::repr(value).cast<std::string>();
					sc_lastStatus = ScriptRunStatus::Ok;
					sc_lastMessage.clear();
				}
			}
			catch (const pybind11::error_already_set& e)
			{
				// The SandboxScope destructor cleared the policy during
				// unwinding, so formatting the traceback is unrestricted.
				sc_lastPolicy = PolicyOrDefault(policy);
				sc_lastStatus = sc_sandbox ? sc_sandbox->Classify(e)
				                         : ScriptRunStatus::ScriptError;
				sc_lastMessage = MessageOf(e);
				ReportError(e, "ScriptEngine::EvalString");
				result = std::nullopt;
			}
			catch (const std::exception& e)
			{
				RecordHostError(e.what());
			}
			if (!FinishRun(runScope, result.has_value()))
				result.reset();
			if (result)
				sc_console.Append(ScriptLineKind::Result, *result + "\n");
		}
		return result;
	}

	/// @brief Compatibility wrapper returning an empty string on failure.
	std::string EvalString(const std::string& expression, const ScriptContext* ctx,
	                       const ScriptPolicy* policy)
	{
		return EvalStringChecked(expression, ctx, policy).value_or(std::string{});
	}

	/// @brief Attach the queue scripted mutations are dispatched to.
	void SetEventQueue(IEventQueue* queue)
	{
		sc_dispatch.SetEventQueue(queue);
	}

	/**
	 * @brief Execute a Python snippet and report whether it raised.
	 * @param code UTF-8 Python source.
	 * @param policy Restrictions for this run; null runs trusted.
	 */
	bool RunStringChecked(const std::string& code, const ScriptContext* ctx,
	                      const ScriptPolicy* policy)
	{
		if (!sc_ready)
		{
			NEURUS_ERR("scripting not initialized");
			RecordNotReady(policy);
			return false;
		}

		return RunSource(code, "ScriptEngine::RunString", {}, ctx, policy);
	}

	/// @brief Execute a snippet; compatibility wrapper that ignores the result.
	void RunString(const std::string& code, const ScriptContext* ctx,
	               const ScriptPolicy* policy)
	{
		(void)RunStringChecked(code, ctx, policy);
	}

	/**
	 * @brief Read and execute a Python file, reporting whether it ran.
	 * @param path Filesystem path to a UTF-8 Python source file.
	 * @param policy Restrictions for this run; null runs trusted.
	 */
	bool RunFileChecked(const std::string& path, const ScriptContext* ctx,
	                    const ScriptPolicy* policy)
	{
		if (!sc_ready)
		{
			NEURUS_ERR("scripting not initialized");
			RecordNotReady(policy);
			return false;
		}

		std::ifstream file(path, std::ios::binary);
		if (!file)
		{
			NEURUS_ERR("ScriptEngine::RunFile: cannot open '" << path << "'");
			sc_lastPolicy = PolicyOrDefault(policy);
			sc_lastStatus = ScriptRunStatus::ScriptError;
			sc_lastMessage = "The script file could not be opened.";
			return false;
		}

		// Slurp the whole file: `py::exec` needs a complete source string, and
		// CPython decodes UTF-8 source itself.
		const std::string source((std::istreambuf_iterator<char>(file)),
		                         std::istreambuf_iterator<char>());

		// A file run also treats the script's own directory as a reload root for
		// this run, so sibling project modules reload without extra setup.
		std::vector<std::string> extraRoots;
		std::error_code pathError;
		const std::filesystem::path requested(path);
		const std::filesystem::path absolute = std::filesystem::absolute(requested, pathError);
		const std::filesystem::path directory = (pathError ? requested : absolute).parent_path();
		if (!directory.empty())
		{
			extraRoots.push_back(directory.generic_string());
		}

		return RunSource(source, "ScriptEngine::RunFile",
		                 "Run " + std::filesystem::path(path).filename().string(), ctx, policy,
		                 extraRoots);
	}

	/// @brief Execute a file; compatibility wrapper that ignores the result.
	void RunFile(const std::string& path, const ScriptContext* ctx, const ScriptPolicy* policy)
	{
		(void)RunFileChecked(path, ctx, policy);
	}

	/// @brief The buffer captured Python output and errors are written to.
	ScriptConsoleBuffer& Console()
	{
		return sc_console;
	}

	/// @brief Queue a snippet for the next ExecutePending().
	void Submit(const std::string& code, const ScriptPolicy* policy)
	{
		PendingRun run;
		run.fromFile = false;
		run.text = code;
		if (policy != nullptr)
		{
			run.policy = *policy;
			run.hasPolicy = true;
		}
		sc_pending.push_back(std::move(run));
	}

	/// @brief Queue a file for the next ExecutePending().
	void SubmitFile(const std::string& path, const ScriptPolicy* policy)
	{
		PendingRun run;
		run.fromFile = true;
		run.text = path;
		if (policy != nullptr)
		{
			run.policy = *policy;
			run.hasPolicy = true;
		}
		sc_pending.push_back(std::move(run));
	}

	/// @brief Run every queued script in order, then clear the queue.
	void ExecutePending(const ScriptContext& ctx)
	{
		if (sc_pending.empty())
		{
			return;
		}

		// Swap out so a script that submits another run cannot mutate this batch.
		std::vector<PendingRun> batch;
		batch.swap(sc_pending);

		for (const PendingRun& run : batch)
		{
			const ScriptPolicy* policy = run.hasPolicy ? &run.policy : nullptr;
			if (run.fromFile)
			{
				RunFile(run.text, &ctx, policy);
			}
			else
			{
				RunString(run.text, &ctx, policy);
			}
		}
	}

	/// @return Outcome of the most recent run.
	ScriptRunStatus LastRunStatus() const
	{
		return sc_lastStatus;
	}

	/// @return Human-readable detail for the last run, empty on success.
	std::string LastRunMessage() const
	{
		return sc_lastMessage;
	}

	/// @return The policy the last run executed under.
	ScriptPolicy LastPolicy() const
	{
		return sc_lastPolicy;
	}

private:
	/**
	 * @brief Reloads changed project modules before a run; false aborts the run.
	 *
	 * A reload that re-executed top-level code is announced on the console so
	 * the user sees why a value changed. A failure names the module, is logged
	 * and is appended as an error line; the new source is never executed.
	 */
	bool PrepareRun(const std::vector<std::string>& extraRoots)
	{
		if (sc_imports.ReloadRoots().empty() && extraRoots.empty())
		{
			return true;
		}

		const ReloadOutcome outcome = sc_imports.ReloadChanged(extraRoots);
		if (!outcome.ok)
		{
			const std::string message = outcome.error.empty()
				? std::string("reloading a changed project module failed")
				: outcome.error;
			sc_console.Append(ScriptLineKind::Error, message + "\n");
			NEURUS_ERR("ScriptEngine: " << message);
			return false;
		}

		for (const ReloadedModule& module : outcome.reloaded)
		{
			std::ostringstream line;
			line << "reloaded module " << module.name << " in " << std::fixed
			     << std::setprecision(3) << module.seconds << "s\n";
			sc_console.Append(ScriptLineKind::Output, line.str());
		}
		return true;
	}

	/// @brief Shared run path: GIL, stdout/stderr capture, sandbox and errors.
	/// @param source Python source to execute.
	/// @param entryName Caller name used in error reporting, not as a label.
	/// @param runName History label for the run; empty means "Run Script".
	/// @param ctx Document view to publish for the run.
	/// @param policy Restrictions for this run; null runs trusted.
	/// @param extraReloadRoots Additional roots for this run (the script directory).
	bool RunSource(const std::string& source, const char* entryName, const std::string& runName,
	               const ScriptContext* ctx, const ScriptPolicy* policy,
	               const std::vector<std::string>& extraReloadRoots = {})
	{
		bool ok = false;
		// Declared before the GIL scope so its destructor runs after the GIL is
		// released, including when an unexpected exception skips the return.
		WatchdogJoin joinGuard(sc_sandbox.get());
		{
			pybind11::gil_scoped_acquire gil;

			// Publish this run's document view. The scope republishes
			// `sc_current` for the run and clears it on every exit path, so no
			// Python object can read a finished run's state.
			ContextScope scope(sc_current, ctx);

			// Bracket the run so the operation sink compacts every write it
			// makes into one undo step. Declared before the exec try-block and
			// after the document is published, so it closes on every exit path -
			// including a raising script - and the run's writes are recorded
			// while the context is still live.
			RunScope runScope(sc_dispatch.EventQueue());

			try
			{
				sc_lastPolicy = PolicyOrDefault(policy);
				runScope.Start(runName);
				// Redirect before running so `print` and tracebacks land in the
				// buffer, and before the policy activates: installing it imports
				// `types`, which the policy may not allow.
				StreamRedirect redirect(sc_console);
				SandboxScope sandboxScope(sc_sandbox.get(), policy,
				                          sc_memoryLimitUnsupportedLogged);

				if (sandboxScope.ApplyFailed())
				{
					sc_lastStatus = ScriptRunStatus::ScriptError;
					sc_lastMessage = "The sandbox policy could not be applied.";
				}
				else if (!PrepareRun(extraReloadRoots))
				{
					sc_lastStatus = ScriptRunStatus::ScriptError;
					sc_lastMessage = "A changed project module could not be reloaded.";
				}
				else
				{
					pybind11::exec(source, pybind11::globals(), pybind11::globals());
					ok = true;
					sc_lastStatus = ScriptRunStatus::Ok;
					sc_lastMessage.clear();
				}
			}
			catch (const pybind11::error_already_set& e)
			{
				// The SandboxScope destructor cleared the policy during
				// unwinding, so formatting the traceback is unrestricted.
				sc_lastPolicy = PolicyOrDefault(policy);
				sc_lastStatus = sc_sandbox ? sc_sandbox->Classify(e)
				                         : ScriptRunStatus::ScriptError;
				sc_lastMessage = MessageOf(e);
				ReportError(e, entryName);
			}
			catch (const std::exception& e)
			{
				RecordHostError(e.what());
			}
			ok = FinishRun(runScope, ok);
		}
		return ok;
	}

	/// @brief The policy a run executed under, for the status accessors.
	static ScriptPolicy PolicyOrDefault(const ScriptPolicy* policy)
	{
		return policy != nullptr ? *policy : ScriptPolicy::Trusted();
	}

	/// @brief Records the "no interpreter" outcome for a rejected run.
	void RecordNotReady(const ScriptPolicy* policy)
	{
		sc_lastPolicy = PolicyOrDefault(policy);
		sc_lastStatus = ScriptRunStatus::NotReady;
		sc_lastMessage = "Scripting is not initialized.";
	}

	/// @brief Extracts the exception's own message, without the traceback.
	static std::string MessageOf(const pybind11::error_already_set& error)
	{
		try
		{
			return pybind11::str(error.value()).cast<std::string>();
		}
		catch (const std::exception& formatError)
		{
			NEURUS_ERR("ScriptEngine: exception message formatting failed: "
			           << formatError.what());
			return error.what();
		}
	}

	/// @brief Formats and routes a Python error to the console buffer and log.
	void ReportError(const pybind11::error_already_set& e, const char* entryName)
	{
		std::string trace = FormatTraceback(e);
		if (trace.empty())
		{
			trace = e.what();
		}

		sc_console.Append(ScriptLineKind::Error, trace);
		NEURUS_ERR(entryName << " failed:\n" << trace);
	}

	/**
	 * @brief Renders an exception with Python's `traceback.format_exception`.
	 * @return The formatted traceback, or empty when formatting fails (the
	 *         caller then falls back to `e.what()`).
	 */
	std::string FormatTraceback(const pybind11::error_already_set& e)
	{
		try
		{
			pybind11::object traceback = pybind11::module_::import("traceback");
			pybind11::list lines =
				traceback.attr("format_exception")(e.type(), e.value(), e.trace());

			std::string text;
			for (auto line : lines)
			{
				text += line.cast<std::string>();
			}
			return text;
		}
		catch (const std::exception& formatError)
		{
			// Formatting is best-effort; `e.what()` still carries the type,
			// value and a condensed trace, so let the caller fall back to it.
			NEURUS_ERR("ScriptEngine: traceback formatting failed: " << formatError.what());
			return {};
		}
	}

	/**
	 * @brief Applies one run's policy and stops it on every exit path.
	 *
	 * Constructed with the GIL held and after the stream redirect, destroyed
	 * during unwinding or at the end of the try block - always before the GIL
	 * guard is released, which is what lets `StopWatchdog()` poll a pending
	 * injection safely. It never joins the watchdog: `RunSource` and
	 * `EvalStringChecked` do that after releasing the GIL.
	 */
	class SandboxScope
	{
	public:
		SandboxScope(ScriptSandbox* sandbox, const ScriptPolicy* policy,
		             bool& memoryLimitUnsupportedLogged)
			: m_sandbox(sandbox)
		{
			if (m_sandbox == nullptr)
			{
				// No helper means no enforceable restriction. Trusted still
				// runs; a sandboxed request is refused rather than downgraded.
				m_applyFailed = policy != nullptr && policy->mode == ScriptMode::Sandboxed;
				return;
			}

			m_sandbox->ClearPolicy();
			if (policy == nullptr || policy->mode != ScriptMode::Sandboxed)
			{
				return;
			}

			// Before the policy activates: the probe must not be judged by it.
			if (policy->memoryLimitBytes > 0
			    && !m_sandbox->ApplyMemoryLimit(policy->memoryLimitBytes)
			    && !memoryLimitUnsupportedLogged)
			{
				NEURUS_ERR("ScriptEngine: in-process memory limiting is unavailable "
				           "on this platform; the run continues unbounded");
				memoryLimitUnsupportedLogged = true;
			}

			if (!m_sandbox->SetPolicy(*policy))
			{
				m_applyFailed = true;
				return;
			}

			m_sandbox->BeginWatchdog(policy->wallClockLimit, PyThreadState_Get());
		}

		~SandboxScope()
		{
			if (m_sandbox == nullptr)
			{
				return;
			}
			// Order matters: the watchdog must not inject while the policy is
			// still clearing, and the memory limit is restored last.
			m_sandbox->StopWatchdog();
			m_sandbox->ClearPolicy();
			m_sandbox->RestoreMemoryLimit();
		}

		SandboxScope(const SandboxScope&) = delete;
		SandboxScope& operator=(const SandboxScope&) = delete;

		/// @return True when a sandboxed policy could not be applied.
		bool ApplyFailed() const
		{
			return m_applyFailed;
		}

	private:
		ScriptSandbox* m_sandbox = nullptr;
		bool           m_applyFailed = false;
	};

	/**
	 * @brief Joins the watchdog after the enclosing GIL scope has unwound.
	 *
	 * Declared before the GIL guard of a run, so destruction order releases the
	 * GIL first and a blocking join cannot deadlock against the watchdog's
	 * `PyGILState_Ensure`.
	 */
	class WatchdogJoin
	{
	public:
		explicit WatchdogJoin(ScriptSandbox* sandbox)
			: m_sandbox(sandbox)
		{
		}

		~WatchdogJoin()
		{
			if (m_sandbox != nullptr)
			{
				m_sandbox->JoinWatchdog();
			}
		}

		WatchdogJoin(const WatchdogJoin&) = delete;
		WatchdogJoin& operator=(const WatchdogJoin&) = delete;

	private:
		ScriptSandbox* m_sandbox = nullptr;
	};

	/**
	 * @brief Publishes one run's document context and clears it on exit.
	 *
	 * The engine owns the slot and the bindings resolve through it; nothing
	 * run-scoped is ever handed to Python, so a finished run cannot be read.
	 */
	class ContextScope
	{
	public:
		ContextScope(ScriptContext& slot, const ScriptContext* ctx)
			: m_slot(slot)
			, m_saved(slot)
		{
			m_slot = ctx != nullptr ? *ctx : ScriptContext{};
		}

		~ContextScope()
		{
			m_slot = m_saved;
		}

		ContextScope(const ContextScope&) = delete;
		ContextScope& operator=(const ContextScope&) = delete;

	private:
		ScriptContext& m_slot;
		ScriptContext  m_saved;  ///< Outer run's document, restored on exit (nested runs).
	};

	/**
	 * @brief Brackets one script run so its writes compact into one undo step.
	 *
	 * Carries the history label at entry and reports the Python outcome at
	 * completion. Final graph validation happens while the document view is
	 * still live. Unwinding an unfinished scope discards pending graph edits.
	 *
	 * Start runs inside the host error boundary. If a subscriber throws after
	 * another subscriber opened a transaction, Finish(false) closes it.
	 */
	class RunScope
	{
	public:
		explicit RunScope(IEventQueue* events) : m_events(events) {}

		void Start(const std::string& name)
		{
			if (m_events)
				m_events->Emit(editor::event::ScriptRunStarted{name});
		}

		std::string Finish(bool success)
		{
			std::string error;
			if (auto* events = std::exchange(m_events, nullptr))
				events->Emit(editor::event::ScriptRunFinished{success, &error});
			return error;
		}

		~RunScope() noexcept
		{
			try
			{
				Finish(false);
			}
			catch (...)
			{
				NEURUS_ERR("[ScriptEngine] ScriptRunFinished could not be emitted");
			}
		}

		RunScope(const RunScope&) = delete;
		RunScope& operator=(const RunScope&) = delete;

	private:
		IEventQueue* m_events = nullptr;
	};

	bool FinishRun(RunScope& scope, bool success)
	{
		std::string error;
		try
		{
			error = scope.Finish(success);
		}
		catch (const std::exception& e)
		{
			error = e.what();
		}
		if (error.empty())
			return success;
		RecordHostError(std::move(error));
		return false;
	}

	void RecordHostError(std::string error)
	{
		sc_lastStatus = ScriptRunStatus::ScriptError;
		sc_lastMessage = std::move(error);
		sc_console.Append(ScriptLineKind::Error, sc_lastMessage + "\n");
	}

	/**
	 * @brief RAII redirection of Python `sys.stdout`/`sys.stderr`.
	 *
	 * Constructed with the GIL held and before a run, it installs two writer
	 * objects that append to the engine's console buffer; the destructor
	 * restores the saved streams. It is destroyed before the
	 * `gil_scoped_acquire` guard, so restoration always happens with the GIL
	 * held and on every exit path (success, Python error, host exception).
	 */
	class StreamRedirect
	{
	public:
		explicit StreamRedirect(ScriptConsoleBuffer& console)
		{
			pybind11::object sys = pybind11::module_::import("sys");
			m_sys = sys;
			m_savedOut = sys.attr("stdout");
			m_savedErr = sys.attr("stderr");

			// Build both writers before touching `sys`, so a failure in either
			// MakeWriter leaves the interpreter's streams untouched.
			pybind11::object outWriter = MakeWriter(console, ScriptLineKind::Output);
			pybind11::object errWriter = MakeWriter(console, ScriptLineKind::Error);

			try
			{
				m_sys.attr("stdout") = outWriter;
				m_sys.attr("stderr") = errWriter;
			}
			catch (...)
			{
				// A half-installed redirect must not outlive the constructor,
				// since a throwing constructor never runs the destructor.
				try
				{
					m_sys.attr("stdout") = m_savedOut;
					m_sys.attr("stderr") = m_savedErr;
				}
				catch (const std::exception& restoreError)
				{
					NEURUS_ERR("ScriptEngine: failed to restore Python streams after a "
					           "redirect failure: " << restoreError.what());
				}
				throw;
			}
		}

		~StreamRedirect()
		{
			try
			{
				m_sys.attr("stdout") = m_savedOut;
				m_sys.attr("stderr") = m_savedErr;
			}
			catch (const std::exception& restoreError)
			{
				NEURUS_ERR("ScriptEngine: failed to restore Python streams: "
				           << restoreError.what());
			}
		}

		StreamRedirect(const StreamRedirect&) = delete;
		StreamRedirect& operator=(const StreamRedirect&) = delete;

	private:
		/// @brief Builds a minimal file-like object appending to `console`.
		static pybind11::object MakeWriter(ScriptConsoleBuffer& console,
		                                   ScriptLineKind kind)
		{
			// SimpleNamespace permits the attribute assignment that a bare
			// `object` and `io.StringIO` (read-only `write`) do not.
			pybind11::object writer =
				pybind11::module_::import("types").attr("SimpleNamespace")();
			writer.attr("write") = pybind11::cpp_function(
				[&console, kind](const std::string& text) -> int
				{
					console.Append(kind, text);
					return static_cast<int>(text.size());
				});
			writer.attr("flush") = pybind11::cpp_function([]() {});
			return writer;
		}

		pybind11::object m_sys;
		pybind11::object m_savedOut;
		pybind11::object m_savedErr;
	};

	/**
	 * @brief Attach a managed virtual environment to the base interpreter.
	 * @param envPath Environment root (the directory that owns `pyvenv.cfg`).
	 *
	 * Uses `site.addsitedir()` plus pinning `sys.executable`/`sys.prefix`, the
	 * standard workaround for embedding into a venv (CPython #66409). A missing
	 * environment is tolerated: the interpreter stays isolated on the base.
	 */
	void AttachEnvironment(const std::string& envPath)
	{
		try
		{
			pybind11::gil_scoped_acquire gil;
			pybind11::dict scope;
			scope["neurus_env"] = envPath;
			pybind11::exec(
				"import os, sys, site, sysconfig\n"
				"env = os.path.abspath(neurus_env)\n"
				"site.addsitedir(sysconfig.get_path('purelib', vars={'base': env, 'platbase': env}))\n"
				"sys.executable = (os.path.join(env, 'Scripts', 'python.exe') if os.name == 'nt'\n"
				"                  else os.path.join(env, 'bin', 'python'))\n"
				"sys.prefix = env\n",
				scope, scope);
		}
		catch (const pybind11::error_already_set& e)
		{
			NEURUS_ERR("ScriptEngine: failed to attach Python env '" << envPath << "': " << e.what());
		}
	}

	/// @brief A run queued by Submit()/SubmitFile(), executed by ExecutePending().
	struct PendingRun
	{
		bool         fromFile = false;  ///< true = @ref text is a path; else source.
		bool         hasPolicy = false; ///< true = @ref policy applies; else trusted.
		std::string  text;
		ScriptPolicy policy;            ///< Copied at submission time.
	};

	bool sc_ready = false;
	std::mutex sc_neuralMutex;  ///< Serialize inference and interpreter shutdown.
	PyThreadState* sc_mainThreadState = nullptr;  ///< Initialization thread state while the GIL is released.
	std::string sc_envPath;              ///< Environment requested at initialization.
	pybind11::module_ sc_neuru;           ///< Embedded module; views registered once.
	pybind11::object sc_neuralExecutor;   ///< Cached PassExecutor for the current source.
	std::string sc_neuralSource;
	int sc_neuralDevice = -1;
	ScriptImportRecorder sc_imports;      ///< Import recording, preload and hot reload.
	ScriptConsoleBuffer sc_console;
	ScriptDispatch sc_dispatch;          ///< Funnel for scripted mutations; attached by SetEventQueue().
	ScriptContext sc_current;            ///< Document published for the run in progress.
	script::ScriptView sc_view{&sc_current, &sc_dispatch};  ///< Injected into the module once.
	std::vector<PendingRun> sc_pending;  ///< Runs queued for the next ExecutePending().
	std::unique_ptr<ScriptSandbox> sc_sandbox;  ///< Guardrail helper; installed at Init().
	ScriptRunStatus sc_lastStatus = ScriptRunStatus::NotReady;  ///< Last run outcome.
	std::string sc_lastMessage;          ///< Last run's message, empty on success.
	ScriptPolicy sc_lastPolicy;          ///< Policy the last run executed under.
	bool sc_memoryLimitUnsupportedLogged = false;  ///< Log the memory-limit warning once.
};

}  // namespace neurus
