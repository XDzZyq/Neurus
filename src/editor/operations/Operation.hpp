/**
 * @file Operation.hpp
 * @brief Abstract undoable operation (ID-based inverse descriptor).
 *
 * An Operation is a value-only description of a scene edit: Apply() dispatches
 * this operation's absolute-set event synchronously, so the existing controller
 * handler performs the actual mutation. Operations carry only integer UIDs plus
 * absolute before/after values - no raw pointers - so they survive scene
 * mutations, serialize trivially, and no-op when the object is gone.
 *
 * Undo/redo is group-theoretic: the undo stack holds the forward operation `g`;
 * undo emits `g.Inverse()` and pushes the inverse to redo; redo emits its
 * inverse. Inverse() must therefore be an involution.
 */

#pragma once

#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <cereal/cereal.hpp>
#include <cereal/types/memory.hpp>
#include <cereal/types/string.hpp>
#include <cereal/types/vector.hpp>

#include "editor/operations/OperationContext.hpp"

namespace neurus {

/// An atomic replay rejected before it mutated the document. Unlike a general
/// Apply failure, its history entry remains safe to retry after the blocker is removed.
class ReplayRefused final : public std::runtime_error
{
public:
	using std::runtime_error::runtime_error;
};

/**
 * @brief Base class for all undoable operations.
 */
class Operation
{
public:
	/// Failed groups keep ordinary edits, compensate atomic edits, and restore
	/// retained absolute values after compensation when their storage overlaps.
	enum class FailurePolicy { Retain, Rollback, Reapply };
	virtual FailurePolicy OnFailure() const { return FailurePolicy::Retain; }
	/// Compatibility hook for a rollback operation owning one resource UID.
	virtual std::optional<int> RollbackDependentUid() const { return std::nullopt; }
	/// All resource UIDs whose edits depend on this atomic operation.
	virtual std::vector<int> RollbackDependentUids() const
	{
		if (auto uid = RollbackDependentUid()) return {*uid};
		return {};
	}
	/// A mutation of this UID is compensated if a preceding rollback owner is discarded.
	virtual std::optional<int> MutatedResourceUid() const { return std::nullopt; }
	virtual std::vector<int> MutatedResourceUids() const
	{
		if (auto uid = MutatedResourceUid()) return {*uid};
		return {};
	}
	virtual bool IsNoOp() const { return false; }
	virtual ~Operation() = default;

	/**
	 * @brief Dispatches this operation's absolute-set event synchronously.
	 * @param ctx Replay context (event queue for synchronous dispatch).
	 * @note Emits an event carrying integer object UIDs; the receiving
	 *       controller handler resolves them and no-ops stale ids.
	 */
	virtual void Apply(OperationContext& ctx) = 0;

	/**
	 * @brief Returns a fresh operation with before/after values swapped.
	 * @return Owning pointer to the inverse operation.
	 * @note Involution: Inverse()->Inverse() must equal the original edit.
	 */
	virtual std::unique_ptr<Operation> Inverse() const = 0;
	/// Failure-only inverse; rollback operations may provide a safer compensation
	/// than their user-facing undo. Ordinary operations use their exact inverse.
	virtual std::unique_ptr<Operation> Compensation() const { return Inverse(); }

	/**
	 * @brief Human-readable label (for Edit menu / debugging).
	 */
	virtual std::string Label() const = 0;

	/**
	 * @brief Coalescing key for merging consecutive edits into one history entry.
	 * @return Non-empty key for mergeable ops, empty (default) for standalone ops.
	 * @note Two ops merge only when their keys are equal and non-empty; encode the
	 *       target UID in the key so edits to different objects never coalesce.
	 */
	virtual std::string MergeKey() const { return {}; }

	/**
	 * @brief Folds a newer same-key op's end state into this op (extends the range).
	 * @param newer The just-submitted op that shares this op's MergeKey().
	 */
	virtual void MergeFrom(const Operation& newer) { (void)newer; }

	/**
	 * @brief Whether recording this op should keep the redo stack intact.
	 * @return false (default) for edits that branch history and clear redo;
	 *         true for "transparent" ops that append to undo without discarding
	 *         a pending redo chain.
	 *
	 * Safe only because operations are absolute state-sets, not deltas: a
	 * preserved redo op replays to its stored end state regardless of any
	 * transparent ops recorded in between. Selection changes use this.
	 */
	virtual bool PreservesRedo() const { return false; }
};

/// Atomic edits are rolled back when their enclosing request is rejected.
class RollbackOperation : public Operation
{
public:
	FailurePolicy OnFailure() const override { return FailurePolicy::Rollback; }
};

/**
 * @brief Generic base for reversible before/after value edits (a "transition").
 *
 * Stores a target UID plus *absolute* before/after values (endpoints, not
 * deltas), and replays by dispatching the scene event the UI would emit. A
 * concrete subclass only declares how a stored value becomes its event via
 * `MakeEvent()` and a static `kLabel`.
 *
 * CRTP lets Inverse() reconstruct the *concrete* subclass with swapped values,
 * so an operation on the redo stack has the same type as a freshly recorded one.
 *
 * @tparam Derived Concrete subclass (CRTP); must provide
 *                 `TEvent MakeEvent(int objectUid, const Value&) const` and
 *                 `static constexpr const char* kLabel`.
 * @tparam TEvent  Scene event struct dispatched on replay.
 * @tparam Value   Stored value type (float, bool, glm::vec3, ...).
 */
template<typename Derived, typename TEvent, typename Value>
class TransitionOp : public Operation
{
public:
	TransitionOp() = default;

	TransitionOp(int uid, Value before, Value after)
		: m_uid(uid)
		, m_before(std::move(before))
		, m_after(std::move(after))
	{}

	void Apply(OperationContext& ctx) override
	{
		// The replayed event carries the target UID; the controller handler
		// resolves it and no-ops stale ids.
		ctx.events.Emit(static_cast<const Derived*>(this)->MakeEvent(m_uid, m_after));
	}
	std::optional<int> MutatedResourceUid() const override { return m_uid; }

	std::unique_ptr<Operation> Inverse() const override
	{
		// Swap before/after and rebuild the concrete type - involution holds.
		return std::make_unique<Derived>(m_uid, m_after, m_before);
	}

	std::string Label() const override { return Derived::kLabel; }

	/**
	 * @brief Adopts @p newer's "after" value, keeping this op's original "before".
	 */
	void MergeFrom(const Operation& newer) override
	{
		m_after = static_cast<const TransitionOp&>(newer).m_after;
	}

	/**
	 * @brief Serializes {uid, before, after}; Value must be cereal-serializable.
	 * @note Templated so cereal's polymorphic machinery can dispatch to the
	 *       registered concrete type; Derived must be default-constructible.
	 */
	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("uid", m_uid),
		   cereal::make_nvp("before", m_before),
		   cereal::make_nvp("after", m_after));
	}

protected:
	int m_uid = 0;      ///< Target object UID (serialized).
	Value m_before{};   ///< Value before the edit (serialized).
	Value m_after{};    ///< Value after the edit (serialized).
};

/**
 * @brief Composes a sequence of operations into a single undo entry.
 *
 * Apply() replays the sequence in forward order; Inverse() returns a composite
 * of the reversed, individually-inverted operations, so inversion is an
 * involution. Used wherever one user gesture spans several primitive edits that
 * must collapse to one history entry (add + select, delete + clear).
 */
class CompositeOp : public Operation
{
public:
	CompositeOp() = default;

	/**
	 * @brief Constructs a composite from a forward-order sequence.
	 * @param ops Primitive operations, applied in order on redo.
	 */
	explicit CompositeOp(std::vector<std::unique_ptr<Operation>> ops)
		: m_ops(std::move(ops))
	{}

	void Apply(OperationContext& ctx) override
	{
		size_t applied = 0;
		try
		{
			for (; applied < m_ops.size(); ++applied)
				m_ops[applied]->Apply(ctx);
		}
		catch (...)
		{
			// The first child refused before any part of this composite ran:
			// preserve the atomic refusal so the caller can retry it later.
			if (applied == 0) throw;
			const auto failure = std::current_exception();
			try
			{
				while (applied > 0)
					m_ops[--applied]->Inverse()->Apply(ctx);
			}
			catch (const ReplayRefused& refused)
			{
				throw std::runtime_error(refused.what());
			}
			// Earlier children may already have mutated the document (and even
			// their compensation can be partial). A composite is not an atomic
			// pre-mutation refusal, even when its child reports one.
			try
			{
				std::rethrow_exception(failure);
			}
			catch (const ReplayRefused& refused)
			{
				throw std::runtime_error(refused.what());
			}
			std::rethrow_exception(failure);
		}
	}

	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<CompositeOp>(InvertedSequence());
	}

	const auto& Children() const { return m_ops; }
	auto& MutableChildren() { return m_ops; }

	FailurePolicy OnFailure() const override
	{
		auto policy = FailurePolicy::Retain;
		for (const auto& op : m_ops)
		{
			if (op->OnFailure() == FailurePolicy::Rollback) return FailurePolicy::Rollback;
			if (op->OnFailure() == FailurePolicy::Reapply) policy = FailurePolicy::Reapply;
		}
		return policy;
	}

	bool IsNoOp() const override
	{
		for (const auto& op : m_ops) if (!op->IsNoOp()) return false;
		return true;
	}

	std::string Label() const override
	{
		return m_ops.empty() ? "Composite" : m_ops.front()->Label();
	}

	/**
	 * @brief Serializes the contained operation sequence polymorphically.
	 * @note All contained concrete types must be registered; every contained type
	 *       must be default-constructible.
	 */
	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(m_ops));
	}

protected:
	/**
	 * @brief Reversed, individually-inverted copy of the sequence.
	 *
	 * The shared inversion step for every composite subclass: each one hands the
	 * result back to its own type, so it keeps its own label across undo and redo.
	 */
	std::vector<std::unique_ptr<Operation>> InvertedSequence() const
	{
		std::vector<std::unique_ptr<Operation>> inv;
		inv.reserve(m_ops.size());
		for (auto it = m_ops.rbegin(); it != m_ops.rend(); ++it)
			inv.push_back((*it)->Inverse());
		return inv;
	}

private:
	std::vector<std::unique_ptr<Operation>> m_ops; ///< Forward-order primitive sequence.
};

/// A multi-edit request keeps its user-facing label in both directions of history.
class NamedCompositeOp : public CompositeOp
{
public:
	NamedCompositeOp() = default;
	NamedCompositeOp(std::vector<std::unique_ptr<Operation>> ops, std::string name)
		: CompositeOp(std::move(ops)), m_name(std::move(name)) {}

	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<NamedCompositeOp>(InvertedSequence(), m_name);
	}
	std::string Label() const override { return m_name; }

	template<class Archive>
	void serialize(Archive& ar)
	{
		CompositeOp::serialize(ar);
		ar(CEREAL_NVP(m_name));
	}

protected:
	std::string m_name;
};

} // namespace neurus
