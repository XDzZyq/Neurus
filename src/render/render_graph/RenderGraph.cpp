/**
 * @file RenderGraph.cpp
 * @brief Implementation of RenderGraph.
 */

#include "RenderGraph.hpp"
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

/// @brief Resolves the neural backend selection once for a frame.
struct NeuralBackendChoice
{
	bridge::BackendSelection selection;
	bool useCUDA = false;
};

NeuralBackendChoice ResolveNeuralBackend(const RenderGraph::NeuralExecution& neural)
{
	// CPU is only the fallback: prefer the resolved CUDA selection whenever
	// Vulkan external-memory interop is available.
	NeuralBackendChoice choice;
	choice.selection = bridge::BackendSelection{bridge::Backend::CPU, 0, neural.deviceUUID};
	if (neural.executor && neural.executor->resolveBackend)
	{
		const bridge::BackendSelection resolved =
			neural.executor->resolveBackend(neural.preference, neural.deviceUUID);
		if (resolved.backend == bridge::Backend::CUDA && neural.externalMemorySupported)
		{
			choice.selection = resolved;
			choice.useCUDA = true;
		}
	}
	return choice;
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

vk::DescriptorBufferInfo RenderGraph::DataBody::OutputBuffer(std::string_view port, const RenderCache& cache) const
{
	if (kind == "Camera" && port == "camera" && cache.GetCameraGPU().IsValid())
		return cache.GetCameraGPU().GetDescriptorInfo();
	return {};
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
			if (input->data.type == "CameraUBO"
			    || (input->IsConnected() && input->incoming.from->data.type == "CameraUBO"))
			{
				if (!input->IsConnected())
				{
					if (input->data.optional)
						continue;
					throw std::runtime_error("RenderGraph::Compile: camera input '" + node->name
					                         + "." + input->name + "' must be connected");
				}
				const auto& producer = *input->incoming.from;
				if (producer.data.type != input->data.type
				    || (!producer.owner->data.Data() || producer.owner->data.Data()->OutputType(producer.data.name) != input->data.type))
					throw std::runtime_error("RenderGraph::Compile: camera input '" + node->name
					                         + "." + input->name + "' requires a Camera resource output");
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
			if (port.direction == PortDirection::Input && port.type == "CameraUBO")
			{
				node->data.Pass()->bufferBindings.push_back({port.name, port.binding, vk::DescriptorType::eUniformBuffer});
				return;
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

	const auto neuralPassOf = [](NodeT* node) -> NeuralPass*
	{
		if (!node->data.Pass()) return nullptr;
		return dynamic_cast<NeuralPass*>(node->data.Pass()->pass);
	};
	const bool hasNeural = std::ranges::any_of(m_compiled, [&](NodeT* node)
	{
		return neuralPassOf(node) != nullptr;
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
	const auto neuralPassOf = [](NodeT* node) -> NeuralPass*
	{
		if (!node->data.Pass()) return nullptr;
		return dynamic_cast<NeuralPass*>(node->data.Pass()->pass);
	};

	// --- Sequential path: record every pass into the caller's command buffer ---
	profiler.WriteFrameBegin(cmd);

	// The backend selection is resolved once per Execute and reused by every
	// neural pass in the graph; CUDA requires external-memory interop.
	bridge::BackendSelection neuralSelection{bridge::Backend::CPU, 0, bridge::DeviceUUID{}};
	bool neuralResolved = false;
	bool useCUDA = false;

	double cpuRecordMs = 0.0;
	for (auto* node : m_compiled)
	{
		if (!node->data.Pass()) continue;
		const std::string& name = node->data.Pass()->io.name;

		// --- Resolve connected resource sources and planned images ---
		const vk::Extent2D renderExtent{ctx.width, ctx.height};
		PassResources resources;

		for (const auto& input : node->inputs)
		{
			if (node->data.Pass()->legacyExternal || !input->IsConnected())
				continue;

			if (input->data.type == "CameraUBO")
			{
				const auto& producer = *input->incoming.from;
				const auto buffer = producer.owner->data.Data()->OutputBuffer(producer.data.name, cache);
				if (!buffer.buffer)
					throw std::runtime_error("RenderGraph::Execute: camera resource '"
					                         + producer.owner->data.id + "." + producer.name + "' is unavailable");
				resources.SetInputBuffer(input->data.name, buffer);
				continue;
			}

			const std::string key =
				ResourceKey(input->incoming.from->owner->data.id, input->incoming.from->name);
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

		for (const auto& output : node->outputs)
		{
			if (node->data.Pass()->legacyExternal)
				continue;

			const std::string key = ResourceKey(node->data.id, output->name);
			const GraphOutputTag* tag = cache.GetResourceTag(key);
			if (!tag)
				continue;  // An untagged output is unused and carries no image.

			if (IsLogicalTag(*tag))
				continue;

			resources.SetOutput(output->data.name, &cache.GetResource(key, renderExtent));
		}

		if (!node->data.Pass()->legacyExternal)
		{
			WritePassBindings(*node->data.Pass()->pass, cache, ctx, resources,
			                  node->data.Pass()->imageBindings, node->data.Pass()->bufferBindings);
		}

		NeuralPass* neuralPass = neuralPassOf(node);
		if (neuralPass)
		{
			if (!neuralResolved)
			{
				neuralResolved = true;
				const NeuralBackendChoice choice = ResolveNeuralBackend(*neural);
				neuralSelection = choice.selection;
				useCUDA = choice.useCUDA;
			}
			neuralPass->UseExternalMemory(useCUDA);
		}

		profiler.BeginPass(cmd, name);
		const auto cpuBegin = std::chrono::steady_clock::now();

		PassStats stats{};
		{
			const PassFrame frame{cache, ctx, std::move(resources), ctx.frameIndex};
			if (neuralPass)
			{
				neuralPass->RecordRead(cmd, frame);
				stats = {};
			}
			else
			{
				stats = node->data.Pass()->pass->Record(cmd, frame);
			}
		}

		const auto cpuEnd = std::chrono::steady_clock::now();
		profiler.EndPass(cmd);

		const double passCPUMs =
			std::chrono::duration<double, std::milli>(cpuEnd - cpuBegin).count();
		cpuRecordMs += passCPUMs;

		PassProfile profile;
		profile.name       = name;
		profile.cpuMs      = passCPUMs;
		profile.gpuMs      = 0.0;
		profile.drawCalls  = stats.drawCalls;
		profile.dispatches = stats.dispatches;
		frameProfile.passes.push_back(std::move(profile));

		frameProfile.drawCalls  += stats.drawCalls;
		frameProfile.dispatches += stats.dispatches;

		if (!neuralPass)
			continue;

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

		render::NeuralImageRequest request;
		try
		{
			request.source = neuralPass->Source();
			request.input = neuralPass->InputView();
			request.output = neuralPass->OutputView();
			request.width = neuralPass->Width();
			request.height = neuralPass->Height();
			request.selection = neuralSelection;
			request.preference = neural->preference;
			request.deviceUUID = neural->deviceUUID;
			request.camera = ResolveCameraInput(*node, cache);
		}
		catch (...)
		{
			neuralPass->Cancel();
			throw;
		}

		if (useCUDA)
		{
			try
			{
				if (!neural->executor || !neural->executor->run)
					throw std::runtime_error("NeuralPass has no neural executor");
				neural->executor->run(request);
				neuralPass->MarkOutputReady();
			}
			catch (const std::exception& error)
			{
				NEURUS_ERR("[NeuralPass] external inference failed: " << error.what());
				neuralPass->Cancel();
				throw;
			}
		}
		else
		{
			try
			{
				if (!neural->executor || !neural->executor->run)
					throw std::runtime_error("NeuralPass has no neural executor");
				neural->executor->run(request);
				neuralPass->MarkOutputReady();
			}
			catch (const std::exception& error)
			{
				NEURUS_ERR("[NeuralPass] Inference failed: " << error.what());
				neuralPass->PassThroughInput();
			}
		}

		// The main command buffer was submitted for the readback; restart it
		// for the write half and the remaining passes.
		cmd.reset();
		cmd.begin(vk::CommandBufferBeginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
		neuralPass->RecordWrite(cmd);
	}

	frameProfile.passCount   = static_cast<uint32_t>(frameProfile.passes.size());
	frameProfile.cpuRecordMs += cpuRecordMs;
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
	const auto neuralPassOf = [](NodeT* node) -> NeuralPass*
	{
		if (!node->data.Pass()) return nullptr;
		return dynamic_cast<NeuralPass*>(node->data.Pass()->pass);
	};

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
		std::vector<size_t> conflictPredEntries;
		std::vector<size_t> waitPredEntries;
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
		entry.neuralPass = neuralPassOf(node);
		entry.graphIndex = m_graph.NodeIndex(node);
		const size_t index = entries.size();
		entries.push_back(std::move(entry));
		entryByNode.emplace(node, index);
	}
	const size_t activeCount = entries.size();
	if (activeCount == 0)
	{
		frameProfile.passCount = 0;
		return {};
	}

	const vk::Extent2D renderExtent{ctx.width, ctx.height};
	std::unordered_map<const Image*, size_t> imageLast;
	std::unordered_map<const Pass*, size_t> passLast;
	std::optional<size_t> lastNeural;

	const auto addWaitPred = [&entries](size_t entryIndex, size_t predecessor)
	{
		if (entryIndex == predecessor) return;
		auto& preds = entries[entryIndex].waitPredEntries;
		if (std::find(preds.begin(), preds.end(), predecessor) == preds.end())
			preds.push_back(predecessor);
	};
	const auto addConflictPred = [&entries, &addWaitPred](size_t entryIndex, size_t predecessor)
	{
		if (entryIndex == predecessor) return;
		addWaitPred(entryIndex, predecessor);
		auto& preds = entries[entryIndex].conflictPredEntries;
		if (std::find(preds.begin(), preds.end(), predecessor) == preds.end())
			preds.push_back(predecessor);
	};

	for (size_t index = 0; index < activeCount; ++index)
	{
		ParallelEntry& entry = entries[index];
		NodeT* node = entry.node;
		PassBody* body = entry.body;

		// Resolve resources exactly like the sequential path, collecting the
		// images this node touches for conflict serialization.
		PassResources resources;
		std::vector<Image*> touchedImages;
		for (const auto& input : node->inputs)
		{
			if (body->legacyExternal || !input->IsConnected())
				continue;

			if (input->data.type == "CameraUBO")
			{
				const auto& producer = *input->incoming.from;
				const auto buffer = producer.owner->data.Data()->OutputBuffer(producer.data.name, cache);
				if (!buffer.buffer)
					throw std::runtime_error("RenderGraph::Execute: camera resource '"
					                         + producer.owner->data.id + "." + producer.name + "' is unavailable");
				resources.SetInputBuffer(input->data.name, buffer);
				continue;
			}

			const std::string key =
				ResourceKey(input->incoming.from->owner->data.id, input->incoming.from->name);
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
			touchedImages.push_back(image);
		}

		for (const auto& output : node->outputs)
		{
			if (body->legacyExternal)
				continue;

			const std::string key = ResourceKey(node->data.id, output->name);
			const GraphOutputTag* tag = cache.GetResourceTag(key);
			if (!tag)
				continue;  // An untagged output is unused and carries no image.

			if (IsLogicalTag(*tag))
				continue;

			Image* image = &cache.GetResource(key, renderExtent);
			resources.SetOutput(output->data.name, image);
			touchedImages.push_back(image);
		}

		if (!body->legacyExternal)
		{
			WritePassBindings(*body->pass, cache, ctx, resources,
			                  body->imageBindings, body->bufferBindings);
		}

		// Direct active graph producers already order host visits; their GPU
		// submissions must also wait on the producer's timeline value.
		for (const auto& input : node->inputs)
		{
			if (!input->IsConnected())
				continue;
			const auto found = entryByNode.find(input->incoming.from->owner);
			if (found != entryByNode.end())
				addWaitPred(index, found->second);
		}

		// Resource conflicts serialize touching passes in compiled order.
		for (Image* image : touchedImages)
		{
			if (!image) continue;
			const auto found = imageLast.find(image);
			if (found == imageLast.end())
			{
				imageLast.emplace(image, index);
			}
			else if (found->second != index)
			{
				addConflictPred(index, found->second);
				found->second = index;
			}
		}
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

		entry.resources = std::move(resources);
	}

	bool anyNeural = false;
	for (const ParallelEntry& entry : entries)
		if (entry.neuralPass)
		{
			anyNeural = true;
			break;
		}
	bridge::BackendSelection neuralSelection{bridge::Backend::CPU, 0, bridge::DeviceUUID{}};
	bool useCUDA = false;
	if (anyNeural)
	{
		const NeuralBackendChoice choice = ResolveNeuralBackend(*neural);
		neuralSelection = choice.selection;
		useCUDA = choice.useCUDA;
		for (const ParallelEntry& entry : entries)
			if (entry.neuralPass)
				entry.neuralPass->UseExternalMemory(useCUDA);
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

	std::vector<std::vector<const NodeT*>> conflictNodes(activeCount);
	for (size_t index = 0; index < activeCount; ++index)
		for (const size_t pred : entries[index].conflictPredEntries)
			conflictNodes[index].push_back(entries[pred].node);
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
		state.pools.clear();
		state.queueFamily = parallel.queueFamilyIndex;
	}

	const size_t requiredBuffers = nodeCount + 1;
	if (state.commandBuffers.size() < requiredBuffers)
	{
		state.commandBuffers.clear();
		state.pools.clear();
		const vk::CommandPoolCreateInfo poolInfo(
			vk::CommandPoolCreateFlagBits::eResetCommandBuffer, parallel.queueFamilyIndex);
		for (size_t slot = 0; slot < requiredBuffers; ++slot)
		{
			auto pool = std::make_unique<vk::raii::CommandPool>(*parallel.device, poolInfo);
			const vk::CommandBufferAllocateInfo allocInfo(
				**pool, vk::CommandBufferLevel::ePrimary, 1);
			state.commandBuffers.emplace_back(*parallel.device, allocInfo);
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

	std::vector<uint64_t> signaled(nodeCount, 0);

	const auto buildWaits = [&](const ParallelEntry& entry,
	                            std::vector<vk::Semaphore>& waitSemaphores,
	                            std::vector<vk::PipelineStageFlags>& waitStages,
	                            std::vector<uint64_t>& waitValues)
	{
		if (frameBeginWait)
		{
			waitSemaphores.push_back(frameBeginSemaphore);
			waitStages.push_back(
				vk::PipelineStageFlags(vk::PipelineStageFlagBits::eAllCommands));
			waitValues.push_back(frameBeginValue);
		}
		for (const size_t predIndex : entry.waitPredEntries)
		{
			const size_t predSlot = entries[predIndex].graphIndex;
			const uint64_t predValue = signaled[predSlot];
			if (predValue == 0)
				throw std::runtime_error(
					"RenderGraph::Execute: predecessor node has not been submitted");
			waitSemaphores.push_back(state.nodeTimelines[predSlot]->Handle());
			waitStages.push_back(
				vk::PipelineStageFlags(vk::PipelineStageFlagBits::eAllCommands));
			waitValues.push_back(predValue);
		}
	};

	GraphT::TraversalHook hook;
	hook.shouldVisit = [&entryLookup](const NodeT& node)
	{
		return entryLookup.find(&node) != entryLookup.end();
	};
	hook.extraPredecessors = [&entryLookup, &conflictNodes](const NodeT& node)
		-> std::vector<const NodeT*>
	{
		const auto found = entryLookup.find(&node);
		if (found == entryLookup.end())
			return {};
		return conflictNodes[found->second];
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
		const vk::CommandBuffer nodeCmd = *state.commandBuffers[slot].front();

		if (entry.neuralPass)
		{
			NeuralPass* neuralPass = entry.neuralPass;
			nodeCmd.reset();
			nodeCmd.begin(vk::CommandBufferBeginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
			profiler.WritePassBegin(nodeCmd, entry.sectionIndex);
			const auto cpuBegin = std::chrono::steady_clock::now();
			double passCPUMs = 0.0;
			{
				const PassFrame frame{cache, ctx, std::move(entry.resources), ctx.frameIndex};
				neuralPass->RecordRead(nodeCmd, frame);
				const auto cpuEnd = std::chrono::steady_clock::now();
				passCPUMs = std::chrono::duration<double, std::milli>(cpuEnd - cpuBegin).count();
			}
			profiler.WritePassEnd(nodeCmd, entry.sectionIndex);
			PassProfile& passProfile = frameProfile.passes[entryIndex];
			passProfile.cpuMs = passCPUMs;
			passProfile.gpuMs = 0.0;
			passProfile.drawCalls = 0;
			passProfile.dispatches = 0;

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
				buildWaits(entry, waitSemaphores, waitStages, waitValues);
				nodeCmd.end();
				const vk::Semaphore signal = state.nodeTimelines[slot]->Handle();
				const uint32_t waitCount = static_cast<uint32_t>(waitSemaphores.size());
				const vk::TimelineSemaphoreSubmitInfo timelineInfo(
					waitCount, waitValues.empty() ? nullptr : waitValues.data(), 1, &readValue);
				const vk::SubmitInfo submitInfo(
					waitCount,
					waitCount ? waitSemaphores.data() : nullptr,
					waitCount ? waitStages.data() : nullptr,
					1, &nodeCmd,
					1, &signal,
					&timelineInfo);
				parallel.queue->Submit(submitInfo);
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

			render::NeuralImageRequest request;
			try
			{
				request.source = neuralPass->Source();
				request.input = neuralPass->InputView();
				request.output = neuralPass->OutputView();
				request.width = neuralPass->Width();
				request.height = neuralPass->Height();
				request.selection = neuralSelection;
				request.preference = neural->preference;
				request.deviceUUID = neural->deviceUUID;
				request.camera = ResolveCameraInput(*node, cache);
			}
			catch (...)
			{
				neuralPass->Cancel();
				throw;
			}

			if (useCUDA)
			{
				try
				{
					if (!neural->executor || !neural->executor->run)
						throw std::runtime_error("NeuralPass has no neural executor");
					neural->executor->run(request);
					neuralPass->MarkOutputReady();
				}
				catch (const std::exception& error)
				{
					NEURUS_ERR("[NeuralPass] external inference failed: " << error.what());
					neuralPass->Cancel();
					throw;
				}
			}
			else
			{
				try
				{
					if (!neural->executor || !neural->executor->run)
						throw std::runtime_error("NeuralPass has no neural executor");
					neural->executor->run(request);
					neuralPass->MarkOutputReady();
				}
				catch (const std::exception& error)
				{
					NEURUS_ERR("[NeuralPass] Inference failed: " << error.what());
					neuralPass->PassThroughInput();
				}
			}

			try
			{
				const uint64_t finalValue = readValue + 1;
				nodeCmd.reset();
				nodeCmd.begin(vk::CommandBufferBeginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
				neuralPass->RecordWrite(nodeCmd);
				nodeCmd.end();
				const vk::Semaphore signal = state.nodeTimelines[slot]->Handle();
				const vk::TimelineSemaphoreSubmitInfo timelineInfo(0, nullptr, 1, &finalValue);
				const vk::SubmitInfo submitInfo(
					0, nullptr, nullptr, 1, &nodeCmd, 1, &signal, &timelineInfo);
				parallel.queue->Submit(submitInfo);
				state.nodeTimelineValues[slot] = finalValue;
				signaled[slot] = finalValue;
			}
			catch (...)
			{
				neuralPass->Cancel();
				throw;
			}
			return;
		}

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
		profiler.WritePassEnd(nodeCmd, entry.sectionIndex);
		nodeCmd.end();

		const double passCPUMs =
			std::chrono::duration<double, std::milli>(cpuEnd - cpuBegin).count();
		PassProfile& passProfile = frameProfile.passes[entryIndex];
		passProfile.cpuMs = passCPUMs;
		passProfile.gpuMs = 0.0;
		passProfile.drawCalls = stats.drawCalls;
		passProfile.dispatches = stats.dispatches;

		std::vector<vk::Semaphore> waitSemaphores;
		std::vector<vk::PipelineStageFlags> waitStages;
		std::vector<uint64_t> waitValues;
		buildWaits(entry, waitSemaphores, waitStages, waitValues);
		const uint64_t signalValue = state.nodeTimelineValues[slot] + 1;
		const vk::Semaphore signal = state.nodeTimelines[slot]->Handle();
		const uint32_t waitCount = static_cast<uint32_t>(waitSemaphores.size());
		const vk::TimelineSemaphoreSubmitInfo timelineInfo(
			waitCount, waitValues.empty() ? nullptr : waitValues.data(), 1, &signalValue);
		const vk::SubmitInfo submitInfo(
			waitCount,
			waitCount ? waitSemaphores.data() : nullptr,
			waitCount ? waitStages.data() : nullptr,
			1, &nodeCmd,
			1, &signal,
			&timelineInfo);
		parallel.queue->Submit(submitInfo);
		state.nodeTimelineValues[slot] = signalValue;
		signaled[slot] = signalValue;
	};

	m_graph.ParallelTraverse(visit, *executor, &hook);

	double cpuRecordMs = 0.0;
	uint32_t drawCalls = 0;
	uint32_t dispatches = 0;
	for (const PassProfile& passProfile : frameProfile.passes)
	{
		cpuRecordMs += passProfile.cpuMs;
		drawCalls += passProfile.drawCalls;
		dispatches += passProfile.dispatches;
	}
	frameProfile.cpuRecordMs = cpuRecordMs;
	frameProfile.drawCalls = drawCalls;
	frameProfile.dispatches = dispatches;
	frameProfile.passCount = static_cast<uint32_t>(frameProfile.passes.size());

	ExecutionResult result;
	result.waits.reserve(entries.size());
	for (const ParallelEntry& entry : entries)
	{
		const size_t slot = entry.graphIndex;
		const uint64_t value = signaled[slot];
		if (value == 0)
			throw std::runtime_error(
				"RenderGraph::Execute: active pass did not signal completion");
		result.waits.push_back(CompletionWait{state.nodeTimelines[slot]->Handle(), value});
	}
	return result;
}

std::optional<render::NeuralCamera> RenderGraph::ResolveCameraInput(const NodeT& node,
                                                                    const RenderCache& cache) const
{
	for (const auto& input : node.inputs)
	{
		if (!input->IsConnected() || input->data.type != "CameraUBO")
			continue;
		const CameraGPU& camera = cache.GetCameraGPU();
		if (!camera.IsValid())
			throw std::runtime_error("RenderGraph: camera input is not initialized");
		const CameraUBOData& data = camera.GetData();
		render::NeuralCamera result;
		std::memcpy(result.viewProj.data(), &data.viewProj[0][0],
		            sizeof(result.viewProj));
		std::memcpy(result.view.data(), &data.view[0][0],
		            sizeof(result.view));
		return result;
	}
	return std::nullopt;
}

void RenderGraph::Clear()
{
	m_graph.nodes.clear();
	m_compiled.clear();
	m_isCompiled = false;
}

void RenderGraph::Reset()
{
	m_compiled.clear();
	m_isCompiled = false;
}

} // namespace neurus
