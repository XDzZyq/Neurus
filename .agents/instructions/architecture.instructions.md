# Architecture constraints

## Layer isolation and ownership

Application wires the concrete components. UI, Script and Renderer depend on
the contracts below. Only Editor and its controllers mutate the scene.

- **Application** (`src/app/`): composition root; owns the Qt app, Preferences,
  `VulkanContext` (instance, device, queues) and the `VkSurfaceKHR`; wires UI,
  Editor, Renderer, Script and the command `SessionServer`.
- **Renderer** (`src/render/`): pure rendering service; borrows the surface,
  device and queues and owns the swapchain and every GPU resource below it;
  consumes read-only scene data; must never mutate application state; must never
  include Editor or UI headers.
- **Editor** (`src/editor/`): application logic and scene mutation; owns the
  Scene, `RenderConfig`, Controllers and the `ResourceManager`; communicates via
  Context, UIEvents, its internal typed EventQueue and posted `render::RenderRequest`s.
- **UI** (`src/ui/`): Qt6 Widgets presentation only; owns the native window and
  exposes its handle (no Vulkan objects); emits signals; must never include
  Renderer headers.
- **Script** (`src/script/`): embedded CPython `neurus` module; reads the scene
  through a read-only `ScriptContext` and mutates only by emitting typed editor
  events through `ScriptDispatch`; never calls Editor methods, never reaches
  project save or snapshot capture, never includes Renderer, Neural or UI
  headers. It exposes a generic Python-free `PythonRuntime` call contract but
  owns no neural execution.
- **Neural** (`src/neural/`): neural pass dispatch (`NeuralExecutor`), owned by
  Application and wired into the Renderer through the renderer-owned
  `render_api/NeuralPassExecutor.hpp` callbacks. It consumes the Script
  `PythonRuntime` contract and Neurus-Bridge stateless backend-selection,
  external-import and synchronization services. It validates the ordered
  `NeuralPassRequest`, imports prepared external views in C++, builds the
  port-layout JSON, passes only ordered DLPack producers (image/buffer imports
  and CPU camera snapshots, then output targets) to Python, and synchronizes
  through Bridge on success or failure; there is no CPU pass-through fallback.
  It owns no interpreter, no Python headers, and no Bridge executor base class.
  Must remain Vulkan-free, Qt-free and independent of Renderer/Editor/UI
  implementation headers.
- **Asset** (`src/asset/`): Vulkan-free CPU-side asset loading (`MeshData`,
  `ImageData`, `PixelFormat`), shared resource serialization and resource-pool copy
  imports. Contextual AssetPath references and shared input/output archives handle
  file resolution and export. ResourceManager is a type-erased pool and does not
  own AssetStore. Register ResourceComponent and, for libraries, ExportComponent
  with Project. Load pinned documents through Project::Load(document, parsed)
  without reopening the file. Deferred factories retain their own loading context.
- **Plugin** (`src/plugin/`): Application-owned package lifecycle and immutable
  contribution catalogs; no Qt, Vulkan, Editor or CPython linkage. UI consumes
  descriptor snapshots. Application injects the catalog owner into Editor and
  forwards template UI intents through `ConnectUIEvent`. UI and Script use the
  same Editor intents. Editor validates catalog generations and resolves declared
  contribution sources. Plugin graphs use normal Project/ResourceComponent and
  RenderGraphRecord deserialization in an isolated source pool; free ImportResources
  copies the selected graph and dependencies with a fresh UID map for each call.
  Shared references stay shared within one import; separate imports are independent.
  Normal shader loading expands source/includes; generic asset copying owns referenced
  files and persists their dependency graph. No resource type has package-specific
  preparation hooks. Editor
  applies imported node records through controllers and fine-grained operations.
  Plugin lifecycle code never mutates documents or uploads GPU resources.
  All plugins share the configured `lib/.venv`; dependency writes and embedded
  runtime leases use the same environment lock. Explicit deferred requests apply
   before Python starts; discovery never installs dependencies.
  The installer normalizes provider version ranges in
  `[tool.neurus.plugin.dependencies]`, separate from Python distribution
  `[project].dependencies`. Validate direct external-record and namespaced Python
  import declarations, then resolve the proposed enabled-provider graph before
  publication; disable/uninstall must not strand enabled consumers. Catalog
  descriptors expose provider dependencies and activate dependency-first. An
  inactive, unhealthy or restart-pending provider makes its consumers inactive.
  Full lifecycle validation stages a separate catalog and uses the same plugin
  test command for child `unit` and embedded `host` modes. Keep immutable pinned
  provider documents and asset stores alive for open sessions across updates;
  a new session can bind the new revision. Python environment writes respect
  runtime leases, and partial changes mark repair-required rather than
  publishing a healthy catalog.
- **Scene** (`src/scene/`): Vulkan-free logical objects (Camera, Light, Mesh,
  Transform, overlays).

## Stateful systems

- Do not use singletons for stateful systems. The existing logging system
  (`LogBuffer::instance()`) is the sole exception.
- Give state an explicit owner and pass the relevant instance, context or
  interface to its consumers. This applies to script contexts, resource pools,
  caches and loading contexts. Do not use mutable globals or thread-local
  state to supply an implicit current instance.
- For resource loading, the
  [resource input archive](../../src/asset/ResourceInputArchive.hpp) receives an
  `IResourceLookup` reference from the pooled loader.
  Each nested loader creates its own archive for the same pool. Serializable
  types declare their `ResourceRef` fields and the archive supplies the lookup.

## Communication

| Intent | Required interface | Who handles it |
| --- | --- | --- |
| UI edits the document | Panel or `UIEvents` signal | Application connects it to `Editor::OnUIEvent`. Editor drains its queue during `Edit()`. |
| Script reads or edits the document | Read through `ScriptContext`. Emit writes via `ScriptDispatch` and `IEventQueue`. | The Editor handler applies the event synchronously. |
| UI displays document state | Application assembles a read-only `UIContext`. | Panels refresh from that view. |
| Renderer executes a neural pass | `render_api/NeuralPassExecutor` callbacks and ordered `NeuralPassRequest` supplied by Application wiring to `NeuralExecutor`. | `NeuralExecutor` selects the Bridge backend once, imports external views and target buffers, dispatches ordered DLPack producers through the Script `PythonRuntime`, and synchronizes in C++; errors cancel and rethrow with no CPU fallback. |
| Renderer reads a frame | `Editor::BuildSnapshot` produces an owned `RenderFrameSnapshot`. Application publishes it to `RenderThread`. | Render passes read that snapshot through `RenderContext::Frame()`. |
| Editor requests GPU work | Post an owned, typed `render::RenderRequest` through `render::RenderRequestSink`. | The render thread drains requests in posting order with the published frame. |
| Window resize, surface replacement, picking or screenshot | Application posts the corresponding `RenderThread` control. | The render thread performs it. Application translates a completed pick into an editor event. |
| CLI requests a scene edit | IPC queues the command in `CommandDispatcher`. | Application drains on the main thread. The editor adapter emits typed edits. |

The concrete `EventQueue` stays inside Editor. Controllers react to events
and dispatch follow-up events synchronously. Renderer must never call back
into Editor or retain a live Editor scene for later reads.

Typed names identify the contract: public input and edits use `editor::intent`,
internal coordination and notifications use `editor::event`, and renderer work
uses `render::*Request` through `render::RenderRequestSink`. An internal
`*SetRequested` message still requests a mutation; it is not a completed fact.
Public intents may be reused during operation replay. Script-run notifications
remain `editor::event` even though Script emits them, because these are lifecycle
facts. Namespaces do not change dispatch timing or grant access to concrete
Editor implementations. The existing CLI/IPC command system remains separate.

UI and Script may include Editor's public input and typed event contracts.
Render graph requests and replay payloads share `editor/events/GraphEvents.hpp`.
Queued UI move requests identify one graph and one node, and own their payloads.
UI also consumes the read-only `HistoryView`, `RenderGraphView` and `ShaderEditorView`. Application
sets `UIContext::activeShader` from Editor's resolved target; the shader panel must not choose
its own owner from scene or graph selection. Queued shader editor requests capture the project
epoch, owner identity and shader UID as user intentions. Editor validates that context
and emits concrete UID-based change events; ShaderController resolves only pooled shader
UID and stage. Forward editing, undo and redo use the same concrete mutation events and
handlers; only the operation system distinguishes replay to suppress duplicate history. Editor owns mesh/graph shader selection and creation routing.
ShaderData owns editable source and structure, including incomplete or invalid edits.
ShaderController keeps only its pending typing gesture internally and submits fine-grained
operations. Editor reads pooled stages for the UI and emits finish/cancel events at selection,
history and project boundaries; it never queries or resets controller state directly.
Explicit compilation replaces SPIR-V and publishes only on success. The current CPU
structure drives graph ports, validation and metadata even when compilation fails; do not
cache a separate compiled structure. Structure edits refresh the graph view immediately,
reconciling compatible socket names and showing unsupported interfaces as diagnostics.
Built-in passes keep their fixed catalog socket roles and descriptor contracts,
including Geometry.camera; custom compute passes define shader-derived sockets
and neural passes define manifest-derived sockets. Neural passes derive their
graph contract from the compiled `NeuralManifest`, not fixed port tables and
not source parsing. `NeuralShader` stores compiled Python source plus the
manifest in its NEURAL `ShaderUnit`; `SetNeuralCompiledProgramOp` carries
before/after source+manifest for undo/redo. `shader.compile()` extracts the
manifest through the `NeuralManifestExtractor` callback that ApplicationCore
wires to `PythonRuntime::Call("neurus.render.neural.runtime", "describe",
source)`; Editor and Shader remain Python-free. `runtime.describe` instantiates
`NeuralPass` in isolation and serializes its ordered declarations without
calling `forward`. Failed extraction, reconciliation or publication keeps the
previous compiled program, sockets and last working GPU graph.
`ReconcilePassPorts` matches neural sockets by exact name/type/tag (image,
camera and buffer inputs share one input namespace; outputs are separate),
preserves connected or selected obsolete sockets as diagnostics, and remaps
scene outputs. Neural image edge validation requires a pass-produced physical
image with matching manifest format/usage/sampler, `CameraUBO` input only from
a Camera data node, and buffer inputs only from data-node outputs of matching
type; neural outputs are images only.
Check proposed links against local CPU producer/consumer and scene-output
contracts before mutating the graph or submitting history. Leave incomplete graph
drafts editable, and do not compile shaders just to inspect sockets or links.
Code, semantic Structure and Shader Graph edits share one pooled shader and history.
Code history records source text; the controller reparses its passive AST and graph
projection on replay. Graph history records addressed nodes, sockets, links and
positions; replay derives diagnostics from the edited graph and restores only the
generated source text field when it changed.
Built-in shader loading compiles GLSL directly and reflects lightweight runtime
interfaces from SPIR-V. Do not construct authoring AST/graphs for defaults or
expose default preview documents in the Shader Editor. Create Shader materializes
the editable document; saved custom shaders retain their authoring state.
ShaderAST and ShaderGraphData are passive Asset models; neither owns GraphMorphism.
ShaderGraphMorphism in the Shader module owns fusion and expansion through the
generic morphisms; ShaderGraphTranslator coordinates semantic analysis and lowering.
UI renders immutable typed computation snapshots and
submits revision-checked semantic edits through Editor; raw AST edits are internal.
Persist graph topology, stable socket/node IDs, layout and incomplete drafts. Track
whether code or graph is authoritative so stale generated code never replaces an
unfinished graph. Syntax parsing and layout edits never publish GPU work. Reject
compilation publication unless the authoritative draft produces current CPU
interface metadata; never pair new bytecode with stale metadata. Compile history
owns exact bytecode and authored stage values needed to undo publication.
Custom compute nodes use the same graph document, publication and runtime mapping.
Their CPU shader contracts derive supported image ports and resource tags; the
renderer uses uploaded metadata and authored sockets without reading pooled shader
data. Keep generic custom execution in a concrete render pass beside existing
passes, with graph-owned descriptor writes, resource access and barriers. An invalid
assigned custom shader preserves the last working graph rather than selecting
the identity recipe. Only a null shader assignment selects that recipe.
Scene and graph selection are mutually exclusive;
one selection operation records both domains, and selection alone never requests compilation.
Script uses `IEventQueue` for
dispatch. Concrete headers such as `Editor.hpp`, `EventBus.hpp` and controller
implementations stay behind that boundary. Application may include the concrete
components it wires. Component libraries must never include Application headers.
When exposing a new Editor contract, add its header for the intended consumer
in `scripts/check_layer_boundaries.py` and cover it in the checker tests.
See [layer responsibilities](../../docs/architecture/layers.md) and
[runtime data flow](../../docs/architecture/data-flow.md).

## Controllers and undo

- `OperationManager` is a generic history engine. It must not depend on render
  graphs, shaders, scene models or concrete domain operations, nor inspect their
  fields to decide compilation, publication or rollback. Domain coordination
  belongs to explicitly owned Editor components observing mutation facts and
  generic operation lifecycle events. Operations remain replay records.
- A controller handles a typed event, makes the live CPU edit, and submits a
  reversible description through `ControllerContext::ops` (`IOperationSink`).
  Only the operation system may call `Operation::Apply`. Only
  `OperationManager` constructs the production `OperationContext` for undo,
  redo and rollback. Controllers must never acquire a replay context or drive
  replay themselves.
- Prefer one event per edit intent and one operation per reversible change.
  Record the target UID and the smallest set of values needed to restore it.
  For example, moving an object records its old and new position. Group
  related edits into a composite for one undo step. Avoid capturing the
  entire scene, config or graph to undo a change to one field.
- Keep controllers stateless wherever possible. Resolve current objects through
  `ControllerContext` in the handler. Controller state is permitted only for internal
  use, such as a pending interaction; never expose a controller as a state/query/lifecycle
  helper for Editor or other higher-level callers. Extract shared state into an
  explicitly owned manager instead. Keep headers limited to declarations and their
  required types. Forward-declare pointer/reference types and put handler
  bodies, concrete operation includes and resource dependencies in the `.cpp`.
  See [controllers](../../docs/editor/controllers.md#controller-design-constraints)
  and [operations](../../docs/editor/operations.md#overview).

## GPU uploads

Shader reflection reports generic resources, interfaces and memory layouts; it
must not include render-graph types or enforce graph-specific resource policy.
RenderGraph owns the interpretation of those facts as ports and supported
bindings. Graph nodes distinguish executable `PassNode` payloads from `DataNode`
resource sources. Only pass nodes own shader selections; data sources such as
Camera must not inherit the renderer's `Pass` interface.

Before implementing an upload, trace the current Mesh or RenderGraph path from
CPU preparation through the typed request to its renderer consumer. Use Mesh
for individual resources and RenderGraph when publication depends on other
uploads. Follow the reference path's payload lifetime, FIFO ordering and GPU
cache ownership. See the [two upload paths](../../docs/render/resources.md#upload-reference-paths).

Neural ports render through `NeuralPass`: manifest-order image and buffer ports
acquire pooled Bridge transport buffers through `RenderCache` and copy through
`NeuralRead` / `NeuralWrite` phases; camera ports snapshot
`CameraGPU::GetData()` per request. Image ports use graph-planned `TransferRead` /
`TransferWrite` transitions; normal source buffer inputs declare `TransferRead`
with `NeuralRead`/Before timing and suppress the static `ShaderRead`/`Pass`
access. Bridge owns transport-buffer path selection (CPU mapped host-visible
`HostPointer` or CUDA dedicated exportable `OpaqueHandle`), copy commands and
internal-buffer barriers; graph resources never include Bridge internal
buffers, and no `HostRead`/`HostWrite`/`ExternalRead`/`ExternalWrite` buffer
accesses are emitted by `NeuralPass`. There is no storage-mode switch or
zero-copy SSBO/image path. `NeuralPass` is self-managed with no descriptor
bindings for its ports. `DeferredRenderer` accepts CUDA only through
`RenderCache::SupportsNeuralBackend` (transfer exportability plus a nonzero
handle type); backend switches and scene-extent resizes drain in-flight frames
and synchronize accelerator imports before `ClearNeuralBuffers()`, keeping the
previous selection and pool if synchronization fails. `NeuralExecutor` validates
through Bridge import rather than a separate external-view branch, keeps
imports and managed tensors alive through `bridge::Synchronize`, preserves
`std::invalid_argument` for malformed requests/imports, and both backends use
the same cancel/rethrow error path with no CPU pass-through.

## Vulkan ownership

- Application owns the instance, device and queues (`src/app/VulkanContext`, no
  `QVulkanInstance`) and the `VkSurfaceKHR`, created with
  `platform::CreateSurface` from the viewport's native window handle.
- Renderer borrows the surface, device and queues and owns everything below
  them: swapchain, pipelines, command pools, ordinary `VkImage`/`VkBuffer`
  resources, graph layout transitions and normal-resource barriers, command
  submission and host waits. It owns the `bridge::ExternalBufferPool` inside
  `RenderCache` and clears it only after draining frames and synchronizing
  accelerator imports.
- Neurus-Bridge's optional Vulkan target owns `ExternalBuffer` and
  `ExternalBufferPool`: backend transport path selection (CPU mapped
  host-visible or CUDA dedicated exportable), internal buffer allocation/map/
  export, copy commands and internal-buffer barriers. Renderer, UI, Script and
  `NeuralExecutor` never choose host-visible vs exportable storage or branch on
  backend storage modes; `SupportsNeuralBackend` is the single CUDA transport
  gate and UI knows only whether a backend device exists.
- UI owns no Vulkan objects; it only exposes the native window handle.
- No shared ownership of GPU resources across layers. GPU-resource classes
  `= delete` copy/assign and use `vk::raii` - never a raw `vkDestroy*`; Bridge
  Vulkan uses the raw Vulkan C API only inside its own target.

## Command sessions

- **Command/IPC/CLI targets stay Qt-free and Vulkan-free.** `neurus_command`,
  `neurus_ipc` and `neurus_cli` must not include Qt, Vulkan, Editor or UI
  headers. The IPC I/O thread never touches editor state; only the
  main-thread drain in `Application::NewFrameSignals` may execute a command.
  The CLI never constructs an `Editor`, and the session registry under
  `~/.neurus/sessions` is per-user and owner-only. See
  [docs/command/overview.md](../../docs/command/overview.md).
