# Data Flow

All cross-layer traffic follows a single unidirectional chain, carried by Qt
signals, typed events and read-only context objects.

## Isolation Chain

Application wires the layers. Editor owns mutations and turns their consequences
into renderer work and owned frame snapshots.

```mermaid
flowchart LR
    ui["UI / CLI / Script"] -->|"editor::intent::*"| editor["Editor and controllers"]
    editor -->|"IOperationSink::Submit"| operations["Operation system"]
    operations -->|"replay intents and internal requests"| editor
    editor -->|"editor::event::*"| consequences["Editor consequences"]
    consequences -->|"render::*Request via Post"| renderer["Renderer"]
    editor -->|"owned RenderFrameSnapshot via Application"| renderer
```

- UI signals reach `Editor::OnUIEvent` through Application and are drained in
  `Edit()`. CLI and Script edits reach the same handlers synchronously.
- Controllers apply scene changes and record undo descriptions through
  `IOperationSink`. Only the operation system drives replay.
- Internal events coordinate controllers, operations and Editor. The namespace
  distinguishes these from public input and renderer requests.
- Renderer consumes owned snapshots and typed requests. It never receives the
  Editor event dispatcher or calls back into Editor.

## Command Path

A command reaches the same editor mutation path from outside the UI:

```mermaid
flowchart LR
    cli["neurus CLI"] -->|loopback IPC<br/>Asio thread| dispatcher["CommandDispatcher queue"]
    dispatcher -->|main-thread drain<br/>NewFrameSignals| executor[ICommandExecutor]
    executor -->|typed events| queue[EventQueue]
    queue --> controllers[Controllers]
    controllers --> operations[Operations]
```

- The IPC thread never touches the editor. It only parses a framed request and
  queues it.
- The main thread drains at most 16 commands per tick and answers only after
  every controller has run, so a response means the change is applied.
- Query commands read the editor's live state directly; mutations use the same
  typed events as a panel edit, including undo/redo.
- `session.close` writes its response before it asks the application to quit.

## Three Event Paths

The names distinguish three contracts; namespace prefixes below are relative to
`neurus`.

| Path | Contract | Examples |
| --- | --- | --- |
| UI / CLI / Script to Editor | `editor::intent::*` | `SetPosition`, `SelectObject`, `Undo` |
| Editor to Renderer | `render::*Request` through `render::RenderRequestSink` | `UploadMeshRequest`, `ResetAccumulationRequest` |
| Internal Editor communication | `editor::event::*` | `SceneModified`, `LightingInvalidated`, `GraphCommitRequested` |

Public edit intents use imperative names. Internal completed facts use past
tense, invalidations say what became stale, and requested work ends in
`Requested`. An internal `ShaderCodeSetRequested` or `GraphNodePositionSetRequested`
still asks a handler to apply a mutation. `ShaderCompiled` reports a completed
compile. The corresponding renderer requests execute later on the render thread.

These namespaces describe purpose rather than exclusive origin. Operations can
reuse public intents during undo/redo; Editor can derive `SelectObject` from
`ObjectClicked`. Raw input facts such as `ViewportFocusLost` belong to the public
`editor::intent` contract. Script-host lifecycle facts such as
`editor::event::ScriptRunStarted` belong to the internal event contract.

Editor payloads remain grouped in domain headers under `src/editor/events/`.
`SceneEvents.hpp`, for example, contains public property edits and internal
membership/restoration requests. Shared helper types remain in `neurus`.
Operation names, serialized history and the existing CLI/IPC command system are
unchanged.

Timing is a separate axis: UI input is deferred until `Edit()`, and CLI, Script
and internal dispatch are synchronous. Renderer requests follow the frame
publication path below. See [Events](../editor/events.md#event-domains).

## UIEvents System (Qt Signals)

- Defined under `src/ui/events/`; the Editor owns only the typed event queue
- QObject singleton with typed Qt signals
- UI panels emit their own signals (for example `Outliner::objectClicked`,
  `RenderConfigPanel::configValueChanged`)
- `Application::ConnectUIEvent<T>` template bridges panel signals ->
  `Editor::OnUIEvent<T>` -> `EventQueue::Enqueue<T>`

## EventQueue System (Typed Event Dispatcher)

- Header-only template-based event dispatcher (no Qt dependency)
- Editor-internal, not an Editor<->Renderer channel: nothing under `src/render/`
  includes it
- Two dispatch paths: `Enqueue` + `Process()` is deferred and belongs to the UI
  boundary only (`Editor::OnUIEvent`, drained once per frame by `Editor::Edit()`);
  `Emit` is synchronous and depth-first and is how everything else inside the
  editor - controllers, operations, script writes - dispatches
- `IEventQueue`, the surface controllers and scripts see, exposes only
  `Subscribe` and `Emit`; `Enqueue`/`Process`/`PendingCount` belong to the
  concrete `EventQueue`, and `Dispatch` refuses beyond 64 live frames
- The Renderer is reached through the frame snapshot and the Editor's posted
  `render::RenderRequest`s; it never receives an event

## Render Request Path (Editor to Renderer GPU work)

The Editor never touches a `VkQueue`, waits on one or writes the renderer's
resource maps. All GPU work it used to do directly - upload a mesh, allocate a
light's shadow maps, (re)generate IBL, rewrite the light SSBOs, warm a per-mesh
pipeline, drop the outgoing scene's resources, reset accumulation, redraw the
overlays - is posted as a typed `render::RenderRequest` value and executed by the
renderer on the thread that submits:

```mermaid
flowchart TD
    edit["Editor::Edit()<br/>Post, no wake"]
    publish["Publish<br/>queue joins the frame"]
    mailbox["FrameMailbox<br/>one slot, latest wins"]
    handoff["requests handed over,<br/>then the frame is drawn"]
    drain["Drain<br/>after the fence wait"]
    execute["Executor<br/>applies each request"]

    edit --> publish --> mailbox --> handoff --> drain --> execute
```

Requests posted inside one `Edit()` are executed for the frame that tick
publishes: every Post precedes the Publish, and Publish moves the posting queue
into the frame it hands over. A request posted after a publish rides the next
published frame, so it never runs against a snapshot older than its own tick -
and a frame that was displaced before the render thread took it hands its
requests to the next publish in posting order. Execution is strict FIFO, which is a contract:
an upload posted after `render::DropSceneResourcesRequest` lands in the new scene, and
one posted before it is discarded with the old one. `render::RedrawOverlaysRequest` is
the one request that does not restart accumulation: it only marks the overlays
stale, so a converged renderer redraws them over the image it already has. A
payload owns the data the renderer reads. Shader uploads copy bytecode and
metadata; graph topology may own shared CPU shader references, but the mapper
reads only their stable UIDs. It never reads mutable scene or shader content and
never executes an Editor callable, so later edits cannot alter queued upload data. See
[Render request path](../render/resources.md#render-request-path).

### Shader uploads and graph publication

CPU preparation calls `render::MakeUploadShaderRequest` while shader data is safe to
read, copying SPIR-V and required reflection metadata into an owned typed
request. `RenderManager::Publish()` validates the active `RenderGraphData` and
posts `render::MakeCompileRenderGraphRequest(graph)` after the required shader uploads:
an unpooled clone without shader references plus a plain `{uid, version}` per
node. A document that fails validation posts nothing. FIFO
execution gives the mapper a populated GPU cache. Null graph or shader selections
use built-in recipes through the same CPU preparation, upload and cache path.
Defaults do not materialize project data.

`UploadManager` creates `ShaderGPU` and `RenderCache` indexes it by shader UID.
`GraphUploader` maps `RenderGraphData` onto `RenderGraph::GraphT` through a
one-way `GraphMorphism`. It resolves node shader UIDs against the GPU cache. It never
reads mutable shader source, IR, SPIR-V or CPU version fields. Passes consume GPU
shader modules and own their pipelines. Reuploading an existing UID changes the
GPU cache revision and refreshes dependent passes/graphs; resource references
and frame fences preserve the lifetime of work using the previous resources.

A successful shader compile posts updated upload data before graph compilation,
including compute shaders. The CPU graph keeps shared shader ownership, but the
render thread uses those references only to read their stable logical UIDs.

## Render Thread (Application to Renderer plumbing)

Once `RenderThread::Start()` runs, the render thread is the only thread that
calls into `DeferredRenderer`. The Application never draws or waits the GPU; it
publishes one `PublishedFrame` per tick and sends control messages
(`src/render/RenderControl.hpp`) that the thread executes between frames, after
the frame fence:

**One publish per tick carries the tick's requests.** `RenderThread::Publish`
takes the snapshot the Application built and moves the posting queue into it, so
one `PublishedFrame {snapshot, requests}` goes into the latest-wins mailbox.
Requests posted between two publishes travel with the second; `Post` itself
neither wakes the render thread nor invalidates anything, because a request is a
command for the next frame rather than a change to a frame already published.
The mailbox drops snapshots, never requests: a frame displaced by a newer
publish, or dropped by an `Invalidate` (resize, surface change), leaves its
requests behind, and the next publish puts them in front of its own, in posting
order. A frame the render thread reuses to finish an accumulation run carries
none - the loop hands a frame's requests over and clears them before it draws, so
a repeat draw posts nothing.

The control messages are:

- **Resize** - `PostResize(w, h)`, fire and forget; the last resize of a batch
  wins. The viewport gets an estimated physical extent at once and is corrected
  from `Status().extent` when the swapchain reports a different one.
- **Pick** - `PostPick(u, v)` with coordinates normalised to the viewport; the
  thread maps them onto its own extent and reads the ID buffer. The click
  handler never waits: it keeps the future, and each UI tick polls it before
  `Edit()` and applies the answer as an `editor::intent::SelectObject` event once ready. A
  newer click replaces an unanswered one; a failure, or a transform gesture
  started in the meantime, keeps the current selection.
- **Surface change** - the new surface is created on the main thread (it needs
  the native window); `PostSurfaceChange` rebuilds the swapchain and the main
  thread waits up to 2 s before destroying the old surface. On timeout or
  failure neither surface is destroyed until shutdown.
- **Screenshot** - `PostScreenshot(allAttachments, directory)`, fire and forget.
  The Application resolves `directory` from the executable location (Qt's
  `applicationDirPath()`), because the process working directory is not under
  the user's control; the render thread hands the path to the renderer
  unchanged, so the Renderer stays Qt-free.

Resize and surface change invalidate the mailbox: both restart accumulation,
so a snapshot published before them would seed frame 0 with a stale camera or
extent. Pick and screenshot only wake the loop - they read whatever was drawn
last and must neither discard nor force a frame. A `render::RenderRequest` does neither:
it rides the next publish and so executes with the snapshot of its own tick.

**Waiting is driven by the work left, not by the tick.** `DeferredRenderer` draws
`r_sampling_count` scene frames after every restart and then stops, so a
publisher that keeps publishing must not keep the GPU busy for nothing. Before
each wait the thread asks `IFrameRenderer::NextWork()`: `Sample` reuses the
snapshot it already holds (`AcquireMode::Reuse`), `Overlay` and `Retry` wait for
a fresh one, and `Idle` parks on the mailbox without acquiring a swapchain image
(`AcquireMode::Idle`), ignoring request-free published frames until a control
message arrives - or taking one that carries requests, so a converged viewport
still sees the edit. A converged viewport therefore costs one parked thread and
no presents.

Shutdown: after the Qt event loop returns, `RenderThread::Stop()` joins the
thread (which breaks any pending promise and leaves the graphics queue idle)
before any GPU member is destroyed.

## Context System (Data)

Two frame views over the same document state, with the Editor as the single
pivot, so neither consumer reaches around it for the other's data:

- `RenderContext` (`src/render_api/RenderContext.hpp`) - the renderer's view. The
  Editor half is a single owned frame snapshot: the Application publishes one
  `PublishedFrame` per tick (the `Editor::BuildSnapshot()` snapshot plus that
  tick's requests), and the render thread points `ctx.snapshot` at the snapshot
  of the frame it is drawing; `DeferredRenderer` then stamps the frame half (`width`,
  `height`, `frameIndex`, `jitter`, `iteration`) through `recordFrame()`. There
  is no second publication path - a pass reads what is being rendered through
  `ctx.Frame()`.
- `UIContext` (`src/ui/UIContext.hpp`) - the UI's view, two fields wide: `scene`
  and `config` queried by the Application from the Editor, plus its typed
  `profile`/`log`/`history`/`scriptConsole` pointers. A panel never names the
  camera or either overlay payload.
- Read-only access to scene data for Renderer
- Data flows: Editor mutates, Renderer consumes
- **`RenderContext` carries the Editor half as one forward-declared
  `const RenderFrameSnapshot*`** (`src/render_api/RenderFrameSnapshot.hpp`) - an owned
  deep copy with no Scene pointers and no lazy reads, so the renderer reads values
  the Editor is free to keep mutating. `UIContext`'s members stay typed pointers
  declared by forward declaration (`const Scene*`, `const RenderConfig*`,
  `const FrameProfile*`, `const LogBuffer*`, `const HistoryView*`,
  `const ScriptConsoleBuffer*`), and **growth is by a new typed field on whichever
  view owns its source** - never by a `void*` slot. A forward declaration adds no
  include, so the typed pointer costs the layer isolation nothing; the type
  erasure it replaced cost 18 `static_cast` sites and two wrong null policies.
- `RenderConfig` (`src/core/RenderConfig.hpp`) is owned by the Editor directly
  (no longer via Project); `BuildSnapshot()` copies it into the snapshot, where a
  pass reads it through `ctx.Frame().Settings()`, and a panel reads the Editor's
  copy through `UIContext::Settings()`. Neither returns null - both fall back to
  `DefaultRenderConfig()`, the single source of truth for render-setting defaults,
  so a pass and a panel cannot disagree about an unset value
- Null policy: `ctx.Frame()` itself is never null - an unpublished context reads
  as an empty frame (no scene, no camera, no draws, default settings), so what a
  pass used to null-check on the context it now checks on the frame
  (`ctx.Frame().HasScene()`, `HasCamera()`, `HasDebugDraw()`). On `UIContext`,
  `config` is always safe through `Settings()` while `scene` MUST be checked
  (`HasScene()`)
- `Editor::SetRenderConfig()` writes UI config changes directly to the
  Editor-owned RenderConfig, which then reaches the renderer in the next frame's
  snapshot and the UI through Application-assembled `UIContext`
