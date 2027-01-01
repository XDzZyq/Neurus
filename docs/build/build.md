# Build

Neurus builds with CMake presets on Windows (MSVC) and macOS (Ninja), with
pre-compiled dependencies fetched by the `lib/external/Neurus-Lib` submodule.

## Prerequisites

- Visual Studio 2022 (MSVC C++20 toolchain)
- CMake >= 3.27
- Vulkan SDK 1.4.x (with `$env:VULKAN_SDK` set)
- Qt 6.8+ (with `CMAKE_PREFIX_PATH` pointing to install)
- GNU Make (via MSYS2, Chocolatey, or Git Bash)
- Rust stable and Cargo only when building the GLSL parser from source

## Quick Start

```bash title="Quick start"
# Clone with submodules
git clone --recurse-submodules https://github.com/XDzZyq/Neurus.git
cd Neurus

# Init submodules, download pre-compiled deps via lib/external/Neurus-Lib/, configure CMake
make update

# Build debug
cmake --build build --config Debug

# Build release
cmake --preset win && cmake --build build --config Release

# Generate VS 2022 solution (outside source tree)
make nobuild
# Opens: ../Neurus_VS2022/Neurus.sln

# Build and run tests
make check
```

## CMake Presets

`CMakePresets.json` defines four configure presets and their build presets:

- `win` - Windows x64 (Visual Studio 17 2022, MSVC), binaryDir `build/`, Debug +
  Release via `--config`; sets `CMAKE_PREFIX_PATH`, `NEURUS_BUILD_TESTS=ON`,
  `NEURUS_ENABLE_VALIDATION=ON`. Build presets: `win-debug`, `win-release`.
- `vs2022` - Visual Studio 2022 solution for IDE development, generated at
  `../Neurus_VS2022`.
- `macos` - macOS arm64 Ninja Multi-Config, binaryDir `build/`, Debug + Release
  in one tree. Build presets: `macos`, `macos-release`.
- `linux` - Linux x64 headless, Ninja single-config, binaryDir `build/linux`,
  `NEURUS_BUILD_UI=OFF`, `NEURUS_BUILD_HEADLESS=ON`. Build preset:
  `linux-debug`.

Makefile convenience targets:

- `make update` - init submodules, download pre-compiled deps, configure CMake
- `make build` - full Debug build; `make build app` / `make build test` narrow to
  `Neurus` (`Neurus.exe` on Windows, `Neurus.app` on macOS) / `neurus_test`
- `make check` - run all tests (or `make check FILTER="-R Pattern"`)

Additional targets:

- `neurus_command` - Qt-free typed command core
- `neurus_ipc` - Qt-free loopback transport and registry
- `neurus_cli` - output name `neurus`, written to `<build>/<config>/cli/` so it
  cannot collide with `Neurus.exe` on a case-insensitive filesystem
- `make release` - configure + build Release
- `make nobuild` - generate the VS 2022 solution at `../Neurus_VS2022`
- `make clean` - clean the Debug build
- `make doc-deps` - install the pinned MkDocs and graphify Python dependencies
- `make doc` - build the structure graph and the web documentation into `site/`
- `make doc-serve` - same, then serve the docs with live reload

## Linux Headless

Linux builds the headless renderer: no Qt, no window system, no swapchain. The
binary is `neurus_headless`, the CLI is `neurus`, and both land in
`build/linux/cli/` so `neurus open` finds the app as a sibling with no `--app`.

Toolchain, provisioned without root (paths are examples; anything on
`PATH`/`LD_LIBRARY_PATH` works):

```bash
# CMake + Ninja (PyPI wheels), and the LunarG Vulkan SDK extraction
python3 -m venv ~/.local/neurus-toolchain/pyenv
~/.local/neurus-toolchain/pyenv/bin/pip install "cmake==3.31.6" ninja uv
# LunarG SDK 1.4.x, extracted to ~/.local/neurus-toolchain/vulkansdk
tar -xJf vulkansdk-linux-x86_64-<version>.tar.xz \
    -C ~/.local/neurus-toolchain/vulkansdk --strip-components=1
```

Add the environment to `~/.bashrc` (`uv` and CMake come from the same venv, so
they land on `PATH` with the rest):

```bash
export VULKAN_SDK=$HOME/.local/neurus-toolchain/vulkansdk/x86_64
export PATH=$HOME/.local/neurus-toolchain/pyenv/bin:$VULKAN_SDK/bin:$PATH
# Loader directory only: the SDK's lib/ also holds libshaderc_shared.so.1, and
# LD_LIBRARY_PATH outranks a binary's RUNPATH, so adding it would load the SDK
# copy instead of the released prebuilt in lib/external/Neurus-Lib/prebuilt/linux.
export LD_LIBRARY_PATH=$VULKAN_SDK/lib/VulkanLoader/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
# The SDK's validation layers are not in the system layer directories.
export VK_ADD_LAYER_PATH=$VULKAN_SDK/share/vulkan/explicit_layer.d${VK_ADD_LAYER_PATH:+:$VK_ADD_LAYER_PATH}
```

Then, in a new shell:

```bash
make update      # submodules, prebuilt shaderc, lib/.venv, configure
make build
make check
```

The environment above puts the SDK's **1.4 loader** first. The system loader is
often older (Ubuntu 22.04 ships 1.3.204) and `VulkanContext` requests
`VK_API_VERSION_1_4`; the context retries at 1.3 only when a loader rejects 1.4
outright. Validation layers resolve their own libraries relative to their
manifests, so `VK_ADD_LAYER_PATH` is what makes the SDK's layer discoverable.

The Linux build consumes shaderc from `lib/external/Neurus-Lib/prebuilt/linux/shaderc`, downloaded
and verified by `make update` from the `lib-<sha12>` release that Neurus-Lib
publishes for every commit on `main`. `cmake/Dependencies.cmake` falls back to
`$VULKAN_SDK/lib/libshaderc_shared.so` only when that archive has not been
fetched yet, so a fresh checkout still configures. `lib/external/Neurus-Lib/prebuilt/linux` carries
shaderc and glsl-lang: `qtadvanceddocking` is a Qt library and the Linux build has no Qt.

**GPU prerequisite.** The NVIDIA kernel module alone is not enough: a container
image without the graphics userland (no `libGLX_nvidia.so.0`) enumerates only
lavapipe, and `/etc/vulkan/icd.d/nvidia_icd.json` fails to load. Install the
driver's graphics libraries matching the loaded module, for example

```bash
sudo sh NVIDIA-Linux-x86_64-<driver>.run --no-kernel-module --silent
sudo ldconfig
vulkaninfo --summary   # must list the physical GPU, not llvmpipe
```

The script layer is always built: every configuration embeds CPython, so
`script.info`, `script.run`, `script.eval`, `script.console` and `script.clear`
behave the same on every platform. `lib/.venv` is therefore a configure
requirement, and configure fails with an actionable message when it is missing.
Provision it with `sh scripts/setup_python_env.sh` (run by `make update`),
which needs `uv` on `PATH` (the toolchain venv above provides it); uv downloads
the pinned CPython (3.12) on first use.

## Web Documentation

The published site at <https://xdzzyq.github.io/Neurus/> is built by
`.github/workflows/docs_build.yml` on every push to master touching `docs/` or
`src/`, and deployed to GitHub Pages from the build artifact. `mkdocs.yml` at the
repository root holds the configuration.

It combines three sources:

- the hand-written pages under `docs/`, which are the only tracked content
- a Doxygen API reference generated from `src/` by the mkdoxy plugin into
  `docs/Neurus/`
- the project structure graph, generated from `src/` by graphify into
  `docs/graphify.html`

The last two are build output and gitignored. Reproduce the whole site locally
with `make doc` - it runs the same steps as CI minus the Pages upload, including
`mkdocs build --strict`, so a green `make doc` predicts a green deploy. Doxygen
and Graphviz must be on `PATH` for the API reference.

Dependencies are pinned in two files rather than one: `.github/requirements-docs.txt`
for MkDocs and `.github/requirements-graph.txt` for graphify, which pulls roughly
thirty extra packages. Prose-only edits need only the former plus `mkdocs serve`;
the structure-graph link simply 404s without the graph present.

Documentation-only commits do not run the C++ matrix. `ci.yml` filters them out
on push and skips the build jobs by condition on pull requests, reporting through
a single `ci-gate` status check. See `.github/instructions/tips.instructions.md`
for the graphify pipeline details.

## GLSL Parser Bridge

Neurus-Lib pins glsl-lang 0.8.1 as the `lib/external/Neurus-Lib/src/glsl-lang` Git submodule and
owns its Rust C ABI bridge under `lib/external/Neurus-Lib/scripts/glsl_lang_bridge/`. The bridge's
`Cargo.lock` pins the remaining Rust dependencies. Neurus links the resulting
static library into `neurus_shader`; shaderc continues to compile SPIR-V.
Neither parser nor bridge depends on Qt or a Vulkan runtime.

`make update` downloads the matching Neurus-Lib release. CMake prefers its
`lib/external/Neurus-Lib/prebuilt/<platform>/glsl-lang/` archive and header, so normal desktop and
headless builds do not require Rust. Consumer CI checks that this archive is
used; Neurus-Lib's producer CI owns the Rust build and ABI smoke test.

If the archive is absent, CMake builds the pinned sources with Rust stable and
Cargo. Set `NEURUS_GLSL_LANG_FROM_SOURCE=ON` to select this path explicitly.
On Windows, use the MSVC Rust toolchain matching the C++ architecture. CMake
finds `cargo` on `PATH`; `CARGO_EXECUTABLE` can name an isolated installation.
Explicit `CARGO_HOME` and `RUSTUP_HOME` values at configure time are retained
for subsequent builds. The first source build needs registry access or a
populated Cargo cache. No separate manual Cargo invocation is required.

## Dependency System

Neurus supports two modes for third-party dependencies that can be compiled
ahead of time.

**Pre-compiled (recommended).** Run `make update` to init the submodules and
download pre-compiled binaries from the
[Neurus-Lib](https://github.com/XDzZyq/Neurus-Lib) GitHub Release. Binaries are
extracted into `lib/external/Neurus-Lib/prebuilt/<platform>/`, inside the `lib/external/Neurus-Lib` submodule
(git-ignored there). The CMake build system automatically detects pre-compiled
libraries and skips source builds for:

- **shaderc** - shader compilation library (saves ~40-60s per build)
- **glsl-lang** - GLSL parser and AST bridge (no Rust toolchain needed by consumers)
- **qtadvanceddocking** - Qt Advanced Docking System (saves ~15s per build),
  **only when its compatibility stamp matches this build** (see below)

GUI builds compile QtNodes from the pinned `lib/external/Neurus-Lib/src/qtnodes` submodule. The
headless build skips QtNodes. A recursive submodule update supplies the GUI
source before configuration.

**Source build (fallback).** If `lib/external/Neurus-Lib/prebuilt/<platform>/` does not contain
pre-compiled binaries, CMake falls back to building from source in `lib/external/Neurus-Lib/src/`.
This requires a one-time shaderc dependency sync:

```
cd lib/external/Neurus-Lib/src/shaderc
python utils/git-sync-deps
```

## Python Environment (Scripting)

The C++ scripting layer (`src/script/`) embeds CPython and uses pybind11 as a
build-time dependency. `make update` provisions a `uv`-managed virtual
environment at `lib/.venv` (outside the dependency submodules, git-ignored by Neurus):

- The interpreter is pinned in `scripts/python/.python-version`.
- Requirements live in `scripts/python/environment.txt` (currently pybind11).
- `scripts/setup_python_env.ps1` (Windows) / `scripts/setup_python_env.sh`
  (macOS/Linux) create the environment; the step is idempotent and prints
  `Using uv Python env at lib/.venv` on success.

`uv` must be installed and on `PATH`. CMake links the base CPython via
`find_package(Python COMPONENTS Development.Embed)`; the environment supplies
pybind11. Set `NEURUS_PYTHON_ENV` to override the environment path at runtime.

## qtadvanceddocking Must Match the Qt Version Exactly

ADS is a Qt C++ library, so its objects carry coalesced (`linkonce_odr`)
instantiations of Qt's inline container templates - the same symbols our own
translation units emit. The linker keeps one definition of each for the whole
binary, so an ADS archive is only safe to link when it was compiled against the
*identical* Qt headers and C++ standard.

Ignoring this cost a day of debugging: an archive built against Homebrew Qt
6.11.1 linked into TUs compiled against CI's Qt 6.11.2 crashed with `SIGSEGV at
0x1`, on the Debug leg only. Qt 6.11.2 had rewritten
`QtPrivate::QPodArrayOps<T>` without changing its mangled names, and `-O3` hides
the mismatch by inlining per TU.

So every pre-compiled ADS archive ships a `build_info.txt` stamp beside it:

```
qt_version=6.11.2
cxx_standard=20
ads_version=4.5.0
compiler=AppleClang 17.0.0.17000013
```

`cmake/Dependencies.cmake` parses it (never `include()`s it) and uses the
archive only when `qt_version` and `cxx_standard` match this build exactly.
Otherwise it says why and builds ADS from source instead - a slower build rather
than a runtime crash. A missing Debug archive is also a mismatch: the Release
one is never substituted for it.

Consequences for maintainers:

- **Rebuild the archives whenever Qt changes.** `brew upgrade qt` alone will
  silently move the build onto the source fallback.
  `lib/external/Neurus-Lib/scripts/build_prebuilt_macos.sh --ads-only` rebuilds just ADS and
  re-stamps it.
- The archives are produced through `lib/external/Neurus-Lib/scripts/ads_standalone/CMakeLists.txt`,
  not by configuring `lib/external/Neurus-Lib/src/qtadvanceddocking` directly, because the submodule
  hardcodes `CXX_STANDARD 17` for Qt6 while Neurus is C++20 - another ODR axis,
  since Qt's containers branch on `#if __cplusplus >= 202002L`. The wrapper pins
  the standard and writes the stamp.
- `-DNEURUS_ADS_FROM_SOURCE=ON` forces the source build regardless.
- shaderc needs none of this: it exposes a C API and links no Qt, so its binary
  does not depend on the headers we compile against.

## MSVC: `/bigobj` Is Mandatory

`CMakeLists.txt` passes `/bigobj` to every MSVC compile. This is not optional
polish - without it the cereal registration TUs fail to compile with:

```
error C1128: number of sections exceeded object file format limit: compile with /bigobj
```

Each `CEREAL_REGISTER_TYPE(...)` expands to template specializations, and MSVC
puts every instantiated function in its own COMDAT section. The registration
files (`src/editor/operations/registrations/OperationRegistration.cpp`,
`src/scene/registrations/TypeRegistration.cpp`,
`src/asset/registrations/DataRegistration.cpp`) are pure macro lists with no code
to merge, so their section count climbs with every registered type and
eventually crosses the default COFF limit of 65535. Adding a handful of new
Operations is enough to trip it - which is exactly what happened when the debug
object property ops landed.

`/bigobj` only widens the section-count limit; it changes no codegen and no ABI.
`cereal` builds itself with the same flag (`lib/external/Neurus-Lib/src/cereal/CMakeLists.txt`). If a
future TU hits C1128 again, the flag is already there - the answer is to split
that TU, not to add the flag.

## Two Build Trees Exist, and Only One Is Live

CI configures `build/` as a **Ninja Multi-Config** tree. The tree local work
actually builds is the **single-config** `build/debug`
(`CMAKE_BUILD_TYPE=Debug`). They are separate trees with separate test
discovery, so a command aimed at the wrong one does not fail, it answers about a
different codebase:

| tree | generator | run its tests with | binaries |
|------|-----------|--------------------|----------|
| `build/debug` | `Ninja` (single-config) | `cd build/debug && ctest` | `build/debug/neurus_test`, macOS `build/debug/Neurus.app/Contents/MacOS/Neurus` |
| `build/` | `Ninja Multi-Config` | `cd build && ctest -C Debug` | `build/Debug/...` per config |

**A bare `ctest` in `build/` prints `Total Tests: 0` and exits 0.** A multi-config
tree has no tests without `-C`, so that run is a green that executed nothing -
and a stale `-C Debug` run is worse, because it reports a plausible pass count
from whatever its last configure saw. Always verify from `build/debug`, and read
an unexpected suite total as "wrong tree", not as tests that disappeared.

macOS filesystems are case-insensitive by default, so the Multi-Config tree's
Debug output directory `build/Debug` **is** `build/debug`, the single-config
tree's root. Re-running `cmake --preset macos` and building Debug writes into the
live tree. Pick one tree per machine and stay in it.

**macOS application bundle**: on macOS the `Neurus` target is a `MACOSX_BUNDLE`,
so the executable lives at `Neurus.app/Contents/MacOS/Neurus` inside the config
directory (for example `build/Debug/Neurus.app/Contents/MacOS/Neurus`) instead
of at the tree root. The bundle is what gives Finder, the Dock and Cmd-Tab the
application icon: `res/ui/logo/neurus.icns` is packaged into
`Contents/Resources` and named by `CFBundleIconFile`. Both `neurus.icns` and
the Windows `neurus.ico` are generated from the source SVG by
`python scripts/make_icon.py`. The POST_BUILD copy still writes `res/` next to
the executable inside the bundle, so `QCoreApplication::applicationDirPath()`
resolves it; launch through `open build/Debug/Neurus.app` or run the inner
binary directly.

Windows is unaffected: there `Neurus` stays a plain `Neurus.exe` in the config
directory.

**Test working directory**: `test/CMakeLists.txt` pins
`gtest_discover_tests(WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")`, so every test
runs with its CWD at its own tree's *root* - where the POST_BUILD step copies
`res/`. For `build/debug` the root and the binary are the same directory; for a
multi-config tree the binary is one level down (`build/Debug/neurus_test` on
CI), which is why CI runs `ctest` from `build/`. Launching elsewhere can break
CWD-relative test helpers and redirect reference images outside the tree.

Project lookup does not use that CWD. When staging fixtures, preserve the
layout relative to each JSON file or rebase its paths. Bundled projects need
`obj/` and `tex/` beside the JSON; `test/asset/projects/` uses `../../../res/`.
Stage plugin `passes/` and `render_graphs/` alongside `res/shaders/`, including
the shader's `common.glsl` dependency.

## CI

- See `.github/workflows/ci.yml` for the exact matrix and steps.
- CI runs Windows x64 and macOS arm64. GPU tests are excluded from CI.
- CI attempts to fetch pre-compiled dependencies first; falls back to source
  build on failure.

## Lint and Format

- No repo-wide formatter configured.
- Follow Blender C/C++ style guidelines (see [Style](../style/style.md)).
- Do not run clang-format on project code unless explicitly requested.
