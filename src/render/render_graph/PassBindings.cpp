/**
 * @file PassBindings.cpp
 * @brief Descriptor writes shared by the graph and its helper tests.
 */

#include "render_graph/PassBindings.hpp"

#include "../DescriptorManager.hpp"
#include "../Image.hpp"

#include <algorithm>
#include <stdexcept>

namespace neurus {

void AppendImageBinding(std::vector<GraphImageBinding>& bindings, std::string_view name,
                        PortDirection direction, std::string_view type, uint32_t binding,
                        std::span<const uint32_t> selfManaged)
{
	if (std::ranges::find(selfManaged, binding) != selfManaged.end())
		return;
	if (direction == PortDirection::Input && IsSamplerPortType(type))
	{
		bindings.push_back({std::string(name), direction, binding, vk::DescriptorType::eCombinedImageSampler,
		                    vk::ImageLayout::eShaderReadOnlyOptimal});
	}
	else if (direction == PortDirection::Output && IsStorageImagePortType(type))
	{
		bindings.push_back({std::string(name), direction, binding, vk::DescriptorType::eStorageImage,
		                    vk::ImageLayout::eGeneral});
	}
}

void WritePassBindings(Pass& pass,
                       RenderCache& cache,
                       const RenderContext& ctx,
                       const PassResources& resources,
                       const std::span<const GraphImageBinding> bindings,
                       const std::span<const GraphBufferPortBinding> bufferBindings)
{
	auto sets = pass.GraphDescriptorSets(ctx.frameIndex);
	std::erase(sets, nullptr);
	if (sets.empty())
		return;

	const vk::Sampler sampler = pass.GraphSampler();

	for (const GraphImageBinding& binding : bindings)
	{
		const Image* image = binding.direction == PortDirection::Input
		                         ? resources.Input(binding.port)
		                         : resources.Output(binding.port);
		if (!image)
			continue;

		const vk::Sampler bound =
			binding.type == vk::DescriptorType::eCombinedImageSampler
				? sampler
				: vk::Sampler{};

		for (auto* set : sets)
			set->WriteImage(binding.binding,
			                vk::DescriptorImageInfo(bound, *image->ImageViewHandle(),
			                                        binding.layout),
			                binding.type);
	}

	for (const auto& binding : bufferBindings)
	{
		const auto* buffer = resources.InputBuffer(binding.port);
		if (!buffer || !buffer->buffer)
			throw std::runtime_error("Graph buffer input '" + binding.port + "' is unavailable");
		for (auto* set : sets)
			set->WriteBuffer(binding.binding, *buffer, binding.type);
	}

	std::vector<GraphBufferBinding> buffers;
	pass.CollectGraphBuffers(cache, ctx.frameIndex, buffers);
	for (const GraphBufferBinding& buffer : buffers)
	{
		if (buffer.info.buffer)
			for (auto* set : sets)
				set->WriteBuffer(buffer.binding, buffer.info, buffer.type);
	}

	std::vector<GraphExternalImage> externals;
	pass.CollectGraphExternalImages(cache, ctx, externals);
	for (const GraphExternalImage& external : externals)
	{
		if (external.info.imageView)
			for (auto* set : sets)
				set->WriteImage(external.binding, external.info, external.type);
	}
}

} // namespace neurus
