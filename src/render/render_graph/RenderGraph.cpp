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

void RenderGraph::Execute(vk::CommandBuffer cmd,
                          RenderCache& cache,
                          const RenderContext& ctx,
                          GPUProfiler& profiler,
                          FrameProfile& frameProfile,
                          const NeuralExecution* neural) const
{
	if (!m_isCompiled)
		throw std::runtime_error("RenderGraph::Execute: graph not compiled");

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
				neuralSelection = {bridge::Backend::CPU, 0, neural->deviceUUID};
				if (neural->executor && neural->executor->resolveBackend)
				{
					const bridge::BackendSelection resolved =
						neural->executor->resolveBackend(neural->preference, neural->deviceUUID);
					if (resolved.backend == bridge::Backend::CUDA && neural->externalMemorySupported)
					{
						neuralSelection = resolved;
						useCUDA = true;
					}
				}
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
