/**
 * @file OperationManager.cpp
 * @brief Undo/redo stack management and synchronous operation replay.
 */

#include "editor/operations/OperationManager.hpp"

#include "core/Log.hpp"
#include "editor/operations/OperationContext.hpp"
#include "editor/operations/ScriptOperations.hpp"
#include "editor/events/EventBus.hpp"
#include "editor/events/OperationEvents.hpp"
#include <algorithm>
#include <iterator>
#include <utility>

namespace neurus {
namespace {

// Always close compensation, even when a stale operation cannot restore its
// target. A failed inverse must not strand the next edit in rollback mode.
template<class Fn>
void Compensate(EventQueue& events, Fn&& restore)
{
	try
	{
		events.Emit(editor::event::OperationRollbackStarted{});
		restore();
	}
	catch (...)
	{
		events.Emit(editor::event::OperationRollbackFinished{});
		throw;
	}
	events.Emit(editor::event::OperationRollbackFinished{});
}

} // namespace

const char* OperationManager::PhaseName(Phase phase)
{
	switch (phase)
	{
	case Phase::Idle: return "Idle";
	case Phase::Replaying: return "Replaying";
	case Phase::Script: return "Script";
	}
	return "Unknown";
}

OperationManager::OperationManager(EventQueue& bus, size_t maxUndoDepth)
	: op_bus(bus)
	, op_maxUndoDepth(maxUndoDepth)
{}

void OperationManager::Submit(std::unique_ptr<Operation> op)
{
	if (!op) return;

	// Replay re-runs the originating handler, which calls Submit again; suppress
	// it so history is not corrupted by its own playback. This is the EXPECTED
	// path on every undo/redo, so it is informational, not an error condition.
	if (op_phase == Phase::Replaying)
	{
		NEURUS_LOG("[OperationManager] Submit suppressed during replay (expected): "
		           << op->Label());
		return;
	}

	// A script run is one history entry: while the scope is open every op is
	// buffered instead of pushed, so the run cannot fragment into N steps. Before
	// the merge logic on purpose - coalescing is a per-entry concern and the
	// buffer is committed as a single composite by EndScriptScope().
	if (op_phase == Phase::Script)
	{
		op_scriptOps.push_back(std::move(op));
		return;
	}

	// The controller already changed the document. Only its inverse is needed on rejection.
	try
	{
		op_bus.Emit(editor::event::OperationCommitRequested{});
	}
	catch (...)
	{
		Compensate(op_bus, [&] { Apply(*op->Inverse()); });
		throw;
	}
	op_bus.Emit(editor::event::OperationCommitFinished{});
	if (!op->IsNoOp())
		Record(std::move(op));
}

void OperationManager::Record(std::unique_ptr<Operation> op)
{
	// Coalesce a stream of same-key edits into the undo-stack top; the live state
	// is already up to date, so merging only extends the recorded range.
	const std::string key = op->MergeKey();
	if (!key.empty() && !op_undo.empty() && op_undo.back()->MergeKey() == key)
	{
		NEURUS_LOG("[OperationManager] Submit: merged '" << op->Label()
		           << "' into the top entry (mergeKey='" << key << "')");
		op_undo.back()->MergeFrom(*op);
		op_redo.clear();
		++op_revision;
		return;
	}

	// A new forward edit normally invalidates the redo timeline; transparent ops
	// (e.g. selection) preserve it, which is safe because operations are
	// absolute state-sets.
	const bool preservesRedo = op->PreservesRedo();
	op_undo.push_back(std::move(op));
	if (!preservesRedo) op_redo.clear();
	EnforceUndoLimit();
	++op_revision;

	NEURUS_LOG("[OperationManager] Submit: '" << op_undo.back()->Label()
	           << "' (undo stack size " << op_undo.size()
	           << ", phase=" << PhaseName(op_phase)
	           << ", mergeKey='" << key << "')");
}

void OperationManager::BeginCommandScope(std::string label)
{
	if (label.empty())
		label = "Command";
	BeginScriptScope(std::move(label));
}

std::string OperationManager::EndCommandScope(bool success)
{
	return EndScriptScope(success);
}

OperationManager::ReplayResult OperationManager::Undo()
{
	if (op_undo.empty())
	{
		NEURUS_ERR("[OperationManager] Undo requested but the undo stack is empty");
		return ReplayResult::Refused;
	}

	NEURUS_LOG("[OperationManager] Undo: popping '" << op_undo.back()->Label()
	           << "' (undo size " << op_undo.size() << ", redo size " << op_redo.size() << ")");

	std::unique_ptr<Operation> inverse = op_undo.back()->Inverse();
	const ReplayResult result = Replay(*inverse);
	if (result == ReplayResult::Applied)
	{
		op_undo.pop_back();
		op_redo.push_back(std::move(inverse));
		++op_revision;
	}
	else if (result == ReplayResult::Failed)
	{
		op_undo.pop_back();
		++op_revision;
		NEURUS_ERR("[OperationManager] Undo failed; broken history entry dropped");
	}
	else
		NEURUS_ERR("[OperationManager] Undo of '" << op_undo.back()->Label()
		           << "' refused before mutation; history retained");

	NEURUS_LOG("[OperationManager] Undo done: (undo size " << op_undo.size()
	           << ", redo size " << op_redo.size() << ")");
	return result;
}

OperationManager::ReplayResult OperationManager::Redo()
{
	if (op_redo.empty())
	{
		NEURUS_ERR("[OperationManager] Redo requested but the redo stack is empty");
		return ReplayResult::Refused;
	}

	NEURUS_LOG("[OperationManager] Redo: popping '" << op_redo.back()->Label()
	           << "' (undo size " << op_undo.size() << ", redo size " << op_redo.size() << ")");

	// The inverse of the inverse is the original forward edit.
	std::unique_ptr<Operation> forward = op_redo.back()->Inverse();
	const ReplayResult result = Replay(*forward);
	if (result == ReplayResult::Applied)
	{
		op_redo.pop_back();
		op_undo.push_back(std::move(forward));
		++op_revision;
	}
	else if (result == ReplayResult::Failed)
	{
		op_redo.pop_back();
		++op_revision;
		NEURUS_ERR("[OperationManager] Redo failed; broken history entry dropped");
	}
	else
		NEURUS_ERR("[OperationManager] Redo of '" << op_redo.back()->Label()
		           << "' refused before mutation; history retained");

	NEURUS_LOG("[OperationManager] Redo done: (undo size " << op_undo.size()
	           << ", redo size " << op_redo.size() << ")");
	return result;
}

void OperationManager::Clear()
{
	NEURUS_LOG("[OperationManager] Clear: dropping " << op_undo.size()
	           << " undo + " << op_redo.size() << " redo entries and "
	           << op_scriptOps.size() << " buffered script op(s)");
	if (op_phase == Phase::Script)
	{
		const auto error = RollbackRequests();
		if (!error.empty()) NEURUS_ERR("[OperationManager] Clear: " << error);
		op_phase = Phase::Idle;
	}
	op_undo.clear();
	op_redo.clear();
	op_scriptOps.clear();
	op_scriptName.clear();
	op_bus.Emit(editor::event::OperationHistoryCleared{});
	++op_revision;
}

void OperationManager::BeginScriptScope(std::string name)
{
	// Nesting has no meaning: only the outermost run boundary could own the
	// commit, and a second Begin would silently discard the first run's buffer.
	if (op_phase != Phase::Idle)
	{
		NEURUS_ERR("[OperationManager] BeginScriptScope ignored: a scope is already open (phase="
		           << PhaseName(op_phase) << ")");
		return;
	}

	op_scriptOps.clear();
	op_scopeError.clear();
	// Only a successful Begin adopts the new label, so an ignored one cannot
	// rename the run whose buffer is still open.
	op_scriptName = std::move(name);
	op_phase = Phase::Script;
	op_bus.Emit(editor::event::OperationScopeStarted{});
	NEURUS_LOG("[OperationManager] BeginScriptScope: buffering edits into one undo step");
}

std::string OperationManager::RollbackRequests()
{
	op_phase = Phase::Idle;
	std::string errors;
	Compensate(op_bus, [&] {
		// Flatten composite descriptors into their original chronological order.
		// An atomic owner claims mutations to any UID in its resource closure.
		std::vector<Operation*> operations;
		auto flatten = [&](auto&& self, Operation& op) -> void {
			if (auto* composite = dynamic_cast<CompositeOp*>(&op))
			{
				for (const auto& child : composite->Children()) self(self, *child);
				return;
			}
			operations.push_back(&op);
		};
		for (const auto& op : op_scriptOps) flatten(flatten, *op);
		std::vector<bool> discard(operations.size(), false);
		std::vector<int> ownedUids;
		for (size_t i = 0; i < operations.size(); ++i)
		{
			auto& op = *operations[i];
			const auto mutations = op.MutatedResourceUids();
			discard[i] = op.OnFailure() == Operation::FailurePolicy::Rollback ||
				std::any_of(mutations.begin(), mutations.end(), [&](int uid) {
					return std::find(ownedUids.begin(), ownedUids.end(), uid) != ownedUids.end();
				});
			if (discard[i])
			{
				const auto uids = op.RollbackDependentUids();
				ownedUids.insert(ownedUids.end(), uids.begin(), uids.end());
			}
		}
		auto restore = [&](Operation& op, bool inverse) {
			try
			{
				if (inverse) Apply(*op.Compensation());
				else Apply(op);
				return true;
			}
			catch (const std::exception& failure)
			{
				if (!errors.empty()) errors += "; ";
				errors += "Rollback of '" + op.Label() + "' failed: " + failure.what();
				NEURUS_ERR("[OperationManager] " << errors);
			}
			catch (...)
			{
				if (!errors.empty()) errors += "; ";
				errors += "Rollback of '" + op.Label() + "' threw a non-standard exception";
				NEURUS_ERR("[OperationManager] " << errors);
			}
			return false;
		};
		// Undo dependent changes before removing their owner. A failed inverse
		// remains live but cannot safely become a partially replayable history step.
		for (size_t i = operations.size(); i-- > 0;)
		{
			if (discard[i]) restore(*operations[i], true);
		}
		if (errors.empty())
		{
			for (size_t i = 0; i < operations.size(); ++i)
			{
				if (!discard[i] && operations[i]->OnFailure() == Operation::FailurePolicy::Reapply)
					restore(*operations[i], false);
				if (!errors.empty()) break;
			}
		}
		// Rebuild surviving composites without replaying their mutations. Even
		// if compensation failed, discard every atomic descriptor: successful
		// inverses must not be undone twice, and failed ones cannot be replayed.
		size_t index = 0;
		auto filter = [&](auto&& self, std::unique_ptr<Operation>& op) -> void {
			if (auto* composite = dynamic_cast<CompositeOp*>(op.get()))
			{
				auto& children = composite->MutableChildren();
				for (auto& child : children) self(self, child);
				std::erase(children, nullptr);
				if (children.empty()) op.reset();
			}
			else if (discard[index++]) op.reset();
		};
		for (auto& op : op_scriptOps) filter(filter, op);
		std::erase(op_scriptOps, nullptr);
	});
	return errors;
}

void OperationManager::RejectScope(const std::string& error)
{
	if (op_phase == Phase::Script && op_scopeError.empty())
		op_scopeError = error;
}

std::string OperationManager::EndScriptScope(bool success)
{
	if (op_phase != Phase::Script)
	{
		NEURUS_ERR("[OperationManager] EndScriptScope ignored: no script scope is open (phase="
		           << PhaseName(op_phase) << ")");
		return {};
	}

	std::string error = std::move(op_scopeError);
	if (success && error.empty())
	{
		try
		{
			op_bus.Emit(editor::event::OperationCommitRequested{true});
			std::erase_if(op_scriptOps, [](const auto& op) { return op->IsNoOp(); });
		}
		catch (const std::exception& failure)
		{
			error = failure.what();
		}
		catch (...)
		{
			error = "Operation commit threw a non-standard exception";
		}
	}
	if (!success || !error.empty())
	{
		const auto rollbackError = RollbackRequests();
		if (!rollbackError.empty())
		{
			if (!error.empty()) error += "; ";
			error += rollbackError;
		}
	}
	else
		op_bus.Emit(editor::event::OperationCommitFinished{});

	op_phase = Phase::Idle;

	std::vector<std::unique_ptr<Operation>> buffered = std::move(op_scriptOps);
	op_scriptOps.clear();

	// The label belongs to this run only: consume it on every exit path, the
	// empty run included, so it can never name the next run.
	std::string runName = std::move(op_scriptName);
	op_scriptName.clear();

	// A run that changed nothing (or only read) must not leave an empty entry on
	// the undo stack - it would make Ctrl+Z appear to do nothing.
	if (buffered.empty())
	{
		NEURUS_LOG("[OperationManager] EndScriptScope: the run recorded no edits");
		return error;
	}

	// The run records as one labelled step: ScriptRunOp is a CompositeOp that
	// reports the run's name ("Run Script" when the host supplied none).
	NEURUS_LOG("[OperationManager] EndScriptScope: committing " << buffered.size()
	           << " buffered op(s) as one step");
	Record(std::make_unique<ScriptRunOp>(std::move(buffered), std::move(runName)));
	return error;
}

void OperationManager::RestoreHistory(std::vector<std::unique_ptr<Operation>> undo,
                                      std::vector<std::unique_ptr<Operation>> redo)
{
	NEURUS_LOG("[OperationManager] RestoreHistory: " << undo.size()
	           << " undo + " << redo.size() << " redo entries");
	op_undo = std::move(undo);
	op_redo = std::move(redo);
	EnforceUndoLimit();
	++op_revision;
}

HistoryView OperationManager::GetHistoryView() const
{
	HistoryView view;
	view.revision = op_revision;

	// Undo entries: oldest to newest (front to back); the last is the next Undo.
	view.undo.reserve(op_undo.size());
	for (const auto& op : op_undo)
		view.undo.push_back(op->Label());

	// Redo entries in replay order: the next Redo is the stack top, so walk it
	// top to bottom.
	view.redo.reserve(op_redo.size());
	for (auto it = op_redo.rbegin(); it != op_redo.rend(); ++it)
		view.redo.push_back((*it)->Label());

	return view;
}

void OperationManager::Apply(Operation& op)
{
	// A synchronous mutation handler may submit a record. Suppress it during
	// both history replay and compensation, and restore the enclosing phase.
	struct RestorePhase
	{
		Phase& current;
		Phase previous;
		~RestorePhase() { current = previous; }
	} guard{op_phase, op_phase};
	op_phase = Phase::Replaying;
	OperationContext ctx{op_bus};
	op.Apply(ctx);
}

OperationManager::ReplayResult OperationManager::Replay(Operation& op)
{
	bool applying = false;
	try
	{
		op_bus.Emit(editor::event::OperationReplayStarted{});
		applying = true;
		Apply(op);
		applying = false;
		try
		{
			op_bus.Emit(editor::event::OperationCommitRequested{false, true});
		}
		catch (...)
		{
			Compensate(op_bus, [&] { Apply(*op.Inverse()); });
			throw;
		}
		op_bus.Emit(editor::event::OperationCommitFinished{});
		return ReplayResult::Applied;
	}
	catch (const ReplayRefused& refusal)
	{
		NEURUS_ERR("[OperationManager] Replay of '" << op.Label()
		           << "' refused before mutation: " << refusal.what());
		op_bus.Emit(editor::event::OperationReplayFailed{});
		return applying ? ReplayResult::Refused : ReplayResult::Failed;
	}
	catch (const std::exception& failure)
	{
		NEURUS_ERR("[OperationManager] Replay of '" << op.Label() << "' failed: " << failure.what());
	}
	catch (...)
	{
		NEURUS_ERR("[OperationManager] Replay of '" << op.Label() << "' threw a non-standard exception");
	}
	op_bus.Emit(editor::event::OperationReplayFailed{});
	return ReplayResult::Failed;
}

void OperationManager::EnforceUndoLimit()
{
	if (op_maxUndoDepth == 0) return; // 0 = unbounded.
	if (op_undo.size() <= op_maxUndoDepth) return;

	// Evict the oldest entries (front) so the newest op_maxUndoDepth remain.
	const size_t excess = op_undo.size() - op_maxUndoDepth;
	NEURUS_LOG("[OperationManager] Evicting " << excess
	           << " oldest entries (undo cap " << op_maxUndoDepth << ")");
	op_undo.erase(op_undo.begin(), op_undo.begin() + excess);
}

} // namespace neurus
