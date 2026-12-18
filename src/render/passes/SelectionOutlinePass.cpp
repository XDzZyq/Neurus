/**
 * @file SelectionOutlinePass.cpp
 * @brief Selected-object edge highlight compute pass implementation.
 */

#include "RenderCache.hpp"
#include "passes/SelectionOutlinePass.hpp"

#include "../PipelineBuilder.hpp"
#include "Image.hpp"
#include "render/render_graph/DescriptorBinder.hpp"
#include "render_api/RenderContext.hpp"
#include "render_api/RenderFrameSnapshot.hpp"
#include "shader/ShaderLibrary.hpp"
#include "shader/ComputeShader.hpp"

#include "core/Log.hpp"

#include "scene/Scene.hpp"

#include <stdexcept>
#include <string>

namespace neurus {

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

SelectionOutlinePass::SelectionOutlinePass(const vk::raii::Device& device,
                                           const vk::raii::PhysicalDevice& physicalDevice,
                                           uint32_t numSets)
	: ComputePass(device, physicalDevice,
	              SelectionOutlinePass::CreateDescriptorSetLayout(device), numSets)
	// --- Self-load compute shader via ShaderLibrary ---
	, p_shader(
		ShaderLibrary::LoadBuiltInComputeShader("selection_outline",
		                                  "res/shaders/compute/selection_outline.comp.glsl"))
{
	BuildPipeline(device, "SelectionOutlinePass");

	NEURUS_LOG("[SelectionOutlinePass] numSets=" << numSets
	           << " shader=" << (p_shader ? "OK" : "FAIL"));

#ifdef _DEBUG
	for (uint32_t i = 0; i < numSets; ++i)
	{
		const std::string dsName = "SelectionOutlinePass_Set" + std::to_string(i);
		p_descriptorSets[i].SetDebugName(dsName.c_str());
	}
#endif
}

// ---------------------------------------------------------------------------
// Descriptor set layout
// ---------------------------------------------------------------------------

DescriptorSetLayout SelectionOutlinePass::CreateDescriptorSetLayout(const vk::raii::Device& device)
{
	return BuildLayout()
		// IDBuffer input (combined image sampler, usampler2D)
		.AddBinding(0,
		            vk::DescriptorType::eCombinedImageSampler,
		            vk::ShaderStageFlagBits::eCompute)
		// SelectionOutline output (storage image, R8)
		.AddBinding(1,
		            vk::DescriptorType::eStorageImage,
		            vk::ShaderStageFlagBits::eCompute)
		.Build(device);
}

// ---------------------------------------------------------------------------
// Pipeline creation
// ---------------------------------------------------------------------------

void SelectionOutlinePass::BuildPipeline(const vk::raii::Device& device,
                                         const std::string& debugName)
{
	if (!p_shader)
	{
		throw std::runtime_error("SelectionOutlinePass: Compute shader not loaded or invalid");
	}

	auto spv = ShaderLibrary::Compile(p_shader->GetStage(ShaderType::COMPUTE),
	                                  ShaderType::COMPUTE, debugName);
	vk::ShaderModuleCreateInfo smCI({}, spv);
	vk::raii::ShaderModule module(device, smCI);
	vk::PipelineShaderStageCreateInfo stageCI({}, vk::ShaderStageFlagBits::eCompute, *module, "main");

	vk::PushConstantRange pushRange(
		vk::ShaderStageFlagBits::eCompute,
		0,
		sizeof(uint32_t));  // activeObjectId

	PipelineBuilder builder;
	p_pipelines.push_back(
		builder.AddShaderStage(stageCI)
			.SetDebugName(debugName.c_str())
			.AddDescriptorSetLayout(*p_descriptorSetLayout.layout())
			.AddPushConstantRange(pushRange)
			.BuildComputePipeline(device));
}

// ---------------------------------------------------------------------------
// I/O declaration
// ---------------------------------------------------------------------------

PassIO SelectionOutlinePass::GetIO() const
{
	PassIO io;
	io.name = "SelectionOutlinePass";
	io.reads = {
		{AttachmentName::IDBuffer, 0,
		 vk::DescriptorType::eCombinedImageSampler,
		 vk::ImageLayout::eShaderReadOnlyOptimal},
	};
	io.writes = {
		{AttachmentName::SelectionOutline, 1,
		 vk::DescriptorType::eStorageImage,
		 vk::ImageLayout::eGeneral},
	};
	return io;
}

void SelectionOutlinePass::CollectGraphAccesses(const PassFrame& frame,
                                                std::vector<GraphImageAccess>& images,
                                                std::vector<GraphBufferAccess>& /*buffers*/) const
{
	if (!frame.ctx.Frame().HasScene())
		return;

	const vk::Extent2D extent{frame.ctx.width, frame.ctx.height};

	GraphImageAccess idAccess;
	idAccess.image = &frame.cache.GetAttachment(AttachmentName::IDBuffer, extent);
	idAccess.usage = GraphImageUsage::SampledRead;
	idAccess.phase = GraphAccessPhase::Pass;
	idAccess.timing = GraphAccessTiming::Before;
	images.push_back(idAccess);

	GraphImageAccess outlineAccess;
	outlineAccess.image = &frame.cache.GetAttachment(AttachmentName::SelectionOutline, extent);
	outlineAccess.usage = GraphImageUsage::StorageWrite;
	outlineAccess.phase = GraphAccessPhase::Pass;
	outlineAccess.timing = GraphAccessTiming::Before;
	images.push_back(outlineAccess);
}

// ---------------------------------------------------------------------------
// Descriptor writes
// ---------------------------------------------------------------------------

void SelectionOutlinePass::WriteDescriptors(uint32_t setIndex, vk::Extent2D extent, RenderCache& cache)
{
	// Image bindings are derived from GetIO(), so the binding list lives in
	// exactly one place.
	const PassIO io = GetIO();
	DescriptorBinder::BindImages(p_descriptorSets[setIndex],
	                             io.reads, io.writes,
	                             cache, extent, *p_sampler);
}

// ---------------------------------------------------------------------------
// Record
// ---------------------------------------------------------------------------

PassStats SelectionOutlinePass::Record(vk::CommandBuffer cmdBuf, RenderCache& cache, const RenderContext& ctx)
{
	PassStats stats{};

	// A frame recorded before a scene exists is legal, and the push constant
	// below reads the active selection off the frame snapshot.
	const RenderFrameSnapshot& frame = ctx.Frame();
	if (!frame.HasScene())
	{
		NEURUS_LOG("[SelectionOutlinePass] No scene, skipping");
		return stats;
	}

	const vk::Extent2D renderExtent{ctx.width, ctx.height};
	const uint32_t    frameIndex   = ctx.frameIndex;

	WriteDescriptors(frameIndex, renderExtent, cache);

	cmdBuf.bindPipeline(vk::PipelineBindPoint::eCompute, *p_pipelines[0].pipeline);

	cmdBuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute,
	                          *p_pipelines[0].pipelineLayout,
	                          0,                                    // firstSet
	                          {p_descriptorSets[frameIndex].handle()},
	                          {});

	{
		// The snapshot carries the selected object's UID directly, and 0 means
		// none - the same value this pass pushes for "nothing selected", so the
		// null branch collapses into the ordinary path.
		const uint32_t activeObjectId = static_cast<uint32_t>(frame.activeObjectId);

		cmdBuf.pushConstants<uint32_t>(
			*p_pipelines[0].pipelineLayout,
			vk::ShaderStageFlagBits::eCompute,
			0,
			activeObjectId);
	}

	const uint32_t groupCountX = (renderExtent.width  + 15) / 16;
	const uint32_t groupCountY = (renderExtent.height + 15) / 16;
	++stats.dispatches;
	cmdBuf.dispatch(groupCountX, groupCountY, 1);

	// The planner transitions SelectionOutline from ShaderWrite to ColorShaderRead
	// before its downstream sampler consumer.

	return stats;
}

} // namespace neurus
