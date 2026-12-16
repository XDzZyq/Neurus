# src/render/passes/CMakeLists.txt - Render Pass Library

add_library(neurus_render_passes STATIC
	# Pass constructors call these helpers; keep their definitions in the same
	# archive so static linking never needs to revisit neurus_render.
	../render_graph/ShaderReflection.hpp
	../render_graph/ShaderReflection.cpp
	# NeuralPass uses InteropBuffer; keep its definitions in this archive so
	# static linking does not need to revisit neurus_render.
	../buffers/InteropBuffer.hpp
	../buffers/InteropBuffer.cpp
	ComposePass.hpp
	ComposePass.cpp
	ComputePass.hpp
	CustomComputePass.hpp
	CustomComputePass.cpp
	DebugPass.hpp
	DebugPass.cpp
	FXAAPass.hpp
	FXAAPass.cpp
	GeometryPass.hpp
	GeometryPass.cpp
	GizmoPass.hpp
	GizmoPass.cpp
	IBLPass.hpp
	IBLPass.cpp
	LightingPass.hpp
	LightingPass.cpp
	NeuralPass.hpp
	NeuralPass.cpp
	Pass.hpp
	Pass.cpp
	SelectionOutlinePass.hpp
	SelectionOutlinePass.cpp
	ShadowDepthPass.hpp
	ShadowDepthPass.cpp
	ShadowIntensityPass.hpp
	ShadowIntensityPass.cpp
	SSAOPass.hpp
	SSAOPass.cpp
	SyncObjects.hpp
)

target_link_libraries(neurus_render_passes PUBLIC
	neurus_shader_gpu
	neurus_shader
	Vulkan::Vulkan
	glm
	stb
	neurus_core
	neurus_scene
	neurus_asset
	neurus_render_api
	neurus_bridge_vulkan
)

target_include_directories(neurus_render_passes PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_include_directories(neurus_render_passes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../..)
target_include_directories(neurus_render_passes PRIVATE ${CMAKE_BINARY_DIR}/generated/shaders)

# GLM_FORCE_DEPTH_ZERO_TO_ONE: glm::ortho/perspective() produce Vulkan [0,1] depth range
target_compile_definitions(neurus_render_passes PRIVATE
	GLM_FORCE_DEPTH_ZERO_TO_ONE
	NEURUS_SHADER_DIR="${CMAKE_SOURCE_DIR}/res/shaders/"
)
