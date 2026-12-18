/**
 * @file RenderGraph.hpp
 * @brief DAG orchestrator that owns render-pass nodes and their port edges.
 *
 * Nodes are built on top of the template `Graph<PassPort, NodeBody>` from
 * `core/Graph.hpp`. A scene pass declares ports from its shader; an overlay
 * pass keeps its historical PassIO names and is treated as a legacy node whose
 * unconnected inputs are external.
 */

#pragma once

#include "../GPUProfiler.hpp"
#include "../TimelineSemaphore.hpp"
#include "render_api/NeuralPassExecutor.hpp"
#include "render_api/ProfilingData.hpp"
#include "../RenderCache.hpp"
#include "../passes/Pass.hpp"
#include "asset/data/render_graph/CPUPorts.hpp"
#include "core/Graph.hpp"
#include "core/ThreadPool.hpp"
#include "DataResources.hpp"
#include "PassBindings.hpp"
#include "PassResources.hpp"
#include "RenderExecutionPlan.hpp"

#include <vulkan/vulkan_raii.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <set>
#include <vector>
#include <variant>

namespace neurus {

class SharedQueue;
class NeuralPass;

/**
 * @brief Owns render-graph nodes + wires them into an execution DAG.
 *
 * Non-copyable, movable. AddPass and Connect return non-owning pointers whose
 * lifetime matches the RenderGraph itself.
 */
class RenderGraph
{
public:
	/// The shader interface metadata carried by a runtime socket.
	struct PassPort
	{
		std::string name;
		PortDirection direction = PortDirection::Input;
		std::string type;
		uint32_t binding = 0;
		uint32_t location = 0;
		std::optional<GraphOutputTag> tag = std::nullopt;
		bool optional = false; ///< Input may remain unconnected.

		static PassPort FromCPUPort(const CPUPort& port)
		{
			return {port.name, port.direction, port.type, port.binding, port.location, port.tag,
			        port.optional};
		}
	};

	/**
	 * @brief Payload stored on each node in the underlying core Graph<>.
	 *
	 * The graph caches `PassIO` at registration. The compiler reads image
	 * bindings from the runtime sockets.
	 */
	struct PassBody
	{
		std::shared_ptr<Pass>     ownedPass;          ///< Custom instance retained by this runtime node.
		Pass*                    pass = nullptr;   ///< Provides Record().
		PassIO                   io;               ///< Cached I/O declaration.
		std::vector<std::string> externalInputs;   ///< Declared out-of-graph inputs.
		bool                     legacyExternal = false; ///< PassIO-only overlay node.

		/// @brief Image descriptors the graph writes before Record().
		std::vector<GraphImageBinding> imageBindings;
		std::vector<GraphBufferPortBinding> bufferBindings;
	};

	struct DataBody
	{
		std::string kind;
		std::string_view OutputType(std::string_view port) const;
		DataOutputResolution ResolveOutput(std::string_view port,
		                                   RenderCache& cache,
		                                   const RenderContext& ctx) const;
	};

	struct NodeBody
	{
		std::string id;
		// GCC evaluates nested-type default construction before RenderGraph is complete.
		std::variant<PassBody, DataBody> payload{PassBody{}};
		PassBody* Pass() { return std::get_if<PassBody>(&payload); }
		const PassBody* Pass() const { return std::get_if<PassBody>(&payload); }
		DataBody* Data() { return std::get_if<DataBody>(&payload); }
		const DataBody* Data() const { return std::get_if<DataBody>(&payload); }
	};

	using GraphT      = Graph<PassPort, NodeBody>;
	using NodeT       = typename GraphT::NodeType;
	using SocketInT   = typename GraphT::SocketInT;
	using SocketOutT  = typename GraphT::SocketOutT;

	RenderGraph() = default;
	~RenderGraph() = default;
	RenderGraph(const RenderGraph&)            = delete;
	RenderGraph& operator=(const RenderGraph&) = delete;
	RenderGraph(RenderGraph&&) noexcept        = default;
	RenderGraph& operator=(RenderGraph&&) noexcept = default;

	/**
	 * @brief Registers a pass and materializes its sockets.
	 *
	 * A pass with shaders (or declared outputs) gets port sockets; a pass with
	 * neither falls back to its PassIO names and allows external inputs.
	 *
	 * @param pass  Non-null pointer to the pass instance.
	 * @return Non-owning node handle; ownership stays with the RenderGraph.
	 * @throws std::runtime_error if `pass` is null.
	 */
	NodeT* AddPass(Pass* pass);

	/**
	 * @brief Registers a pass with a precomputed port table.
	 *
	 * The supplied port table is used to create runtime sockets.
	 *
	 * @param pass            Non-null pointer to the pass instance.
	 * @param ports           Ports to materialize.
	 * @param externalInputs  Inputs the pass resolves outside the graph.
	 * @param id              Document node id for resource keys.
	 */
	NodeT* AddPass(Pass* pass, const CPUPorts& ports,
	               std::vector<std::string> externalInputs = {},
	               std::string id = {});

	/// Creates the payload for a pass node before it is added to a graph.
	static NodeBody MakePassBody(Pass& pass, std::vector<std::string> externalInputs,
	                             std::string id, bool legacyExternal = false);
	static NodeBody MakeDataBody(std::string kind, std::string id);
	NodeT* AddDataSource(std::string kind, std::string id = {});

	/**
	 * @brief Adopts a graph built elsewhere, such as the uploader's target.
	 *
	 * The compiled order is dropped: the caller compiles the adopted graph.
	 */
	void Adopt(GraphT graph);

	/**
	 * @brief Wires one named producer port to one named consumer port.
	 * @return false if either endpoint does not declare that port.
	 */
	bool Connect(NodeT* producer, std::string_view fromPort,
	             NodeT* consumer, std::string_view toPort);

	/**
	 * @brief Stage 1 compatibility overload for the overlay graph.
	 *
	 * Delegates to the port overload with `AttachmentNameToString(resource)`.
	 */
	bool Connect(NodeT* producer, AttachmentName resource, NodeT* consumer);

	/**
	 * @brief Validates that every input is connected or external, then caches
	 *        the topological execution order.
	 *
	 * @throws std::runtime_error naming the node and port on an unconnected input.
	 */
	void Compile(const std::set<std::string>* active = nullptr);

	/// @brief Services a neural pass needs to execute its inference in-graph.
	struct NeuralExecution
	{
		const vk::raii::Device* device = nullptr;
		SharedQueue* queue = nullptr;
		uint64_t timeoutNs = 5'000'000'000;
		const render::NeuralPassExecutor* executor = nullptr;
		bridge::BackendPreference preference = bridge::BackendPreference::Automatic;
		bridge::BackendSelection selection{}; ///< Pre-resolved by the caller.
	};

	/// @brief Services needed to execute pass nodes as parallel queue submissions.
	struct ParallelExecution
	{
		const vk::raii::Device* device = nullptr;
		SharedQueue* queue = nullptr;
		uint32_t queueFamilyIndex = 0;
		ThreadPool* threadPool = nullptr; ///< Optional override; graph owns a pool when null.
	};

	/// @brief One timeline semaphore value the caller's frame submit must wait on.
	struct CompletionWait
	{
		vk::Semaphore semaphore = {};
		uint64_t value = 0;
	};

	/// @brief Timeline waits produced by a parallel graph execution.
	struct ExecutionResult
	{
		std::vector<CompletionWait> waits;
	};

	/**
	 * @brief Walk the compiled order and invoke each pass's Record(), driving
	 *        GPU + CPU profiling around every pass.
	 *
	 * Clears and repopulates @p frameProfile.passes in execution order and
	 * recomputes its aggregate counters; GPU times are left for the caller.
	 * Neural passes run their inference between RecordRead and RecordWrite,
	 * submitting and waiting on the main command buffer through @p neural.
	 * When @p parallel is non-null every pass node records into its own command
	 * buffer and is submitted through @p parallel->queue, returning the
	 * completion waits the caller's frame submit must honor.
	 *
	 * @pre    Compile() has been called since the last topology change.
	 * @throws std::runtime_error if the graph has not been compiled, if a
	 *         NeuralPass is present without neural execution services, or if
	 *         parallel execution lacks a device or queue.
	 */
	ExecutionResult Execute(vk::CommandBuffer cmd,
	                        RenderCache& cache,
	                        const RenderContext& ctx,
	                        GPUProfiler& profiler,
	                        FrameProfile& frameProfile,
	                        const NeuralExecution* neural = nullptr,
	                        const ParallelExecution* parallel = nullptr);

	/**
	 * @brief Resolves a node's connected CameraUBO input into CPU matrices.
	 *
	 * Returns nullopt when @p node has no connected CameraUBO input.
	 * @throws std::runtime_error when the camera resource is not initialized.
	 */
	std::optional<render::NeuralCamera> ResolveCameraInput(const NodeT& node,
	                                                      const RenderCache& cache) const;

	/** @return Number of registered passes. */
	size_t PassCount() const;

	/**
	 * @brief The underlying generic graph.
	 *
	 * Exposed so the uploader can map a CPU document onto it and so tests can
 * inspect sockets without going through Compile()/Execute().
	 */
	GraphT& GraphData() { return m_graph; }
	const GraphT& GraphData() const { return m_graph; }

	/** @return Cached execution order; empty if Compile() has not yet run. */
	const std::vector<NodeT*>& CompiledOrder() const { return m_compiled; }

	/** @return Static execution plan compiled alongside the execution order. */
	const RenderExecutionPlan& ExecutionPlan() const { return m_executionPlan; }

	/** @return Barrier plan produced by the most recent successful Execute(). */
	const GraphBarrierPlan& LastBarrierPlan() const { return m_lastBarrierPlan; }

	/** @brief Drop the cached order (call after edits before the next Compile). */
	void Reset();

	/**
	 * @brief Remove all nodes and clear the compiled order.
	 *
	 * Pass objects are non-owning and outlive the graph, so only the
	 * node/socket bookkeeping is discarded.
	 */
	void Clear();

private:
	ExecutionResult SequentialExecute(vk::CommandBuffer cmd,
	                                  RenderCache& cache,
	                                  const RenderContext& ctx,
	                                  GPUProfiler& profiler,
	                                  FrameProfile& frameProfile,
	                                  const NeuralExecution* neural);
	ExecutionResult ParallelExecute(vk::CommandBuffer cmd,
	                                RenderCache& cache,
	                                const RenderContext& ctx,
	                                GPUProfiler& profiler,
	                                FrameProfile& frameProfile,
	                                const NeuralExecution* neural,
	                                const ParallelExecution& parallel);
	render::NeuralImageRequest MakeNeuralRequest(const NodeT& node,
	                                             const NeuralPass& neuralPass,
	                                             const bridge::BackendSelection& selection,
	                                             const NeuralExecution& neural,
	                                             const RenderCache& cache) const;

	GraphT               m_graph;
	std::vector<NodeT*>  m_compiled;
	bool                 m_isCompiled = false;
	RenderExecutionPlan  m_executionPlan;
	GraphBarrierPlan     m_lastBarrierPlan;

	/// @brief Timeline semaphore signalled by each neural readback submission.
	mutable std::unique_ptr<TimelineSemaphore> m_neuralTimeline;
	mutable uint64_t                           m_nextNeuralTimelineValue = 0;

	/// @brief Lazily allocated parallel execution resources.
	struct ParallelState
	{
		const vk::raii::Device* device = nullptr;
		uint32_t queueFamily = 0;
		// Declare pools before command-buffer batches so reverse destruction
		// destroys command buffers first while their pools are still alive.
		std::vector<std::unique_ptr<vk::raii::CommandPool>> pools;
		std::vector<vk::raii::CommandBuffers> commandBuffers;
		std::vector<vk::raii::CommandBuffers> preludeCommandBuffers;
		std::vector<std::unique_ptr<TimelineSemaphore>> nodeTimelines;
		std::vector<uint64_t> nodeTimelineValues;
		std::unique_ptr<TimelineSemaphore> frameBeginTimeline;
		uint64_t nextFrameBeginValue = 0;
		std::unique_ptr<ThreadPool> threadPool;
	};
	std::unique_ptr<ParallelState> m_parallelState;
};

} // namespace neurus
