/**
 * @file PythonRuntime.hpp
 * @brief Python-free contract for calling into the embedded interpreter.
 *
 * Consumers outside the Script layer (such as the neural executor) call Python
 * through this generic string protocol instead of depending on `ScriptEngine`
 * or pybind11. The implementation acquires the interpreter lock and GIL, so
 * calls are serialized with main-thread script runs and interpreter shutdown.
 *
 * @note A main-thread script must never block waiting on a render-thread call
 *       while holding the interpreter lock: the render thread waits for the
 *       same interpreter lock before entering Python.
 */

#pragma once

#include <span>
#include <string>
#include <string_view>

namespace neurus::script
{

class PythonRuntime
{
public:
	virtual ~PythonRuntime() = default;

	/// @return True while the interpreter is initialized and accepting calls.
	virtual bool IsReady() const = 0;

	/**
	 * @brief Call a Python function in a module with positional string args.
	 *
	 * Acquires the interpreter lock and GIL, imports @p module, resolves
	 * @p function, converts each argument to `str`, calls it and converts the
	 * result to a string (`None` becomes an empty string).
	 *
	 * @return The function result as a string, or empty for `None`.
	 * @throws std::runtime_error when the runtime is not ready or Python raises.
	 */
	virtual std::string Call(std::string_view module, std::string_view function,
	                         std::span<const std::string> args) = 0;
};

}  // namespace neurus::script
