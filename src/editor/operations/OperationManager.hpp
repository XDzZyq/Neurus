/**
 * @file OperationManager.hpp
 * @brief Undo/redo history over event-replay operations.
 *
 * Holds two stacks of forward operations: undo emits the top op's Inverse()
 * synchronously (re-running the controller handler), redo emits the inverse of
 * the inverse. Replay is guarded by Phase::Replaying, so the Submit() the
 * re-run handler performs is suppressed rather than corrupting the stacks.
 *
 * A third phase, Phase::Script, exists for script runs: opening the script scope
 * makes Submit() buffer into op_scriptOps instead of the undo stack, so the whole
 * run can be committed as one ScriptRunOp - one history entry carrying the run's
 * label - when the scope closes. Without it a single run would fragment into one
 * step per property write, which is not what "run script" means to a user.
 *
 * Needs no scene or resource access: operations are pure value descriptors that
 * dispatch events carrying integer UIDs, resolved by the handlers at replay
 * time. Implements IOperationSink so controllers record without knowing the
 * concrete type.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "editor/operations/HistoryView.hpp"
#include "editor/operations/IOperationSink.hpp"
#include "editor/operations/Operation.hpp"

namespace neurus {

class EventQueue;
struct CPUGraphDiagnostic;

/**
 * @brief Owns the undo/redo history and drives synchronous replay.
 */
class OperationManager : public IOperationSink
{
public:
	/** @brief Default cap on undo-stack depth (per Issue #19). */
	static constexpr size_t kDefaultMaxUndoDepth = 256;

	/**
	 * @brief Constructs the manager.
	 * @param bus Event queue operations replay their events on.
	 * @param maxUndoDepth Cap on undo-stack entries; oldest are evicted past it.
	 */
	OperationManager(EventQueue& bus, size_t maxUndoDepth = kDefaultMaxUndoDepth);

	// --- IOperationSink ---
	void Submit(std::unique_ptr<Operation> op) override;

	/**
	 * @brief Opens a script run's buffer, so the whole run lands as one entry.
	 *
	 * Logs and returns when a phase is already open (a nested or overlapping
	 * run, or a call during replay), keeping the name the open scope already
	 * holds. The refusal is not harmless: the caller's later Submit() calls keep
	 * buffering into the still-open scope, and the next successful
	 * EndScriptScope() commits two runs as a single undo step.
	 *
	 * @param name History label for the run; empty means the default "Run Script".
	 */
	void BeginScriptScope(std::string name = {}) override;
	std::string EndScriptScope(bool success = true) override;
	/// Compile drafts already recorded in the open group before a graph query.
	void FlushGraphDrafts(std::vector<CPUGraphDiagnostic>* diagnostics = nullptr);
	void RejectScope(const std::string& error);
	/// Discard imported UIDs after inverse graph edits if this scope rolls back.
	void TrackCreatedResources(std::span<const int> uids);

	/**
	 * @brief Opens a command's edit buffer, so all of its writes land as one entry.
	 *
	 * Same buffering mechanism as a script run; only the origin differs. A
	 * command executes on the main thread with no script scope open, so this is
	 * normally a no-op wrapper around BeginScriptScope() with a command label.
	 *
	 * @param label History label for the command; empty means "Command".
	 */
	void BeginCommandScope(std::string label = {});
	/// True while a caller already owns the undo group (for example a script run).
	bool HasOpenScope() const { return op_phase == Phase::Script; }

	/// @brief Commits the buffered command edits as one composite entry.
	std::string EndCommandScope(bool success = true);

	// --- History control ---
	/** @brief Undoes the most recent operation (no-op if none). */
	void Undo();
	/** @brief Redoes the most recently undone operation (no-op if none). */
	void Redo();

	bool CanUndo() const { return !op_undo.empty(); }
	bool CanRedo() const { return !op_redo.empty(); }

	/**
	 * @brief Builds a read-only snapshot of both stacks for display.
	 * @return Labels (oldest-first undo, replay-order redo) plus the revision.
	 */
	HistoryView GetHistoryView() const;

	/** @brief Clears both stacks and any half-open script buffer. */
	void Clear();

	// --- Persistence hooks ---
	/** @brief Undo stack, oldest to newest (next-undo last). Read-only. */
	const std::vector<std::unique_ptr<Operation>>& GetUndoStack() const { return op_undo; }
	/** @brief Redo stack, bottom to top (next-redo last). Read-only. */
	const std::vector<std::unique_ptr<Operation>>& GetRedoStack() const { return op_redo; }

	/**
	 * @brief Replaces both stacks wholesale (project load).
	 * @param undo New undo stack (ownership taken).
	 * @param redo New redo stack (ownership taken).
	 * @note Does NOT replay: the ops are absolute state-sets restored as-is; the
	 *       live scene is loaded separately.
	 */
	void RestoreHistory(std::vector<std::unique_ptr<Operation>> undo,
	                    std::vector<std::unique_ptr<Operation>> redo);

private:
	/**
	 * @brief Recording phase.
	 *
	 * Idle records normally; Replaying suppresses Submit() because undo/redo
	 * re-runs the originating handler; Script buffers Submit() into op_scriptOps
	 * so one script run lands as a single history entry.
	 */
	enum class Phase { Idle, Replaying, Script };

	/**
	 * @brief Display name of @p phase, for the log lines.
	 */
	static const char* PhaseName(Phase phase);

	/**
	 * @brief Emits an operation synchronously under the replay guard.
	 * @return true if the operation applied, false only if Apply() threw and the
	 *         op must be dropped.
	 */
	bool Replay(Operation& op);
	void Apply(Operation& op, bool historyReplay);
	void Record(std::unique_ptr<Operation> op);
	void RollbackGraphRequests();

	/**
	 * @brief Evicts the oldest undo entries so the stack stays within the depth.
	 */
	void EnforceUndoLimit();

	EventQueue& op_bus;

	std::vector<std::unique_ptr<Operation>> op_undo;
	std::vector<std::unique_ptr<Operation>> op_redo;

	/// Ops recorded while a script scope is open; committed as one ScriptRunOp.
	std::vector<std::unique_ptr<Operation>> op_scriptOps;
	std::vector<int> op_createdResources; ///< Imported resources owned by the open scope until commit.

	/// History label of the open script run; empty means "Run Script".
	std::string op_scriptName;
	std::string op_scopeError; ///< First rejected edit in the current scope.

	/// Maximum undo-stack depth; oldest entries evicted past this.
	size_t op_maxUndoDepth = kDefaultMaxUndoDepth;

	/// Monotonic counter bumped on every stack change; drives UI change detection.
	uint64_t op_revision = 0;

	Phase op_phase = Phase::Idle;
};

} // namespace neurus
