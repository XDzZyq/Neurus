cmake_minimum_required(VERSION 3.27)
project(Neurus VERSION 0.1.0 LANGUAGES CXX)

# ---------------------------------------------------------------------------
# C++ Standard
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---------------------------------------------------------------------------
# MSVC Settings
# ---------------------------------------------------------------------------
if(MSVC)
	add_compile_options(/W4 /utf-8 /MP)
	# Every TU that includes <cereal/archives/json.hpp> + <cereal/types/polymorphic.hpp>
	# emits one COMDAT section per instantiated function. The registration TUs
	# (editor/operations/registrations, scene/registrations) are all-macro files
	# with nothing to fold, so they blow past MSVC's default 65535-section COFF
	# limit (error C1128) as soon as a few more types are registered. /bigobj only
	# widens that limit -- no codegen or ABI change -- and cereal builds itself the
	# same way (see lib/external/Neurus-Lib/src/cereal/CMakeLists.txt).
	add_compile_options(/bigobj)
	# Suppress MSVC-specific noisy warnings for third-party headers
	add_compile_options(/wd4100)  # unreferenced formal parameter
	add_compile_options(/wd4127)  # conditional expression is constant
	add_compile_options(/wd4189)  # local variable is initialized but not referenced
	add_compile_options(/wd4201)  # nonstandard extension: nameless struct/union
	add_compile_options(/wd4324)  # structure was padded due to alignment specifier
endif()

# ---------------------------------------------------------------------------
# Apple Linker Settings
# ---------------------------------------------------------------------------
if(APPLE)
	# CMake repeats static archives on purpose to resolve cyclic dependencies
	# between the layer libraries. ld64 since Xcode 15 reports every repeat as
	# "ignoring duplicate libraries"; the repetition is intentional, so the
	# warning is turned off rather than the link order reworked.
	add_link_options(-Wl,-no_warn_duplicate_libraries)
endif()

# ---------------------------------------------------------------------------
# Project Options
# ---------------------------------------------------------------------------
option(NEURUS_BUILD_TESTS "Build unit tests" ON)
option(NEURUS_ENABLE_VALIDATION "Enable Vulkan validation layers" OFF)

# The Qt UI is a Windows/macOS product. Linux has no window-system surface
# implementation (src/platform/linux/LinuxSurface.cpp is a headless stub), so the
# platform default there is off: a plain `cmake -B build` on a server must not
# require Qt.
if(WIN32 OR APPLE)
	set(NEURUS_UI_DEFAULT ON)
else()
	set(NEURUS_UI_DEFAULT OFF)
endif()
option(NEURUS_BUILD_UI "Build the Qt6 UI and the GUI executable" ${NEURUS_UI_DEFAULT})

# The headless renderer is the Linux build of Neurus: no Qt, no window system.
# Windows and macOS keep the GUI as their product, so it defaults on only for
# the platforms that have no GUI surface implementation.
if(WIN32 OR APPLE)
	set(NEURUS_HEADLESS_DEFAULT OFF)
else()
	set(NEURUS_HEADLESS_DEFAULT ON)
endif()
option(NEURUS_BUILD_HEADLESS "Build the headless (windowless) renderer" ${NEURUS_HEADLESS_DEFAULT})

# ---------------------------------------------------------------------------
# Debug macro (uniform across compilers)
# ---------------------------------------------------------------------------
# MSVC's CRT auto-defines _DEBUG in Debug builds; Clang/GCC do not. Define it
# ourselves so NEURUS_LOG and any other _DEBUG-guarded code behave the same on
# every platform.
add_compile_definitions($<$<CONFIG:Debug>:_DEBUG>)

# ---------------------------------------------------------------------------
# Dependencies
# ---------------------------------------------------------------------------

# GLM (header-only math library)
add_subdirectory(lib/external/Neurus-Lib/src/glm EXCLUDE_FROM_ALL)
target_include_directories(glm INTERFACE lib/external/Neurus-Lib/src/glm)

# STB (header-only image library - stub, only stb_image.h needed later)
add_library(stb INTERFACE)
target_include_directories(stb INTERFACE lib/external/Neurus-Lib/src/stb)

# Cereal (header-only serialization library)
add_library(cereal INTERFACE)
target_include_directories(cereal INTERFACE lib/external/Neurus-Lib/src/cereal/include)

# Standalone Asio (header-only networking, loopback command transport)
add_library(asio INTERFACE)
target_include_directories(asio SYSTEM INTERFACE lib/external/Neurus-Lib/src/asio/include)
target_compile_definitions(asio INTERFACE
	ASIO_STANDALONE
	ASIO_NO_DEPRECATED
	WIN32_LEAN_AND_MEAN
	_WIN32_WINNT=0x0601)
if(WIN32)
	target_link_libraries(asio INTERFACE ws2_32 mswsock bcrypt)
endif()

# CLI11 (header-only command-line parser)
add_library(cli11 INTERFACE)
target_include_directories(cli11 SYSTEM INTERFACE lib/external/Neurus-Lib/src/cli11/include)

# nlohmann/json (header-only JSON used by the command protocol)
add_library(nlohmann_json INTERFACE)
target_include_directories(nlohmann_json SYSTEM INTERFACE lib/external/Neurus-Lib/src/json/include)

# Vulkan (from SDK)
# The LunarG Linux SDK keeps its loader under lib/VulkanLoader/lib rather than
# lib/, which FindVulkan does not probe; point it at the loader explicitly.
if(UNIX AND NOT APPLE AND DEFINED ENV{VULKAN_SDK}
   AND EXISTS "$ENV{VULKAN_SDK}/lib/VulkanLoader/lib/libvulkan.so"
   AND NOT Vulkan_LIBRARY)
	set(Vulkan_LIBRARY "$ENV{VULKAN_SDK}/lib/VulkanLoader/lib/libvulkan.so" CACHE FILEPATH
		"Vulkan loader library" FORCE)
endif()
find_package(Vulkan REQUIRED)
if(NOT Vulkan_FOUND)
	message(FATAL_ERROR "Vulkan SDK not found. Set VULKAN_SDK environment variable.")
endif()

# Qt6 (window, QML, EventBus). Optional: the headless renderer is Qt-free, so a
# Linux server needs no Qt install at all.
if(NEURUS_BUILD_UI)
	find_package(Qt6 REQUIRED COMPONENTS Core Gui GuiPrivate Quick Qml Widgets Test)
else()
	message(STATUS "Neurus UI disabled (NEURUS_BUILD_UI=OFF): Qt is not required")
endif()

# ---------------------------------------------------------------------------
# Scripting (embedded CPython + pybind11) - always on
# ---------------------------------------------------------------------------
# The uv-managed environment under lib/ (owned by Neurus) reuses the base
# interpreter's DLL and headers (PEP 405), so we link the base CPython and
# attach the environment at runtime (script-system design, sections 8 and 9).
# There is no switch: every build embeds the script engine, so the `script.*`
# command family behaves identically on every platform.
	# Managed environment. Overridable for release bundling or another env.
	set(NEURUS_PYTHON_ENV "${CMAKE_SOURCE_DIR}/lib/.venv" CACHE PATH
		"Path to the Neurus-managed Python environment (uv venv)")

	if(WIN32)
		set(Python_EXECUTABLE "${NEURUS_PYTHON_ENV}/Scripts/python.exe")
	else()
		set(Python_EXECUTABLE "${NEURUS_PYTHON_ENV}/bin/python")
	endif()

	# Resolve the base prefix up front: it is both the FindPython root (a venv
	# ships no headers or import libraries) and the runtime PyConfig home.
	execute_process(
		COMMAND "${Python_EXECUTABLE}" -c "import sys;print(sys.base_prefix)"
		OUTPUT_VARIABLE NEURUS_PYTHON_HOME
		OUTPUT_STRIP_TRAILING_WHITESPACE
		RESULT_VARIABLE NEURUS_PYTHON_HOME_RESULT
		ERROR_QUIET
	)
	if(NOT NEURUS_PYTHON_HOME_RESULT EQUAL 0 OR NEURUS_PYTHON_HOME STREQUAL "")
		message(FATAL_ERROR
			"'${Python_EXECUTABLE}' could not be run. "
			"Run 'make update' to provision lib/.venv, or set -DNEURUS_PYTHON_ENV=<path>.")
	endif()
	# Normalize to forward slashes so the value is a valid C string literal.
	file(TO_CMAKE_PATH "${NEURUS_PYTHON_HOME}" NEURUS_PYTHON_HOME)

	# STANDARD keeps an active VIRTUAL_ENV variable from steering the search;
	# Python_ROOT_DIR points at the base install that owns the headers/libraries.
	set(Python_FIND_VIRTUALENV STANDARD)
	set(Python_ROOT_DIR "${NEURUS_PYTHON_HOME}")
	find_package(Python REQUIRED COMPONENTS Development.Embed)

	# pybind11 comes from the env (no extra submodule): ask the interpreter
	# where its CMake config lives, and fall back to the conventional layout.
	execute_process(
		COMMAND "${Python_EXECUTABLE}" -m pybind11 --cmakedir
		OUTPUT_VARIABLE NEURUS_PYBIND11_CMAKEDIR
		OUTPUT_STRIP_TRAILING_WHITESPACE
		RESULT_VARIABLE NEURUS_PYBIND11_QUERY_RESULT
		ERROR_QUIET
	)
	if(NEURUS_PYBIND11_QUERY_RESULT EQUAL 0 AND IS_DIRECTORY "${NEURUS_PYBIND11_CMAKEDIR}")
		set(pybind11_DIR "${NEURUS_PYBIND11_CMAKEDIR}" CACHE PATH
			"pybind11 CMake package directory" FORCE)
	else()
		set(pybind11_DIR "${NEURUS_PYTHON_ENV}/Lib/site-packages/pybind11/share/cmake/pybind11"
			CACHE PATH "pybind11 CMake package directory" FORCE)
	endif()
	find_package(pybind11 CONFIG REQUIRED)

	# The CPython runtime DLL lives in the base prefix root. Windows never
	# searches the environment directory, so copy it next to each executable.
	if(WIN32)
		set(NEURUS_PYTHON_DLL
			"${NEURUS_PYTHON_HOME}/python${Python_VERSION_MAJOR}${Python_VERSION_MINOR}.dll")
	endif()

	message(STATUS "Neurus scripting: Python ${Python_VERSION} (base: ${NEURUS_PYTHON_HOME})")

	# Generated home for the embedded interpreter (see ScriptEngineImpl.hpp).
	file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated/script")
	# Normalize the environment path so it is a valid C string literal.
	file(TO_CMAKE_PATH "${NEURUS_PYTHON_ENV}" NEURUS_PYTHON_ENV_STR)
	configure_file(
		"${CMAKE_SOURCE_DIR}/src/script/neurus_python_config.hpp.in"
		"${CMAKE_BINARY_DIR}/generated/script/neurus_python_config.hpp"
		@ONLY
	)


# ---------------------------------------------------------------------------
# Pre-compiled / Source Dependency Resolution
# ---------------------------------------------------------------------------
# Dependencies.cmake provides neurus_find_dependency() which prefers
# pre-compiled libraries in lib/external/Neurus-Lib/prebuilt/<platform>/<name>/ over source builds
# in lib/external/Neurus-Lib/src/<name>/. Run `make update` to download pre-compiled binaries.
# ---------------------------------------------------------------------------
include(cmake/Dependencies.cmake)
neurus_detect_platform()

# Qt-Advanced-Docking is a Qt C++ library: only a build with a UI can use it.
if(NEURUS_BUILD_UI)
	neurus_find_dependency(qtadvanceddocking)
endif()
neurus_find_dependency(shaderc)

# Neurus-Bridge owns Vulkan/accelerator interop. Build its native library from
# the pinned internal Neurus-Bridge submodule; its Python extension is packaged separately.
set(NEURUS_BRIDGE_BUILD_PYTHON OFF CACHE BOOL "Build the Neurus-Bridge Python extension" FORCE)
set(NEURUS_BRIDGE_BUILD_TESTS OFF CACHE BOOL "Build Neurus-Bridge standalone tests" FORCE)
set(NEURUS_BRIDGE_BUILD_VULKAN ON CACHE BOOL "Build Neurus-Bridge Vulkan interop" FORCE)
add_subdirectory(lib/internal/Neurus-Bridge EXCLUDE_FROM_ALL)

# Locate windeployqt for DLL deployment (Windows UI only)
if(WIN32 AND NEURUS_BUILD_UI)
	find_program(WINDEPLOYQT windeployqt
		HINTS "${Qt6_DIR}/../../../bin"  # e.g. D:/Qt/6.11.1/msvc2022_64/bin
		DOC "Path to windeployqt executable"
		REQUIRED
	)
	message(STATUS "Found windeployqt: ${WINDEPLOYQT}")
endif()



# ---------------------------------------------------------------------------
# Output Directories
# ---------------------------------------------------------------------------
# Place executables directly in build/Debug/ (or build/Release/) instead of
# mirroring the source tree under build/src/Debug/.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

# ---------------------------------------------------------------------------
# Subdirectories
# ---------------------------------------------------------------------------


add_subdirectory(src)

if(NEURUS_BUILD_TESTS)
	enable_testing()
	add_subdirectory(lib/external/Neurus-Lib/src/googletest EXCLUDE_FROM_ALL)
	add_subdirectory(test)
endif()
