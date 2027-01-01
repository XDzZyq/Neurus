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

/// @brief One DLPack managed tensor passed as a "dltensor" Python capsule.
///
/// The call takes ownership of managedTensor when the call begins. If Python
/// consumes the capsule (renaming it), ownership moves to the consumer and
/// destroy is not called by the Script layer. Otherwise destroy is called
/// exactly once, including when the Python call raises.
struct PythonDLPackArgument
{
	void* managedTensor = nullptr;
	void (*destroy)(void* managedTensor) = nullptr;
};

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

	/**
	 * @brief Call a Python function with positional string args and DLPack capsules.
	 *
	 * Passes @p args as `str` followed by one `"dltensor"` PyCapsule per
	 * @p dlpackArgs entry, with `None` for an empty entry whose fields are
	 * both null. The runtime owns every non-null managed tensor when the call
	 * begins: capsules destroy unconsumed tensors exactly once, and entries
	 * Python does not consume are destroyed on any failure. An entry with
	 * only one of `managedTensor`/`destroy` set is rejected.
	 *
	 * @return The function result as a string, or empty for `None`.
	 * @throws std::invalid_argument for an incomplete DLPack argument pair.
	 * @throws std::runtime_error when the runtime is not ready or Python raises.
	 */
	virtual std::string CallWithDLPack(std::string_view module, std::string_view function,
	                                   std::span<const std::string> args,
	                                   std::span<const PythonDLPackArgument> dlpackArgs) = 0;
};

}  // namespace neurus::script
