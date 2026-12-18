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

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>
#include <utility>
#include <functional>

#include "core/Log.hpp"
#include "editor/events/IEventQueue.hpp"
#include "editor/events/ScriptEvents.hpp"
#include "platform/PlatformProcess.hpp"
#include "script/ScriptDispatch.hpp"
#include "script/ScriptEngine.hpp"
#include "script/ScriptImports.hpp"
#include "script/PluginImports.hpp"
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
struct ScriptEngine::Impl : script::PythonRuntime
{
	/**
	 * @brief Initialize CPython in isolated mode against the base interpreter.
	 * @param envPath Managed virtual environment to attach, or empty.
	 * @return true when the interpreter is ready.
	 */
	bool Init(const std::string& envPath)
	{
		std::lock_guard interpreterLock(sc_interpreterMutex);
		if (sc_ready.load())
		{
			return true;
		}
		sc_initThread = std::this_thread::get_id();

		auto statusText = [](const PyStatus& status) -> const char*
		{
			return status.err_msg != nullptr ? status.err_msg : "(no message)";
		};

		const std::string validationEnvironment = EnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV");
		const std::string pluginRoot = EnvironmentValue("NEURUS_PLUGIN_ROOT");
		if (!validationEnvironment.empty() && (pluginRoot.empty() ||
			!std::filesystem::path(std::u8string(validationEnvironment.begin(), validationEnvironment.end())).is_absolute() ||
			!std::filesystem::path(std::u8string(pluginRoot.begin(), pluginRoot.end())).is_absolute()))
		{
			NEURUS_ERR("ScriptEngine: staged Python requires paired absolute plugin root and environment");
			return false;
		}
		const bool staged = !validationEnvironment.empty() && !pluginRoot.empty() &&
			std::filesystem::path(std::u8string(validationEnvironment.begin(), validationEnvironment.end())).is_absolute() &&
			std::filesystem::path(std::u8string(pluginRoot.begin(), pluginRoot.end())).is_absolute();
		sc_envPath = staged ? validationEnvironment :
			(envPath.empty() ? std::string(NEURUS_PYTHON_ENV) : envPath);
		// Set the filesystem encoding before PyConfig_SetBytesString can implicitly
		// preinitialize Python under an ASCII locale (e.g. headless Linux CI).
		PyPreConfig preconfig;
		PyPreConfig_InitIsolatedConfig(&preconfig);
		preconfig.utf8_mode = 1;
		PyStatus status = Py_PreInitialize(&preconfig);
		if (PyStatus_Exception(status))
		{
			NEURUS_ERR("ScriptEngine: Py_PreInitialize failed: " << statusText(status));
			return false;
		}
		PyConfig config;
		PyConfig_InitIsolatedConfig(&config);
		// In Python 3.12 site.venv() establishes sys.prefix from pyvenv.cfg.
		// Disabling site leaves the base prefix even with a staged executable.
		config.site_import = 1;

		// The venv does not contain the standard library. CPython must resolve
		// codecs and extension modules against the real base interpreter even
		// when its executable belongs to the staged venv.
		status = PyConfig_SetBytesString(&config, &config.home, NEURUS_PYTHON_HOME);
		if (PyStatus_Exception(status))
		{
			PyConfig_Clear(&config);
			NEURUS_ERR("ScriptEngine: failed to set Python home '" << NEURUS_PYTHON_HOME
			          << "': " << statusText(status));
			return false;
		}
		if (staged)
		{
			config.use_environment = 0;
			config.pathconfig_warnings = 0;
			const auto venvRoot = std::filesystem::path(
				std::u8string(sc_envPath.begin(), sc_envPath.end()));
			const auto python = venvRoot / "bin/python";
			const auto windowsPython = venvRoot / "Scripts/python.exe";
			const auto selected = std::filesystem::is_regular_file(python) ? python : windowsPython;
			if (!std::filesystem::is_regular_file(venvRoot / "pyvenv.cfg") ||
			    !std::filesystem::is_regular_file(selected))
			{
				PyConfig_Clear(&config);
				NEURUS_ERR("ScriptEngine: staged Python environment is invalid: " << sc_envPath);
				return false;
			}
			// site.venv() defaults to exposing the base site when this key is
			// absent. Refuse that configuration before Python can import anything
			// from the shared environment or execute its .pth files.
			std::ifstream venvConfig(venvRoot / "pyvenv.cfg");
			bool privateSite = false;
			std::string line;
			while (std::getline(venvConfig, line))
			{
				const auto separator = line.find('=');
				if (separator == std::string::npos) continue;
				auto normalize = [](std::string value)
				{
					const auto first = value.find_first_not_of(" \t\r\n");
					if (first == std::string::npos) return std::string{};
					const auto last = value.find_last_not_of(" \t\r\n");
					value = value.substr(first, last - first + 1);
					std::transform(value.begin(), value.end(), value.begin(),
						[](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
					return value;
				};
				if (normalize(line.substr(0, separator)) == "include-system-site-packages")
					privateSite = normalize(line.substr(separator + 1)) == "false";
			}
			if (!venvConfig.eof() || !privateSite)
			{
				PyConfig_Clear(&config);
				NEURUS_ERR("ScriptEngine: staged Python must exclude shared site-packages: " << sc_envPath);
				return false;
			}
			const auto encoded = selected.u8string();
			const std::string selectedUtf8(encoded.begin(), encoded.end());
			status = PyConfig_SetBytesString(&config, &config.program_name, selectedUtf8.c_str());
			if (PyStatus_Exception(status))
			{
				PyConfig_Clear(&config);
				NEURUS_ERR("ScriptEngine: failed to select staged Python executable: " << statusText(status));
				return false;
			}
			status = PyConfig_SetBytesString(&config, &config.executable, selectedUtf8.c_str());
			if (PyStatus_Exception(status))
			{
				PyConfig_Clear(&config);
				NEURUS_ERR("ScriptEngine: failed to configure staged Python executable: " << statusText(status));
				return false;
			}
			// site.venv() discovers the staged prefix through the real launcher
			// and pyvenv.cfg; home still supplies the base stdlib to path discovery.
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
		if (staged)
		{
			pybind11::module_ sys = pybind11::module_::import("sys");
			const auto actualPrefix = pybind11::str(sys.attr("prefix")).cast<std::string>();
			const auto actualExecutable = pybind11::str(sys.attr("executable")).cast<std::string>();
			const auto executablePath = std::filesystem::path(
				std::u8string(actualExecutable.begin(), actualExecutable.end()));
			const auto prefixPath = std::filesystem::path(
				std::u8string(sc_envPath.begin(), sc_envPath.end()));
			const auto relativeExecutable = executablePath.lexically_relative(prefixPath);
			NEURUS_LOG("ScriptEngine staged interpreter: selected=" << sc_envPath
				<< " prefix=" << actualPrefix << " executable=" << actualExecutable);
			if (std::filesystem::weakly_canonical(std::filesystem::path(
				std::u8string(actualPrefix.begin(), actualPrefix.end()))) !=
				std::filesystem::weakly_canonical(prefixPath) ||
				relativeExecutable.empty() || relativeExecutable.is_absolute() ||
				*relativeExecutable.begin() == ".." ||
				!std::filesystem::is_regular_file(executablePath))
			{
				NEURUS_ERR("ScriptEngine: staged Python provenance differs from the selected environment: "
					<< actualPrefix << " (selected " << sc_envPath << ", executable " << actualExecutable << ")");
				sys.release();
				pybind11::finalize_interpreter();
				return false;
			}
		}

		// A staged validation host must never attach the normal shared site.
		// Otherwise an explicit path wins, then the build-time managed environment.
		if (!AttachEnvironment(sc_envPath, staged))
		{
			pybind11::finalize_interpreter();
			return false;
		}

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

		sc_ready.store(true);
		// The renderer runs inference on its own thread. The initialization
		// thread must relinquish the GIL before that thread can enter Python.
		sc_mainThreadState = PyEval_SaveThread();
		return true;
	}

	/// @brief Finalize CPython and pybind11's interpreter-local bindings exactly once.
	void Shutdown()
	{
		// Shared with Call() and every main-thread entry point so no Python
		// frame can be active when the interpreter is finalized. Must run on
		// the initialization thread after all runtime callers have stopped.
		std::lock_guard interpreterLock(sc_interpreterMutex);
		if (!sc_ready.load())
		{
			return;
		}
		assert(sc_initThread == std::this_thread::get_id());

		sc_ready.store(false);
		PyEval_RestoreThread(sc_mainThreadState);
		sc_mainThreadState = nullptr;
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
		sc_pluginImports = pybind11::object();
		// Drop the module handle before finalizing: its destructor decrefs, which
		// must not happen after the interpreter is gone.
		sc_neuru = pybind11::module_();
		// Never invoked from a finalizer/atexit path, and guarded above so a
		// second call is a no-op (design section 8). pybind11 must also discard
		// its type registry before a later engine initializes a new interpreter.
		pybind11::finalize_interpreter();
	}

	/**
	 * @brief Call a Python function in a module with positional string args.
	 *
	 * Acquires the interpreter mutex and GIL, so render-thread calls cannot
	 * interleave with main-thread runs, sandbox policy or stream redirection.
	 * Throws std::runtime_error when the engine is not ready or Python fails.
	 */
	std::string Call(std::string_view module, std::string_view function,
	                 std::span<const std::string> args) override
	{
		return InvokePython(module, function, args, {});
	}

	/**
	 * @brief Call a Python function with string args followed by DLPack capsules.
	 *
	 * Takes ownership of every non-null managed tensor when the call begins.
	 * Unconsumed capsules and not-yet-wrapped arguments are destroyed exactly
	 * once, including on Python call or capsule creation failures.
	 */
	std::string CallWithDLPack(std::string_view module, std::string_view function,
	                           std::span<const std::string> args,
	                           std::span<const script::PythonDLPackArgument> dlpackArgs) override
	{
		return InvokePython(module, function, args, dlpackArgs);
	}

	/// @brief True between a successful `Init()` and `Shutdown()`.
	bool IsReady() const override
	{
		return sc_ready.load();
	}

	/// @return Python runtime version, or empty before initialization.
	std::string PythonVersion() const
	{
		std::lock_guard interpreterLock(sc_interpreterMutex);
		if (!sc_ready.load())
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
		std::lock_guard interpreterLock(sc_interpreterMutex);
		return sc_envPath;
	}

	/**
	 * @brief Import packages now, reporting per package instead of throwing.
	 * @param packages Package names, in order.
	 */
	std::vector<ScriptPreloadResult> Preload(const std::vector<std::string>& packages)
	{
		std::lock_guard interpreterLock(sc_interpreterMutex);
		if (!sc_ready.load())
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
		std::lock_guard interpreterLock(sc_interpreterMutex);
		if (!sc_ready.load())
			return {};
		pybind11::gil_scoped_acquire gil;
		return sc_imports.LoadedModules();
	}

	/// @brief Replace the directories whose modules may be hot-reloaded.
	void SetReloadRoots(const std::vector<std::string>& roots)
	{
		std::lock_guard interpreterLock(sc_interpreterMutex);
		if (sc_ready.load())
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
		std::lock_guard interpreterLock(sc_interpreterMutex);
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
		std::lock_guard interpreterLock(sc_interpreterMutex);
		if (!sc_ready.load())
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
			ContextScope scope(sc_current, ctx, sc_view);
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

	void SetPluginPackageMounted(ScriptEngine::PluginPackageMounted callback)
	{
		sc_pluginPackageMounted = std::move(callback);
	}

	/**
	 * @brief Execute a Python snippet and report whether it raised.
	 * @param code UTF-8 Python source.
	 * @param policy Restrictions for this run; null runs trusted.
	 */
	bool RunStringChecked(const std::string& code, const ScriptContext* ctx,
	                      const ScriptPolicy* policy)
	{
		std::lock_guard interpreterLock(sc_interpreterMutex);
		if (!sc_ready.load())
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
		std::lock_guard interpreterLock(sc_interpreterMutex);
		if (!sc_ready.load())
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

		// Read the complete source; CPython decodes UTF-8 during compilation.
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
		                 extraRoots, path.c_str());
	}

	ScriptEntryResult InvokeEntry(const ScriptEntryRequest& request,
	                              const ScriptContext* ctx, const ScriptPolicy* policy)
	{
		std::lock_guard interpreterLock(sc_interpreterMutex);
		ScriptEntryResult result;
		if (!sc_ready.load())
		{
			RecordNotReady(policy);
			return result;
		}
		const std::string identity = request.nameSpace + ":" + request.contribution;
		const std::size_t separator = request.entry.find(':');
		if (separator == std::string::npos || separator == 0 || separator + 1 == request.entry.size())
		{
			RecordHostError("Invalid plugin entry for " + identity);
			return result;
		}
		const std::string moduleName = request.entry.substr(0, separator);
		const std::string functionName = request.entry.substr(separator + 1);
		const std::string entryName = "Plugin " + identity;
		const auto run = [&]()
		{
			auto imports = PreparePluginPackages(request.providerRoots, request.providerDependencies,
				request.nameSpace, request.pythonRoot);
			const std::string packageName = "neurus_plugins." + request.nameSpace;
			pybind11::object module = pybind11::module_::import(
				(packageName + "." + moduleName).c_str());
			pybind11::object callable = module.attr(functionName.c_str());
			if (!PyCallable_Check(callable.ptr()))
				throw std::runtime_error("Plugin entry is not callable: " + identity);
			pybind11::module_ json = pybind11::module_::import("json");
			pybind11::module_ types = pybind11::module_::import("types");
			pybind11::dict callContext;
			callContext["provider"] = request.nameSpace;
			callContext["version"] = request.version;
			callContext["resource_root"] = request.resourceRoot;
			callContext["project_root"] = request.projectRoot;
			callContext["source"] = request.source;
			std::function<pybind11::object(pybind11::handle)> freeze =
				[&](pybind11::handle value) -> pybind11::object
			{
				if (pybind11::isinstance<pybind11::dict>(value))
				{
					pybind11::dict copied;
					for (const auto& item : pybind11::reinterpret_borrow<pybind11::dict>(value))
						copied[item.first] = freeze(item.second);
					return types.attr("MappingProxyType")(copied);
				}
				if (pybind11::isinstance<pybind11::list>(value))
				{
					pybind11::tuple copied(pybind11::len(value));
					std::size_t index = 0;
					for (const auto& item : pybind11::reinterpret_borrow<pybind11::list>(value))
						copied[index++] = freeze(item);
					return copied;
				}
				return pybind11::reinterpret_borrow<pybind11::object>(value);
			};
			callContext["config"] = freeze(json.attr("loads")(request.config.dump()));
			pybind11::object frozenContext = types.attr("MappingProxyType")(callContext);
			pybind11::object returned;
			if (request.command)
			{
				pybind11::list argv;
				for (const std::string& token : request.argv)
					argv.append(token);
				returned = callable(frozenContext, argv);
			}
			else
				returned = callable(frozenContext);
			const std::string encoded = json.attr("dumps")(
				returned, pybind11::arg("allow_nan") = false).cast<std::string>();
			if (encoded.size() > 1024 * 1024)
				throw std::runtime_error("Plugin result exceeds the one-megabyte limit: " + identity);
			result.value = nlohmann::json::parse(encoded);
		};
		result.ok = RunAction(run, entryName.c_str(),
			"Run " + identity, ctx, policy, {}, true, &result.help);
		return result;
	}

	ScriptEntryResult RunPluginTests(const ScriptTestRequest& request,
	                               const ScriptContext* ctx, const ScriptPolicy* policy)
	{
		std::lock_guard interpreterLock(sc_interpreterMutex);
		ScriptEntryResult outcome;
		if (!sc_ready.load())
		{
			RecordNotReady(policy);
			return outcome;
		}
		bool passed = false;
		const auto run = [&]()
		{
			auto imports = PreparePluginPackages(request.providerRoots, request.providerDependencies,
				request.nameSpace, request.pythonRoot, request.nameSpace, request.testsPath);
			const std::string packageName = "neurus_plugins." + request.nameSpace;
			const std::string testsName = packageName + ".__tests__";
			pybind11::module_ sys = pybind11::module_::import("sys");
			pybind11::dict modules = sys.attr("modules");
			if (!modules.contains(testsName.c_str()))
			{
				pybind11::object testsPackage = pybind11::module_::import("types")
					.attr("ModuleType")(testsName);
				pybind11::list paths;
				paths.append(request.testsPath);
				testsPackage.attr("__path__") = paths;
				testsPackage.attr("__package__") = testsName;
				modules[pybind11::str(testsName)] = testsPackage;
				pybind11::object parent = modules[pybind11::str(packageName)];
				parent.attr("__tests__") = testsPackage;
			}
			pybind11::module_ unittest = pybind11::module_::import("unittest");
			pybind11::object loader = unittest.attr("TestLoader")();
			pybind11::object suite = unittest.attr("TestSuite")();
			pybind11::module_ fnmatch = pybind11::module_::import("fnmatch");
			std::size_t matchedFiles = 0;
			for (const auto& item : std::filesystem::directory_iterator(
				std::filesystem::path(std::u8string(request.testsPath.begin(), request.testsPath.end()))))
			{
				if (!item.is_regular_file() || item.path().extension() != ".py") continue;
				const auto filenameBytes = item.path().filename().u8string();
				const std::string filename(filenameBytes.begin(), filenameBytes.end());
				if (!fnmatch.attr("fnmatchcase")(filename, request.pattern).cast<bool>()) continue;
				++matchedFiles;
				const auto stemBytes = item.path().stem().u8string();
				suite.attr("addTests")(loader.attr("loadTestsFromName")(
					testsName + "." + std::string(stemBytes.begin(), stemBytes.end())));
			}
			if (matchedFiles == 0)
				throw std::runtime_error("No declared plugin test files matched: " + request.nameSpace);
			pybind11::object report = pybind11::module_::import("io").attr("StringIO")();
			pybind11::object runner = unittest.attr("TextTestRunner")(
				pybind11::arg("stream") = report, pybind11::arg("verbosity") = 2);
			pybind11::object result = runner.attr("run")(suite);
			passed = result.attr("wasSuccessful")().cast<bool>();
			const std::string text = report.attr("getvalue")().cast<std::string>();
			sc_console.Append(passed ? ScriptLineKind::Output : ScriptLineKind::Error, text);
			outcome.value = {{"tests", result.attr("testsRun").cast<int>()},
			                 {"failures", pybind11::len(result.attr("failures"))},
			                 {"errors", pybind11::len(result.attr("errors"))}};
			if (result.attr("testsRun").cast<int>() == 0)
				throw std::runtime_error("Plugin test suite contains no tests: " + request.nameSpace);
			if (!passed) throw std::runtime_error("Plugin tests failed: " + request.nameSpace);
		};
		outcome.ok = RunAction(run, "ScriptEngine::RunPluginTests",
			"Test " + request.nameSpace, ctx, policy, {});
		return outcome;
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
		std::lock_guard interpreterLock(sc_interpreterMutex);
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
		std::lock_guard interpreterLock(sc_interpreterMutex);
		return sc_lastStatus;
	}

	/// @return Human-readable detail for the last run, empty on success.
	std::string LastRunMessage() const
	{
		std::lock_guard interpreterLock(sc_interpreterMutex);
		return sc_lastMessage;
	}

	/// @return The policy the last run executed under.
	ScriptPolicy LastPolicy() const
	{
		std::lock_guard interpreterLock(sc_interpreterMutex);
		return sc_lastPolicy;
	}

private:
	/// @brief Heap payload attached to a DLPack capsule for its destructor.
	struct DLPackCapsuleContext
	{
		void* managedTensor = nullptr;
		void (*destroy)(void* managedTensor) = nullptr;
	};

	/// @brief Frees a capsule's context and destroys its tensor only if unconsumed.
	static void DestroyDLPackCapsule(PyObject* capsule)
	{
		if (capsule == nullptr || !PyCapsule_CheckExact(capsule))
			return;
		auto* context = static_cast<DLPackCapsuleContext*>(PyCapsule_GetContext(capsule));
		if (context == nullptr)
			return;
		PyCapsule_SetContext(capsule, nullptr);
		if (PyCapsule_IsValid(capsule, "dltensor") && context->destroy != nullptr)
			context->destroy(context->managedTensor);
		delete context;
	}

	/**
	 * @brief Destroys DLPack tensors that no capsule has taken ownership of.
	 *
	 * Constructed before argument validation and capsule creation so every
	 * early return, validation failure, allocation failure or Python error
	 * destroys each not-yet-wrapped managed tensor exactly once.
	 */
	class DLPackArgumentGuard
	{
	public:
		explicit DLPackArgumentGuard(std::span<const script::PythonDLPackArgument> arguments)
			: m_arguments(arguments)
		{
		}

		~DLPackArgumentGuard()
		{
			for (std::size_t index = m_firstWrapped; index < m_arguments.size(); ++index)
			{
				const script::PythonDLPackArgument& argument = m_arguments[index];
				if (argument.managedTensor != nullptr && argument.destroy != nullptr)
					argument.destroy(argument.managedTensor);
			}
		}

		DLPackArgumentGuard(const DLPackArgumentGuard&) = delete;
		DLPackArgumentGuard& operator=(const DLPackArgumentGuard&) = delete;

		/// @brief Marks every argument before @p count as owned by a capsule.
		void Release(std::size_t count)
		{
			m_firstWrapped = count;
		}

	private:
		std::span<const script::PythonDLPackArgument> m_arguments;
		std::size_t m_firstWrapped = 0;
	};

	/// @brief Shared call path for Call and CallWithDLPack.
	std::string InvokePython(std::string_view module, std::string_view function,
	                         std::span<const std::string> args,
	                         std::span<const script::PythonDLPackArgument> dlpackArgs)
	{
		std::lock_guard interpreterLock(sc_interpreterMutex);
		DLPackArgumentGuard unwrapped(dlpackArgs);
		if (!sc_ready.load())
			throw std::runtime_error("ScriptEngine: Python is not initialized");
		if (module.empty() || function.empty())
			throw std::invalid_argument("ScriptEngine: module and function must be named");
		for (const script::PythonDLPackArgument& argument : dlpackArgs)
		{
			const bool hasTensor = argument.managedTensor != nullptr;
			const bool hasDestroy = argument.destroy != nullptr;
			if (hasTensor != hasDestroy)
				throw std::invalid_argument(
					"ScriptEngine: DLPack argument requires both managedTensor and destroy");
		}

		const std::string moduleName(module);
		const std::string functionName(function);
		pybind11::gil_scoped_acquire gil;
		try
		{
			pybind11::module_ pythonModule = pybind11::module_::import(moduleName.c_str());
			pybind11::object callable = pythonModule.attr(functionName.c_str());
			if (!PyCallable_Check(callable.ptr()))
				throw std::runtime_error("ScriptEngine: Python attribute is not callable: " +
				                         moduleName + "." + functionName);
			pybind11::tuple callArgs(args.size() + dlpackArgs.size());
			for (std::size_t index = 0; index < args.size(); ++index)
				callArgs[index] = pybind11::str(args[index]);
			for (std::size_t index = 0; index < dlpackArgs.size(); ++index)
			{
				const script::PythonDLPackArgument& argument = dlpackArgs[index];
				if (argument.managedTensor == nullptr)
				{
					// Both fields are null (validated above): keep the slot as None.
					callArgs[args.size() + index] = pybind11::none();
					unwrapped.Release(index + 1);
					continue;
				}
				auto* context = new DLPackCapsuleContext{argument.managedTensor, argument.destroy};
				PyObject* rawCapsule = PyCapsule_New(argument.managedTensor, "dltensor",
				                                     &DestroyDLPackCapsule);
				if (rawCapsule == nullptr)
				{
					delete context;
					throw pybind11::error_already_set();
				}
				if (PyCapsule_SetContext(rawCapsule, context) != 0)
				{
					pybind11::error_already_set error;
					Py_DECREF(rawCapsule);
					delete context;
					throw error;
				}
				// The capsule now owns the context and the managed tensor.
				pybind11::object capsule =
					pybind11::reinterpret_steal<pybind11::object>(rawCapsule);
				unwrapped.Release(index + 1);
				callArgs[args.size() + index] = capsule;
			}
			PyObject* rawResult = PyObject_CallObject(callable.ptr(), callArgs.ptr());
			if (rawResult == nullptr)
				throw pybind11::error_already_set();
			pybind11::object result = pybind11::reinterpret_steal<pybind11::object>(rawResult);
			if (result.is_none())
				return {};
			return pybind11::str(result).cast<std::string>();
		}
		catch (const pybind11::error_already_set& error)
		{
			throw std::runtime_error(std::string("ScriptEngine: Python call ") + moduleName + "." +
			                         functionName + " failed: " + error.what());
		}
	}

	std::string EnsurePluginPackage(const std::string& nameSpace, const std::string& pythonRoot)
	{
		pybind11::object mounted = pybind11::none();
		if (sc_pluginPackageMounted)
			mounted = pybind11::cpp_function([this](const std::string& name, const std::string& root)
			{ sc_pluginPackageMounted(name, root); });
		if (sc_sandbox && sc_sandbox->IsInstalled())
			return sc_sandbox->MountPluginPackage(nameSpace, pythonRoot, mounted).cast<std::string>();
		// Trusted runs remain usable when the sandbox could not install.
		if (!sc_pluginImports) sc_pluginImports = pybind11::dict();
		pybind11::dict imports = sc_pluginImports.cast<pybind11::dict>();
		if (!imports.contains("mount_plugin_package"))
			pybind11::exec(script::kPluginImportSource, imports, imports);
		return imports["mount_plugin_package"](nameSpace, pythonRoot, mounted).cast<std::string>();
	}

	struct PluginImports
	{
		ScriptSandbox* sandbox;
		bool enabled;
		PluginImports(ScriptSandbox* owner, bool active) : sandbox(owner), enabled(active) {}
		PluginImports(const PluginImports&) = delete;
		PluginImports& operator=(const PluginImports&) = delete;
		PluginImports(PluginImports&& other) noexcept : sandbox(other.sandbox), enabled(other.enabled)
		{ other.enabled = false; }
		~PluginImports() { if (enabled) sandbox->ClearPluginDependencies(); }
	};

	PluginImports PreparePluginPackages(
		const std::vector<std::pair<std::string, std::string>>& roots,
		const std::vector<std::pair<std::string, std::vector<std::string>>>& dependencies,
		const std::string& nameSpace, const std::string& pythonRoot,
		const std::string& testOwner = {}, const std::string& testRoot = {})
	{
		const bool guard = !dependencies.empty() && sc_sandbox && sc_sandbox->IsInstalled();
		if (guard) sc_sandbox->SetPluginDependencies(dependencies, testOwner, testRoot);
		PluginImports scope{sc_sandbox.get(), guard};
		for (const auto& [provider, root] : roots)
			EnsurePluginPackage(provider, root);
		EnsurePluginPackage(nameSpace, pythonRoot);
		return scope;
	}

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
	/// @param filename Filename used in Python tracebacks and persisted code objects.
	bool RunSource(const std::string& source, const char* entryName, const std::string& runName,
	               const ScriptContext* ctx, const ScriptPolicy* policy,
	               const std::vector<std::string>& extraReloadRoots = {}, const char* filename = "<string>")
	{
		return RunAction([&]() {
			// Keep the filename and source line offsets in frames, including functions
			// invoked in later runs, without pybind11::exec's encoding preamble.
			auto code = pybind11::reinterpret_steal<pybind11::object>(
				Py_CompileString(source.c_str(), filename, Py_file_input));
			if (!code) throw pybind11::error_already_set();
			auto globals = pybind11::globals();
			auto result = pybind11::reinterpret_steal<pybind11::object>(
				PyEval_EvalCode(code.ptr(), globals.ptr(), globals.ptr()));
			if (!result) throw pybind11::error_already_set();
		},
		                 entryName, runName, ctx, policy, extraReloadRoots);
	}

	bool RunAction(const std::function<void()>& action, const char* entryName,
	               const std::string& runName, const ScriptContext* ctx,
	               const ScriptPolicy* policy, const std::vector<std::string>& extraReloadRoots,
	               bool allowSystemExit = false, bool* help = nullptr)
	{
		std::lock_guard interpreterLock(sc_interpreterMutex);
		bool ok = false;
		// Declared before the GIL scope so its destructor runs after the GIL is
		// released, including when an unexpected exception skips the return.
		WatchdogJoin joinGuard(sc_sandbox.get());
		{
			pybind11::gil_scoped_acquire gil;

			// Publish this run's document view. The scope republishes
			// `sc_current` for the run and clears it on every exit path, so no
			// Python object can read a finished run's state.
			ContextScope scope(sc_current, ctx, sc_view);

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
					action();
					ok = true;
					sc_lastStatus = ScriptRunStatus::Ok;
					sc_lastMessage.clear();
				}
			}
			catch (const pybind11::error_already_set& e)
			{
				if (allowSystemExit && PyErr_GivenExceptionMatches(e.type().ptr(), PyExc_SystemExit))
				{
					PyObject* rawCode = PyObject_GetAttrString(e.value().ptr(), "code");
					bool success = false;
					if (rawCode != nullptr)
					{
						const pybind11::object code = pybind11::reinterpret_steal<pybind11::object>(rawCode);
						success = code.is_none();
						if (PyLong_Check(code.ptr()))
						{
							int overflow = 0;
							const long long value = PyLong_AsLongLongAndOverflow(code.ptr(), &overflow);
							if (PyErr_Occurred()) PyErr_Clear();
							else success = overflow == 0 && value == 0;
						}
					}
					else PyErr_Clear();
					if (success)
					{
						ok = true;
						if (help) *help = true;
						sc_lastStatus = ScriptRunStatus::Ok;
						sc_lastMessage.clear();
					}
					else
					{
						sc_lastStatus = ScriptRunStatus::ScriptError;
						sc_lastMessage = std::string(entryName) + " exited with a nonzero SystemExit.";
						ReportError(e, entryName);
					}
				}
				else
				{
					// SandboxScope cleared the policy during unwinding.
					sc_lastPolicy = PolicyOrDefault(policy);
					sc_lastStatus = sc_sandbox ? sc_sandbox->Classify(e)
					                         : ScriptRunStatus::ScriptError;
					sc_lastMessage = MessageOf(e);
					ReportError(e, entryName);
				}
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
		ContextScope(ScriptContext& slot, const ScriptContext* ctx, script::ScriptView& view)
			: m_slot(slot)
			, m_saved(slot)
			, m_view(view)
			, m_outerOrigins(view.origins)
		{
			m_slot = ctx != nullptr ? *ctx : ScriptContext{};
			m_view.origins = &m_origins;
		}

		~ContextScope()
		{
			m_view.origins = m_outerOrigins;
			m_slot = std::move(m_saved);
		}

		ContextScope(const ContextScope&) = delete;
		ContextScope& operator=(const ContextScope&) = delete;

	private:
		ScriptContext& m_slot;
		ScriptContext  m_saved;  ///< Outer run's document, restored on exit (nested runs).
		script::ScriptView& m_view;
		script::ShaderOrigins* m_outerOrigins;
		script::ShaderOrigins m_origins;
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
		if (const auto* origins = sc_view.origins; origins && error == origins->rejectedError)
			error = origins->rejectedOrigin + ": " + error;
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
	bool AttachEnvironment(const std::string& envPath, bool staged)
	{
		try
		{
			pybind11::gil_scoped_acquire gil;
			pybind11::dict scope;
			scope["neurus_env"] = envPath;
			scope["neurus_staged"] = staged;
			if (staged)
			{
				const auto stageRoot = std::filesystem::weakly_canonical(std::filesystem::path(
					std::u8string(envPath.begin(), envPath.end())));
				pybind11::dict variables;
				variables["base"] = envPath;
				variables["platbase"] = envPath;
				const auto purelib = pybind11::module_::import("sysconfig").attr("get_path")(
					"purelib", pybind11::arg("vars") = variables).cast<std::string>();
				const auto sitePath = std::filesystem::weakly_canonical(std::filesystem::path(
					std::u8string(purelib.begin(), purelib.end())));
				const auto relative = sitePath.lexically_relative(stageRoot);
				if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
				{
				NEURUS_ERR("ScriptEngine: staged Python site escaped the selected environment: " << purelib);
				return false;
				}
				scope["neurus_site"] = purelib;
			}
			pybind11::exec(
				"import os, sys, site, sysconfig\n"
				"env = os.path.abspath(neurus_env)\n"
				"site.addsitedir(sysconfig.get_path('purelib', vars={'base': env, 'platbase': env}))\n"
				"if neurus_staged and neurus_site not in sys.path:\n"
				"    raise RuntimeError('staged Python site was not attached')\n"
				"if not neurus_staged:\n"
				"    sys.executable = (os.path.join(env, 'Scripts', 'python.exe') if os.name == 'nt'\n"
				"                      else os.path.join(env, 'bin', 'python'))\n"
				"    sys.prefix = env\n",
				scope, scope);
			return true;
		}
		catch (const pybind11::error_already_set& e)
		{
			NEURUS_ERR("ScriptEngine: failed to attach Python env '" << envPath << "': " << e.what());
			return !staged;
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

	std::atomic<bool> sc_ready{false};
	/// Serializes interpreter entry (Call, main-thread runs) and shutdown.
	/// Recursive because a script run may dispatch host callbacks that re-enter
	/// the engine on the same thread. A main-thread script must never block
	/// waiting on the render thread while holding this mutex.
	mutable std::recursive_mutex sc_interpreterMutex;
	std::thread::id sc_initThread;        ///< Initialization thread; Shutdown runs here.
	PyThreadState* sc_mainThreadState = nullptr;  ///< Initialization thread state while the GIL is released.
	std::string sc_envPath;              ///< Environment requested at initialization.
	pybind11::module_ sc_neuru;           ///< Embedded module; views registered once.
	ScriptEngine::PluginPackageMounted sc_pluginPackageMounted;
	pybind11::object sc_pluginImports;    ///< Fallback created after interpreter startup.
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
