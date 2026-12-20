/**
 * @file RenderGraph.cpp
 * @brief Implementation of RenderGraph.
 */

#include "RenderGraph.hpp"
#include "DataResources.hpp"
#include "render_api/RenderContext.hpp"
#include "ResourceTag.hpp"
#include "asset/data/render_graph/DataKinds.hpp"
#include "core/Log.hpp"
#include "render/SharedQueue.hpp"
#include "render/passes/NeuralPass.hpp"
#include "render/resources/CameraGPU.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace neurus {

namespace {

/// @brief Finds an output socket by port name.
RenderGraph::SocketOutT* FindOutput(RenderGraph::NodeT* node, const std::string_view name)
{
	for (const auto& output : node->outputs)
	{
		if (output->name == name)
			return output.get();
	}
	return nullptr;
}

/// @brief Finds an input socket by port name.
RenderGraph::SocketInT* FindInput(RenderGraph::NodeT* node, const std::string_view name)
{
	for (const auto& input : node->inputs)
	{
		if (input->name == name)
			return input.get();
	}
	return nullptr;
}

/// @brief Returns the neural pass behind a graph node, or null for other nodes.
NeuralPass* NeuralPassOf(RenderGraph::NodeT* node)
{
	if (!node->data.Pass()) return nullptr;
	return dynamic_cast<NeuralPass*>(node->data.Pass()->pass);
}

/// @brief Resolves a node's connected resources and writes its pass bindings.
PassResources ResolvePassResources(const RenderGraph::NodeT& node,
                                   RenderCache& cache,
                                   const RenderContext& ctx)
{
	const RenderGraph::PassBody& body = *node.data.Pass();
	const vk::Extent2D renderExtent{ctx.width, ctx.height};
	PassResources resources;

	for (const auto& input : node.inputs)
	{
		if (body.legacyExternal || !input->IsConnected())
			continue;

		const auto& producer = *input->incoming.from;
		if (const auto* data = producer.owner->data.Data())
		{
			const DataOutputResolution resolved =
				data->ResolveOutput(producer.data.name, cache, ctx);
			if (!resolved.valid())
			{
				if (input->data.optional)
					continue;
				throw std::runtime_error("RenderGraph::Execute: data output '"
				                         + producer.owner->data.id + "."
				                         + producer.data.name + "' is unavailable");
			}
			if (resolved.IsBuffer())
			{
				resources.SetInputBuffer(input->data.name, resolved.buffer,
				                         resolved.trackedBuffer);
				continue;
			}
			if (resolved.IsImage())
			{
				resources.SetInputImageDescriptor(input->data.name, resolved.image,
				                                  resolved.descriptorType);
				if (resolved.trackedImage)
					resources.SetInput(input->data.name, resolved.trackedImage);
				continue;
			}
			throw std::runtime_error("RenderGraph::Execute: data output '"
			                         + producer.owner->data.id + "."
			                         + producer.data.name + "' is unavailable");
		}

		const std::string key =
			ResourceKey(producer.owner->data.id, producer.data.name);
		Image* image = cache.FindPlannedResource(key);
		if (!image)
		{
			const GraphOutputTag* tag = cache.GetResourceTag(key);
			if (tag && IsLogicalTag(*tag))
				continue;
			throw std::runtime_error(
				"RenderGraph::Execute: missing resource '" + key + "'");
		}
		resources.SetInput(input->data.name, image);
	}

	for (const auto& output : node.outputs)
	{
		if (body.legacyExternal)
			continue;

		const std::string key = ResourceKey(node.data.id, output->name);
		const GraphOutputTag* tag = cache.GetResourceTag(key);
		if (!tag)
			continue;  // An untagged output is unused and carries no image.

		if (IsLogicalTag(*tag))
			continue;

		Image* image = &cache.GetResource(key, renderExtent);
		resources.SetOutput(output->data.name, image);
	}

	if (!body.legacyExternal)
	{
		WritePassBindings(*body.pass, cache, ctx, resources,
		                  body.imageBindings, body.bufferBindings);
	}
	return resources;
}

/// @brief True when a phase carries any planned transition or clear.
bool HasPhaseOps(const GraphPhaseOps& ops)
{
	return !ops.images.empty() || !ops.buffers.empty();
}

/// @brief Commits phases already submitted before neural inference starts.
void CommitSubmittedNeuralReadPhases(const GraphBarrierPlan& plan, const size_t neuralIndex)
{
	for (size_t index = 0; index < neuralIndex; ++index)
	{
		const GraphNodeBarrierPlan& node = plan.nodes[index];
		CommitGraphPhaseOps(node.passBefore);
		CommitGraphPhaseOps(node.passAfter);
		CommitGraphPhaseOps(node.neuralReadBefore);
		CommitGraphPhaseOps(node.neuralReadAfter);
		CommitGraphPhaseOps(node.neuralWriteBefore);
		CommitGraphPhaseOps(node.neuralWriteAfter);
	}
	const GraphNodeBarrierPlan& current = plan.nodes[neuralIndex];
	CommitGraphPhaseOps(current.passBefore);
	CommitGraphPhaseOps(current.passAfter);
	CommitGraphPhaseOps(current.neuralReadBefore);
	CommitGraphPhaseOps(current.neuralReadAfter);
}

/// @brief Restarts a command buffer for a neural pass's write half.
void RecordNeuralWrite(vk::CommandBuffer cmd, NeuralPass& neuralPass,
                       const GraphPhaseOps& before, const GraphPhaseOps& after)
{
	cmd.reset();
	cmd.begin(vk::CommandBufferBeginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
	EmitGraphPhaseOps(cmd, before);
	neuralPass.RecordWrite(cmd);
	EmitGraphPhaseOps(cmd, after);
}

/// @brief Runs neural inference with uniform log/cancel/rethrow error semantics.
void RunNeuralInference(const RenderGraph::NeuralExecution& neural,
                        NeuralPass& neuralPass,
                        const render::NeuralPassRequest& request)
{
	try
	{
		if (!neural.executor || !neural.executor->run)
			throw std::runtime_error("NeuralPass has no neural executor");
		neural.executor->run(request);
		neuralPass.MarkOutputReady();
	}
	catch (const std::exception& error)
	{
		NEURUS_ERR("[NeuralPass] inference failed: " << error.what());
		neuralPass.Cancel();
		throw;
	}
	catch (...)
	{
		NEURUS_ERR("[NeuralPass] inference failed: unknown error");
		neuralPass.Cancel();
		throw;
	}
}

/// @brief Builds a pass profile entry with no GPU timing yet.
PassProfile MakePassProfile(std::string_view name, double cpuMs, const PassStats& stats)
{
	PassProfile profile;
	profile.name = std::string(name);
	profile.cpuMs = cpuMs;
	profile.gpuMs = 0.0;
	profile.drawCalls = stats.drawCalls;
	profile.dispatches = stats.dispatches;
	return profile;
}

/// @brief Fills an already-reserved profile slot with its pass timings and stats.
void FillPassProfile(PassProfile& profile, double cpuMs, const PassStats& stats)
{
	profile.cpuMs = cpuMs;
	profile.gpuMs = 0.0;
	profile.drawCalls = stats.drawCalls;
	profile.dispatches = stats.dispatches;
}

/// @brief Recomputes the frame-wide profile totals from the pass entries.
void SummarizeProfile(FrameProfile& frameProfile)
{
	double cpuMs = 0.0;
	uint32_t drawCalls = 0;
	uint32_t dispatches = 0;
	for (const PassProfile& pass : frameProfile.passes)
	{
		cpuMs += pass.cpuMs;
		drawCalls += pass.drawCalls;
		dispatches += pass.dispatches;
	}
	frameProfile.cpuRecordMs = cpuMs;
	frameProfile.drawCalls = drawCalls;
	frameProfile.dispatches = dispatches;
	frameProfile.passCount = static_cast<uint32_t>(frameProfile.passes.size());
}

} // anonymous namespace

RenderGraph::NodeT* RenderGraph::AddPass(Pass* pass)
{
	if (!pass)
		throw std::runtime_error("RenderGraph::AddPass: pass must be non-null");
	// The legacy path materializes PassIO sockets. A pass with uploaded shaders
	// needs its port table, so reject rather than silently drop its ports.
	if (!pass->GetShaders().empty())
		throw std::runtime_error("RenderGraph::AddPass: a pass with uploaded shaders requires explicit ports");

	const PassIO io = pass->GetIO();
	return AddPass(pass, {}, PassExternalInputs(io.name));
}

RenderGraph::NodeT* RenderGraph::AddPass(Pass* pass, const CPUPorts& ports,
                                         std::vector<std::string> externalInputs,
                                         std::string id)
{
	if (!pass)
		throw std::runtime_error("RenderGraph::AddPass: pass must be non-null");

	auto body = MakePassBody(*pass, std::move(externalInputs), std::move(id), ports.ports.empty());
	auto nodeName = body.Pass()->io.name.empty() ? std::string("Pass") : body.Pass()->io.name;
	auto* node = m_graph.AddNode(std::move(nodeName), std::move(body));
	m_isCompiled = false;
	m_compiled.clear();
	m_executionPlan.Clear();
	m_lastBarrierPlan = GraphBarrierPlan{};

	if (node->data.Pass()->legacyExternal)
	{
		// Overlay passes still declare image I/O through PassIO. Their socket
		// names are the attachment names and any unconnected input is external.
		for (const auto& binding : node->data.Pass()->io.reads)
		{
			auto* input = node->AddInput(AttachmentNameToString(binding.resource));
			input->data = PassPort{input->name, PortDirection::Input, "",
			                         binding.binding, 0};
		}
		for (const auto& binding : node->data.Pass()->io.writes)
		{
			auto* output = node->AddOutput(AttachmentNameToString(binding.resource));
			output->data = PassPort{output->name, PortDirection::Output, "",
			                          binding.binding, 0};
		}
	}
	else
	{
		for (const CPUPort& port : ports.ports)
		{
			if (port.direction == PortDirection::Input)
			{
				auto* input = node->AddInput(port.name);
				input->data = PassPort::FromCPUPort(port);
			}
			else
			{
				auto* output = node->AddOutput(port.name);
				output->data = PassPort::FromCPUPort(port);
			}
		}
	}

	return node;
}

RenderGraph::NodeBody RenderGraph::MakePassBody(Pass& pass, std::vector<std::string> externalInputs,
                                                std::string id, bool legacyExternal)
{
	PassBody body;
	body.pass = &pass;
	body.io = pass.GetIO();
	if (id.empty()) id = body.io.name.empty() ? "Pass" : body.io.name;
	body.externalInputs = std::move(externalInputs);
	body.legacyExternal = legacyExternal;
	return {std::move(id), std::move(body)};
}

std::string_view RenderGraph::DataBody::OutputType(std::string_view port) const
{
	const auto* info = FindDataKind(kind);
	const auto* output = info ? info->ports.Find(port, PortDirection::Output) : nullptr;
	return output ? std::string_view(output->type) : std::string_view{};
}

DataOutputResolution RenderGraph::DataBody::ResolveOutput(const std::string_view port,
                                                          RenderCache& cache,
                                                          const RenderContext& ctx) const
{
	return ResolveDataOutput(kind, port, cache, ctx);
}

RenderGraph::NodeBody RenderGraph::MakeDataBody(std::string kind, std::string id)
{
	if (!FindDataKind(kind)) throw std::invalid_argument("Unknown graph data kind: " + kind);
	if (id.empty()) id = kind;
	return {std::move(id), DataBody{std::move(kind)}};
}

RenderGraph::NodeT* RenderGraph::AddDataSource(std::string kind, std::string id)
{
	auto body = MakeDataBody(kind, std::move(id));
	auto name = body.id;
	auto* node = m_graph.AddNode(std::move(name), std::move(body));
	for (const auto& port : FindDataKind(kind)->ports.Outputs())
		node->AddOutput(port.name)->data = PassPort::FromCPUPort(port);
	Reset();
	return node;
}

size_t RenderGraph::PassCount() const
{
	if (m_isCompiled)
		return std::ranges::count_if(m_compiled, [](const auto* node) { return node->data.Pass() != nullptr; });
	return std::ranges::count_if(m_graph.nodes, [](const auto& node) { return node->data.Pass() != nullptr; });
}

void RenderGraph::Adopt(GraphT graph)
{
	m_graph = std::move(graph);
	m_compiled.clear();
	m_isCompiled = false;
	m_executionPlan.Clear();
	m_lastBarrierPlan = GraphBarrierPlan{};
}

bool RenderGraph::Connect(NodeT* producer, const std::string_view fromPort,
                          NodeT* consumer, const std::string_view toPort)
{
	if (!producer || !consumer)
		return false;

	SocketOutT* out = FindOutput(producer, fromPort);
	if (!out)
		return false;

	SocketInT* in = FindInput(consumer, toPort);
	if (!in)
		return false;

	const bool ok = m_graph.Connect(out, in);
	if (ok)
	{
		m_isCompiled = false;
		m_compiled.clear();
		m_executionPlan.Clear();
		m_lastBarrierPlan = GraphBarrierPlan{};
	}
	return ok;
}

bool RenderGraph::Connect(NodeT* producer, const AttachmentName resource, NodeT* consumer)
{
	const char* name = AttachmentNameToString(resource);
	return Connect(producer, name, consumer, name);
}

void RenderGraph::Compile(const std::set<std::string>* active)
{
	m_isCompiled = false;
	m_executionPlan.Clear();
	m_lastBarrierPlan = GraphBarrierPlan{};
	m_compiled = m_graph.TopologicalSort();
	if (active)
		std::erase_if(m_compiled, [&](const NodeT* node) { return !active->contains(node->name); });
	for (auto* node : m_compiled)
	{
		if (!node->data.Pass()) continue;
		if (node->data.Pass()->legacyExternal)
			continue;

		for (const auto& input : node->inputs)
		{
			const bool cameraInput = input->data.type == "CameraUBO"
			    || (input->IsConnected() && input->incoming.from->data.type == "CameraUBO");
			if (cameraInput)
			{
				if (!input->IsConnected())
				{
					if (input->data.optional)
						continue;
					throw std::runtime_error("RenderGraph::Compile: camera input '" + node->name
					                         + "." + input->name + "' must be connected");
				}
				const auto& producer = *input->incoming.from;
				const auto* data = producer.owner->data.Data();
				if (producer.data.type != input->data.type
				    || !data || data->OutputType(producer.data.name) != input->data.type)
					throw std::runtime_error("RenderGraph::Compile: camera input '" + node->name
					                         + "." + input->name + "' requires a Camera resource output");
			}
			else if (input->IsConnected())
			{
				const auto& producer = *input->incoming.from;
				if (const auto* data = producer.owner->data.Data())
				{
					const std::string_view outputType = data->OutputType(producer.data.name);
					if (outputType != input->data.type)
					{
						throw std::runtime_error("RenderGraph::Compile: data input '" + node->name
						                         + "." + input->name + "' requires type '"
						                         + input->data.type + "' but data output '"
						                         + producer.owner->data.id + "."
						                         + producer.data.name + "' provides '"
						                         + std::string(outputType) + "'");
					}
				}
			}
			if (input->IsConnected())
				continue;
			if (input->data.optional)
				continue;

			const auto& external = node->data.Pass()->externalInputs;
			if (std::find(external.begin(), external.end(), input->data.name) != external.end())
				continue;

			throw std::runtime_error(
				"RenderGraph::Compile: node '" + node->name + "' input '"
				+ input->name + "' is not connected and is not external");
		}
	}

	// --- Binding plan: descriptors for connected inputs and image outputs ---
	for (auto* node : m_compiled)
	{
		if (!node->data.Pass()) continue;
		node->data.Pass()->imageBindings.clear();
		node->data.Pass()->bufferBindings.clear();
		if (node->data.Pass()->legacyExternal)
			continue;

		const auto selfManaged = node->data.Pass()->pass->SelfManagedBindings();
		const auto append = [&](const PassPort& port)
		{
			if (std::ranges::find(selfManaged, port.binding) != selfManaged.end())
				return;
			if (port.direction == PortDirection::Input)
			{
				if (const auto descriptorType = BufferPortDescriptorTypeOf(port.type))
				{
					node->data.Pass()->bufferBindings.push_back(
						{port.name, port.binding, *descriptorType, port.optional});
					return;
				}
			}
			AppendImageBinding(node->data.Pass()->imageBindings, port.name, port.direction, port.type,
			                   port.binding, selfManaged);
		};
		for (const auto& input : node->inputs)
			if (input->IsConnected())
				append(input->data);
		for (const auto& output : node->outputs)
			append(output->data);
	}

	RenderExecutionPlan executionPlan;
	executionPlan.Compile(*this);
	m_executionPlan = std::move(executionPlan);
	m_lastBarrierPlan = GraphBarrierPlan{};
	m_isCompiled = true;
}

RenderGraph::ExecutionResult RenderGraph::Execute(vk::CommandBuffer cmd,
                                                  RenderCache& cache,
                                                  const RenderContext& ctx,
                                                  GPUProfiler& profiler,
                                                  FrameProfile& frameProfile,
                                                  const NeuralExecution* neural,
                                                  const ParallelExecution* parallel)
{
	if (!m_isCompiled)
		throw std::runtime_error("RenderGraph::Execute: graph not compiled");
	if (parallel && (!parallel->device || !parallel->queue))
		throw std::runtime_error("RenderGraph::Execute: parallel execution requires a device and queue");

	const bool hasNeural = std::ranges::any_of(m_compiled, [&](NodeT* node)
	{
		return NeuralPassOf(node) != nullptr;
	});
	if (hasNeural && (!neural || !neural->device || !neural->queue))
		throw std::runtime_error("RenderGraph::Execute: NeuralPass requires neural execution services");

	// Profiling is driven here so passes stay unaware of it: each pass is
	// bracketed with GPU timestamps and its CPU-side Record() is timed.
	frameProfile.passes.clear();
	frameProfile.passes.reserve(m_compiled.size());
	frameProfile.drawCalls = 0;
	frameProfile.dispatches = 0;
	frameProfile.cpuRecordMs = 0.0;

	if (!parallel)
		return SequentialExecute(cmd, cache, ctx, profiler, frameProfile, neural);
	else
		return ParallelExecute(cmd, cache, ctx, profiler, frameProfile, neural, *parallel);
}

RenderGraph::ExecutionResult RenderGraph::SequentialExecute(vk::CommandBuffer cmd,
                                                            RenderCache& cache,
                                                            const RenderContext& ctx,
                                                            GPUProfiler& profiler,
                                                            FrameProfile& frameProfile,
                                                            const NeuralExecution* neural)
{
	// --- Sequential path: record every pass into the caller's command buffer ---
	profiler.WriteFrameBegin(cmd);

	struct SequentialEntry
	{
		NodeT* node = nullptr;
		Pass* pass = nullptr;
		NeuralPass* neuralPass = nullptr;
		PassResources resources;
	};

	const auto& planNodes = m_executionPlan.Nodes();
	std::vector<SequentialEntry> entries;
	std::vector<GraphNodeAccess> nodeAccesses;
	entries.reserve(m_compiled.size());
	nodeAccesses.reserve(planNodes.size());

	for (NodeT* node : m_compiled)
	{
		PassBody* body = node->data.Pass();
		if (!body)
			continue;

		const size_t index = entries.size();
		if (index >= planNodes.size())
			throw std::runtime_error("RenderGraph::Execute: execution plan is out of date");
		const RenderPlanNode& planNode = planNodes[index];
		if (planNode.nodeId != node->data.id)
			throw std::runtime_error("RenderGraph::Execute: execution plan is out of date");

		NeuralPass* neuralPass = NeuralPassOf(node);
		if (neuralPass)
			neuralPass->SetNeuralBackend(neural->selection);

		PassResources resources = ResolvePassResources(*node, cache, ctx);
		PassFrame frame{cache, ctx, std::move(resources), ctx.frameIndex};
		body->pass->PrepareGraphFrame(frame);
		GraphNodeAccess access = ResolveRenderPlanNodeAccess(planNode, cache, ctx);
		body->pass->CollectGraphAccesses(frame, access.images, access.buffers);
		GroupGraphAccessesByPhase(access);
		nodeAccesses.push_back(std::move(access));

		SequentialEntry entry;
		entry.node = node;
		entry.pass = body->pass;
		entry.neuralPass = neuralPass;
		entry.resources = std::move(frame.resources);
		entries.push_back(std::move(entry));
	}

	if (planNodes.size() != entries.size())
		throw std::runtime_error("RenderGraph::Execute: execution plan is out of date");

	m_lastBarrierPlan = PlanGraphBarriers(nodeAccesses);
	const GraphBarrierPlan& barrierPlan = m_lastBarrierPlan;

	for (size_t index = 0; index < entries.size(); ++index)
	{
		SequentialEntry& entry = entries[index];
		NodeT* node = entry.node;
		const std::string& name = node->data.Pass()->io.name;
		const GraphNodeBarrierPlan& nodePlan = barrierPlan.nodes[index];

		if (entry.neuralPass)
		{
			NeuralPass* neuralPass = entry.neuralPass;
			EmitGraphPhaseOps(cmd, nodePlan.neuralReadBefore);
			profiler.BeginPass(cmd, name);
			const auto cpuBegin = std::chrono::steady_clock::now();

			{
				neuralPass->RecordRead(cmd);
				EmitGraphPhaseOps(cmd, nodePlan.neuralReadAfter);
			}

			const auto cpuEnd = std::chrono::steady_clock::now();
			profiler.EndPass(cmd);
			const double passCPUMs =
				std::chrono::duration<double, std::milli>(cpuEnd - cpuBegin).count();
			frameProfile.passes.push_back(MakePassProfile(name, passCPUMs, PassStats{}));

			// --- Submit the readback half and wait for the host to read it ---
			try
			{
				if (!m_neuralTimeline)
					m_neuralTimeline = std::make_unique<TimelineSemaphore>(
						*neural->device, "RenderGraph::NeuralTimeline");

				cmd.end();
				const uint64_t value = ++m_nextNeuralTimelineValue;
				const vk::Semaphore signal = m_neuralTimeline->Handle();
				const vk::TimelineSemaphoreSubmitInfo timelineInfo(0, nullptr, 1, &value);
				const vk::SubmitInfo submitInfo(0, nullptr, nullptr, 1, &cmd, 1, &signal, &timelineInfo);
				neural->queue->Submit(submitInfo);
				if (!m_neuralTimeline->Wait(value, neural->timeoutNs))
				{
					neuralPass->Cancel();
					throw std::runtime_error("NeuralPass readback submission timed out");
				}
			}
			catch (...)
			{
				neuralPass->Cancel();
				throw;
			}

			// The readback submission covered every earlier phase and this node's
			// read half, and its timeline wait proved they completed. Commit those
			// tracked states before inference can fail so a retry sees the GPU state
			// the submitted command buffer actually reached.
			CommitSubmittedNeuralReadPhases(barrierPlan, index);

			render::NeuralPassRequest request;
			try
			{
				request = MakeNeuralRequest(*node, *neuralPass, neural->selection, *neural, cache);
			}
			catch (...)
			{
				neuralPass->Cancel();
				throw;
			}

			RunNeuralInference(*neural, *neuralPass, request);

			// The main command buffer was submitted for the readback; restart it
			// for the write half and the remaining passes.
			RecordNeuralWrite(cmd, *neuralPass, nodePlan.neuralWriteBefore,
			                  nodePlan.neuralWriteAfter);
			continue;
		}

		EmitGraphPhaseOps(cmd, nodePlan.passBefore);
		profiler.BeginPass(cmd, name);
		const auto cpuBegin = std::chrono::steady_clock::now();

		PassStats stats{};
		{
			const PassFrame frame{cache, ctx, std::move(entry.resources), ctx.frameIndex};
			stats = entry.pass->Record(cmd, frame);
		}

		const auto cpuEnd = std::chrono::steady_clock::now();
		EmitGraphPhaseOps(cmd, nodePlan.passAfter);
		profiler.EndPass(cmd);

		const double passCPUMs =
			std::chrono::duration<double, std::milli>(cpuEnd - cpuBegin).count();
		frameProfile.passes.push_back(MakePassProfile(name, passCPUMs, stats));
	}

	CommitGraphBarrierPlan(barrierPlan);
	SummarizeProfile(frameProfile);
	return {};
}

RenderGraph::ExecutionResult RenderGraph::ParallelExecute(vk::CommandBuffer cmd,
                                                          RenderCache& cache,
                                                          const RenderContext& ctx,
                                                          GPUProfiler& profiler,
                                                          FrameProfile& frameProfile,
                                                          const NeuralExecution* neural,
                                                          const ParallelExecution& parallel)
{
	(void)cmd;
	// --- Parallel path ---
	// Plan every active pass node on the main thread, then let
	// Graph::ParallelTraverse schedule independent nodes across worker threads.
	struct ParallelEntry
	{
		NodeT* node = nullptr;
		PassBody* body = nullptr;
		Pass* pass = nullptr;
		NeuralPass* neuralPass = nullptr;
		size_t graphIndex = 0;
		uint32_t sectionIndex = GPUProfiler::kInvalidSection;
		PassResources resources;
		std::vector<size_t> workPredEntries;
		std::vector<size_t> barrierPredEntries;
		std::vector<size_t> extraPredEntries;
	};

	std::vector<ParallelEntry> entries;
	entries.reserve(m_compiled.size());
	std::unordered_map<const NodeT*, size_t> entryByNode;
	for (NodeT* node : m_compiled)
	{
		if (!node->data.Pass()) continue;
		ParallelEntry entry;
		entry.node = node;
		entry.body = node->data.Pass();
		entry.pass = entry.body->pass;
		entry.neuralPass = NeuralPassOf(node);
		entry.graphIndex = m_graph.NodeIndex(node);
		const size_t index = entries.size();
		entries.push_back(std::move(entry));
		entryByNode.emplace(node, index);
	}
	const auto& planNodes = m_executionPlan.Nodes();
	if (planNodes.size() != entries.size())
		throw std::runtime_error("RenderGraph::Execute: execution plan is out of date");
	for (size_t index = 0; index < entries.size(); ++index)
	{
		if (planNodes[index].nodeId != entries[index].node->data.id)
			throw std::runtime_error("RenderGraph::Execute: execution plan is out of date");
	}
	const size_t activeCount = entries.size();
	if (activeCount == 0)
	{
		m_lastBarrierPlan = GraphBarrierPlan{};
		frameProfile.passCount = 0;
		return {};
	}

	std::unordered_map<const Pass*, size_t> passLast;
	std::optional<size_t> lastNeural;

	const auto addWorkPred = [&entries](const size_t entryIndex, const size_t predecessor)
	{
		if (entryIndex == predecessor) return;
		auto& preds = entries[entryIndex].workPredEntries;
		if (std::find(preds.begin(), preds.end(), predecessor) == preds.end())
			preds.push_back(predecessor);
	};
	const auto addBarrierPred = [&entries](const size_t entryIndex, const size_t predecessor)
	{
		if (entryIndex == predecessor) return;
		auto& preds = entries[entryIndex].barrierPredEntries;
		if (std::find(preds.begin(), preds.end(), predecessor) == preds.end())
			preds.push_back(predecessor);
	};
	const auto addExtraPred = [&entries](const size_t entryIndex, const size_t predecessor)
	{
		if (entryIndex == predecessor) return;
		auto& preds = entries[entryIndex].extraPredEntries;
		if (std::find(preds.begin(), preds.end(), predecessor) == preds.end())
			preds.push_back(predecessor);
	};
	const auto addConflictPred = [&](const size_t entryIndex, const size_t predecessor)
	{
		if (entryIndex == predecessor) return;
		addWorkPred(entryIndex, predecessor);
		addExtraPred(entryIndex, predecessor);
	};

	std::vector<GraphNodeAccess> nodeAccesses;
	nodeAccesses.reserve(activeCount);

	for (size_t index = 0; index < activeCount; ++index)
	{
		ParallelEntry& entry = entries[index];
		NodeT* node = entry.node;
		const RenderPlanNode& planNode = planNodes[index];

		if (entry.neuralPass)
			entry.neuralPass->SetNeuralBackend(neural->selection);

		PassResources resources = ResolvePassResources(*node, cache, ctx);
		PassFrame frame{cache, ctx, std::move(resources), ctx.frameIndex};
		entry.pass->PrepareGraphFrame(frame);
		GraphNodeAccess access = ResolveRenderPlanNodeAccess(planNode, cache, ctx);
		entry.pass->CollectGraphAccesses(frame, access.images, access.buffers);
		GroupGraphAccessesByPhase(access);
		nodeAccesses.push_back(std::move(access));
		entry.resources = std::move(frame.resources);

		// Direct active graph producers already order host visits; their GPU
		// submissions must also wait on the producer's timeline value.
		for (const auto& input : node->inputs)
		{
			if (!input->IsConnected())
				continue;
			const auto found = entryByNode.find(input->incoming.from->owner);
			if (found != entryByNode.end())
				addWorkPred(index, found->second);
		}

		// Shared pass instances and neural passes serialize in compiled order.
		{
			const auto found = passLast.find(entry.pass);
			if (found == passLast.end())
			{
				passLast.emplace(entry.pass, index);
			}
			else if (found->second != index)
			{
				addConflictPred(index, found->second);
				found->second = index;
			}
		}
		if (entry.neuralPass)
		{
			if (lastNeural && *lastNeural != index)
				addConflictPred(index, *lastNeural);
			lastNeural = index;
		}
	}

	m_lastBarrierPlan = PlanGraphBarriers(nodeAccesses);
	const GraphBarrierPlan& barrierPlan = m_lastBarrierPlan;
	for (size_t index = 0; index < activeCount; ++index)
	{
		const GraphNodeBarrierPlan& nodePlan = barrierPlan.nodes[index];
		for (const size_t pred : nodePlan.workPredecessors)
		{
			addWorkPred(index, pred);
			addExtraPred(index, pred);
		}
		for (const size_t pred : nodePlan.barrierPredecessors)
		{
			addBarrierPred(index, pred);
			addExtraPred(index, pred);
		}
	}

	// Reserve profile sections and slots in compiled order on the main thread.
	frameProfile.passes.resize(activeCount);
	for (size_t index = 0; index < activeCount; ++index)
	{
		const std::string& name = entries[index].body->io.name;
		entries[index].sectionIndex = profiler.ReservePass(name);
		PassProfile& passProfile = frameProfile.passes[index];
		passProfile.name = name;
		passProfile.cpuMs = 0.0;
		passProfile.gpuMs = 0.0;
		passProfile.drawCalls = 0;
		passProfile.dispatches = 0;
	}

	std::vector<std::vector<const NodeT*>> extraPredNodes(activeCount);
	for (size_t index = 0; index < activeCount; ++index)
		for (const size_t pred : entries[index].extraPredEntries)
			extraPredNodes[index].push_back(entries[pred].node);
	const auto& entryLookup = entryByNode;

	// --- Parallel resources: per-slot pools, command buffers and timelines ---
	if (!m_parallelState)
		m_parallelState = std::make_unique<ParallelState>();
	ParallelState& state = *m_parallelState;
	const size_t nodeCount = m_graph.nodes.size();
	const bool deviceChanged = state.device != parallel.device;
	if (deviceChanged)
	{
		state.commandBuffers.clear();
		state.preludeCommandBuffers.clear();
		state.pools.clear();
		state.nodeTimelines.clear();
		state.nodeTimelineValues.clear();
		state.frameBeginTimeline.reset();
		state.nextFrameBeginValue = 0;
		state.device = parallel.device;
		state.queueFamily = parallel.queueFamilyIndex;
	}
	else if (state.queueFamily != parallel.queueFamilyIndex)
	{
		state.commandBuffers.clear();
		state.preludeCommandBuffers.clear();
		state.pools.clear();
		state.queueFamily = parallel.queueFamilyIndex;
	}

	const size_t requiredBuffers = nodeCount + 1;
	if (state.commandBuffers.size() < requiredBuffers ||
	    state.preludeCommandBuffers.size() < requiredBuffers)
	{
		state.commandBuffers.clear();
		state.preludeCommandBuffers.clear();
		state.pools.clear();
		const vk::CommandPoolCreateInfo poolInfo(
			vk::CommandPoolCreateFlagBits::eResetCommandBuffer, parallel.queueFamilyIndex);
		for (size_t slot = 0; slot < requiredBuffers; ++slot)
		{
			auto pool = std::make_unique<vk::raii::CommandPool>(*parallel.device, poolInfo);
			const vk::CommandBufferAllocateInfo allocInfo(
				**pool, vk::CommandBufferLevel::ePrimary, 1);
			state.commandBuffers.emplace_back(*parallel.device, allocInfo);
			state.preludeCommandBuffers.emplace_back(*parallel.device, allocInfo);
			state.pools.push_back(std::move(pool));
		}
	}

	if (state.nodeTimelines.size() > nodeCount)
		state.nodeTimelines.resize(nodeCount);
	while (state.nodeTimelines.size() < nodeCount)
	{
		state.nodeTimelines.push_back(std::make_unique<TimelineSemaphore>(
			*parallel.device, "RenderGraph::NodeTimeline"));
	}
	state.nodeTimelineValues.resize(nodeCount, 0);

	ThreadPool* executor = parallel.threadPool;
	if (!executor)
	{
		if (!state.threadPool)
			state.threadPool = std::make_unique<ThreadPool>();
		executor = state.threadPool.get();
	}

	// --- Frame-begin pre-command-buffer (only when GPU timestamps exist) ---
	bool frameBeginWait = false;
	vk::Semaphore frameBeginSemaphore = {};
	uint64_t frameBeginValue = 0;
	if (profiler.Available())
	{
		if (!state.frameBeginTimeline)
			state.frameBeginTimeline = std::make_unique<TimelineSemaphore>(
				*parallel.device, "RenderGraph::FrameTimeline");
		frameBeginValue = ++state.nextFrameBeginValue;
		frameBeginSemaphore = state.frameBeginTimeline->Handle();
		const vk::CommandBuffer preCmd =
			*state.commandBuffers[nodeCount].front();
		preCmd.reset();
		preCmd.begin(vk::CommandBufferBeginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
		profiler.WriteFrameBegin(preCmd);
		preCmd.end();
		const vk::TimelineSemaphoreSubmitInfo timelineInfo(0, nullptr, 1, &frameBeginValue);
		const vk::SubmitInfo submitInfo(
			0, nullptr, nullptr, 1, &preCmd, 1, &frameBeginSemaphore, &timelineInfo);
		parallel.queue->Submit(submitInfo);
		frameBeginWait = true;
	}

	std::vector<uint64_t> workSignaled(nodeCount, 0);
	std::vector<uint64_t> barrierSignaled(nodeCount, 0);

	const auto appendWait = [](std::vector<vk::Semaphore>& waitSemaphores,
	                           std::vector<vk::PipelineStageFlags>& waitStages,
	                           std::vector<uint64_t>& waitValues,
	                           const vk::Semaphore semaphore,
	                           const uint64_t value)
	{
		for (size_t i = 0; i < waitSemaphores.size(); ++i)
		{
			if (static_cast<VkSemaphore>(waitSemaphores[i]) == static_cast<VkSemaphore>(semaphore))
			{
				waitValues[i] = std::max(waitValues[i], value);
				return;
			}
		}
		waitSemaphores.push_back(semaphore);
		waitStages.push_back(
			vk::PipelineStageFlags(vk::PipelineStageFlagBits::eAllCommands));
		waitValues.push_back(value);
	};

	const auto appendFrameBeginWait = [&](std::vector<vk::Semaphore>& waitSemaphores,
	                                      std::vector<vk::PipelineStageFlags>& waitStages,
	                                      std::vector<uint64_t>& waitValues)
	{
		if (frameBeginWait)
			appendWait(waitSemaphores, waitStages, waitValues, frameBeginSemaphore, frameBeginValue);
	};

	const auto appendWorkPredecessorWait = [&](const size_t predIndex,
	                                           std::vector<vk::Semaphore>& waitSemaphores,
	                                           std::vector<vk::PipelineStageFlags>& waitStages,
	                                           std::vector<uint64_t>& waitValues)
	{
		const size_t predSlot = entries[predIndex].graphIndex;
		const uint64_t predValue = workSignaled[predSlot];
		if (predValue == 0)
			throw std::runtime_error(
				"RenderGraph::Execute: predecessor node has not been submitted");
		appendWait(waitSemaphores, waitStages, waitValues,
		           state.nodeTimelines[predSlot]->Handle(), predValue);
	};

	const auto appendBarrierPredecessorWait = [&](const size_t predIndex,
	                                              std::vector<vk::Semaphore>& waitSemaphores,
	                                              std::vector<vk::PipelineStageFlags>& waitStages,
	                                              std::vector<uint64_t>& waitValues)
	{
		const size_t predSlot = entries[predIndex].graphIndex;
		const GraphNodeBarrierPlan& predPlan = barrierPlan.nodes[predIndex];
		const bool nonPreludeOps = HasPhaseOps(predPlan.passAfter)
		                        || HasPhaseOps(predPlan.neuralReadAfter)
		                        || HasPhaseOps(predPlan.neuralWriteBefore)
		                        || HasPhaseOps(predPlan.neuralWriteAfter);
		uint64_t predValue = nonPreludeOps ? 0 : barrierSignaled[predSlot];
		if (predValue == 0)
			predValue = workSignaled[predSlot];
		if (predValue == 0)
			throw std::runtime_error(
				"RenderGraph::Execute: predecessor node has not been submitted");
		appendWait(waitSemaphores, waitStages, waitValues,
		           state.nodeTimelines[predSlot]->Handle(), predValue);
	};

	const auto buildPreludeWaits = [&](const ParallelEntry& entry,
	                                   std::vector<vk::Semaphore>& waitSemaphores,
	                                   std::vector<vk::PipelineStageFlags>& waitStages,
	                                   std::vector<uint64_t>& waitValues)
	{
		appendFrameBeginWait(waitSemaphores, waitStages, waitValues);
		for (const size_t predIndex : entry.workPredEntries)
			appendWorkPredecessorWait(predIndex, waitSemaphores, waitStages, waitValues);
	};

	const auto buildWorkWaits = [&](const ParallelEntry& entry,
	                                const bool hasPrelude,
	                                const uint64_t preludeValue,
	                                std::vector<vk::Semaphore>& waitSemaphores,
	                                std::vector<vk::PipelineStageFlags>& waitStages,
	                                std::vector<uint64_t>& waitValues)
	{
		appendFrameBeginWait(waitSemaphores, waitStages, waitValues);
		if (hasPrelude)
		{
			appendWait(waitSemaphores, waitStages, waitValues,
			           state.nodeTimelines[entry.graphIndex]->Handle(), preludeValue);
		}
		for (const size_t predIndex : entry.workPredEntries)
			appendWorkPredecessorWait(predIndex, waitSemaphores, waitStages, waitValues);
		for (const size_t predIndex : entry.barrierPredEntries)
			appendBarrierPredecessorWait(predIndex, waitSemaphores, waitStages, waitValues);
	};

	const auto submitWithTimeline = [&](const vk::CommandBuffer buffer,
	                                    const vk::Semaphore signal,
	                                    const uint64_t signalValue,
	                                    const std::vector<vk::Semaphore>& waitSemaphores,
	                                    const std::vector<vk::PipelineStageFlags>& waitStages,
	                                    const std::vector<uint64_t>& waitValues)
	{
		const uint32_t waitCount = static_cast<uint32_t>(waitSemaphores.size());
		const vk::TimelineSemaphoreSubmitInfo timelineInfo(
			waitCount, waitValues.empty() ? nullptr : waitValues.data(), 1, &signalValue);
		const vk::SubmitInfo submitInfo(
			waitCount,
			waitCount ? waitSemaphores.data() : nullptr,
			waitCount ? waitStages.data() : nullptr,
			1, &buffer,
			1, &signal,
			&timelineInfo);
		parallel.queue->Submit(submitInfo);
	};

	const auto submitPrelude = [&](const ParallelEntry& entry,
	                               const size_t slot,
	                               const GraphPhaseOps& ops,
	                               uint64_t& preludeValue) -> bool
	{
		if (!HasPhaseOps(ops))
		{
			preludeValue = 0;
			return false;
		}
		preludeValue = state.nodeTimelineValues[slot] + 1;
		state.nodeTimelineValues[slot] = preludeValue;
		const vk::CommandBuffer preludeCmd = *state.preludeCommandBuffers[slot].front();
		preludeCmd.reset();
		preludeCmd.begin(vk::CommandBufferBeginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
		EmitGraphPhaseOps(preludeCmd, ops);
		preludeCmd.end();
		std::vector<vk::Semaphore> waitSemaphores;
		std::vector<vk::PipelineStageFlags> waitStages;
		std::vector<uint64_t> waitValues;
		buildPreludeWaits(entry, waitSemaphores, waitStages, waitValues);
		submitWithTimeline(preludeCmd, state.nodeTimelines[slot]->Handle(), preludeValue,
		                   waitSemaphores, waitStages, waitValues);
		barrierSignaled[slot] = preludeValue;
		return true;
	};

	GraphT::TraversalHook hook;
	hook.shouldVisit = [&entryLookup](const NodeT& node)
	{
		return entryLookup.find(&node) != entryLookup.end();
	};
	hook.extraPredecessors = [&entryLookup, &extraPredNodes](const NodeT& node)
		-> std::vector<const NodeT*>
	{
		const auto found = entryLookup.find(&node);
		if (found == entryLookup.end())
			return {};
		return extraPredNodes[found->second];
	};

	const auto visit = [&](NodeT* node)
	{
		const auto foundEntry = entryLookup.find(node);
		if (foundEntry == entryLookup.end())
			return;
		const size_t entryIndex = foundEntry->second;
		ParallelEntry& entry = entries[entryIndex];
		const size_t slot = entry.graphIndex;
		if (slot >= nodeCount)
			throw std::runtime_error("RenderGraph::Execute: node is not part of the graph");
		const GraphNodeBarrierPlan& nodePlan = barrierPlan.nodes[entryIndex];
		const vk::CommandBuffer nodeCmd = *state.commandBuffers[slot].front();

		if (entry.neuralPass)
		{
			NeuralPass* neuralPass = entry.neuralPass;
			uint64_t preludeValue = 0;
			const bool hasPrelude = submitPrelude(entry, slot, nodePlan.neuralReadBefore, preludeValue);
			nodeCmd.reset();
			nodeCmd.begin(vk::CommandBufferBeginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
			profiler.WritePassBegin(nodeCmd, entry.sectionIndex);
			const auto cpuBegin = std::chrono::steady_clock::now();
			double passCPUMs = 0.0;
			{
				neuralPass->RecordRead(nodeCmd);
				EmitGraphPhaseOps(nodeCmd, nodePlan.neuralReadAfter);
				const auto cpuEnd = std::chrono::steady_clock::now();
				passCPUMs = std::chrono::duration<double, std::milli>(cpuEnd - cpuBegin).count();
			}
			profiler.WritePassEnd(nodeCmd, entry.sectionIndex);
			FillPassProfile(frameProfile.passes[entryIndex], passCPUMs, PassStats{});

			uint64_t readValue = 0;
			try
			{
				readValue = state.nodeTimelineValues[slot] + 1;
				// Advance the value even if the wait below times out: reusing a
				// value a pending submission may signal is a validation error.
				state.nodeTimelineValues[slot] = readValue;
				std::vector<vk::Semaphore> waitSemaphores;
				std::vector<vk::PipelineStageFlags> waitStages;
				std::vector<uint64_t> waitValues;
				buildWorkWaits(entry, hasPrelude, preludeValue,
				               waitSemaphores, waitStages, waitValues);
				nodeCmd.end();
				const vk::Semaphore signal = state.nodeTimelines[slot]->Handle();
				submitWithTimeline(nodeCmd, signal, readValue,
				                   waitSemaphores, waitStages, waitValues);
				if (!state.nodeTimelines[slot]->Wait(readValue, neural->timeoutNs))
				{
					neuralPass->Cancel();
					throw std::runtime_error("NeuralPass readback submission timed out");
				}
			}
			catch (...)
			{
				neuralPass->Cancel();
				throw;
			}

			render::NeuralPassRequest request;
			try
			{
				request = MakeNeuralRequest(*node, *neuralPass, neural->selection, *neural, cache);
			}
			catch (...)
			{
				neuralPass->Cancel();
				throw;
			}

			RunNeuralInference(*neural, *neuralPass, request);

			try
			{
				const uint64_t finalValue = readValue + 1;
				RecordNeuralWrite(nodeCmd, *neuralPass, nodePlan.neuralWriteBefore,
				                  nodePlan.neuralWriteAfter);
				nodeCmd.end();
				const vk::Semaphore signal = state.nodeTimelines[slot]->Handle();
				std::vector<vk::Semaphore> noWaits;
				std::vector<vk::PipelineStageFlags> noStages;
				std::vector<uint64_t> noValues;
				submitWithTimeline(nodeCmd, signal, finalValue, noWaits, noStages, noValues);
				state.nodeTimelineValues[slot] = finalValue;
				workSignaled[slot] = finalValue;
			}
			catch (...)
			{
				neuralPass->Cancel();
				throw;
			}
			return;
		}

		uint64_t preludeValue = 0;
		const bool hasPrelude = submitPrelude(entry, slot, nodePlan.passBefore, preludeValue);

		nodeCmd.reset();
		nodeCmd.begin(vk::CommandBufferBeginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
		profiler.WritePassBegin(nodeCmd, entry.sectionIndex);
		const auto cpuBegin = std::chrono::steady_clock::now();
		PassStats stats{};
		{
			const PassFrame frame{cache, ctx, std::move(entry.resources), ctx.frameIndex};
			stats = entry.pass->Record(nodeCmd, frame);
		}
		const auto cpuEnd = std::chrono::steady_clock::now();
		EmitGraphPhaseOps(nodeCmd, nodePlan.passAfter);
		profiler.WritePassEnd(nodeCmd, entry.sectionIndex);
		nodeCmd.end();

		const double passCPUMs =
			std::chrono::duration<double, std::milli>(cpuEnd - cpuBegin).count();
		FillPassProfile(frameProfile.passes[entryIndex], passCPUMs, stats);

		std::vector<vk::Semaphore> waitSemaphores;
		std::vector<vk::PipelineStageFlags> waitStages;
		std::vector<uint64_t> waitValues;
		buildWorkWaits(entry, hasPrelude, preludeValue,
		               waitSemaphores, waitStages, waitValues);
		const uint64_t signalValue = state.nodeTimelineValues[slot] + 1;
		const vk::Semaphore signal = state.nodeTimelines[slot]->Handle();
		submitWithTimeline(nodeCmd, signal, signalValue,
		                   waitSemaphores, waitStages, waitValues);
		state.nodeTimelineValues[slot] = signalValue;
		workSignaled[slot] = signalValue;
	};

	m_graph.ParallelTraverse(visit, *executor, &hook);

	SummarizeProfile(frameProfile);

	ExecutionResult result;
	result.waits.reserve(entries.size());
	for (const ParallelEntry& entry : entries)
	{
		const size_t slot = entry.graphIndex;
		const uint64_t value = workSignaled[slot];
		if (value == 0)
			throw std::runtime_error(
				"RenderGraph::Execute: active pass did not signal completion");
		result.waits.push_back(CompletionWait{state.nodeTimelines[slot]->Handle(), value});
	}

	CommitGraphBarrierPlan(barrierPlan);
	return result;
}

render::NeuralPassRequest RenderGraph::MakeNeuralRequest(const NodeT& node,
                                                         const NeuralPass& neuralPass,
                                                         const bridge::BackendSelection& selection,
                                                         const NeuralExecution& neural,
                                                         const RenderCache& cache) const
{
	(void)node;
	render::NeuralPassRequest request;
	request.source = neuralPass.Source();
	request.inputs = neuralPass.InputBindings();
	request.outputs = neuralPass.OutputBindings();
	request.selection = selection;
	request.preference = neural.preference;
	request.deviceUUID = selection.deviceUUID;

	std::optional<render::NeuralCamera> cameraSnapshot;
	for (render::NeuralInputBinding& input : request.inputs)
	{
		if (input.kind != render::NeuralBindingKind::Camera)
			continue;
		if (!cameraSnapshot)
		{
			const CameraGPU& camera = cache.GetCameraGPU();
			if (!camera.IsValid())
				throw std::runtime_error("RenderGraph: camera input is not initialized");
			const CameraUBOData& data = camera.GetData();
			render::NeuralCamera snapshot;
			std::memcpy(snapshot.viewProj.data(), &data.viewProj[0][0],
			            sizeof(snapshot.viewProj));
			std::memcpy(snapshot.view.data(), &data.view[0][0],
			            sizeof(snapshot.view));
			cameraSnapshot = snapshot;
		}
		input.camera = *cameraSnapshot;
	}
	return request;
}

void RenderGraph::Clear()
{
	m_graph.nodes.clear();
	m_compiled.clear();
	m_isCompiled = false;
	m_executionPlan.Clear();
	m_lastBarrierPlan = GraphBarrierPlan{};
}

void RenderGraph::Reset()
{
	m_compiled.clear();
	m_isCompiled = false;
	m_executionPlan.Clear();
	m_lastBarrierPlan = GraphBarrierPlan{};
}

} // namespace neurus
