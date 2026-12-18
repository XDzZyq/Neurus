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

std::optional<vk::DescriptorType> BufferPortDescriptorTypeOf(const std::string_view type)
{
	const auto descriptor = BufferPortDescriptorFor(type);
	if (!descriptor)
		return std::nullopt;
	switch (*descriptor)
	{
	case BufferPortDescriptor::UniformBuffer:
		return vk::DescriptorType::eUniformBuffer;
	case BufferPortDescriptor::StorageBuffer:
		return vk::DescriptorType::eStorageBuffer;
	}
	return std::nullopt;
}

void WritePassBindings(Pass& pass,
                       RenderCache& cache,
                       const RenderContext& ctx,
                       const PassResources& resources,
                       const std::span<const GraphImageBinding> bindings,
                       const std::span<const GraphBufferPortBinding> bufferBindings)
{
	DescriptorSet* set = pass.GraphDescriptorSet(ctx.frameIndex);
	if (!set)
		return;

	std::optional<vk::Sampler> passSampler;
	const auto resolvePassSampler = [&]() -> vk::Sampler
	{
		if (!passSampler)
			passSampler = pass.GraphSampler();
		return *passSampler;
	};

	for (const GraphImageBinding& binding : bindings)
	{
		if (binding.direction == PortDirection::Input)
		{
			if (const DataInputImageDescriptor* data = resources.InputImageDescriptor(binding.port))
			{
				set->WriteImage(binding.binding, data->info, data->type);
				continue;
			}
		}

		const Image* image = binding.direction == PortDirection::Input
		                         ? resources.Input(binding.port)
		                         : resources.Output(binding.port);
		if (!image)
			continue;

		const vk::Sampler bound =
			binding.type == vk::DescriptorType::eCombinedImageSampler
				? resolvePassSampler()
				: vk::Sampler{};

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
		set->WriteBuffer(binding.binding, *buffer, binding.type);
	}

	std::vector<GraphBufferBinding> buffers;
	pass.CollectGraphBuffers(cache, ctx.frameIndex, buffers);
	for (const GraphBufferBinding& buffer : buffers)
	{
		if (buffer.info.buffer)
			set->WriteBuffer(buffer.binding, buffer.info, buffer.type);
	}

	std::vector<GraphExternalImage> externals;
	pass.CollectGraphExternalImages(cache, ctx, externals);
	for (const GraphExternalImage& external : externals)
	{
		if (external.info.imageView)
			set->WriteImage(external.binding, external.info, external.type);
	}
}

} // namespace neurus
