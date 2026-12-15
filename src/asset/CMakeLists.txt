# Passive CPU resource data and file access do not depend on shader tooling.
add_library(neurus_asset_data STATIC
	AssetStore.hpp
	AssetStore.cpp
	AssetCopyContext.hpp
	AssetCopyContext.cpp
	ResourceManager.hpp
	ResourceManager.cpp
	ResourcePoolArchive.cpp
	ResourceImport.hpp
	ResourceImport.cpp
	ShaderExportArchive.hpp
	ShaderExportArchive.cpp
	ReferenceArchive.hpp
	ReferenceArchive.cpp
	ResourceRef.hpp
	ResourceInputArchive.hpp
	ResourceInputArchive.cpp
	ResourceOutputArchive.hpp
	ResourceOutputArchive.cpp
	ResourceType.hpp
	ResourceType.cpp
	PixelFormat.hpp
	BuiltInImages.hpp
	BuiltInImages.cpp
	registrations/DataRegistration.hpp
	registrations/DataRegistration.cpp
	data/ImageData.hpp
	data/ImageData.cpp
	data/MeshData.hpp
	data/MeshData.cpp
	data/AssetPath.hpp
	data/AssetPath.cpp
	data/RenderGraphData.hpp
	data/RenderGraphData.cpp
	data/RenderGraphNodeData.hpp
	data/render_graph/GraphEndpoint.hpp
	data/render_graph/GraphOutputTag.hpp
	data/render_graph/RenderGraphRecord.hpp
	data/render_graph/RenderGraphRecord.cpp
	data/render_graph/PassShaderCatalog.hpp
	data/render_graph/PortSource.hpp
	data/render_graph/CPUGraphValidation.hpp
	data/render_graph/CPUGraphValidation.cpp
	data/render_graph/CPUPorts.hpp
	data/render_graph/CPUPorts.cpp
	data/render_graph/PassKinds.hpp
	data/render_graph/DataKinds.hpp
	data/shader/ShaderStage.hpp
	data/shader/ShaderAST.hpp
	data/shader/ShaderGraphData.hpp
	data/shader/ShaderGraphData.cpp
	data/shader/ShaderGraphLayout.hpp
	data/shader/ShaderGraphLayout.cpp
	data/shader/ShaderInterface.hpp
	data/shader/ShaderInterface.cpp
	data/shader/ShaderStruct.hpp
	data/shader/ShaderStruct.cpp
	data/shader/ShaderStructSerialize.hpp
	data/shader/ShaderUnit.hpp
	data/ShaderData.hpp
	data/ShaderData.cpp
)
target_link_libraries(neurus_asset_data PUBLIC glm stb neurus_core cereal nlohmann_json PRIVATE neurus_platform_paths)
target_include_directories(neurus_asset_data PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(neurus_asset_data PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/.. ${Vulkan_INCLUDE_DIRS}) # SPIR-V enums
target_compile_definitions(neurus_asset_data PRIVATE
	NEURUS_RES_DIR="${CMAKE_SOURCE_DIR}/res/"
	NEURUS_SHADER_DIR="${CMAKE_SOURCE_DIR}/res/shaders/"
)
target_compile_features(neurus_asset_data PUBLIC cxx_std_20)

# Project components persist CPU resources and scene state.
add_library(neurus_asset STATIC
	Project.hpp
	Project.cpp
	PinnedResourceSession.hpp
	PinnedResourceSession.cpp
	Serializable.hpp
	components/ConfigComponent.hpp
	components/ConfigComponent.cpp
	components/ExportComponent.hpp
	components/ExportComponent.cpp
	components/GraphComponent.hpp
	components/GraphComponent.cpp
	components/SceneComponent.hpp
	components/SceneComponent.cpp
	components/UIComponent.hpp
	components/UIComponent.cpp
	components/ResourceComponent.hpp
	components/ResourceComponent.cpp
)
target_link_libraries(neurus_asset PUBLIC neurus_asset_data neurus_scene PRIVATE nlohmann_json)
target_include_directories(neurus_asset PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(neurus_asset PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_compile_features(neurus_asset PUBLIC cxx_std_20)
