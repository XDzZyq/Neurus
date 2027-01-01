# glsl-lang is a CPU-only parser/emitter. Keep its Rust ABI private to neurus_shader.
option(NEURUS_GLSL_LANG_FROM_SOURCE "Build the GLSL parser instead of using its Neurus-Lib archive" OFF)

set(NEURUS_GLSL_CRATE "${CMAKE_SOURCE_DIR}/lib/external/Neurus-Lib/scripts/glsl_lang_bridge")
set(NEURUS_GLSL_UPSTREAM "${CMAKE_SOURCE_DIR}/lib/external/Neurus-Lib/src/glsl-lang")
set(NEURUS_GLSL_PREBUILT "${CMAKE_SOURCE_DIR}/lib/external/Neurus-Lib/prebuilt/${NEURUS_PLATFORM}/glsl-lang")
if(WIN32)
	set(NEURUS_GLSL_ARCHIVE_NAME "neurus_glsl_lang.lib")
else()
	set(NEURUS_GLSL_ARCHIVE_NAME "libneurus_glsl_lang.a")
endif()

set(NEURUS_GLSL_ARCHIVE "${NEURUS_GLSL_PREBUILT}/lib/${NEURUS_GLSL_ARCHIVE_NAME}")
if(NOT NEURUS_GLSL_LANG_FROM_SOURCE AND EXISTS "${NEURUS_GLSL_ARCHIVE}"
	AND EXISTS "${NEURUS_GLSL_PREBUILT}/include/neurus_glsl_lang.h")
	message(STATUS "Using pre-compiled glsl-lang from ${NEURUS_GLSL_PREBUILT}")
	set(NEURUS_GLSL_INCLUDE_DIR "${NEURUS_GLSL_PREBUILT}/include")
	set(NEURUS_DEP_GLSL_LANG_FROM_LIB TRUE)
else()
	find_program(CARGO_EXECUTABLE cargo
		HINTS "$ENV{CARGO_HOME}/bin" "$ENV{USERPROFILE}/.cargo/bin" "$ENV{HOME}/.cargo/bin"
		REQUIRED)
	if(NOT EXISTS "${NEURUS_GLSL_UPSTREAM}/lang/Cargo.toml")
		message(FATAL_ERROR "glsl-lang sources are missing; run make update to initialize Neurus-Lib submodules")
	endif()
	message(STATUS "Building glsl-lang from the pinned Neurus-Lib sources")
	set(NEURUS_DEP_GLSL_LANG_FROM_LIB FALSE)
	set(NEURUS_GLSL_TARGET_DIR "${CMAKE_BINARY_DIR}/rust")
	set(NEURUS_GLSL_ARCHIVE "${NEURUS_GLSL_TARGET_DIR}/release/${NEURUS_GLSL_ARCHIVE_NAME}")
	set(NEURUS_GLSL_INCLUDE_DIR "${NEURUS_GLSL_CRATE}/include")

	# Retain explicitly configured toolchain homes for later IDE/shell builds.
	set(NEURUS_CARGO_HOME "$ENV{CARGO_HOME}" CACHE PATH "Optional Cargo home for the GLSL backend")
	set(NEURUS_RUSTUP_HOME "$ENV{RUSTUP_HOME}" CACHE PATH "Optional Rustup home for the GLSL backend")
	set(NEURUS_GLSL_ENV)
	foreach(toolchain_home CARGO_HOME RUSTUP_HOME)
		if(NEURUS_${toolchain_home})
			list(APPEND NEURUS_GLSL_ENV "${toolchain_home}=${NEURUS_${toolchain_home}}")
		endif()
	endforeach()

	file(GLOB_RECURSE NEURUS_GLSL_RUST_SOURCES CONFIGURE_DEPENDS
		"${NEURUS_GLSL_CRATE}/src/*" "${NEURUS_GLSL_CRATE}/include/*"
		"${NEURUS_GLSL_UPSTREAM}/*.rs" "${NEURUS_GLSL_UPSTREAM}/*.lalrpop"
		"${NEURUS_GLSL_UPSTREAM}/*Cargo.toml" "${NEURUS_GLSL_UPSTREAM}/*Cargo.lock")
	add_custom_command(
		OUTPUT "${NEURUS_GLSL_ARCHIVE}"
		COMMAND "${CMAKE_COMMAND}" -E env ${NEURUS_GLSL_ENV} "${CARGO_EXECUTABLE}" build --release --locked
			--manifest-path "${NEURUS_GLSL_CRATE}/Cargo.toml"
			--target-dir "${NEURUS_GLSL_TARGET_DIR}"
		DEPENDS ${NEURUS_GLSL_RUST_SOURCES}
			"${NEURUS_GLSL_CRATE}/Cargo.toml" "${NEURUS_GLSL_CRATE}/Cargo.lock"
		COMMENT "Building the glsl-lang parser and AST bridge"
		VERBATIM)
	add_custom_target(neurus_glsl_lang_build DEPENDS "${NEURUS_GLSL_ARCHIVE}")
endif()

add_library(neurus_glsl_lang STATIC IMPORTED GLOBAL)
set_target_properties(neurus_glsl_lang PROPERTIES
	IMPORTED_LOCATION "${NEURUS_GLSL_ARCHIVE}"
	INTERFACE_INCLUDE_DIRECTORIES "${NEURUS_GLSL_INCLUDE_DIR}")
if(TARGET neurus_glsl_lang_build)
	add_dependencies(neurus_glsl_lang neurus_glsl_lang_build)
endif()
if(WIN32)
	set_property(TARGET neurus_glsl_lang PROPERTY INTERFACE_LINK_LIBRARIES
		userenv ws2_32 bcrypt ntdll advapi32 synchronization)
elseif(UNIX)
	find_package(Threads REQUIRED)
	set_property(TARGET neurus_glsl_lang PROPERTY INTERFACE_LINK_LIBRARIES
		Threads::Threads ${CMAKE_DL_LIBS} m)
endif()
