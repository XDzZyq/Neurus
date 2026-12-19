/**
 * @file RenderExecutionPlan.cpp
 * @brief Compiles static port accesses and resolves them at frame execution.
 */

#include "render_graph/RenderExecutionPlan.hpp"

#include "render_graph/DataResources.hpp"
#include "render_graph/RenderGraph.hpp"
#include "render_graph/ResourceTag.hpp"

#include "../RenderCache.hpp"
#include "../passes/NeuralPass.hpp"
#include "asset/data/render_graph/CPUPorts.hpp"
#include "render_api/RenderContext.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace neurus {

namespace {

/// @brief Total order of access phases matching execution order.
int PhaseRank(const GraphAccessPhase phase)
{
	switch (phase)
	{
	case GraphAccessPhase::Pass:
		return 0;
	case GraphAccessPhase::NeuralRead:
		return 1;
	case GraphAccessPhase::NeuralWrite:
		return 2;
	}
	return 0;
}

template<typename Access>
void GroupAccessListByPhase(std::vector<Access>& accesses)
{
	std::stable_sort(accesses.begin(), accesses.end(),
	                 [](const Access& lhs, const Access& rhs)
	                 {
		                 return PhaseRank(lhs.phase) < PhaseRank(rhs.phase);
	                 });
}

const RenderPlanPortOverride* FindOverride(const std::vector<RenderPlanPortOverride>& overrides,
                                           const std::string_view port,
                                           const PortDirection direction)
{
	for (const RenderPlanPortOverride& override : overrides)
		if (override.port == port && override.direction == direction)
			return &override;
	return nullptr;
}

void ApplyOverride(const RenderPlanPortOverride& override, RenderPlanImageAccess& access)
{
	access.usage = override.usage;
	access.phase = override.phase;
	access.clearWhenUndefined = override.clearWhenUndefined;
	access.refineDepthSampledRead = false;
}

/// @brief True for output port types that never describe a graph image.
bool IsNonImageOutputType(const std::string_view type)
{
	return type.empty() || IsBufferPortType(type) || type == "logical" || type == "CameraUBO";
}

} // anonymous namespace

void RenderExecutionPlan::Compile(const RenderGraph& graph)
{
	m_nodes.clear();
	const auto& compiled = graph.CompiledOrder();
	m_nodes.reserve(compiled.size());

	for (RenderGraph::NodeT* node : compiled)
	{
		const RenderGraph::PassBody* body = node->data.Pass();
		if (!body)
			continue;

		RenderPlanNode entry;
		entry.nodeId = node->data.id;
		entry.passName = body->io.name;
		entry.graphSlot = graph.GraphData().NodeIndex(node);

		if (body->pass)
		{
			for (const GraphPortAccessOverride& override : body->pass->GraphPortAccessOverrides())
			{
				entry.overrides.push_back(RenderPlanPortOverride{
					std::string(override.port), override.direction, override.usage,
					override.phase, override.clearWhenUndefined});
			}
		}

		if (!body->legacyExternal && body->pass)
		{
			for (const auto& input : node->inputs)
			{
				if (!input->IsConnected())
					continue;

				const auto& producer = *input->incoming.from;
				const RenderGraph::NodeT& producerNode = *producer.owner;
				const RenderGraph::PassPort& producerPort = producer.data;

				if (const RenderGraph::DataBody* data = producerNode.data.Data())
				{
					const std::string key = ResourceKey(producerNode.data.id, producerPort.name);
					if (IsSamplerPortType(input->data.type))
					{
						RenderPlanImageAccess access;
						access.resourceKey = key;
						access.resourcePort = producerPort.name;
						access.dataKind = data->kind;
						access.usage = GraphImageUsage::SampledRead;
						access.phase = GraphAccessPhase::Pass;
						access.timing = GraphAccessTiming::Before;
						access.optional = input->data.optional;
						access.refineDepthSampledRead = true;
						if (const RenderPlanPortOverride* override =
						        FindOverride(entry.overrides, input->data.name, PortDirection::Input))
							ApplyOverride(*override, access);
						entry.images.push_back(std::move(access));
					}
					else if (IsBufferPortType(input->data.type))
					{
						// NeuralPass collects its own per-port buffer accesses at
						// NeuralRead/NeuralWrite phases; emitting a static
						// ShaderRead/Pass access here would duplicate and
						// mis-phase them.
						if (dynamic_cast<const NeuralPass*>(body->pass) != nullptr)
							continue;
						RenderPlanBufferAccess access;
						access.resourceKey = key;
						access.resourcePort = producerPort.name;
						access.dataKind = data->kind;
						access.usage = GraphBufferUsage::ShaderRead;
						access.phase = GraphAccessPhase::Pass;
						access.timing = GraphAccessTiming::Before;
						access.optional = input->data.optional;
						entry.buffers.push_back(std::move(access));
					}
					continue;
				}

				if (!producerPort.tag || IsLogicalTag(*producerPort.tag))
					continue;

				if (!IsSamplerPortType(input->data.type))
				{
					throw std::runtime_error(
						"RenderGraph::Compile: node '" + node->data.id + "' input '"
						+ input->data.name + "' requires a sampler for image resource '"
						+ ResourceKey(producerNode.data.id, producerPort.name) + "'");
				}

				RenderPlanImageAccess access;
				access.resourceKey = ResourceKey(producerNode.data.id, producerPort.name);
				access.resourcePort = producerPort.name;
				access.usage = GraphImageUsage::SampledRead;
				access.phase = GraphAccessPhase::Pass;
				access.timing = GraphAccessTiming::Before;
				access.refineDepthSampledRead = true;
				if (const RenderPlanPortOverride* override =
				        FindOverride(entry.overrides, input->data.name, PortDirection::Input))
					ApplyOverride(*override, access);
				entry.images.push_back(std::move(access));
			}

			for (const auto& output : node->outputs)
			{
				const RenderGraph::PassPort& port = output->data;
				if (!port.tag || IsLogicalTag(*port.tag))
					continue;
				if (IsNonImageOutputType(port.type))
					continue;

				GraphImageUsage usage;
				if (IsStorageImagePortType(port.type))
					usage = GraphImageUsage::StorageWrite;
				else if (port.type == "d32_sfloat")
					usage = GraphImageUsage::DepthAttachment;
				else
					usage = GraphImageUsage::ColorAttachment;

				RenderPlanImageAccess access;
				access.resourceKey = ResourceKey(node->data.id, port.name);
				access.resourcePort = port.name;
				access.usage = usage;
				access.phase = GraphAccessPhase::Pass;
				access.timing = GraphAccessTiming::Before;
				access.ownOutput = true;
				if (const RenderPlanPortOverride* override =
				        FindOverride(entry.overrides, port.name, PortDirection::Output))
					ApplyOverride(*override, access);
				entry.images.push_back(std::move(access));
			}

			GroupAccessListByPhase(entry.images);
			GroupAccessListByPhase(entry.buffers);
		}

		m_nodes.push_back(std::move(entry));
	}
}

void RenderExecutionPlan::Clear()
{
	m_nodes.clear();
}

const RenderPlanNode* RenderExecutionPlan::FindNode(const std::string_view nodeId) const
{
	for (const RenderPlanNode& node : m_nodes)
		if (node.nodeId == nodeId)
			return &node;
	return nullptr;
}

GraphNodeAccess ResolveRenderPlanNodeAccess(const RenderPlanNode& node,
                                            RenderCache& cache,
                                            const RenderContext& ctx)
{
	GraphNodeAccess access;
	const vk::Extent2D extent{ctx.width, ctx.height};

	for (const RenderPlanImageAccess& descriptor : node.images)
	{
		Image* image = nullptr;
		if (!descriptor.dataKind.empty())
		{
			const DataOutputResolution resolved =
				ResolveDataOutput(descriptor.dataKind, descriptor.resourcePort, cache, ctx);
			if (!resolved.valid())
			{
				if (descriptor.optional)
					continue;
				throw std::runtime_error(
					"RenderGraph::Execute: data output '" + descriptor.resourceKey + "' is unavailable");
			}
			if (!resolved.IsImage())
			{
				if (descriptor.optional)
					continue;
				throw std::runtime_error(
					"RenderGraph::Execute: data output '" + descriptor.resourceKey
					+ "' does not provide an image");
			}
			image = resolved.trackedImage;
			if (!image)
				continue;
		}
		else if (descriptor.ownOutput)
		{
			image = &cache.GetResource(descriptor.resourceKey, extent);
		}
		else
		{
			image = cache.FindPlannedResource(descriptor.resourceKey);
			if (!image)
			{
				const GraphOutputTag* tag = cache.GetResourceTag(descriptor.resourceKey);
				if (tag && IsLogicalTag(*tag))
					continue;
				throw std::runtime_error(
					"RenderGraph::Execute: missing resource '" + descriptor.resourceKey + "'");
			}
		}

		if (!image)
			continue;

		GraphImageAccess imageAccess;
		imageAccess.image = image;
		imageAccess.usage = descriptor.usage;
		if (descriptor.refineDepthSampledRead && IsDepthImageFormat(image->Format()))
			imageAccess.usage = GraphImageUsage::DepthSampledRead;
		imageAccess.phase = descriptor.phase;
		imageAccess.timing = descriptor.timing;
		imageAccess.clearWhenUndefined = descriptor.clearWhenUndefined;
		access.images.push_back(imageAccess);
	}

	for (const RenderPlanBufferAccess& descriptor : node.buffers)
	{
		if (descriptor.dataKind.empty())
			continue;

		const DataOutputResolution resolved =
			ResolveDataOutput(descriptor.dataKind, descriptor.resourcePort, cache, ctx);
		if (!resolved.valid())
		{
			if (descriptor.optional)
				continue;
			throw std::runtime_error(
				"RenderGraph::Execute: data output '" + descriptor.resourceKey + "' is unavailable");
		}
		if (!resolved.IsBuffer())
		{
			if (descriptor.optional)
				continue;
			throw std::runtime_error(
				"RenderGraph::Execute: data output '" + descriptor.resourceKey
				+ "' does not provide a buffer");
		}
		if (!resolved.trackedBuffer)
			continue;

		GraphBufferAccess bufferAccess;
		bufferAccess.buffer = resolved.trackedBuffer;
		bufferAccess.usage = descriptor.usage;
		bufferAccess.phase = descriptor.phase;
		bufferAccess.timing = descriptor.timing;
		access.buffers.push_back(bufferAccess);
	}

	return access;
}

void GroupGraphAccessesByPhase(GraphNodeAccess& access)
{
	GroupAccessListByPhase(access.images);
	GroupAccessListByPhase(access.buffers);
}

} // namespace neurus
