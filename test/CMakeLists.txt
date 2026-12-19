# test/CMakeLists.txt - Unit Tests

# The source list is built first so the headless build can drop the Qt-only
# tests instead of compiling them against a Qt that is not installed.
set(NEURUS_TEST_SOURCES
	shared/TestVulkanShared.cpp
	shared/TestVulkanShared.hpp
	shared/TestWindow.hpp
	shared/TestMinimalSpv.hpp
	shared/test_main.cpp
	render/test_arraybuffer.cpp
	render/test_buffers.cpp
	render/test_buffer.cpp
	render/test_vulkan_context.cpp
	render/test_syncobjects.cpp
	render/test_image.cpp
	render/test_descriptor.cpp
	render/test_texture.cpp
	render/test_material.cpp
	render/test_mesh.cpp
	render/test_attachments.cpp
	render/test_renderpass.cpp
	render/test_gbuffer.cpp
	render/test_geometry_pipeline_warm.cpp
	render/test_ibl.cpp
	render/test_ibl_render.cpp
	render/test_lighting.cpp
	render/test_model_render.cpp
	render/test_deferred_shading.cpp
	render/test_ssao.cpp
	render/test_screenshot.cpp
	render/test_scene_wiring.cpp
	render/test_offscreen_render.cpp
	render/test_shadow_cubemap.cpp
	render/test_shadow_intensity.cpp
	render/test_sun_shadow_intensity.cpp
	render/test_multilight_shadow.cpp
	render/test_temporal_shadow.cpp
	render/test_sun_shadow_depth.cpp
	render/test_fxaa.cpp
	render/test_debug_pass.cpp
	render/test_gizmo_pass.cpp
	render/test_pickpixel.cpp
	render/test_render_graph.cpp
	render/test_render_graph_pipeline.cpp
	render/test_pass_factory.cpp
	render/test_graph_uploader.cpp
	render/test_pass_bindings.cpp
	render/test_shader_reflection.cpp
	render/test_resource_tag.cpp
	render/test_graph_access.cpp
	render/test_graph_barriers.cpp
	render/test_data_resources.cpp
	render/test_render_cache_resources.cpp
	render/test_null_scene_passes.cpp
	render/test_overlay_blend.cpp
	render/test_render_frame_snapshot.cpp
	render/test_frame_mailbox.cpp
	render/test_render_request_queue.cpp
	render/test_render_thread.cpp
	render/test_render_request_executor.cpp
	render/test_render_request_processor.cpp
	render/test_shared_queue.cpp
	render/test_timeline_semaphore.cpp
	editor/test_camera_controller.cpp
	editor/test_debug_draw_builder.cpp
	editor/test_editor_command_adapter.cpp
	editor/test_editor_overlay_redraw.cpp
	editor/test_editor_viewport.cpp
	editor/test_gizmo_draw_builder.cpp
	editor/test_input.cpp
	editor/test_event_bus.cpp
	editor/test_event_bus_typed.cpp
	editor/test_object_controller.cpp
	editor/test_scene_controller.cpp
	editor/test_operation_manager.cpp
	editor/test_operation_serialization.cpp
	editor/test_script_controller.cpp
	editor/test_shader_create.cpp
	editor/test_shader_editor_panel.cpp
	editor/test_ui_events_script.cpp
	editor/test_transform_gizmo.cpp
	editor/test_transform_gizmo_controller.cpp
	editor/test_viewport_camera.cpp
	scene/test_camera.cpp
	scene/test_mesh.cpp
	scene/test_uid.cpp
	scene/test_transform.cpp
	scene/test_light.cpp
	scene/test_sprite.cpp
	scene/test_scene.cpp
	scene/test_scene_integration.cpp
	scene/test_scene_serialize.cpp
	scene/test_scene_camera_activation.cpp
	scene/test_debug.cpp
	asset/test_project_roundtrip.cpp
	asset/test_resource_manager.cpp
	asset/test_default_project.cpp
	asset/test_serialize_optional.cpp
	asset/test_ui_component.cpp
	core/test_selections.cpp
	core/test_log_buffer.cpp
	core/test_uid.cpp
	ui/test_log_model.cpp
	ui/test_debug_properties.cpp
	ui/test_i18n.cpp
	ui/test_po_catalog.cpp
	ui/test_dock_identity.cpp
	ui/test_node_editor_panel.cpp
	ui/test_floating_window.cpp
	ui/test_layout_restore.cpp
	ui/test_viewport.cpp
	ui/test_ui_context.cpp
	ui/test_code_highlighter_python.cpp
	ui/test_script_console_panel.cpp
	ui/test_preferences_dialog.cpp
	ui/test_theme.cpp
	ui/test_appearance.cpp
	ui/test_widget_theme.cpp
	ui/test_run_script_menu.cpp
	app/test_preferences.cpp
	platform/test_platform_paths.cpp
	platform/test_platform_system.cpp
	command/test_command_types.cpp
	command/test_command_json.cpp
	command/test_dispatcher.cpp
	command/test_frame.cpp
	command/test_session_registry.cpp
	command/test_ipc_roundtrip.cpp
	command/test_cli_parse.cpp
	cli/test_plugin_discovery.cpp
	command/test_process_launch.cpp
	command/test_terminal_binding.cpp
	app/test_app_args.cpp
	session/test_session_command.cpp
)

# Headless build: no Qt, so the UI tests, the QApplication test runner and every
# test whose subject is a QObject (the UIEvents bus, the Qt input translation,
# the UI panels) are not built. Everything else runs against the headless
# renderer and the real GPU.
if(NOT NEURUS_BUILD_UI)
	list(FILTER NEURUS_TEST_SOURCES EXCLUDE REGEX "^ui/")
	list(REMOVE_ITEM NEURUS_TEST_SOURCES
		shared/test_main.cpp
		editor/test_event_bus.cpp
		editor/test_input.cpp
		editor/test_operation_manager.cpp
		editor/test_operation_serialization.cpp
		editor/test_scene_controller.cpp
		editor/test_shader_editor_panel.cpp
		editor/test_ui_events_script.cpp
	)
	list(APPEND NEURUS_TEST_SOURCES shared/test_main_headless.cpp)
endif()

add_executable(neurus_test ${NEURUS_TEST_SOURCES})

# Scripting engine unit tests. The script layer is always built.
target_sources(neurus_test PRIVATE
	script/test_script_engine.cpp
	script/test_neural_executor.cpp
	script/test_plugin_entry.cpp
	command/test_process_capture.cpp
	script/test_script_bindings.cpp
	script/test_script_writes.cpp
	script/test_script_shader.cpp
	script/test_script_file_roundtrip.cpp
	script/test_script_graph.cpp
	script/test_script_preload.cpp
	script/test_script_isolation.cpp
	script/test_script_sandbox.cpp
)

target_link_libraries(neurus_test PRIVATE
	neurus_shader
	shaderc_shared
	neurus_scene
	neurus_session
	neurus_app_core
	neurus_platform
	neurus_command
	neurus_ipc
	neurus_render
	neurus_render_passes
	neurus_editor
	neurus_asset
	gtest
	cli11
	neurus_cli_core
	Vulkan::Vulkan
)

if(NEURUS_BUILD_UI)
	target_link_libraries(neurus_test PRIVATE
		neurus_app
		neurus_ui
		Qt6::Core
		Qt6::Test
		Qt6::Quick
		Qt6::Qml
	)
endif()

if(WIN32)
	target_sources(neurus_test PRIVATE shared/win/TestWindowWin32.cpp)

	# The prebuilt qtadvanceddocking archive ships without its PDB, so linking it
	# reports one LNK4099 per object file. The GUI target suppresses the same
	# warning; the test binary links the same archive and needs the same switch.
	target_link_options(neurus_test PRIVATE /ignore:4099)
elseif(APPLE)
	target_sources(neurus_test PRIVATE
		shared/mac/TestWindowMacOS.cpp
		command/test_process_mac.cpp
	)
elseif(UNIX AND NOT APPLE)
	target_sources(neurus_test PRIVATE shared/linux/TestWindowLinux.cpp)
endif()

if(MSVC)
	# std::tmpfile has no portable safe replacement - tmpfile_s is Windows-only -
	# so the CRT deprecation warning is suppressed for this one test file.
	set_source_files_properties(platform/test_platform_system.cpp
		PROPERTIES COMPILE_DEFINITIONS "_CRT_SECURE_NO_WARNINGS")
endif()

target_link_libraries(neurus_test PRIVATE
	neurus_script
)

target_include_directories(neurus_test PRIVATE
	${CMAKE_SOURCE_DIR}/src
	${CMAKE_SOURCE_DIR}/test
)

# Compute relative path from CMAKE_BINARY_DIR to source root for
# reference image resolution at CTest CWD (WORKING_DIRECTORY below).
file(RELATIVE_PATH TEST_RELATIVE_PROJECT_DIR "${CMAKE_BINARY_DIR}" "${CMAKE_SOURCE_DIR}")

target_compile_definitions(neurus_test PRIVATE
	TEST_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
	TEST_RELATIVE_PROJECT_DIR="${TEST_RELATIVE_PROJECT_DIR}"
	GLM_FORCE_DEPTH_ZERO_TO_ONE
)

# Enable Qt MOC for test files containing QObject subclasses
if(NEURUS_BUILD_UI)
	set_target_properties(neurus_test PROPERTIES AUTOMOC ON)
endif()

# MSVC: disable Qt's MOC warnings in test code
if(MSVC)
	target_compile_options(neurus_test PRIVATE /wd4100 /wd4189 /FS)
endif()

# Windows: deploy Qt DLLs so test executable can run standalone
# MUST come before gtest_discover_tests (POST_BUILD ordering)
if(WIN32 AND WINDEPLOYQT)
	# Qt6Test DLL is not auto-deployed by windeployqt, so we copy it manually
	file(REAL_PATH "${Qt6_DIR}/../../../bin" _qt6_bin_dir)
	add_custom_command(TARGET neurus_test POST_BUILD
		COMMAND "${WINDEPLOYQT}"
			--no-opengl-sw
			--no-system-d3d-compiler
			--no-compiler-runtime
			--verbose 0
			$<TARGET_FILE:neurus_test>
		COMMAND ${CMAKE_COMMAND} -E copy
			"${_qt6_bin_dir}/$<IF:$<CONFIG:Debug>,Qt6Testd.dll,Qt6Test.dll>"
			$<TARGET_FILE_DIR:neurus_test>
		COMMENT "Deploying Qt DLLs for test executable (including Qt6Test)"
	)
endif()

# Deploy shaderc_shared.dll alongside the test executable
if(WIN32 AND TARGET shaderc_shared)
	add_custom_command(TARGET neurus_test POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E copy_if_different
			$<TARGET_FILE:shaderc_shared>
			$<TARGET_FILE_DIR:neurus_test>
		COMMENT "Copying shaderc_shared.dll for runtime access"
	)
endif()

# Deploy the CPython runtime DLL so the ScriptEngine tests can load Python.
if(WIN32)
	add_custom_command(TARGET neurus_test POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E copy_if_different
			"${NEURUS_PYTHON_DLL}"
			"$<TARGET_FILE_DIR:neurus_test>"
		COMMENT "Copying the CPython runtime DLL for runtime access"
	)
endif()

# Copy res/ to the build directory so tests can access assets from CWD
# (ctest runs from CMAKE_BINARY_DIR; no relative path probing needed)
add_custom_command(TARGET neurus_test POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E copy_directory
		"${CMAKE_SOURCE_DIR}/res"
		"${CMAKE_BINARY_DIR}/res"
	COMMENT "Copying res/ to build directory for test access"
)

# Copy test fixtures to the build directory. These live under test/ because res/
# is shipped runtime content; tests still reach them relative to CWD.
add_custom_command(TARGET neurus_test POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E copy_directory
		"${CMAKE_CURRENT_SOURCE_DIR}/scripts"
		"${CMAKE_BINARY_DIR}/testdata/scripts"
	COMMENT "Copying test fixtures to build directory for test access"
)

# Register tests with CTest.
# WORKING_DIRECTORY pinned to CMAKE_BINARY_DIR so res/ and testdata/ (copied
# there by POST_BUILD) are always resolvable relative to CWD.
include(GoogleTest)

# This executable proves that document/shader/editor behavior does not require
# the renderer, Vulkan loader, Qt, or the embedded Python runtime.
add_executable(neurus_cpu_test
	shared/test_main_headless.cpp
	core/test_graph.cpp
	core/test_graph_morphism.cpp
	core/test_graph_clone.cpp
	asset/test_meshdata.cpp
	asset/test_imagedata.cpp
	asset/test_neural_manifest.cpp
	asset/test_pass_ports.cpp
	asset/test_graph_component.cpp
	asset/test_project_exports.cpp
	asset/test_resource_import.cpp
	plugin/test_plugin_catalog.cpp
	asset/test_project_lazy_save.cpp
	asset/test_shader_data.cpp
	asset/test_shader_data_source.cpp
	asset/test_shader_graph_data.cpp
	asset/test_render_graph_data.cpp
	asset/test_render_graph_document.cpp
	render/test_shader_parser.cpp
	render/test_shader_ast.cpp
	render/test_shader_graph.cpp
	render/test_shader_graph_types.cpp
	render/test_shader_graph_corpus.cpp
	render/test_shader_ports.cpp
	editor/test_editor_render_graph.cpp
	editor/test_active_shader.cpp
	editor/test_editor_scene_lifecycle.cpp
	editor/test_shader_controller.cpp
	editor/test_render_config_controller.cpp
	render_api/test_render_requests.cpp
)
target_link_libraries(neurus_cpu_test PRIVATE
	neurus_shader
	neurus_editor
	neurus_render_api
	neurus_asset
	neurus_scene
	neurus_plugin
	gtest
	nlohmann_json
)
target_include_directories(neurus_cpu_test PRIVATE
	${CMAKE_SOURCE_DIR}/src
	${CMAKE_SOURCE_DIR}/test
	${Vulkan_INCLUDE_DIRS} # SPIR-V format declarations; no Vulkan loader linkage.
)
target_compile_definitions(neurus_cpu_test PRIVATE
	TEST_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
	TEST_RELATIVE_PROJECT_DIR="${TEST_RELATIVE_PROJECT_DIR}"
	GLM_FORCE_DEPTH_ZERO_TO_ONE
)
add_custom_command(TARGET neurus_cpu_test POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E copy_directory
		"${CMAKE_SOURCE_DIR}/res" "${CMAKE_BINARY_DIR}/res"
)
if(WIN32 AND TARGET shaderc_shared)
	add_custom_command(TARGET neurus_cpu_test POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E copy_if_different
			$<TARGET_FILE:shaderc_shared> $<TARGET_FILE_DIR:neurus_cpu_test>
	)
endif()
# Discover CPU cases once after linking. CTest groups them when it reads the
# configuration-specific JSON, so changes to labels do not require relinking.
get_property(_neurus_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
set(_neurus_cpu_dir "${CMAKE_CURRENT_BINARY_DIR}")
set(_neurus_cpu_include "${_neurus_cpu_dir}/neurus_cpu_$<CONFIG>_include.cmake")
file(GENERATE OUTPUT "${_neurus_cpu_include}"
	CONTENT "set(NEURUS_CPU_EXECUTABLE [==[$<TARGET_FILE:neurus_cpu_test>]==])
set(NEURUS_CPU_WORKING_DIR [==[${CMAKE_BINARY_DIR}]==])
set(NEURUS_CPU_JSON [==[${_neurus_cpu_dir}/neurus_cpu_$<CONFIG>_list.json]==])
include([==[${CMAKE_SOURCE_DIR}/cmake/NeurusCPUDiscover.cmake]==])
")
if(_neurus_multi_config)
	file(WRITE "${_neurus_cpu_dir}/neurus_cpu_include.cmake"
		"set(cpu_include \"${_neurus_cpu_dir}/neurus_cpu_\${CTEST_CONFIGURATION_TYPE}_include.cmake\")
if(NOT EXISTS \"\${cpu_include}\")
  message(FATAL_ERROR \"Missing CPU test include for configuration '\${CTEST_CONFIGURATION_TYPE}'\")
endif()
include(\"\${cpu_include}\")
")
	set(_neurus_cpu_include "${_neurus_cpu_dir}/neurus_cpu_include.cmake")
else()
	set(_neurus_cpu_include "${_neurus_cpu_dir}/neurus_cpu_${CMAKE_BUILD_TYPE}_include.cmake")
endif()
add_custom_command(TARGET neurus_cpu_test POST_BUILD
	BYPRODUCTS "${_neurus_cpu_dir}/neurus_cpu_$<CONFIG>_list.json"
	COMMAND "${CMAKE_COMMAND}" -E rm -f "${_neurus_cpu_dir}/neurus_cpu_$<CONFIG>_list.json"
	COMMAND "$<TARGET_FILE:neurus_cpu_test>" --gtest_list_tests
		"--gtest_output=json:${_neurus_cpu_dir}/neurus_cpu_$<CONFIG>_list.json"
	WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
	VERBATIM
)
add_test(NAME Neurus.LayerBoundaries
	COMMAND "${Python_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/check_layer_boundaries.py"
)
add_test(NAME Neurus.LayerBoundaryChecker
	COMMAND "${Python_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test_check_layer_boundaries.py"
)

add_test(NAME Neurus.PluginPackages
	COMMAND "${Python_EXECUTABLE}" -m unittest discover
		-s "${CMAKE_SOURCE_DIR}/test/plugin" -p test_host_installer.py -v)
set_tests_properties(Neurus.PluginPackages PROPERTIES LABELS "Layer::Plugin;Severity::High")

gtest_discover_tests(neurus_test
	TEST_PREFIX "Neurus."
	NO_PRETTY_TYPES NO_PRETTY_VALUES
	DISCOVERY_TIMEOUT 30
	WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
)

set_tests_properties(Neurus.LayerBoundaries PROPERTIES LABELS "Layer::Architecture;Severity::High")
set_tests_properties(Neurus.LayerBoundaryChecker PROPERTIES LABELS "Layer::Architecture;Severity::Medium")
set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${CMAKE_SOURCE_DIR}/cmake/NeurusTestLabels.cmake")
set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${_neurus_cpu_include}")
