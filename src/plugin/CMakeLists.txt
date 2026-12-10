add_library(neurus_plugin STATIC
	PluginCatalog.hpp
	PluginManager.hpp
	PluginManager.cpp
)

set(NEURUS_PLUGIN_HELPER "${PROJECT_SOURCE_DIR}/scripts/plugin/host_installer.py")
set(NEURUS_PLUGIN_PYTHON_EXECUTABLE "${Python_EXECUTABLE}")
set(NEURUS_PLUGIN_ENVIRONMENT "${NEURUS_PYTHON_ENV}")
configure_file(neurus_plugin_config.hpp.in
	"${CMAKE_BINARY_DIR}/generated/plugin/neurus_plugin_config.hpp" @ONLY)
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/generated/$<CONFIG>/plugin/neurus_plugin_cli.hpp"
	CONTENT "#pragma once\n#define NEURUS_PLUGIN_CLI_EXECUTABLE \"$<TARGET_FILE:neurus_cli>\"\n")
target_include_directories(neurus_plugin PUBLIC "${PROJECT_SOURCE_DIR}/src"
	"${CMAKE_BINARY_DIR}/generated" "${CMAKE_BINARY_DIR}/generated/$<CONFIG>")
target_link_libraries(neurus_plugin PUBLIC neurus_platform_paths nlohmann_json)
