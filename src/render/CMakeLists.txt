# src/render/CMakeLists.txt - Renderer Layer

# Leaf GPU shader resource shared by renderer services and pass implementations.
# It depends on CPU contracts, never on either of its renderer consumers.
add_library(neurus_shader_gpu STATIC
	resources/ShaderGPU.hpp
	resources/ShaderGPU.cpp
)
target_include_directories(neurus_shader_gpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(neurus_shader_gpu PUBLIC neurus_render_api Vulkan::Vulkan)

add_library(neurus_render STATIC
	buffers/ArrayBuffer.hpp
	buffers/Buffer.hpp
	buffers/Buffer.cpp
	buffers/BufferLayout.hpp
	buffers/BufferLayout.cpp
	buffers/CPUBuffer.hpp
	buffers/CPUBuffer.cpp
	buffers/InteropBuffer.hpp
	buffers/InteropBuffer.cpp
	buffers/GPUBuffer.hpp
	buffers/GPUBuffer.cpp
	buffers/IndexBuffer.hpp
	buffers/IndexBuffer.cpp
	buffers/StagingBuffer.hpp
	buffers/StagingBuffer.cpp
	buffers/UniformBuffer.hpp
	buffers/VertexBuffer.hpp
	buffers/VertexBuffer.cpp
	Barrier.hpp
	Barrier.cpp
	Image.hpp
	Image.cpp
	DescriptorManager.hpp
	DescriptorManager.cpp
	DescriptorLayout.hpp
	Swapchain.hpp
	Swapchain.cpp
	OutputTarget.hpp
	targets/SwapchainTarget.hpp
	targets/SwapchainTarget.cpp
	targets/OffscreenTarget.hpp
	targets/OffscreenTarget.cpp
	resources/MeshGPU.hpp
	resources/EnvironmentGPU.hpp
	resources/LightGPU.hpp
	resources/LightingCache.hpp
	resources/LightingCache.cpp
	resources/CameraGPU.hpp
	resources/CameraGPU.cpp
	resources/DebugCache.hpp
	resources/DebugCache.cpp
	resources/GizmoCache.hpp
	resources/GizmoCache.cpp
	resources/PipelineCache.hpp
	resources/PipelineCache.cpp
	Texture.hpp
	Texture.cpp
	PipelineBuilder.hpp
	PipelineBuilder.cpp
	ShadowSampling.hpp
	RenderCache.hpp
	RenderCache.cpp
	FrameMailbox.hpp
	FrameMailbox.cpp
	PublishedFrame.hpp
	SharedQueue.hpp
	SharedQueue.cpp
	FramesInFlight.hpp
	TimelineSemaphore.hpp
	TimelineSemaphore.cpp
	requests/RenderRequestExecutor.hpp
	requests/RenderRequestExecutor.cpp
	requests/RenderRequestProcessor.hpp
	requests/RenderRequestProcessor.cpp
	RenderControl.hpp
	IFrameRenderer.hpp
	RenderThread.hpp
	RenderThread.cpp
	overlay/OverlayEngine.hpp
	overlay/OverlayEngine.cpp
	GPUProfiler.hpp
	GPUProfiler.cpp
	DeferredRenderer.hpp
	DeferredRenderer.cpp
	Screenshot.hpp
	Screenshot.cpp
	UploadManager.hpp
	UploadManager.cpp
	render_graph/DescriptorBinder.hpp
	render_graph/GraphAccess.hpp
	render_graph/GraphAccess.cpp
	render_graph/GraphBarrierPlan.hpp
	render_graph/GraphBarrierPlan.cpp
	render_graph/RenderExecutionPlan.hpp
	render_graph/RenderExecutionPlan.cpp
	render_graph/ResourceTag.hpp
	render_graph/ResourceTag.cpp
	render_graph/PassResources.hpp
	render_graph/PassResources.cpp
	render_graph/PassBindings.hpp
	render_graph/PassBindings.cpp
	render_graph/DataResources.hpp
	render_graph/DataResources.cpp
	render_graph/PassFactory.hpp
	render_graph/PassFactory.cpp
	render_graph/GraphUploader.hpp
	render_graph/GraphUploader.cpp
	render_graph/RenderGraph.hpp
	render_graph/RenderGraph.cpp
)

add_subdirectory(passes)

target_link_libraries(neurus_render PUBLIC
	neurus_shader_gpu
	neurus_shader
	Vulkan::Vulkan
	glm
	stb
	neurus_core
	neurus_asset
	neurus_render_api
	neurus_scene
	neurus_render_passes
	neurus_bridge_vulkan
)

target_include_directories(neurus_render PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(neurus_render PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_compile_definitions(neurus_render PRIVATE
	NEURUS_SHADER_DIR="${CMAKE_SOURCE_DIR}/res/shaders/"
)

