/**
 * @file GeometryPass.cpp
 * @brief G-Buffer geometry pass implementation.
 */

#include "passes/GeometryPass.hpp"
#include "asset/data/render_graph/PassKinds.hpp"

#include "passes/Pass.hpp"
#include "RenderCache.hpp"
#include "render_api/RenderContext.hpp"
#include "render/Barrier.hpp"
#include "PipelineBuilder.hpp"
#include "DescriptorLayout.hpp"


#include "core/Log.hpp"

#include "../resources/MeshGPU.hpp"
#include "render_api/RenderFrameSnapshot.hpp"
#include "render_api/RenderRequests.hpp"

#include <array>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace neurus {

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

GeometryPass::GeometryPass(RenderCache& cache, const vk::raii::Device& device,
                           const vk::raii::PhysicalDevice& physicalDevice)
	: GeometryPass(device, physicalDevice,
	               cache.EnsureDefaultShader(kGeometryShaders[0].name))
{
}

GeometryPass::GeometryPass(const vk::raii::Device& device,
                           const vk::raii::PhysicalDevice& physicalDevice,
                           std::shared_ptr<const ShaderGPU> shader)
	// --- Descriptor set layout ---
	: p_cameraLayout(MakeDescriptorLayout(device, RequireShader(shader)))
	// --- Descriptor pool (1 set, 1 UBO) ---
	, p_descriptorPool(device,
	                   1,
	                   DescriptorPool::CalculatePoolSizes({&p_cameraLayout}, 1))
	// --- Camera descriptor set (allocated from pool) ---
	, p_cameraDescriptorSet(std::move(
	      p_descriptorPool.Allocate(p_cameraLayout, 1).front()))
	// --- Cached uploaded shader modules ---
	, p_shader(std::move(shader))
{
	p_device = &device;
	p_physicalDevice = &physicalDevice;

	// The camera UBO lives in the cache, so binding 0 is written in Record()
	// rather than here. With one frame in flight the handle never actually
	// changes, but writing it per frame keeps this pass correct if the UBO
	// ever becomes a ring.

#ifdef _DEBUG
	p_cameraDescriptorSet.SetDebugName("GeometryPass_CameraSet");
#endif

	p_vertexLayout.AddAttribute(0, vk::Format::eR32G32B32Sfloat, 0);   // pos @ 0
	p_vertexLayout.AddAttribute(1, vk::Format::eR32G32B32Sfloat, 12);  // normal @ 12
	p_vertexLayout.AddAttribute(2, vk::Format::eR32G32Sfloat, 24);      // uv @ 24

	BuildPipeline(device, "GeometryPass");

	NEURUS_LOG("[GeometryPass] shader=" << (p_shader ? "OK" : "FAIL")
	          << " colorAttachments=7"
	          << " depthAttachments=1"
	          << " vertexStride=" << p_vertexLayout.GetStride());
}

// ---------------------------------------------------------------------------
// Pipeline creation
// ---------------------------------------------------------------------------

void GeometryPass::BuildPipeline(const vk::raii::Device& device,
                                  const std::string& debugName)
{
	if (!p_shader)
	{
		throw std::runtime_error("GeometryPass: Render shader not loaded or invalid");
	}

	const auto vertModule = p_shader->Module(ShaderType::VERTEX);
	const auto fragModule = p_shader->Module(ShaderType::FRAGMENT);
	vk::PipelineShaderStageCreateInfo vertStageCI({}, vk::ShaderStageFlagBits::eVertex, vertModule, "main");
	vk::PipelineShaderStageCreateInfo fragStageCI({}, vk::ShaderStageFlagBits::eFragment, fragModule, "main");

	PipelineBuilder builder;
	builder.SetDebugName(debugName.c_str())
	       .AddShaderStage(vertStageCI)
	       .AddShaderStage(fragStageCI);
	ConfigureGBufferPipeline(builder);
	p_pipelines.push_back(builder.BuildGraphicsPipeline(device));
}

// ---------------------------------------------------------------------------
// Shared G-Buffer pipeline configuration
// ---------------------------------------------------------------------------

void GeometryPass::ConfigureGBufferPipeline(PipelineBuilder& builder)
{
	static const vk::PipelineColorBlendAttachmentState kBlendNone(
		VK_FALSE, vk::BlendFactor::eOne, vk::BlendFactor::eZero, vk::BlendOp::eAdd,
		vk::BlendFactor::eOne, vk::BlendFactor::eZero, vk::BlendOp::eAdd,
		vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
		vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA);

	builder.SetColorFormats({
		vk::Format::eR16G16B16A16Sfloat,
		vk::Format::eR16G16B16A16Sfloat,
		vk::Format::eR8G8B8A8Srgb,
		vk::Format::eR8G8B8A8Unorm,
		vk::Format::eR32Uint,
		vk::Format::eR16G16B16A16Sfloat,
		vk::Format::eR32Sfloat
	});
	builder.SetDepthFormat(vk::Format::eD32Sfloat);
	builder.SetDepthStencil(true, true, vk::CompareOp::eLess);
	builder.SetVertexInput(p_vertexLayout);
	builder.AddDescriptorSetLayout(*p_cameraLayout.layout());

	vk::PushConstantRange pushRange = MakePushConstantRange(
		*p_shader, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment);
	builder.SetPushConstantRanges({pushRange});

	builder.SetInputAssembly(vk::PrimitiveTopology::eTriangleList);
	builder.SetRasterization(vk::PolygonMode::eFill,
	                         vk::CullModeFlagBits::eNone,
	                         vk::FrontFace::eClockwise);
	builder.SetMultisampling();

	for (int i = 0; i < 7; ++i)
		builder.AddColorBlendAttachment(kBlendNone);
}

// ---------------------------------------------------------------------------
// Per-mesh custom pipeline creation
// ---------------------------------------------------------------------------

Pipeline GeometryPass::CreatePerMeshPipeline(const ShaderGPU& shader)
{
	PipelineBuilder builder;
	builder.SetDebugName("PerMeshPipeline")
	       .AddShaderStage(vk::PipelineShaderStageCreateInfo(
		       {}, vk::ShaderStageFlagBits::eVertex, shader.Module(ShaderType::VERTEX), "main"))
	       .AddShaderStage(vk::PipelineShaderStageCreateInfo(
		       {}, vk::ShaderStageFlagBits::eFragment, shader.Module(ShaderType::FRAGMENT), "main"));
	ConfigureGBufferPipeline(builder);
	return builder.BuildGraphicsPipeline(*p_device);
}

Pipeline* GeometryPass::ResolveMeshPipeline(RenderCache& cache, int shaderId, int version)
{
	auto* warmed = cache.GetPipelineCache().GetPipeline(shaderId, version);
	if (!warmed)
		return nullptr;
	const auto shader = cache.GetShader(shaderId);
	if (!shader || shader->GetVersion() != version
	    || !shader->HasStage(ShaderType::VERTEX) || !shader->HasStage(ShaderType::FRAGMENT))
		return nullptr;
	const auto key = std::pair{shaderId, version};
	if (const auto found = p_meshPipelineVariants.find(key); found != p_meshPipelineVariants.end())
		return &found->second;

	const std::array<const ShaderGPU*, 1> selected = {shader.get()};
	const std::array<const ShaderGPU*, 1> expected = {p_shader.get()};
	const auto required = ReflectDescriptorLayout(selected).bindings;
	const auto& available = p_cameraLayout.bindings();
	const bool compatible = std::ranges::all_of(required, [&](const auto& binding) {
		return std::ranges::any_of(available, [&](const auto& candidate) {
			return candidate.binding == binding.binding && candidate.descriptorType == binding.descriptorType
			    && candidate.descriptorCount == binding.descriptorCount
			    && (candidate.stageFlags & binding.stageFlags) == binding.stageFlags;
		});
	});
	if (!compatible || PushConstantRangeFromShaders(selected, vk::ShaderStageFlagBits::eAll).size
	    != PushConstantRangeFromShaders(expected, vk::ShaderStageFlagBits::eAll).size)
	{
		if (p_reportedMissingPipelines.insert(shaderId).second)
			NEURUS_ERR("[GeometryPass] Rejected warmed mesh shader " << shaderId
			           << ": uploaded bindings or push constants exceed the selected G-Buffer contract");
		return nullptr;
	}
	if (required == available)
		return warmed;

	// Global pipelines use the canonical G-Buffer layout. Descriptor sets with
	// additional graph resources require a pipeline built with this pass's layout.
	auto variant = CreatePerMeshPipeline(*shader);
	if (!*variant.pipeline)
		return nullptr;
	return &p_meshPipelineVariants.emplace(key, std::move(variant)).first->second;
}

// ---------------------------------------------------------------------------
// Per-mesh pipeline warm (render thread, before recording)
// ---------------------------------------------------------------------------

bool GeometryPass::EnsureMeshPipeline(RenderCache& cache, const render::EnsurePipelineRequest& request)
{
	PipelineCache& pipelines = cache.GetPipelineCache();
	if (pipelines.GetPipeline(request.shaderId, request.version))
		return true;

	const auto shader = cache.GetShader(request.shaderId);
	if (!shader || shader->GetVersion() != request.version
		|| !shader->HasStage(ShaderType::VERTEX) || !shader->HasStage(ShaderType::FRAGMENT))
		return false;

	const std::array<const ShaderGPU*, 1> selected = {shader.get()};
	const std::array<const ShaderGPU*, 1> expected = {p_shader.get()};
	if (ReflectDescriptorLayout(selected).bindings != ReflectDescriptorLayout(expected).bindings
		|| PushConstantRangeFromShaders(selected, vk::ShaderStageFlagBits::eAll).size
			!= PushConstantRangeFromShaders(expected, vk::ShaderStageFlagBits::eAll).size)
	{
		NEURUS_ERR("[GeometryPass] Rejected mesh shader " << request.shaderId
		           << ": uploaded bindings or push constants differ from the G-Buffer contract");
		return false;
	}

	Pipeline pipeline = CreatePerMeshPipeline(*shader);
	if (!*pipeline.pipeline)
		return false;

	pipelines.UsePipeline(request.shaderId, std::move(pipeline), request.version);
	p_reportedMissingPipelines.erase(request.shaderId);
	NEURUS_LOG("[GeometryPass] Warmed per-mesh pipeline for shaderId="
	           << request.shaderId << " version=" << request.version);
	return true;
}

// ---------------------------------------------------------------------------
// Record
// ---------------------------------------------------------------------------

PassStats GeometryPass::Record(vk::CommandBuffer cmdBuf, const PassFrame& frame)
{
	PassStats stats{};

	const RenderFrameSnapshot& snapshot = frame.ctx.Frame();

	const vk::Extent2D renderExtent{frame.ctx.width, frame.ctx.height};

	Image* gPosition          = frame.resources.Output("gPosition");
	Image* gNormal            = frame.resources.Output("gNormal");
	Image* gAlbedo            = frame.resources.Output("gAlbedo");
	Image* gMetallicRoughness = frame.resources.Output("gMetallicRoughness");
	Image* gObjectID          = frame.resources.Output("gObjectID");
	Image* gEmissionColor     = frame.resources.Output("gEmissionColor");
	Image* gEmissionStrength  = frame.resources.Output("gEmissionStrength");
	Image* depth              = frame.resources.Output("depth");
	if (!gPosition || !gNormal || !gAlbedo || !gMetallicRoughness || !gObjectID
	    || !gEmissionColor || !gEmissionStrength || !depth)
	{
		NEURUS_ERR("[GeometryPass] graph did not provide the G-Buffer output set");
		return stats;
	}

	// The graph resolves the connected Camera output and writes its descriptor.
	const auto* camera = frame.resources.InputBuffer("camera");
	if (!camera || !camera->buffer)
	{
		return stats;
	}

	const std::array<Image*, 7> gBufferColorAttachments = {
		gPosition,
		gNormal,
		gAlbedo,
		gMetallicRoughness,
		gObjectID,
		gEmissionColor,
		gEmissionStrength,
	};

	std::vector<vk::ImageView> colorViews;
	colorViews.reserve(7);
	for (Image* attachment : gBufferColorAttachments)
	{
		Barrier::Transition(cmdBuf, *attachment, ImageState::ColorAttachment);
		colorViews.push_back(*attachment->ImageViewHandle());
	}

	Barrier::Transition(cmdBuf, *depth, ImageState::DepthAttachment);
	vk::ImageView depthView = *depth->ImageViewHandle();

	const auto clearValues = Pass::PresetClearValues(Pass::PassType::G_BUFFER);

	BeginPass(cmdBuf, colorViews, &depthView, clearValues, renderExtent);

	const vk::Viewport viewport(0.0f, 0.0f,
	                            static_cast<float>(renderExtent.width),
	                            static_cast<float>(renderExtent.height),
	                            0.0f, 1.0f);
	cmdBuf.setViewport(0, viewport);

	const vk::Rect2D scissor({0, 0}, renderExtent);
	cmdBuf.setScissor(0, scissor);

	if (snapshot.HasScene())
	{
		for (const auto& inst : snapshot.meshes)
		{
			if (!inst.hasGeometry) continue;
			if (!inst.visibleInViewport || !inst.rendered) continue;

			const MeshGPU* gpuPtr = frame.cache.GetMeshGPU(inst.objectId);
			if (!gpuPtr)
			{
				NEURUS_ERR("[GeometryPass] GetMeshGPU returned nullptr for objectId=" << inst.objectId);
				continue;
			}

			bool usingCustomPipeline = false;
			vk::PipelineLayout activeLayout = *p_pipelines[0].pipelineLayout;
			if (inst.shaderObjectId != 0)
			{
				const int shaderId = inst.shaderObjectId;
				const int version  = inst.shaderVersion;

				// Only warmed, uploaded versions may draw. Graph-specific layout
				// variants consume immutable GPU shaders and remain owned by this pass.
				Pipeline* customPipeline = ResolveMeshPipeline(frame.cache, shaderId, version);
				if (!customPipeline)
				{
					if (p_reportedMissingPipelines.insert(shaderId).second)
					{
						NEURUS_LOG("[GeometryPass] No per-mesh pipeline for shaderId="
						           << shaderId << " version=" << version
						           << " (objectId=" << inst.objectId
						           << ") - falling back to default pipeline");
					}
				}
				else
				{
					cmdBuf.bindPipeline(vk::PipelineBindPoint::eGraphics,
					                    *customPipeline->pipeline);
					// Bind camera descriptor set with the custom pipeline's layout
					cmdBuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics,
					    *customPipeline->pipelineLayout,
					    0,
					    {p_cameraDescriptorSet.handle()},
					    {});
					activeLayout = *customPipeline->pipelineLayout;
					usingCustomPipeline = true;
				}
			}

			if (!usingCustomPipeline)
			{
				cmdBuf.bindPipeline(vk::PipelineBindPoint::eGraphics, *p_pipelines[0].pipeline);
				cmdBuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics,
				                          *p_pipelines[0].pipelineLayout,
				                          0,
				                          {p_cameraDescriptorSet.handle()},
				                          {});
			}

			const glm::mat4 model = inst.model;
			const glm::mat4 normalMat = glm::mat4(inst.normalMatrix);

			MeshPushConstants pushConstants{model, normalMat,
			                               static_cast<uint32_t>(inst.objectId)};

			// Push constants must use the layout of the currently bound pipeline
			// (default layout, or the per-mesh custom pipeline's layout when set).
			cmdBuf.pushConstants<MeshPushConstants>(activeLayout,
			    vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
			    0, pushConstants);

			const vk::DeviceSize vbOffset = 0;
			cmdBuf.bindVertexBuffers(0, gpuPtr->vertexBuffer->buffer(), vbOffset);
			cmdBuf.bindIndexBuffer(gpuPtr->indexBuffer->buffer(), 0, vk::IndexType::eUint32);
			++stats.drawCalls;
			cmdBuf.drawIndexed(gpuPtr->indexCount, 1, 0, 0, 0);
		}
	}

	EndPass(cmdBuf);

	return stats;
}

// ---------------------------------------------------------------------------
// BeginPass / EndPass
// ---------------------------------------------------------------------------

void GeometryPass::BeginPass(vk::CommandBuffer cmdBuf,
                              std::span<const vk::ImageView> colorImageViews,
                              const vk::ImageView* pDepthImageView,
                              std::span<const vk::ClearValue> clearValues,
                              vk::Extent2D renderExtent)
{
	const uint32_t colorCount = static_cast<uint32_t>(colorImageViews.size());

	if (colorCount != Pass::ColorAttachmentCount(Pass::PassType::G_BUFFER))
	{
		throw std::invalid_argument(
			"GeometryPass::BeginPass: expected " + std::to_string(Pass::ColorAttachmentCount(Pass::PassType::G_BUFFER)) + " color attachments, got "
			+ std::to_string(colorCount));
	}

	const bool depthProvided = (pDepthImageView != nullptr);
	if (!depthProvided)
	{
		throw std::invalid_argument(
			"GeometryPass::BeginPass: depth attachment required for G_BUFFER pass");
	}

	const auto colorLoadOp  = Pass::ColorLoadOpFor(Pass::PassType::G_BUFFER);
	const auto colorStoreOp = Pass::ColorStoreOpFor(Pass::PassType::G_BUFFER);

	std::vector<vk::RenderingAttachmentInfo> colorAttachmentInfos;
	colorAttachmentInfos.reserve(colorCount);

	for (uint32_t i = 0; i < colorCount; ++i)
	{
		colorAttachmentInfos.push_back(vk::RenderingAttachmentInfo(
			colorImageViews[i],
			vk::ImageLayout::eColorAttachmentOptimal,
			vk::ResolveModeFlagBits::eNone,
			nullptr,
			vk::ImageLayout::eUndefined,
			colorLoadOp,
			colorStoreOp,
			(i < static_cast<uint32_t>(clearValues.size())) ? clearValues[i] : vk::ClearValue{}));
	}

	const auto depthLoadOp  = Pass::DepthLoadOpFor(Pass::PassType::G_BUFFER);
	const auto depthStoreOp = Pass::DepthStoreOpFor(Pass::PassType::G_BUFFER);

	const size_t depthClearIndex = colorCount;

	vk::RenderingAttachmentInfo depthAttachmentInfo(
		*pDepthImageView,
		vk::ImageLayout::eDepthStencilAttachmentOptimal,
		vk::ResolveModeFlagBits::eNone,
		nullptr,
		vk::ImageLayout::eUndefined,
		depthLoadOp,
		depthStoreOp,
		(depthClearIndex < clearValues.size()) ? clearValues[depthClearIndex] : vk::ClearValue{});

	vk::RenderingInfo renderingInfo(
		{},
		vk::Rect2D({0, 0}, renderExtent),
		1,
		0,
		colorAttachmentInfos,
		&depthAttachmentInfo,
		nullptr);

	cmdBuf.beginRendering(renderingInfo);
}

void GeometryPass::EndPass(vk::CommandBuffer cmdBuf)
{
	cmdBuf.endRendering();
}

PassIO GeometryPass::GetIO() const
{
	PassIO io;
	io.name = "GeometryPass";
	return io;
}

std::vector<const ShaderGPU*> GeometryPass::GetShaders() const
{
	return {p_shader.get()};
}

} // namespace neurus
