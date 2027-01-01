# CPU shader processing; no Vulkan device or Qt dependency.
include(${CMAKE_SOURCE_DIR}/cmake/NeurusGlslLang.cmake)
add_library(neurus_shader STATIC
	ShaderAstBackend.hpp
	ShaderAstBackend.cpp
	ShaderGraphTranslator.hpp
	ShaderGraphTranslator.cpp
	ShaderGraphTranslationInternal.hpp
	ShaderGraphMorphism.cpp
	ShaderGraphImport.cpp
	ShaderGraphLower.cpp
	ShaderGraphTypes.cpp
	ShaderGraphInterface.cpp
	BuiltInRenderData.hpp
	BuiltInRenderData.cpp
	RenderShader.hpp
	RenderShader.cpp
	ComputeShader.hpp
	ComputeShader.cpp
	NeuralShader.hpp
	NeuralShader.cpp
	ShaderParser.hpp
	ShaderParser.cpp
	ShaderGenerator.hpp
	ShaderGenerator.cpp
	ShaderCompiler.hpp
	ShaderCompiler.cpp
	ShaderLibrary.hpp
	ShaderLibrary.cpp
	registrations/ShaderRegistration.hpp
	registrations/ShaderRegistration.cpp
)
target_include_directories(neurus_shader PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_include_directories(neurus_shader PRIVATE ${Vulkan_INCLUDE_DIRS}) # SPIR-V enums only; no Vulkan linkage
target_link_libraries(neurus_shader PUBLIC neurus_asset_data PRIVATE shaderc_shared neurus_glsl_lang nlohmann_json)
target_compile_features(neurus_shader PUBLIC cxx_std_20)
