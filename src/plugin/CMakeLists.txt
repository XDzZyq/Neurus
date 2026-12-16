add_library(neurus_plugin STATIC
	PluginCatalog.hpp
	PluginManager.hpp
	PluginManager.cpp
)

set(NEURUS_RESOURCE_REGISTRATIONS
	"${PROJECT_SOURCE_DIR}/src/asset/registrations/DataRegistration.cpp"
	"${PROJECT_SOURCE_DIR}/src/shader/registrations/ShaderRegistration.cpp"
	"${PROJECT_SOURCE_DIR}/src/scene/registrations/TypeRegistration.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${NEURUS_RESOURCE_REGISTRATIONS})
execute_process(COMMAND "${Python_EXECUTABLE}"
	"${PROJECT_SOURCE_DIR}/scripts/generate_plugin_resource_types.py"
	--check --header "${CMAKE_BINARY_DIR}/generated/plugin/resource_types.hpp"
	RESULT_VARIABLE NEURUS_RESOURCE_TYPES_RESULT)
if(NOT NEURUS_RESOURCE_TYPES_RESULT EQUAL 0)
	message(FATAL_ERROR "Plugin resource type metadata does not match production registrations")
endif()

set(NEURUS_PLUGIN_PYTHON_EXECUTABLE "${Python_EXECUTABLE}")
set(NEURUS_PLUGIN_ENVIRONMENT "${NEURUS_PYTHON_ENV}")
configure_file(neurus_plugin_config.hpp.in
	"${CMAKE_BINARY_DIR}/generated/plugin/neurus_plugin_config.hpp" @ONLY)
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/generated/$<CONFIG>/plugin/neurus_plugin_cli.hpp"
	CONTENT "#pragma once\n#define NEURUS_PLUGIN_CLI_EXECUTABLE \"$<TARGET_FILE:neurus_cli>\"\n")
# The GUI/headless targets copy res/ beside their executables. The standalone
# CLI also needs the runtime helper when only its target is built.
file(GENERATE OUTPUT "$<TARGET_FILE_DIR:neurus_cli>/res/plugin/host_installer.py"
	INPUT "${PROJECT_SOURCE_DIR}/res/plugin/host_installer.py")
file(GENERATE OUTPUT "$<TARGET_FILE_DIR:neurus_cli>/res/plugin/resource_types.json"
	INPUT "${PROJECT_SOURCE_DIR}/res/plugin/resource_types.json")
target_include_directories(neurus_plugin PUBLIC "${PROJECT_SOURCE_DIR}/src"
	"${CMAKE_BINARY_DIR}/generated" "${CMAKE_BINARY_DIR}/generated/$<CONFIG>")
target_link_libraries(neurus_plugin PUBLIC neurus_platform_paths nlohmann_json)
