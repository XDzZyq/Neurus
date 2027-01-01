/**
 * @file GraphBarrierPlan.hpp
 * @brief Barrier planning and emission helpers for graph-owned resources.
 *
 * The planner turns per-node resource access declarations into ordered phase
 * operations, layout transitions, fallback clears and forward-only hazard edges.
 * Emission records the planned explicit barriers; final tracked states are
 * committed only after every node has recorded successfully.
 */

#pragma once

#include "GraphAccess.hpp"
#include "../Image.hpp"
#include "../buffers/Buffer.hpp"

#include <vulkan/vulkan.hpp>

#include <cstddef>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace neurus {

/**
 * @brief One explicit image transition planned for a phase.
 *
 * When @p clearAfter is set, the planner followed the barrier with a clear of
 * the image in the @p after layout (after is TransferDst).
 */
struct GraphImageBarrierOp
{
	Image*                             image = nullptr;
	ImageState                         before = ImageState::Undefined;
	ImageState                         after = ImageState::Undefined;
	std::optional<vk::ClearColorValue> clearAfter = std::nullopt; // after barrier, clear in `after` layout
};

/**
 * @brief One explicit buffer transition planned for a phase.
 */
struct GraphBufferBarrierOp
{
	Buffer*      buffer = nullptr;
	BufferState  before = BufferState::Undefined;
	BufferState  after = BufferState::Undefined;
};

/**
 * @brief Barrier operations recorded around one phase of a node.
 */
struct GraphPhaseOps
{
	std::vector<GraphImageBarrierOp>  images;
	std::vector<GraphBufferBarrierOp> buffers;
};

/**
 * @brief All planned phase operations and ordering edges for one node.
 */
struct GraphNodeBarrierPlan
{
	GraphPhaseOps passBefore, passAfter;
	GraphPhaseOps neuralReadBefore, neuralReadAfter;
	GraphPhaseOps neuralWriteBefore, neuralWriteAfter;
	std::vector<size_t> workPredecessors;    // must finish work before this node
	std::vector<size_t> barrierPredecessors; // transition prelude must finish
};

/**
 * @brief Complete barrier plan for a compiled node sequence.
 */
struct GraphBarrierPlan
{
	std::vector<GraphNodeBarrierPlan>      nodes;
	std::unordered_map<Image*, ImageState> finalImageStates;
	std::unordered_map<Buffer*, BufferState> finalBufferStates;
};

/**
 * @brief Resource accesses one graph node contributes to barrier planning.
 */
struct GraphNodeAccess
{
	std::vector<GraphImageAccess>  images;
	std::vector<GraphBufferAccess> buffers;
};

/**
 * @brief Plans explicit before/after barriers and ordering edges for @p nodes.
 *
 * Accesses are processed in node order and declaration order. The tracked state
 * of each resource starts at its current State(). Every write emits a barrier
 * from the tracked state to its required state, including same-state writes.
 * A read that changes state (or clears an Undefined image) emits the transition
 * and becomes its owner; later same-state readers point their
 * barrierPredecessors at that owner instead of emitting a duplicate barrier.
 * Hazard edges only point from earlier to later nodes.
 *
 * @param nodes  Node accesses in compiled execution order.
 * @return The barrier plan and the final tracked states after execution.
 */
GraphBarrierPlan PlanGraphBarriers(std::span<const GraphNodeAccess> nodes);

/**
 * @brief Records the transitions and fallback clears in @p ops.
 *
 * Transitions use explicit before/after states without mutating tracked state.
 *
 * @param cmd  Command buffer in recording state.
 * @param ops  Phase operations to record.
 */
void EmitGraphPhaseOps(vk::CommandBuffer cmd, const GraphPhaseOps& ops);

/**
 * @brief Commits the tracked states reached by one executed phase.
 *
 * Applies each image and buffer operation's after state without emitting a
 * barrier, in the same order as EmitGraphPhaseOps(). Null operands are skipped.
 *
 * @param ops  Phase operations whose after states become tracked states.
 */
void CommitGraphPhaseOps(const GraphPhaseOps& ops);

/**
 * @brief Commits the plan's final tracked image and buffer states.
 *
 * Call after all nodes recorded and emitted their planned operations.
 *
 * @param plan  Plan whose final states become each resource's tracked state.
 */
void CommitGraphBarrierPlan(const GraphBarrierPlan& plan);

} // namespace neurus
