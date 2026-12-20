/**
 * @file GraphBarrierPlan.cpp
 * @brief Plans graph-owned barriers and records or commits the resulting ops.
 */

#include "render_graph/GraphBarrierPlan.hpp"

#include "../Barrier.hpp"

#include <algorithm>
#include <utility>

namespace neurus {

namespace {

/// @brief Tracked image state and hazard history across the compiled node order.
struct ImageLifetime
{
	ImageState            state = ImageState::Undefined;
	std::optional<size_t> lastWriter;
	std::optional<size_t> transitionOwner;
	std::vector<size_t>   activeReaders;
};

/// @brief Tracked buffer state, external-write marker and hazard history.
struct BufferLifetime
{
	BufferState           state = BufferState::Undefined;
	bool                  externalWritePending = false;
	bool                  externalReadPending = false;
	std::optional<size_t> lastWriter;
	std::optional<size_t> transitionOwner;
	std::vector<size_t>   activeReaders;
};

void AppendUnique(std::vector<size_t>& list, const size_t value)
{
	if (std::find(list.begin(), list.end(), value) == list.end())
		list.push_back(value);
}

/// @brief Adds a predecessor edge, skipping self edges and duplicates.
void AddPredecessor(std::vector<size_t>& list, const size_t pred, const size_t nodeIndex)
{
	if (pred == nodeIndex)
		return;
	AppendUnique(list, pred);
}

void AddPredecessors(std::vector<size_t>& list,
                     const std::vector<size_t>& preds,
                     const size_t nodeIndex)
{
	for (const size_t pred : preds)
		AddPredecessor(list, pred, nodeIndex);
}

/// @brief Selects the phase bucket for a request's phase and timing.
GraphPhaseOps& PhaseOps(GraphNodeBarrierPlan& node,
                        const GraphAccessPhase phase,
                        const GraphAccessTiming timing)
{
	const bool before = timing == GraphAccessTiming::Before;
	switch (phase)
	{
	case GraphAccessPhase::Pass:
		return before ? node.passBefore : node.passAfter;
	case GraphAccessPhase::NeuralRead:
		return before ? node.neuralReadBefore : node.neuralReadAfter;
	case GraphAccessPhase::NeuralWrite:
		return before ? node.neuralWriteBefore : node.neuralWriteAfter;
	}
	return node.passBefore;
}

/// @brief Points every active reader and the previous writer at a new writer.
void AddWriteHazards(GraphNodeBarrierPlan& node,
                     const std::optional<size_t>& lastWriter,
                     const std::vector<size_t>& activeReaders,
                     const size_t nodeIndex)
{
	AddPredecessors(node.workPredecessors, activeReaders, nodeIndex);
	if (lastWriter)
		AddPredecessor(node.workPredecessors, *lastWriter, nodeIndex);
}

void PlanImageAccess(const GraphImageAccess& access,
                     const size_t nodeIndex,
                     GraphNodeBarrierPlan& node,
                     std::unordered_map<Image*, ImageLifetime>& lifetimes)
{
	if (!access.image)
		return;

	Image& image = *access.image;
	auto [it, inserted] = lifetimes.try_emplace(&image);
	ImageLifetime& life = it->second;
	if (inserted)
		life.state = image.State();

	const ImageState required = RequiredImageState(access.usage);
	const bool reads = GraphImageUsageReads(access.usage);
	const bool writes = GraphImageUsageWrites(access.usage);
	GraphPhaseOps& ops = PhaseOps(node, access.phase, access.timing);

	if (writes)
	{
		// Every write emits a pre-barrier, including same-state WAW ordering.
		AddWriteHazards(node, life.lastWriter, life.activeReaders, nodeIndex);
		ops.images.push_back({&image, life.state, required, std::nullopt});
		life.state = required;
		life.lastWriter = nodeIndex;
		life.transitionOwner = nodeIndex;
		life.activeReaders.clear();
		return;
	}

	if (!reads)
		return;

	// A read waits on the last writer's work regardless of state changes.
	if (life.lastWriter)
		AddPredecessor(node.workPredecessors, *life.lastWriter, nodeIndex);

	const bool clearOnUndefined = access.clearWhenUndefined.has_value() &&
	                              life.state == ImageState::Undefined;
	const bool changesState = life.state != required;

	if (clearOnUndefined)
	{
		AddPredecessors(node.workPredecessors, life.activeReaders, nodeIndex);
		ops.images.push_back({&image, life.state, ImageState::TransferDst, access.clearWhenUndefined});
		ops.images.push_back({&image, ImageState::TransferDst, required, std::nullopt});
		life.state = required;
		life.transitionOwner = nodeIndex;
	}
	else if (changesState)
	{
		// Readers requiring different states serialize before the transition.
		AddPredecessors(node.workPredecessors, life.activeReaders, nodeIndex);
		ops.images.push_back({&image, life.state, required, std::nullopt});
		life.state = required;
		life.transitionOwner = nodeIndex;
	}
	else if (life.transitionOwner)
	{
		AddPredecessor(node.barrierPredecessors, *life.transitionOwner, nodeIndex);
	}

	AppendUnique(life.activeReaders, nodeIndex);
}

void PlanBufferAccess(const GraphBufferAccess& access,
                      const size_t nodeIndex,
                      GraphNodeBarrierPlan& node,
                      std::unordered_map<Buffer*, BufferLifetime>& lifetimes)
{
	if (!access.buffer)
		return;

	Buffer& buffer = *access.buffer;
	auto [it, inserted] = lifetimes.try_emplace(&buffer);
	BufferLifetime& life = it->second;
	if (inserted)
		life.state = buffer.State();

	GraphPhaseOps& ops = PhaseOps(node, access.phase, access.timing);

	if (access.usage == GraphBufferUsage::HostWrite)
	{
		// External host write: record the state without a barrier command.
		AddWriteHazards(node, life.lastWriter, life.activeReaders, nodeIndex);
		life.state = BufferState::HostWrite;
		life.lastWriter = nodeIndex;
		life.transitionOwner.reset();
		life.externalWritePending = false;
		life.externalReadPending = false;
		life.activeReaders.clear();
		return;
	}

	if (access.usage == GraphBufferUsage::ExternalWrite)
	{
		// External device write: preserve state, force the next access's barrier.
		AddWriteHazards(node, life.lastWriter, life.activeReaders, nodeIndex);
		life.lastWriter = nodeIndex;
		life.transitionOwner.reset();
		life.externalWritePending = true;
		life.externalReadPending = false;
		life.activeReaders.clear();
		return;
	}

	if (access.usage == GraphBufferUsage::ExternalRead)
	{
		// External device read: transition to General so prior Vulkan writes are
		// visible to the importer, always emit the barrier, and force the next
		// access to barrier after the external consumer observes the buffer.
		if (life.lastWriter)
			AddPredecessor(node.workPredecessors, *life.lastWriter, nodeIndex);
		AddPredecessors(node.workPredecessors, life.activeReaders, nodeIndex);
		ops.buffers.push_back({&buffer, life.state, BufferState::General});
		life.state = BufferState::General;
		life.transitionOwner = nodeIndex;
		life.externalWritePending = false;
		life.externalReadPending = true;
		AppendUnique(life.activeReaders, nodeIndex);
		return;
	}

	const BufferState required = RequiredBufferState(access.usage);
	const bool reads = GraphBufferUsageReads(access.usage);
	const bool writes = GraphBufferUsageWrites(access.usage);
	const bool forced = life.externalWritePending || life.externalReadPending;

	if (writes)
	{
		AddWriteHazards(node, life.lastWriter, life.activeReaders, nodeIndex);
		ops.buffers.push_back({&buffer, life.state, required});
		life.state = required;
		life.lastWriter = nodeIndex;
		life.transitionOwner = nodeIndex;
		life.externalWritePending = false;
		life.externalReadPending = false;
		life.activeReaders.clear();
		return;
	}

	if (!reads)
		return;

	if (life.lastWriter)
		AddPredecessor(node.workPredecessors, *life.lastWriter, nodeIndex);

	const bool changesState = life.state != required;
	const bool transition = forced || changesState;

	if (transition)
	{
		if (changesState || forced)
			AddPredecessors(node.workPredecessors, life.activeReaders, nodeIndex);
		ops.buffers.push_back({&buffer, life.state, required});
		life.state = required;
		life.transitionOwner = nodeIndex;
	}
	else if (life.transitionOwner)
	{
		AddPredecessor(node.barrierPredecessors, *life.transitionOwner, nodeIndex);
	}

	life.externalWritePending = false;
	life.externalReadPending = false;
	AppendUnique(life.activeReaders, nodeIndex);
}

void NormalizePredecessors(std::vector<size_t>& preds)
{
	std::sort(preds.begin(), preds.end());
	preds.erase(std::unique(preds.begin(), preds.end()), preds.end());
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Planning
// ---------------------------------------------------------------------------

GraphBarrierPlan PlanGraphBarriers(const std::span<const GraphNodeAccess> nodes)
{
	GraphBarrierPlan plan;
	plan.nodes.resize(nodes.size());

	std::unordered_map<Image*, ImageLifetime> imageLifetimes;
	std::unordered_map<Buffer*, BufferLifetime> bufferLifetimes;

	for (size_t nodeIndex = 0; nodeIndex < nodes.size(); ++nodeIndex)
	{
		const GraphNodeAccess& access = nodes[nodeIndex];
		GraphNodeBarrierPlan& nodePlan = plan.nodes[nodeIndex];

		for (const GraphImageAccess& imageAccess : access.images)
			PlanImageAccess(imageAccess, nodeIndex, nodePlan, imageLifetimes);
		for (const GraphBufferAccess& bufferAccess : access.buffers)
			PlanBufferAccess(bufferAccess, nodeIndex, nodePlan, bufferLifetimes);
	}

	for (GraphNodeBarrierPlan& node : plan.nodes)
	{
		NormalizePredecessors(node.workPredecessors);
		NormalizePredecessors(node.barrierPredecessors);
	}

	for (const auto& [image, life] : imageLifetimes)
		plan.finalImageStates.emplace(image, life.state);
	for (const auto& [buffer, life] : bufferLifetimes)
		plan.finalBufferStates.emplace(buffer, life.state);

	return plan;
}

// ---------------------------------------------------------------------------
// Emission and commit
// ---------------------------------------------------------------------------

void EmitGraphPhaseOps(vk::CommandBuffer cmd, const GraphPhaseOps& ops)
{
	for (const GraphImageBarrierOp& op : ops.images)
	{
		if (!op.image)
			continue;
		Barrier::Transition(cmd, *op.image, op.before, op.after);
		if (op.clearAfter)
		{
			cmd.clearColorImage(*op.image->ImageHandle(),
			                    Barrier::ToVulkanImageState(op.after).layout,
			                    *op.clearAfter,
			                    op.image->AllSubresources());
		}
	}

	for (const GraphBufferBarrierOp& op : ops.buffers)
	{
		if (!op.buffer)
			continue;
		Barrier::Transition(cmd, *op.buffer, op.before, op.after);
	}
}

void CommitGraphPhaseOps(const GraphPhaseOps& ops)
{
	for (const GraphImageBarrierOp& op : ops.images)
	{
		if (!op.image)
			continue;
		Barrier::SetState(*op.image, op.after);
	}
	for (const GraphBufferBarrierOp& op : ops.buffers)
	{
		if (!op.buffer)
			continue;
		Barrier::SetState(*op.buffer, op.after);
	}
}

void CommitGraphBarrierPlan(const GraphBarrierPlan& plan)
{
	for (const auto& [image, state] : plan.finalImageStates)
	{
		if (image)
			Barrier::SetState(*image, state);
	}
	for (const auto& [buffer, state] : plan.finalBufferStates)
	{
		if (buffer)
			Barrier::SetState(*buffer, state);
	}
}

} // namespace neurus
