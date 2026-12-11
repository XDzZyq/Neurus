#include "render/passes/CustomComputePass.hpp"

#include "asset/data/render_graph/CPUPorts.hpp"
#include "asset/data/render_graph/DataKinds.hpp"
#include "render/Barrier.hpp"
#include "render/DescriptorLayout.hpp"
#include "render/Image.hpp"
#include "render/PipelineBuilder.hpp"
#include "render/render_graph/ResourceTag.hpp"
#include "render/resources/ShaderGPU.hpp"

#include <cstdint>
#include <stdexcept>
#include <utility>

namespace neurus {
namespace {

/// Check GPU-dependent limits before constructing a layout or pipeline for the candidate.
const ShaderGPU& requireComputeShader(const std::shared_ptr<const ShaderGPU>& shader,
                                     const vk::raii::PhysicalDevice& physicalDevice)
{
	const auto& selected = RequireShader(shader);
	if (selected.GetType() != ShaderType::COMPUTE || !selected.HasStage(ShaderType::COMPUTE)
	    || selected.HasStage(ShaderType::VERTEX) || selected.HasStage(ShaderType::FRAGMENT)
	    || selected.HasStage(ShaderType::GEOMETRY))
		throw std::invalid_argument("CustomComputePass requires exactly one compute stage");

	const auto& ir = selected.GetStage(ShaderType::COMPUTE).parsed;
	const auto limits = physicalDevice.getProperties().limits;
	for (const auto& block : ir.ubuffer_list)
		if (!IsDataResourceBlock(block))
			throw std::invalid_argument("CustomComputePass has an unsupported uniform buffer");
	if (ir.local_size_x == 0 || ir.local_size_y == 0 || ir.local_size_z != 1
	    || ir.local_size_x > limits.maxComputeWorkGroupSize[0]
	    || ir.local_size_y > limits.maxComputeWorkGroupSize[1]
	    || uint64_t(ir.local_size_x) * ir.local_size_y > limits.maxComputeWorkGroupInvocations)
		throw std::invalid_argument("CustomComputePass workgroup size exceeds device limits or is not two-dimensional");

	uint32_t sampledImages = 0, storageImages = 0;
	for (const auto& uniform : ir.uniform_list)
	{
		const auto type = uniform.actualType.empty() ? ShaderStruct::ParseType(uniform.type) : uniform.actualType;
		if (type == "sampler2D")
		{
			++sampledImages;
			continue;
		}
		if (type != "image2D")
			throw std::invalid_argument("CustomComputePass requires sampled or storage 2D images");
		const auto tag = CustomComputeOutputTag(uniform.imageFormat);
		if (!tag)
			throw std::invalid_argument("CustomComputePass has an unsupported output format");
		const auto supported = physicalDevice.getFormatProperties(FormatFromTag(*tag)).optimalTilingFeatures;
		const auto required = vk::FormatFeatureFlagBits::eStorageImage | vk::FormatFeatureFlagBits::eSampledImage;
		if ((supported & required) != required)
			throw std::invalid_argument("CustomComputePass output format is not supported by the device");
		++storageImages;
	}
	if (ir.ubuffer_list.size() > limits.maxPerStageDescriptorUniformBuffers
	    || ir.ubuffer_list.size() > limits.maxDescriptorSetUniformBuffers
	    || sampledImages > limits.maxPerStageDescriptorSamplers
	    || sampledImages > limits.maxPerStageDescriptorSampledImages
	    || sampledImages > limits.maxDescriptorSetSamplers
	    || sampledImages > limits.maxDescriptorSetSampledImages
	    || storageImages > limits.maxPerStageDescriptorStorageImages
	    || storageImages > limits.maxDescriptorSetStorageImages
	    || sampledImages + storageImages + ir.ubuffer_list.size() > limits.maxPerStageResources)
		throw std::invalid_argument("CustomComputePass image bindings exceed device limits");
	return selected;
}

} // namespace

CustomComputePass::CustomComputePass(const vk::raii::Device& device,
                                     const vk::raii::PhysicalDevice& physicalDevice,
                                     uint32_t numSets,
                                     std::shared_ptr<const ShaderGPU> shader)
	: ComputePass(device, physicalDevice,
	              MakeDescriptorLayout(device, requireComputeShader(shader, physicalDevice)), numSets)
	, m_shader(std::move(shader))
{
	const auto& ir = m_shader->GetStage(ShaderType::COMPUTE).parsed;
	m_localSize = {ir.local_size_x, ir.local_size_y};
	const auto limits = physicalDevice.getProperties().limits;
	m_maxGroupCount = {limits.maxComputeWorkGroupCount[0], limits.maxComputeWorkGroupCount[1]};
	for (const auto& uniform : ir.uniform_list)
	{
		const auto type = uniform.actualType.empty() ? ShaderStruct::ParseType(uniform.type) : uniform.actualType;
		(type == "sampler2D" ? m_inputs : m_outputs).push_back(uniform.name);
	}
	BuildPipeline(device, "CustomComputePass");
}

void CustomComputePass::BuildPipeline(const vk::raii::Device& device, const std::string& debugName)
{
	const vk::PipelineShaderStageCreateInfo stage({}, vk::ShaderStageFlagBits::eCompute,
	                                             m_shader->Module(ShaderType::COMPUTE), "main");
	p_pipelines.push_back(PipelineBuilder()
		.AddShaderStage(stage)
		.SetDebugName(debugName.c_str())
		.AddDescriptorSetLayout(*p_descriptorSetLayout.layout())
		.BuildComputePipeline(device));
}

PassStats CustomComputePass::Record(vk::CommandBuffer cmdBuf, const PassFrame& frame)
{
	for (const auto& block : m_shader->GetStage(ShaderType::COMPUTE).parsed.ubuffer_list)
	{
		const auto& name = block.varName.empty() ? block.name : block.varName;
		const auto* camera = frame.resources.InputBuffer(name);
		if (!camera || !camera->buffer)
			throw std::runtime_error("CustomComputePass camera input '" + name + "' is unavailable");
	}
	const vk::Extent2D extent{frame.ctx.width, frame.ctx.height};
	const uint32_t gx = extent.width / m_localSize[0] + (extent.width % m_localSize[0] != 0);
	const uint32_t gy = extent.height / m_localSize[1] + (extent.height % m_localSize[1] != 0);
	if (gx > m_maxGroupCount[0] || gy > m_maxGroupCount[1])
		throw std::runtime_error("CustomComputePass dispatch exceeds device limits");

	for (const auto& name : m_inputs)
	{
		auto* image = frame.resources.Input(name);
		if (!image || image->Extent() != extent)
			throw std::runtime_error("CustomComputePass input '" + name + "' is missing or has an incompatible extent");
		Barrier::Transition(cmdBuf, *image, ImageState::ColorShaderRead);
	}
	for (const auto& name : m_outputs)
	{
		auto* image = frame.resources.Output(name);
		if (!image || image->Extent() != extent)
			throw std::runtime_error("CustomComputePass output '" + name + "' is missing or has an incompatible extent");
		Barrier::Transition(cmdBuf, *image, ImageState::ShaderWrite);
	}

	const auto fi = frame.frameIndex % p_descriptorSets.size();
	cmdBuf.bindPipeline(vk::PipelineBindPoint::eCompute, *p_pipelines[0].pipeline);
	cmdBuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *p_pipelines[0].pipelineLayout,
	                          0, {p_descriptorSets[fi].handle()}, {});
	cmdBuf.dispatch(gx, gy, 1);
	return {0, 1};
}

PassIO CustomComputePass::GetIO() const
{
	PassIO io;
	io.name = "CustomComputePass";
	return io;
}

std::vector<const ShaderGPU*> CustomComputePass::GetShaders() const
{
	return {m_shader.get()};
}

} // namespace neurus
