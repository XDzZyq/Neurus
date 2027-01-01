/**
 * @file RenderExecutionPlan.hpp
 * @brief Static per-node resource accesses compiled from graph ports.
 *
 * Compilation captures the pass nodes, their graph slots and the port-derived
 * image/buffer access descriptors keyed by logical resource identity. Execution
 * resolves those keys to concrete resources, appends dynamic frame accesses and
 * plans state-dependent barriers once per frame.
 */

#pragma once

#include "GraphAccess.hpp"
#include "GraphBarrierPlan.hpp"
#include "../Image.hpp"
#include "../buffers/Buffer.hpp"

#include <vulkan/vulkan.hpp>

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace neurus {

class RenderCache;
class RenderGraph;
struct RenderContext;

/**
 * @brief One static image access compiled for a graph node.
 */
struct RenderPlanImageAccess
{
	std::string                   resourceKey;   ///< "nodeId/port" logical identity.
	std::string                   resourcePort;  ///< Producer output port name.
	std::string                   dataKind;      ///< Data node kind, or empty for planned images.
	GraphImageUsage               usage = GraphImageUsage::SampledRead;
	GraphAccessPhase              phase = GraphAccessPhase::Pass;
	GraphAccessTiming             timing = GraphAccessTiming::Before;
	std::optional<vk::ClearColorValue> clearWhenUndefined = std::nullopt;
	bool                          refineDepthSampledRead = false; ///< Sampler input picks DepthSampledRead on depth formats.
	bool                          optional = false;              ///< Data output may be unavailable.
	bool                          ownOutput = false;             ///< Key is this node's own output resource.
};

/**
 * @brief One static buffer access compiled for a graph node.
 */
struct RenderPlanBufferAccess
{
	std::string       resourceKey;   ///< "nodeId/port" logical identity.
	std::string       resourcePort;  ///< Producer output port name.
	std::string       dataKind;      ///< Data node kind.
	GraphBufferUsage  usage = GraphBufferUsage::ShaderRead;
	GraphAccessPhase  phase = GraphAccessPhase::Pass;
	GraphAccessTiming timing = GraphAccessTiming::Before;
	bool              optional = false; ///< Data output may be unavailable.
};

/**
 * @brief Copy of one pass port override captured by the compiled plan.
 */
struct RenderPlanPortOverride
{
	std::string                        port;
	PortDirection                      direction = PortDirection::Input;
	GraphImageUsage                    usage = GraphImageUsage::SampledRead;
	GraphAccessPhase                   phase = GraphAccessPhase::Pass;
	std::optional<vk::ClearColorValue> clearWhenUndefined = std::nullopt;
};

/**
 * @brief Static execution metadata for one active pass node.
 */
struct RenderPlanNode
{
	std::string                        nodeId;
	std::string                        passName;
	size_t                             graphSlot = 0;
	std::vector<RenderPlanImageAccess>  images;
	std::vector<RenderPlanBufferAccess> buffers;
	std::vector<RenderPlanPortOverride> overrides;
};

/**
 * @brief Cached static execution plan built from a compiled RenderGraph.
 */
class RenderExecutionPlan
{
public:
	/// @brief Rebuilds the plan from every active pass node in @p graph.
	void Compile(const RenderGraph& graph);

	/// @brief Drops all compiled node entries.
	void Clear();

	/// @return True when the plan has no active pass nodes.
	bool Empty() const noexcept { return m_nodes.empty(); }

	/// @return Number of active pass node entries.
	size_t NodeCount() const noexcept { return m_nodes.size(); }

	/// @return Active pass node entries in compiled registration order.
	const std::vector<RenderPlanNode>& Nodes() const noexcept { return m_nodes; }

	/// @brief Finds one compiled entry by its document node id.
	const RenderPlanNode* FindNode(std::string_view nodeId) const;

private:
	std::vector<RenderPlanNode> m_nodes;
};

/**
 * @brief Resolves a compiled node's static keys to concrete image/buffer pointers.
 *
 * Pass output keys resolve through RenderCache's planned resources; data output
 * keys resolve through RenderCache's data providers. Optional data outputs that
 * are unavailable and untracked provider handles contribute no access.
 *
 * @throws std::runtime_error when a required resource or provider is missing or
 *         provides a different resource kind than the port requires.
 */
GraphNodeAccess ResolveRenderPlanNodeAccess(const RenderPlanNode& node,
                                            RenderCache& cache,
                                            const RenderContext& ctx);

/**
 * @brief Groups accesses by phase order (Pass, NeuralRead, NeuralWrite).
 *
 * Declaration order within each phase is preserved, including timing order.
 */
void GroupGraphAccessesByPhase(GraphNodeAccess& access);

} // namespace neurus
