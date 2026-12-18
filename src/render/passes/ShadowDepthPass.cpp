/**
 * @file ShadowDepthPass.cpp
 * @brief Point-light shadow depth cubemap pass and sun-light orthographic shadow pass.
 *
 * Point lights render all 6 cubemap faces in one multiview pass: static face
 * view-projection matrices come from an SSBO, per-light and per-draw data from
 * push constants. Sun lights take a separate depth-only orthographic pass with
 * a single lightViewProj push constant.
 */

#include "passes/ShadowDepthPass.hpp"
#include "passes/ShadowTargets.hpp"
#include "asset/data/render_graph/PassKinds.hpp"
#include "render_api/RenderContext.hpp"
#include "render_api/RenderFrameSnapshot.hpp"
#include "RenderCache.hpp"
#include "../resources/MeshGPU.hpp"
#include "../PipelineBuilder.hpp"
#include "DescriptorLayout.hpp"
#include "render/ShadowSampling.hpp"


#include "scene/Light.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"

#include "core/Log.hpp"

#include <glm/gtc/matrix_transform.hpp>

namespace neurus {

namespace {
	constexpr float kNearPlane = 0.1f;
	constexpr vk::Format kDepthFmt = vk::Format::eD32Sfloat;
} // anon

// ===========================================================================
// Static helpers - 6 cubemap face view-projection matrices from origin
// ===========================================================================

namespace {

/**
 * @brief Computes the 6 view-projection matrices for a cubemap centred on the
 *        origin.
 *
 * The vertex shader offsets each vertex by the light position, so one set of
 * matrices serves every point light.
 */
std::array<glm::mat4, 6> MakeFaceVPs(const glm::mat4& proj)
{
	// Six cubemap face directions (+X, -X, +Y, -Y, +Z, -Z) with matching up vectors
	return {{
		proj * glm::lookAt(glm::vec3(0.0f), glm::vec3( 1, 0, 0), glm::vec3( 0,-1, 0)),  // +X
		proj * glm::lookAt(glm::vec3(0.0f), glm::vec3(-1, 0, 0), glm::vec3( 0,-1, 0)),  // -X
		proj * glm::lookAt(glm::vec3(0.0f), glm::vec3( 0, 1, 0), glm::vec3( 0, 0, 1)),  // +Y
		proj * glm::lookAt(glm::vec3(0.0f), glm::vec3( 0,-1, 0), glm::vec3( 0, 0,-1)),  // -Y
		proj * glm::lookAt(glm::vec3(0.0f), glm::vec3( 0, 0, 1), glm::vec3( 0,-1, 0)),  // +Z
		proj * glm::lookAt(glm::vec3(0.0f), glm::vec3( 0, 0,-1), glm::vec3( 0,-1, 0)),  // -Z
	}};
}

} // anon

// ===========================================================================
// Constructor
// ===========================================================================

ShadowDepthPass::ShadowDepthPass(RenderCache& cache, const vk::raii::Device& device,
                                    const vk::raii::PhysicalDevice& physicalDevice,
                                    SharedQueue& graphicsQueue,
                                    uint32_t queueFamilyIndex,
                                    uint32_t resolution)
	: ShadowDepthPass(device, physicalDevice, graphicsQueue, queueFamilyIndex, resolution,
	                  cache.EnsureDefaultShader(kShadowDepthShaders[0].name),
	                  cache.EnsureDefaultShader(kShadowDepthShaders[1].name))
{
}

ShadowDepthPass::ShadowDepthPass(const vk::raii::Device& device,
                                const vk::raii::PhysicalDevice& physicalDevice,
                                SharedQueue& graphicsQueue, uint32_t queueFamilyIndex,
                                uint32_t resolution, std::shared_ptr<const ShaderGPU> multiviewShader,
                                std::shared_ptr<const ShaderGPU> sunShader)
	: Pass()
	, p_resolution(resolution)
	, p_queue(&graphicsQueue)
	, p_queueFamilyIndex(queueFamilyIndex)
	, p_multiviewShader(std::move(multiviewShader))
	, p_sunShader(std::move(sunShader))
{
	p_device = &device;
	p_physicalDevice = &physicalDevice;

	p_vtxLayout.AddAttribute(0, vk::Format::eR32G32B32Sfloat, 0);
	p_vtxLayout.AddAttribute(1, vk::Format::eR32G32B32Sfloat, 12);
	p_vtxLayout.AddAttribute(2, vk::Format::eR32G32Sfloat, 24);

	createSSBOResources(device, physicalDevice, graphicsQueue, queueFamilyIndex);
	BuildPipeline(device, "ShadowDepthPass");

		NEURUS_LOG("[ShadowDepthPass] resolution=" << resolution
	           << " faceVPSize=" << kFaceVPSize
	           << " staticFarPlane=" << kStaticFarPlane
	           << " multiviewShader=" << (p_multiviewShader ? "OK" : "FAIL")
	           << " sunShader=" << (p_sunShader ? "OK" : "FAIL"));
}

// ===========================================================================
// createSSBOResources - SSBO, descriptor pool & set
// ===========================================================================

void ShadowDepthPass::createSSBOResources(const vk::raii::Device& device,
                                           const vk::raii::PhysicalDevice& physicalDevice,
                                           SharedQueue& queue, uint32_t qfi)
{
	// --- Compute static face VP matrices once ---
	const glm::mat4 proj = glm::perspective(glm::radians(90.0f), 1.0f,
	                                        kNearPlane, kStaticFarPlane);
	const auto faceVPs = MakeFaceVPs(proj);

	// --- Upload to device-local storage buffer ---
	p_faceVPs = std::make_unique<GPUBuffer>(
		device, physicalDevice, queue, qfi,
		kFaceVPSize,
		vk::BufferUsageFlagBits::eStorageBuffer,
		"ShadowDepthFaceVPs");
	p_faceVPs->Upload(faceVPs.data(), kFaceVPSize);

	// --- Descriptor layout, pool, and set ---
	p_ssboLayout = MakeDescriptorLayout(device, *p_multiviewShader);
	p_ssboPool = DescriptorPool(device, 1,
	                            DescriptorPool::CalculatePoolSizes({&p_ssboLayout}, 1));
	p_ssboSet = std::make_unique<DescriptorSet>(
		std::move(p_ssboPool.Allocate(p_ssboLayout, 1).front()));
	p_ssboSet->WriteBuffer(0, p_faceVPs->GetDescriptorInfo(),
	                       vk::DescriptorType::eStorageBuffer);
#ifdef _DEBUG
	p_ssboSet->SetDebugName("ShadowDepth_FaceVPSSBO");
#endif

	NEURUS_LOG("[ShadowDepthPass] SSBO with 6 faceVP matrices uploaded");
}

// ===========================================================================
// createPipeline - multiview colour+depth pipeline (all 6 faces in single pass)
// ===========================================================================

void ShadowDepthPass::BuildPipeline(const vk::raii::Device& device,
                                     const std::string& debugName)
{
	// --- Multiview cubemap depth pipeline ---
	{
		if (!p_multiviewShader)
		{
			throw std::runtime_error("ShadowDepthPass: Multiview shader not loaded or invalid");
		}

		const auto vertModule = p_multiviewShader->Module(ShaderType::VERTEX);
	const auto fragModule = p_multiviewShader->Module(ShaderType::FRAGMENT);
		vk::PipelineShaderStageCreateInfo vertStageCI({}, vk::ShaderStageFlagBits::eVertex, vertModule, "main");
		vk::PipelineShaderStageCreateInfo fragStageCI({}, vk::ShaderStageFlagBits::eFragment, fragModule, "main");

		std::vector<vk::PushConstantRange> pushRanges = {
			MakePushConstantRange(*p_multiviewShader,
			                      vk::ShaderStageFlagBits::eVertex |
			                          vk::ShaderStageFlagBits::eFragment),
		};

		std::vector<vk::DescriptorSetLayout> dslayouts = { *p_ssboLayout.layout() };

		PipelineBuilder builder;
		p_pipelines.push_back(
			builder
				.SetDebugName((debugName + "::Multiview").c_str())
				.AddShaderStage(vertStageCI)
				.AddShaderStage(fragStageCI)
				.SetVertexInput(p_vtxLayout)
				.SetInputAssembly(vk::PrimitiveTopology::eTriangleList)
				.SetViewMask(0x3f)  // 6 faces of cubemap
				.SetRasterization(vk::PolygonMode::eFill,
				                  vk::CullModeFlagBits::eNone,
				                  vk::FrontFace::eClockwise)
				.SetMultisampling()
				.SetDepthStencil(true, true, vk::CompareOp::eLessOrEqual)
				.AddColorBlendAttachment(vk::PipelineColorBlendAttachmentState(
					VK_FALSE,
					vk::BlendFactor::eOne, vk::BlendFactor::eZero,
					vk::BlendOp::eAdd,
					vk::BlendFactor::eOne, vk::BlendFactor::eZero,
					vk::BlendOp::eAdd,
					vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
					vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA))
				.SetColorFormats({vk::Format::eR32G32B32A32Sfloat})
				.SetDepthFormat(kDepthFmt)
				.SetDescriptorSetLayouts(dslayouts)
				.SetPushConstantRanges(pushRanges)
				.BuildGraphicsPipeline(device));
	}

	// --- Sun orthographic depth-only pipeline ---
	{
		if (!p_sunShader)
		{
			throw std::runtime_error("ShadowDepthPass: Sun shader not loaded or invalid");
		}

		const auto vertModule = p_sunShader->Module(ShaderType::VERTEX);
	const auto fragModule = p_sunShader->Module(ShaderType::FRAGMENT);
		vk::PipelineShaderStageCreateInfo vertStageCI({}, vk::ShaderStageFlagBits::eVertex, vertModule, "main");
		vk::PipelineShaderStageCreateInfo fragStageCI({}, vk::ShaderStageFlagBits::eFragment, fragModule, "main");

		std::vector<vk::PushConstantRange> pushRanges = {
			MakePushConstantRange(*p_sunShader, vk::ShaderStageFlagBits::eVertex),
		};

		PipelineBuilder builder;
		p_pipelines.push_back(
			builder
				.SetDebugName((debugName + "::Sun").c_str())
				.AddShaderStage(vertStageCI)
				.AddShaderStage(fragStageCI)
				.SetVertexInput(p_vtxLayout)
				.SetInputAssembly(vk::PrimitiveTopology::eTriangleList)
				.SetRasterization(vk::PolygonMode::eFill,
				                  vk::CullModeFlagBits::eNone,
				                  vk::FrontFace::eClockwise)
				.SetMultisampling()
				.SetDepthStencil(true, true, vk::CompareOp::eLessOrEqual)
				.SetDepthFormat(kDepthFmt)
				.SetPushConstantRanges(pushRanges)
				.BuildGraphicsPipeline(device));
	}
}

// ===========================================================================
// Record
// ===========================================================================

PassStats ShadowDepthPass::Record(vk::CommandBuffer cmdBuf, const PassFrame& passFrame)
{
	PassStats stats{};

	RenderCache& cache = passFrame.cache;
	const RenderContext& ctx = passFrame.ctx;
	const RenderFrameSnapshot& frame = ctx.Frame();

	// A frame recorded before a scene exists is legal.
	if (!frame.HasScene()) { NEURUS_LOG("[ShadowDepthPass] No scene, skipping"); return stats; }

	const std::vector<ShadowDepthTarget> targets = CollectShadowDepthTargets(passFrame);

	const vk::Viewport viewport(0.f, 0.f,
	                            static_cast<float>(p_resolution),
	                            static_cast<float>(p_resolution),
	                            0.f, 1.f);
	const vk::Rect2D scissor({0, 0}, {p_resolution, p_resolution});

	for (const ShadowDepthTarget& target : targets)
	{
		if (target.isSun) continue;

		const LightSnapshot& ls = *target.light;
		const glm::vec3 lightPos = ls.type == LightType::AREALIGHT
			? AreaShadowSamplePosition(ls, ctx.planeJitter) : ls.position;
		const float farPlane = (ls.type == LightType::SPOTLIGHT || ls.type == LightType::AREALIGHT)
			? Light::spot_shadow_far
			: Light::point_shadow_far;

		// --- Per-light data: lightWorldPos + farPlane at offset 0 ---
		{
			LightPushData lp = {};
			lp.lpx = lightPos.x;
			lp.lpy = lightPos.y;
			lp.lpz = lightPos.z;
			lp.farPlane = farPlane;

			cmdBuf.pushConstants<LightPushData>(*p_pipelines[0].pipelineLayout,
			    vk::ShaderStageFlagBits::eVertex |
			    vk::ShaderStageFlagBits::eFragment,
			    0, lp);
		}

		cmdBuf.setViewport(0, viewport);
		cmdBuf.setScissor(0, scissor);

		// --- Render all 6 faces in a single multiview pass ---
		cmdBuf.bindPipeline(vk::PipelineBindPoint::eGraphics, *p_pipelines[0].pipeline);
		cmdBuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics,
		                          *p_pipelines[0].pipelineLayout, 0,
		                          vk::ArrayProxy<const vk::DescriptorSet>(p_ssboSet->handle()), {});

		{
			Image& depthMap = *target.depthMap;
			Image& colorMap = *target.colorMap;

			vk::RenderingAttachmentInfo depthAtt(
				depthMap.ArrayView(),
				vk::ImageLayout::eDepthStencilAttachmentOptimal,
				vk::ResolveModeFlagBits::eNone, nullptr,
				vk::ImageLayout::eUndefined,
				vk::AttachmentLoadOp::eClear,
				vk::AttachmentStoreOp::eStore,
				vk::ClearDepthStencilValue(1.0f, 0));

			// Colour attachment: the light's colour cubemap.
			vk::RenderingAttachmentInfo colorAtt(
				colorMap.ArrayView(),
				vk::ImageLayout::eColorAttachmentOptimal,
				vk::ResolveModeFlagBits::eNone, nullptr,
				vk::ImageLayout::eUndefined,
				vk::AttachmentLoadOp::eClear,
				vk::AttachmentStoreOp::eStore,
				vk::ClearColorValue(std::array<float, 4>{1.0f, 1.0f, 1.0f, 1.0f}));

			vk::RenderingInfo renderInfo(
				{}, {{0, 0}, {p_resolution, p_resolution}},
				1u, 0x3Fu, colorAtt, &depthAtt, nullptr);

			cmdBuf.beginRendering(renderInfo);
		}

		for (const MeshInstanceSnapshot& inst : frame.meshes)
		{
			if (!inst.hasGeometry) continue;
			if (!inst.visibleInViewport || !inst.rendered) continue;

			const MeshGPU* gpuPtr = cache.GetMeshGPU(inst.objectId);
			if (!gpuPtr)
			{
				NEURUS_ERR("[ShadowDepthPass] GetMeshGPU returned nullptr for objectId=" << inst.objectId);
				continue;
			}

			const glm::mat4 model = inst.model;

			// Push model matrix at offset 16 (light data at offset 0
			// persists from the per-light push above).
			cmdBuf.pushConstants<glm::mat4>(*p_pipelines[0].pipelineLayout,
			    vk::ShaderStageFlagBits::eVertex |
			    vk::ShaderStageFlagBits::eFragment,
			    kModelPushOffset, model);
			cmdBuf.bindVertexBuffers(0, gpuPtr->vertexBuffer->buffer(), {vk::DeviceSize{0}});
			cmdBuf.bindIndexBuffer(gpuPtr->indexBuffer->buffer(), 0, vk::IndexType::eUint32);
			++stats.drawCalls;
			cmdBuf.drawIndexed(gpuPtr->indexCount, 1, 0, 0, 0);
		}

		cmdBuf.endRendering();

	}

	// =========================================================================
	// Sun light pass - orthographic depth-only (non-multiview)
	// =========================================================================

	{
		const vk::Viewport sunViewport(0.f, 0.f,
		                               static_cast<float>(kSunResolution),
		                               static_cast<float>(kSunResolution),
		                               0.f, 1.f);
		const vk::Rect2D sunScissor({0, 0}, {kSunResolution, kSunResolution});

		// The camera comes from the context, not the Scene: the editor injects
		// the frame's camera, and the sun shadow must centre on that one or the
		// shadow slides off the visible part of the world. Nothing follows this
		// block, so returning here skips only the sun path - the point-light
		// work above is already recorded.
		if (!frame.HasCamera())
		{
			NEURUS_LOG("[ShadowDepthPass] No camera in RenderContext, skipping sun path");
			return stats;
		}
		const glm::vec3 center = frame.camera.target;

		const float field = Light::sun_shadow_field;
		const float nearPlane = Light::sun_shadow_near;
		const float farPlane = Light::sun_shadow_far;
		const glm::mat4 orthoProj = glm::ortho(-field, field, -field, field,
		                                       nearPlane, farPlane);

		constexpr glm::vec3 kWorldUp(0.0f, 0.0f, 1.0f);
		constexpr glm::vec3 kAltUp(1.0f, 0.0f, 0.0f);

		for (const ShadowDepthTarget& target : targets)
		{
			if (!target.isSun) continue;

			const LightSnapshot& ls = *target.light;
			const glm::vec3 sunDir = glm::normalize(ls.direction);
			const glm::vec3 eye = center - sunDir * Light::sun_depth_range;

			// --- Degenerate up-vector check ---
			const glm::vec3 up = (glm::abs(glm::dot(sunDir, kWorldUp)) > 0.999f)
				? kAltUp : kWorldUp;

			const glm::mat4 lightView = glm::lookAt(eye, center, up);
			const glm::mat4 lightViewProj = orthoProj * lightView;

			cmdBuf.pushConstants<glm::mat4>(*p_pipelines[1].pipelineLayout,
			                                vk::ShaderStageFlagBits::eVertex,
			                                0, lightViewProj);

			Image& sunImage = *target.depthMap;

			// --- Depth attachment (2D, not cubemap) ---
			vk::RenderingAttachmentInfo depthAtt(
				sunImage.ImageViewHandle(),
				vk::ImageLayout::eDepthStencilAttachmentOptimal,
				vk::ResolveModeFlagBits::eNone, nullptr,
				vk::ImageLayout::eUndefined,
				vk::AttachmentLoadOp::eClear,
				vk::AttachmentStoreOp::eStore,
				vk::ClearDepthStencilValue(1.0f, 0));

			// Depth-only dynamic rendering (layerCount=1 required when viewMask=0)
			vk::RenderingInfo renderInfo(
				{}, {{0, 0}, {kSunResolution, kSunResolution}},
				1u, 0u, nullptr, &depthAtt, nullptr);

			cmdBuf.setViewport(0, sunViewport);
			cmdBuf.setScissor(0, sunScissor);
			cmdBuf.bindPipeline(vk::PipelineBindPoint::eGraphics, *p_pipelines[1].pipeline);

			cmdBuf.beginRendering(renderInfo);

			// The sun mesh walk filters on geometry only, unlike the point path
			// above - the sun cascade covers meshes the viewport hides.
			for (const MeshInstanceSnapshot& inst : frame.meshes)
			{
				if (!inst.hasGeometry) continue;

				const MeshGPU* gpuPtr = cache.GetMeshGPU(inst.objectId);
				if (!gpuPtr || !gpuPtr->vertexBuffer || !gpuPtr->indexBuffer) continue;

				const glm::mat4 model = inst.model;
				const glm::mat4 mvp = lightViewProj * model;

				cmdBuf.pushConstants<glm::mat4>(*p_pipelines[1].pipelineLayout,
				    vk::ShaderStageFlagBits::eVertex,
				    0, mvp);

				cmdBuf.bindVertexBuffers(0, gpuPtr->vertexBuffer->buffer(), {vk::DeviceSize{0}});
				cmdBuf.bindIndexBuffer(gpuPtr->indexBuffer->buffer(), 0, vk::IndexType::eUint32);
				++stats.drawCalls;
				cmdBuf.drawIndexed(gpuPtr->indexCount, 1, 0, 0, 0);
			}

			cmdBuf.endRendering();
		}
	}

	return stats;
}

PassIO ShadowDepthPass::GetIO() const
{
	PassIO io;
	io.name = "ShadowDepthPass";
	return io;
}

void ShadowDepthPass::CollectGraphAccesses(const PassFrame& frame,
                                           std::vector<GraphImageAccess>& images,
                                           std::vector<GraphBufferAccess>& /*buffers*/) const
{
	AppendShadowDepthAccesses(frame, images);
}

std::vector<const ShaderGPU*> ShadowDepthPass::GetShaders() const
{
	return {p_multiviewShader.get(), p_sunShader.get()};
}

void ShadowDepthPass::CollectGraphBuffers(RenderCache& cache, uint32_t frameIndex,
                                          std::vector<GraphBufferBinding>& out) const
{
	(void)cache;
	(void)frameIndex;
	if (p_faceVPs)
	{
		out.push_back({0, p_faceVPs->GetDescriptorInfo(),
		               vk::DescriptorType::eStorageBuffer});
	}
}

} // namespace neurus
