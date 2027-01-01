# Architecture Overview

Neurus is a Vulkan-PyTorch neural renderer with C++ and a programmable neural
rendering pipeline designed for experimentation with modern rendering
algorithms, organized into strictly isolated layers.

## System Design Philosophy

The architecture prioritizes:

- **Strict layer isolation** - UI, Editor, Renderer, Script and Command
  boundaries must not be violated
- **Minimal global state** - State is explicit and localized
- **Explicit data flow** - Communication via UIEvents (Qt Signals/Slots),
  typed `render::RenderRequest` values (Editor to Renderer), Context objects, and typed
  editor events (Script to Editor); the `EventQueue` typed dispatcher stays
  inside the Editor
- **Stateless rendering** - Renderer does not own application-level state
- **Deterministic GPU resource management** - Vulkan resources have explicit
  RAII ownership via the `vk::raii` namespace

## Layer Diagram

```mermaid
flowchart TD
    ui["UI Layer<br/>src/ui"]
    editor["Editor Layer<br/>src/editor"]
    renderer["Renderer Layer<br/>src/render"]

    ui -->|"UIEvents"| editor
    editor -->|"snapshot + requests"| renderer
```

The remaining layers sit outside that chain:

```mermaid
%%{init: {"flowchart": {"rankSpacing": 40}}}%%
flowchart TB
    application["Application<br/>src/app - composition root"]
    script["Script<br/>src/script - embedded CPython"]

    application ~~~ script
```

The shared, Vulkan-free libraries:

```mermaid
%%{init: {"flowchart": {"rankSpacing": 40}}}%%
flowchart TB
        asset["Asset<br/>src/asset - CPU data"]
        scene["Scene<br/>src/scene - objects"]
        core["Core<br/>src/core - utilities"]
        shader["Shader<br/>src/shader - CPU tooling"]

        asset ~~~ scene ~~~ core
        shader -->|"asset values + source IO"| asset
```

### The event bus is the pivot

Every editor mutation crosses one node, whichever layer starts it:

```mermaid
flowchart TD
    ui["UI panels"] --> uiEvents["UIEvents"]
    uiEvents --> onUIEvent["Editor::OnUIEvent"]
    onUIEvent -->|"Enqueue"| bus["EventBus"]
    bus -->|"Process per Edit()"| controllers["Controllers"]
    controllers -->|"Emit"| bus
    script["Script"] -->|"Emit"| bus
    controllers -->|"record"| ops["Operations"]
    ops -->|"replay"| bus
    controllers -->|"mutate"| scene["Scene + pool"]
    scene -->|"snapshot + requests"| renderer["Renderer"]
```

The bus carries four paths, and they differ only in who starts the walk:

- **UI intent**: `UIEvents` -> `Editor::OnUIEvent` -> `Enqueue` -> `Process` -> controllers.
- **Script write**: `ScriptDispatch::Emit` -> controllers, synchronously.
- **Undo / redo**: a controller records an `Operation`; `Apply()` re-emits the
  original event through the bus, so replay runs the same handler a live edit
  runs.
- **GPU work**: controllers mutate the Scene, and the Editor posts
  `render::RenderRequest`s and publishes the frame snapshot to the Renderer - the
  Renderer never sees an event.

A command arrives from a separate process:

```mermaid
flowchart LR
    cli["neurus CLI<br/>separate process"]
    host["Host application<br/>SessionServer"]

    cli -->|"JSON request"| host
    host -->|"result"| cli
```

Scene objects (`src/scene/`) and Core utilities (`src/core/`) are shared across
layers.

The Application layer is the composition root. It creates the window, the
Vulkan context and surface, the editor, the renderer and its thread, the script
engine and the session server. One tick drains session commands first, then runs
queued scripts, then applies a finished pick, and only then calls `Editor::Edit()`,
builds the frame snapshot, publishes it and refreshes the UI from `UIContext`.
Commands and scripts therefore see their mutations applied in the tick that
issued them.

Two composition roots exist and share one service. `ApplicationCore`
(`src/app/ApplicationCore.hpp`) is Qt-free and owns the preferences file, the
script engine and the open project; it exposes document I/O, the `script.*`
commands and the sandbox project root. The Qt application owns one and adds the
window, UI, surface and Qt signal wiring; the headless application owns one and
adds the offscreen target and its own loop. The dependency is one-way - the core
knows nothing of Qt, the UI or Vulkan - which is what lets `neurus_headless`
link no Qt at all while the CLI sees identical behaviour on every platform.

### Generated Structure Graph

<!-- The link below is raw HTML on purpose. graphify.html is generated build
     output and gitignored, so a markdown link would be reported by MkDocs link
     validation and fail `mkdocs build --strict` on any build where the graph
     has not been generated (a plain `mkdocs serve`, or a CI run where the
     non-fatal graphify step failed). Raw hrefs are passed through unvalidated
     AND unrewritten, so this path is URL-relative to /architecture/overview/,
     not source-relative like a markdown link would be. That is also why the
     call to action below is a raw <a class="md-button"> rather than
     attr_list's [text](url){ .md-button }, which would be validated. -->

The diagrams above are hand-maintained. For a generated counterpart, the
structure graph maps the
classes and functions in `src/` and the calls, inheritance and containment
between them, grouped into communities that track the layer boundaries above. It
is built from tree-sitter ASTs by
[graphify](https://github.com/Graphify-Labs/graphify) during the documentation
build; regenerate it with `make doc`. Shaders do not appear, and the page needs
network access to load its layout engine.

<a href="../../graphify.html" target="_blank" rel="noopener" class="md-button md-button--primary">Open the structure graph</a>
