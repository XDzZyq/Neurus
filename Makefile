# ---------------------------------------------------------------------------
# Neurus - Convenience Build Wrapper
#
# This Makefile provides quick-build shortcuts. All real logic is in CMake.
# Requires: cmake >= 3.27
#   Windows: Visual Studio 2022 with C++20 toolchain
#   macOS:   Ninja, AppleClang, Homebrew Qt6 + Vulkan SDK
# ---------------------------------------------------------------------------

# --- Platform detection ---
# $(OS) is set to Windows_NT by Windows itself, so the Windows branch does not
# depend on finding a shell before it can be configured. uname is only asked for
# when that variable is absent, so a Windows machine without it still parses.
ifneq ($(OS),Windows_NT)
  UNAME := $(shell uname -s)
endif

ifeq ($(OS),Windows_NT)
  # A PowerShell 7 parent leaks its own module directories into Windows
  # PowerShell 5.1 through sh, and 5.1 then fails to load
  # Microsoft.PowerShell.Utility (Get-FileHash disappears). Removing the
  # variable lets 5.1 rebuild its module path from the registry.
  unexport PSModulePath

  PRESET        := win
  PRESET_REL    := win
  PYTHON        := python
  SETUP_PY_ENV  := powershell -ExecutionPolicy Bypass -File scripts/setup_python_env.ps1
  FETCH_PREBUILT := $(PYTHON) lib/external/Neurus-Lib/scripts/fetch_prebuilt.py
  BUILD_DIR     := build
  APP_TARGET    := Neurus
else ifeq ($(UNAME),Darwin)
  PRESET        := macos
  PRESET_REL    := macos
  PYTHON        := python3
  SETUP_PY_ENV  := sh scripts/setup_python_env.sh
  FETCH_PREBUILT := $(PYTHON) lib/external/Neurus-Lib/scripts/fetch_prebuilt.py
  BUILD_DIR     := build
  APP_TARGET    := Neurus
else ifeq ($(UNAME),Linux)
  # Headless Linux: no Qt, no window system. CMake, Ninja, the Vulkan SDK and uv
  # must already be on PATH/LD_LIBRARY_PATH (see docs/build/build.md).
  PRESET        := linux
  PRESET_REL    := linux
  PYTHON        := python3
  # The script layer is always built, so lib/.venv is provisioned here; uv must
  # be on PATH (it ships with the toolchain venv, see docs/build/build.md).
  SETUP_PY_ENV  := sh scripts/setup_python_env.sh
  # Downloads and verifies the linux-x64 archive published for this commit.
  FETCH_PREBUILT := $(PYTHON) lib/external/Neurus-Lib/scripts/fetch_prebuilt.py
  BUILD_DIR     := build/linux
  # Linux's product executable is the headless renderer, not the Qt app.
  APP_TARGET    := neurus_headless
else
  $(error Unsupported platform '$(UNAME)': Neurus builds on Windows, macOS and headless Linux)
endif

.PHONY: configure build test clean nobuild release help app check update \
        doc doc-deps doc-graph doc-serve

# --- Debug (default) ---

configure:
	cmake --preset $(PRESET)

# Full build only when no sub-target (app/test) is specified.
#   make build       → full build
#   make build app   → Neurus.exe only
#   make build test  → both Google Test executables
build:
ifeq ($(filter app test,$(MAKECMDGOALS)),)
	cmake --build $(BUILD_DIR) --config Debug
endif

# Build the platform's product executable: Neurus on Windows/macOS, and the
# headless renderer on Linux (there is no Qt application there).
app:
	cmake --build $(BUILD_DIR) --target $(APP_TARGET) --config Debug

# Build both Google Test executables (make test or make build test)
test:
	cmake --build $(BUILD_DIR) --target neurus_test neurus_cpu_test --config Debug

# Run tests. Pass FILTER for specific tests.
#   make check                          → all tests
#   make check FILTER="-R DeferredShading" → filtered
#
# There are two build trees and they are NOT interchangeable:
#   build/       multi-config (cmake --preset win|macos)
#   build/debug  single-config Ninja (the tree local work actually builds)
# On macOS the filesystem is case-insensitive, so build/Debug and build/debug
# are the same directory and only the single-config cache survives in it — but
# build/CTestTestfile.cmake is a separate, older file. Running `ctest -C Debug`
# from build/ therefore reports whatever that stale file last saw (841 tests)
# instead of the live suite (959), which is a green that silently skipped 118.
# Prefer build/debug whenever it exists; Windows has no such alias, so it falls
# back to the multi-config tree.
CHECK_DIR := $(if $(wildcard build/debug/CMakeCache.txt),build/debug,$(if $(wildcard build/linux/CMakeCache.txt),build/linux,build))
CHECK_CONFIG := $(if $(filter build/debug build/linux,$(CHECK_DIR)),,-C Debug)

check:
	cd $(CHECK_DIR) && ctest $(CHECK_CONFIG) --output-on-failure $(FILTER)

clean:
	cmake --build $(BUILD_DIR) --target clean

# --- Release ---

release:
	cmake --preset $(PRESET_REL) && cmake --build $(BUILD_DIR) --config Release

# --- Visual Studio 2022 (outside source tree) ---

nobuild:
	cmake --preset vs2022
	@echo ""
	@echo "  Visual Studio solution generated at ../Neurus_VS2022/Neurus.sln"
	@echo "  Open it in VS 2022, right-click Neurus -> Set as Startup Project, then F5."
	@echo ""

# --- Documentation ---

# The web documentation has two generated inputs besides the hand-written pages
# under docs/: the Doxygen API reference, which mkdoxy produces as a MkDocs
# plugin during the build, and the graphify structure graph, which is a separate
# tool and so is run here. Both land in docs/ and are gitignored.
#
# Prose-only edits need none of this: install .github/requirements-docs.txt and
# run `mkdocs serve`. The structure-graph link degrades to a 404 without it,
# which is why that link is raw HTML rather than a validated markdown link.

doc-deps:
	$(PYTHON) -m pip install -r .github/requirements-docs.txt \
	                         -r .github/requirements-graph.txt

# AST-only and keyless: .graphifyignore confines the scan to src/, so nothing
# reaches the semantic pass.
#
# `--force` is required for idempotency, not speed. The cleanup script below
# overwrites graph.json with its cleaned output, and a normal incremental
# extract would then treat that reduced graph as its baseline and whittle it
# down further on every run - locally the graph shrank from 5,300 nodes to 1,769
# over three invocations. `--force` skips the manifest gate so each run starts
# from source. CI never saw this because a fresh checkout has no manifest.
#
# scripts/post_rebuild_cleanup.py is not optional. The raw extraction is ~5x
# larger and
# dominated by noise (C++ keywords, STL, Vulkan-HPP, GLM and Qt type nodes), with
# hundreds of trivial communities named after whatever symbol happens to be their
# hub. The script strips that noise, merges duplicate and file-vs-class nodes,
# prunes communities of three nodes or fewer, applies the curated naming rules,
# then regenerates graph.json, GRAPH_REPORT.md and graph.html. Skipping it also
# pushes the graph past graphify's 5000-node visualisation ceiling, which
# silently degrades the page to a community-only aggregate.
doc-graph:
	@command -v graphify >/dev/null 2>&1 \
	  || { echo "graphify not on PATH - run: make doc-deps"; exit 1; }
	graphify extract . --out . --force
	$(PYTHON) scripts/post_rebuild_cleanup.py
	cp graphify-out/graph.html docs/graphify.html

# Structure graph + full site. Mirrors what .github/workflows/docs_build.yml
# does, minus the Pages upload, so a green `make doc` predicts a green deploy.
#
# The build is retried once because mkdoxy 1.2.8 ignores doxygen's exit code and
# stderr, so an intermittent doxygen failure surfaces only later as a missing
# index.xml - roughly one clean run in four. See
# .agents/instructions/lessons.instructions.md.
doc: doc-graph
	@command -v mkdocs >/dev/null 2>&1 \
	  || { echo "mkdocs not on PATH - run: make doc-deps"; exit 1; }
	@if mkdocs build --strict; then :; else \
	  echo ""; \
	  echo "  mkdocs build failed (likely the mkdoxy/doxygen flake) - retrying once"; \
	  echo ""; \
	  rm -rf site; \
	  mkdocs build --strict; \
	fi
	@echo ""
	@echo "  Site built at site/index.html"
	@echo ""

doc-serve: doc-graph
	mkdocs serve

# --- Help ---

help:
	@echo "Neurus Build System"
	@echo "==================="
	@echo ""
	@echo "  make update         - Init submodules, download pre-compiled deps via lib/external/Neurus-Lib/, configure CMake"
	@echo "  make configure      - Configure Debug build (VS 2022)"
	@echo "  make build          - Build everything (Debug)"
	@echo "  make build app      - Build Neurus.exe only"
	@echo "  make build test     - Build both Google Test executables"
	@echo "  make app            - Alias: build Neurus.exe only"
	@echo "  make test           - Alias: build both Google Test executables"
	@echo "  make check          - Run all tests"
	@echo "  make check FILTER=\"-R Pattern\" - Run specific tests"
	@echo "  make clean          - Clean Debug build"
	@echo "  make release        - Configure + Build Release"
	@echo "  make nobuild        - Generate VS 2022 solution at ../Neurus_VS2022"
	@echo ""
	@echo "  make doc-deps       - Install pinned MkDocs + graphify dependencies"
	@echo "  make doc            - Build structure graph + web documentation into site/"
	@echo "  make doc-serve      - Build structure graph, then serve docs with live reload"

# --- Dependency Setup ---

# googletest is `update = none` (lazy) in lib/external/Neurus-Lib/.gitmodules; init it on demand.
update:
	git submodule update --init --recursive --depth 1
	git -C lib/external/Neurus-Lib -c "submodule.src/googletest.update=checkout" submodule update --init --depth 1 src/googletest
	$(FETCH_PREBUILT)
	$(SETUP_PY_ENV)
	cmake --preset $(PRESET) $(if $(BINARY_DIR),-B $(BINARY_DIR),)
