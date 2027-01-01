<p align="center">
  <img src="res/ui/logo/neurus.svg" width="112" alt="Neurus logo">
</p>

# Neurus

[![CI](https://github.com/XDzZyq/Neurus/actions/workflows/ci.yml/badge.svg)](https://github.com/XDzZyq/Neurus/actions/workflows/ci.yml)
[![Docs](https://github.com/XDzZyq/Neurus/actions/workflows/docs_build.yml/badge.svg)](https://xdzzyq.github.io/Neurus/)

**A Vulkan-PyTorch neural renderer with C++** - spanning a continuous spectrum
from classical rendering algorithms to data-driven neural rendering.

- **Programmable** - Python scripting and a plugin system for shaders, render
  graphs and PyTorch `NeuralPass` nodes
- **Agentic** - drive a live editor session through the `neurus` CLI and MCP
- **Real-time** - deferred PBR and compute passes share one render graph with
  CUDA/CPU neural execution through Neurus-Bridge

Neurus is as much an editor as a renderer: a Qt6 desktop application with a
dockable viewport, scene outliner, transform gizmos and a live GLSL editor,
sitting on a deferred PBR pipeline and a render graph that executes
programmable PyTorch `NeuralPass` nodes. Neural passes exchange Vulkan images
and buffers with PyTorch through Neurus-Bridge over CUDA with a CPU fallback,
and can be authored, compiled, wired and published from Python or an installable
plugin.

![Neurus demonstration showing the rendered viewport, scene controls, and render graph editor](docs/assets/cover.png)

## Documentation

**<https://xdzzyq.github.io/Neurus/>**

Architecture and data flow, renderer internals, editor and UI guides, the build
and test manuals, a Doxygen API reference generated from `src/`, and an
interactive map of the source tree.

## What's inside

- **Neural rendering pipeline** - programmable PyTorch `NeuralPass` nodes in
  the render graph, Vulkan/CUDA tensor interop through Neurus-Bridge, CPU
  fallback, and Python/plugin authoring
- **Deferred PBR pipeline** - shadow mapping, SSAO, image-based lighting, FXAA,
  and temporal accumulation via Halton jitter
- **Qt6 editor** - dockable viewport (Qt Advanced Docking), outliner, property
  panels, transform gizmo, debug overlays, and translated UI
- **Live shader editing** - per-mesh GLSL with pipeline rebuild on save
- **Project workflow** - undo/redo operations and project serialization
- **Tested** - GPU and non-GPU suites, including reference-image regression

## Getting started

Requires CMake 3.27+, the Vulkan SDK 1.4.x, Qt 6, and a C++20 toolchain
(Visual Studio 2022 or AppleClang). GNU Make is used as a thin wrapper.

```bash
git clone --recurse-submodules https://github.com/XDzZyq/Neurus.git
cd Neurus

make update    # init submodules, fetch pre-compiled deps, configure CMake
make build     # Debug build
make check     # run the test suite
```

`make help` lists every target. Platform specifics, the two build trees, and the
pre-compiled dependency system are covered in the
[build guide](docs/build/build.md).

## Project structure

```
src/
  app/        application lifetime, Vulkan context and wiring
  render/     renderer: passes, pipelines, GPU resources (Vulkan-HPP)
  render_api/ CPU-only snapshots, contexts and typed renderer requests
  neural/     neural executor: PyTorch pass dispatch through Neurus-Bridge
  editor/     application logic: scene mutation, controllers, operations
  ui/         Qt6 Widgets presentation
  script/     embedded CPython bindings for the `neurus` module
  scene/      Vulkan-free scene objects (camera, light, mesh, transform)
  asset/      Vulkan-free CPU asset values, source IO and project persistence
  shader/     CPU shader parsing, generation, compilation and shader bundles
  core/       UIDs, serialization, logging, render config
  command/    typed command definitions and the JSON command protocol
  ipc/        local IPC transport and session registry
  cli/        headless `neurus` command-line client
  platform/   native window and surface glue
test/         mirrors src/, plus shared GPU fixtures and session tests
res/          shaders (`<name>.<stage>.glsl`), meshes, textures, UI assets
docs/         product documentation (published as the site above)
cmake/        CMake helper modules
lib/          dependency submodules (external/Neurus-Lib, internal/...) and the Neurus Python env
scripts/      tooling: Python env setup, translation extraction, knowledge-graph cleanup
```

## Contributing

[`AGENTS.md`](AGENTS.md) is the entry point for the project's hard rules and
routes to the coding conventions and development workflow under
[`.agents/instructions/`](.agents/instructions/README.md).
The [neurus-develop skill](.agents/skills/neurus-develop/SKILL.md) guides
agents through design decisions for editor operations and rendering changes.

## License

[GNU GPL-3.0](LICENSE)
