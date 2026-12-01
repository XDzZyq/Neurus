/**
 * @file ScriptController.cpp
 * @brief Run-boundary handlers that open and close the one-step script scope.
 */

#include "editor/controllers/ScriptController.hpp"

#include "editor/events/ScriptEvents.hpp"

#include <stdexcept>
#include <utility>

namespace {

/**
 * @brief Handles editor::event::ScriptRunStarted: opens the buffering scope with the run's label.
 * @param e Run boundary carrying the host-chosen history label.
 * @param ctx Controller context carrying the operation sink.
 */
void OnScriptRunStarted(const neurus::editor::event::ScriptRunStarted& e, const neurus::ControllerContext& ctx)
{
	ctx.ops.BeginScriptScope(e.name);
}

/**
 * @brief Handles editor::event::ScriptRunFinished: commits everything the run recorded.
 * @param ctx Controller context carrying the operation sink.
 * @note Emitted even when the run raised, so the scope always closes and the
 *       preceding writes are still one undoable step.
 */
void OnScriptRunFinished(const neurus::editor::event::ScriptRunFinished& e, const neurus::ControllerContext& ctx)
{
	auto error = ctx.ops.EndScriptScope(e.success);
	if (e.error)
		*e.error = std::move(error);
	else if (!error.empty())
		throw std::runtime_error(error);
}

} // anonymous namespace

namespace neurus {

void ScriptController::Init(ControllerContext& ctx)
{
	// The context is captured BY VALUE so the stored handler lambdas are fully
	// self-contained, like the other controllers.
	ctx.events.Subscribe<editor::event::ScriptRunStarted>(
		[ctx](const editor::event::ScriptRunStarted& e) { OnScriptRunStarted(e, ctx); });
	ctx.events.Subscribe<editor::event::ScriptRunFinished>(
		[ctx](const editor::event::ScriptRunFinished& e) { OnScriptRunFinished(e, ctx); });
}

} // namespace neurus
