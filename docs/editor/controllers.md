# Controllers

Controllers are the Editor's event-driven reaction layer: each one subscribes to
typed events in `Init()` and mutates state in its handlers, with no per-frame
polling.

## Controller design constraints

- **Keep controllers as stateless as possible.** Use local variables for a discrete request. The document owns the live value and the operation owns the values needed for undo. Keep a controller member only when the interaction itself spans events, such as a drag whose begin and end events delimit one gesture.
- **Keep controller state internal.** A controller must not expose its state as a query or lifecycle service for Editor or other higher-level callers. Put shared editing state in an explicitly owned manager.
- **Keep the header light.** Declare the controller interface and include only what those declarations require. Forward-declare types used through pointers or references. Keep a controller’s handlers and private helpers in its implementation file. Extract a shared helper when multiple controllers use the same behavior.
- **Respect the controller's knowledge boundary.** Handle typed requests through `ControllerContext`. The same graph request can come from the UI, a command or a script. `ScriptController` translates script boundaries into operation scopes. `OperationManager` owns grouping and replay. The Editor publishes render requests and the renderer owns GPU allocation and execution.
- **Submit history after the edit.** A handler receives a typed request, changes the CPU document, then passes the reversible description to `ctx.ops.Submit`. The operation manager owns the recording buffer, creates `OperationContext`, and calls `Operation::Apply` for undo, redo, or rollback.
- **Record the scope of the edit.** `OnSetPosition` resolves the object's UID, changes the position, and submits `SetPositionOp(uid, before, after)`. Undo then restores that position while preserving independent edits to the object's rotation or scale. For a graph connection replacement, group the unlink and link into one history entry. A whole-document snapshot would also restore unrelated nodes and connections.
- **Return results on the request.** For synchronous mutations that can fail, give the event a caller-owned reply slot for the result or diagnostic, as `editor::intent::CreateMeshShader` does. Fill it before `Emit` returns. The caller owns presentation or exception translation. Keep deferred validation errors on the scope-completion reply.

## The event-driven pattern

Controllers receive discrete events rather than polling. Only the UI boundary is
deferred: `Editor::Edit()` drains the events a panel signal queued in the previous
frame. Everything else - a controller reaction, a script write, an operation
replay - goes through `Emit`, which runs the handlers before it returns:

```mermaid
flowchart LR
    edit["Editor::Edit()"] --> syncIn["viewport camera sync<br/>before the drain"]
    syncIn --> process["Process()<br/>deferred UI events"]
    process --> camera["CameraController handles each event"]
    process --> sceneController["SceneController handles each event"]
    process --> others["the other registered controllers"]
    camera --> syncOut["camera sync again<br/>the drain may change it"]
    sceneController --> syncOut
    others --> syncOut
```

Outside the drain, `ctx.events.Emit(editor::intent::SetPosition{...})` is synchronous and may be
called anywhere in the editor: `ObjectController::OnSetPosition` runs before
`Emit` returns.

Input translation (mouse events to camera events) is handled in
`Editor::Initialize()` via `editor::intent::MouseMove`/`editor::intent::MouseScroll` subscriptions, so
`Edit()` is two viewport-camera syncs around one `EventQueue::Process()` call.

## The base class

```cpp
class Controllers
{
public:
    virtual ~Controllers() = default;
    virtual void Init(ControllerContext& ctx) = 0;
};
```

- `Init(ControllerContext& ctx)` receives the controller context (event dispatch,
  pooled-object lookup, operation sink, scene/config providers).
- Derived classes subscribe to typed events in `Init()` (for example,
  `ctx.events.Subscribe<editor::event::CameraZoomRequested>()`).
- Handlers emit through `ctx.events.Emit(...)`, which is synchronous: the event a
  handler emits is fully handled before the handler resumes.
- Stored via `std::unique_ptr<Controllers>` in the Editor's controller list.

## ControllerContext

`ControllerContext` (`src/editor/controllers/ControllerContext.hpp`) is the only
thing a controller depends on. It bundles the three controller-facing interfaces:

- `IEventQueue& events` for `Subscribe` and synchronous `Emit`
- `IResourceLookup& resources` for pooled-object lookup by id
- `IOperationSink& ops` for recording undoable operations, including the
  `BeginScriptScope` / `EndScriptScope` pair that compacts one script run into
  one entry

plus providers for the Editor-owned singletons that are not pooled UID objects:

- `scene`: the current Scene, re-queried per use because New/Load swaps it
- `config`: the live `RenderConfig`, mutable
- `viewport`: the viewport composition root, mutable
- `render`: the render document and publication service

There is one handle per Editor-owned thing, and the viewport is one thing: the
modal transform state is `viewport()->Gizmo()`, not a `gizmo` provider of its
own, because a second provider is a second name for the same object and free to
be wired to a different one.

The viewport handle is mutable only so that `Gizmo()` is reachable; its own
mutators (extent, camera, cursor, overlay dirty flags) stay the Editor's
per-frame job by documented contract, not by a `const` that had to be routed
around. A read-only handler should still bind `const EditorViewport*` locally,
since every query it needs is const.

The Editor owns the context for the lifetime of the subscriptions. Handlers may
capture it by reference or capture its interface handles by value. Resolve the
current scene and other replaceable resources inside each handler.

## Registration

```cpp
template<typename T>
void Editor::RegisterController()
{
    auto ctrl = std::make_unique<T>();
    ctrl->Init(ed_ctx);
    ed_controllers.push_back(std::move(ctrl));
}
```

The context carries everything a controller needs (event dispatch, pool lookup,
operation sink, scene, and render config), so every controller - including
`SceneController`, `ObjectController`, `ScriptController` and
`RenderConfigController` - is registered uniformly through
`RegisterController<T>()`; no providers are constructed manually. Controllers are
event-driven, so no per-frame polling is required.

Registration order matters where two subscribers handle the same event: handlers
run in registration order, and because dispatch is synchronous they also run in
that order within one call. That is why `SceneController`, registered with the
controllers, removes objects before the Editor's own `editor::event::SceneObjectDeleteRequested`
subscription re-syncs the viewport camera. Where subscribers share no event type,
order is free: `ObjectController` and `SceneController` never see the same event,
and neither does the gizmo with `CameraController` - the gizmo takes
`editor::intent::MouseMove` and reads the cursor from `e.position`, while `CameraController`
takes the `Camera*` events the Editor derives from it.

## Mutation notification

`neurus::notify` (`src/editor/controllers/MutationNotify.hpp`) is the single answer
to "what does a scene mutation imply?", shared by every controller. Mutating a
scene object is never just the write: something has to reset temporal
accumulation, something has to refresh the light SSBO the write did not touch,
and something has to mark the project unsaved. Which of those apply is a function
of two things only, the object's type and whether the edit is final, so it is
answered here once instead of at each mutation site.

Two tiers:

- `ObjectMutated(obj, events)` is committed (a panel edit, an add, a confirmed
  gesture) and emits `editor::event::LightingInvalidated` for a light, plus `editor::event::SceneModified` and
  `editor::event::RenderInvalidated`.
- `ObjectPreviewed(obj, events)` is transient (one frame of a live drag) and
  emits the cheap `editor::event::LightDataInvalidated` for a light, plus `editor::event::RenderInvalidated`, and
  deliberately no `editor::event::SceneModified`, because that flag is one-way: nothing
  un-dirties a project, so a cancelled gesture that had emitted it would leave the
  document needing a save for a change that no longer exists.

The tier asymmetry in light work is deliberate, not an oversight: a preview runs
per mouse-move and buys the single-struct update, while a committed edit pays for
the authoritative full-dict rebuild, since `UploadLighting` filters by shader
variant and visibility while walking `light_list`.

`Mutated`/`LightStructChanged`/`LightingRebuilt`/`Repaint` are the primitives the
two tiers compose, for handlers that already know the type (a light's power edit)
or mutate no object at all (a gizmo guide that appeared or vanished). The type
test itself is `ObjectID::IsLight()`, a member because two of the ten GOTypes
answer yes and every copy of the test is a place to forget the second one.

Scope: this is mutation policy, not a general event facade. A camera orbit and a
render-setting change mutate no scene object and have no tier, so they emit
`editor::event::RenderInvalidated` directly.

## CameraController

`src/editor/controllers/CameraController.hpp/cpp` owns event-driven camera
manipulation (orbit/zoom/dolly/pan) via `CameraEvents`.

```cpp
void CameraController::Init(ControllerContext& ctx)
{
    // Gesture boundaries: capture the "before" pose on begin, record one op on end.
    ctx.events.Subscribe<editor::event::CameraDragBeginRequested>([this, ctx](const editor::event::CameraDragBeginRequested& e) { /* capture */ });
    ctx.events.Subscribe<editor::event::CameraDragEndRequested>([this, ctx](const editor::event::CameraDragEndRequested& e) { /* record */ });

    ctx.events.Subscribe<editor::event::CameraRotateRequested>([ctx](const editor::event::CameraRotateRequested& e) { OnCameraRotate(e, ctx); });
    ctx.events.Subscribe<editor::event::CameraPushRequested>([ctx](const editor::event::CameraPushRequested& e) { OnCameraPush(e, ctx); });
    ctx.events.Subscribe<editor::event::CameraSlideRequested>([ctx](const editor::event::CameraSlideRequested& e) { OnCameraSlide(e, ctx); });
    ctx.events.Subscribe<editor::event::CameraZoomRequested>([ctx](const editor::event::CameraZoomRequested& e) { OnCameraZoom(e, ctx); });
    ctx.events.Subscribe<editor::event::CameraResizeRequested>([ctx](const editor::event::CameraResizeRequested& e) { OnCameraResize(e, ctx); });
}
```

Design:

- Event-driven: no per-frame `Update()` polling needed.
- Receives discrete camera events (rotate, zoom, push, slide) from the Editor.
- Each event carries the camera's integer UID (`camId`) plus a delta magnitude;
  the handler resolves it through `ResolveCamera`. `ResolveCamera` resolves
  against the resource pool, not `cam_list`, so the viewport camera (pooled,
  never scene content) is manipulated by the same events as any scene camera.
- Does not own the camera; resolves it by UID per event.

`CameraController::OnCameraResize` resizes whichever camera a
`editor::event::CameraResizeRequested` names, resolved through the pool. The Editor emits it for the
active camera on a viewport resize and on a camera handoff (activation,
deactivation, load), so a camera restored on a different window size (or never
framed) gets the current aspect once. The controller never needs to know whether
that UID is a scene camera or the viewport camera.

## SceneController

`src/editor/controllers/SceneController.hpp/cpp` owns the scene **document**:
selection, scene membership (add/delete) and camera activation. Object property
writes belong to `ObjectController`.

```cpp
void SceneController::Init(ControllerContext& ctx)
{
    // Selection
    ctx.events.Subscribe<editor::intent::SelectObject>(...);
    ctx.events.Subscribe<editor::intent::DeselectObject>(...);
    ctx.events.Subscribe<editor::event::SelectionRestoreRequested>(...);
    // Active camera (scene state, independent of selection)
    ctx.events.Subscribe<editor::intent::SetActiveCamera>(...);
    // Membership
    ctx.events.Subscribe<editor::event::SceneObjectAddRequested>(...);
    ctx.events.Subscribe<editor::event::SceneObjectDeleteRequested>(...);
    ctx.events.Subscribe<editor::intent::DeleteObjects>(...);
}
```

Seven subscriptions in total; each forwards to a free-function handler.

Design:

- Stateless: all handlers are free functions in an anonymous namespace.
- Events carry `int objectUid`; handlers resolve it against the current Scene
  (typed pool lookup, for example `mesh_list.find(objectUid)`) through the
  context's scene provider and mutate the document directly. The add handler also
  fetches the pooled object by UID, because the pool owns the resource.
- Scene-owned state (selection, membership, active camera) is reached through the
  context's scene provider; events never carry the scene.
- Most mutating handlers finish with a `neurus::notify` call rather than their own
  `Emit`s, so the `EditorEvents` they emit (`editor::event::SceneModified`, `editor::event::LightingInvalidated`,
  `editor::event::RenderInvalidated`) cannot drift from the gizmo's. The add handler also emits
  its own follow-up event: it asks for the GPU upload before it submits its
  composite. Camera activation records the op and mutates only the Scene; the
  Editor republishes the active camera after the dispatch and emits the
  `editor::event::CameraResizeRequested` that frames it for the viewport.
- GPU uploads are delegated to the Editor via `EditorEvents`
  (`editor::event::LightDataInvalidated`, `editor::event::LightingInvalidated`, `editor::event::SceneModified`, `editor::event::RenderInvalidated`,
  `editor::event::SceneObjectGPUUploadRequested`), which the Editor subscribes to and turns into
  `render::RenderRequest` values posted to the `DeferredRenderer`; the renderer executes
  them at its per-frame drain.

### Import/Add split and the delete path

`Editor::OnMeshImport`/`OnCameraAdd`/`OnLightAdd`/... only load the resource into
the pool and forward the object UID via `editor::event::SceneObjectAddRequested`. The
`SceneController` fetches the pooled object by UID, registers it, selects it, and
records `CompositeOp[SceneObjectAddOp({u},true), SetSelectionOp(...)]`.

The Delete gesture (`editor::intent::DeleteObjects`) is forward-only and carries an
explicit UID list. The Editor subscribes to the UI's `editor::intent::DeleteSelection` intent and
stamps it with the current selection's UIDs; a CLI or script command emits it
directly. The `SceneController` removes exactly the listed objects through one
batched `editor::event::SceneObjectDeleteRequested`, so the batched handler is the single
removal path shared with replay (no replay-only handling), and records
`CompositeOp[SetSelectionOp(before->after), SceneObjectAddOp(uids,false)]` (delete
of N is one op; the selection entry is skipped when nothing changed, and it is
first so undo restores the exact pre-delete selection after the objects come
back). The emit deliberately precedes the submit: the removal runs synchronously
inside it, while `SceneObjectAddOp` stores only a UID list and a direction, so
the later submit reads no state the removal invalidated.

Content creation (`editor::intent::ImportMesh`, `editor::intent::AddCamera`,
`editor::intent::DuplicateObject`) also lands in the Editor, which owns the pool: it
creates the object and fills the emitter's borrowed `ObjectCreateResult` reply
slot during the synchronous dispatch. A null slot means the outcome is only
logged. The script layer uses these instead of calling the Editor.

Light membership changes emit `editor::event::LightingInvalidated` (the SSBO is a scene projection).
GPU caches (`MeshGPU`, shadow maps) are scene-scoped: `UploadSceneResources`
uploads only objects present at load, and an object entering the scene (live add
or undo/redo replay) or a light whose shadow was just enabled emits
`editor::event::SceneObjectGPUUploadRequested`, which the Editor resolves with an on-demand
upload (skip-if-cached).

### Pure-intent wrapping

The Editor subscribes to the UI's `editor::intent::ObjectClicked` and `editor::intent::DeleteSelection` intents
and stamps the dedicated scene events `editor::intent::SelectObject{ objectUid, modifiers }`
and `editor::intent::DeleteObjects{ uids }` (the two wrap subscriptions in
`Editor::Initialize`). Panels never stamp the scene.

## ObjectController

`src/editor/controllers/ObjectController.hpp/cpp` owns **every object property
write**: visibility, transforms, and the camera / mesh / light / environment /
debug knobs. That is 26 subscriptions; see `SceneEvents.hpp` for the structs.

```cpp
void ObjectController::Init(ControllerContext& ctx)
{
    // Visibility, position/rotation/scale, camera target/fov/pose,
    // mesh shadow/material, light power/color/radius/shadow/cutoff,
    // environment intensity/rotation, and every Debug*Changed knob.
    ctx.events.Subscribe<editor::intent::SetPosition>([ctx](const editor::intent::SetPosition& e) { OnSetPosition(e, ctx); });
    // ... one Subscribe per property event
}
```

Design:

- Resolution goes through `IResourceLookup`, never the scene. Writability is a
  property of the pool, not of scene membership, so a pooled object that is not in
  the document - an object held by undo history, or the pooled viewport camera -
  is editable. That is also what lets a script write to an object it holds before
  the object enters the scene.
- It never reads the scene: `test/editor/test_object_controller.cpp` hands it a
  scene provider that calls `ADD_FAILURE()`, so a regression cannot pass silently.
- Stateless: free functions in an anonymous namespace. Most handlers capture the
  before value, mutate through the pool, submit one forward operation through
  `ctx.ops`, and route the consequences through `neurus::notify`.
  `OnSetCameraPose` follows the same shape: an absolute pose write applies
  the pose and records a `CameraTransformOp`, and the replay of that op re-enters
  the handler with `Submit` suppressed by the phase guard.
- Debug property handlers go through one `ForDebugObject(resources, uid, fn)`
  helper that probes the `DebugLine`, `DebugPoints` and `DebugMesh` pools in turn
  and invokes a generic lambda on the first hit. The three classes share
  `ObjectID` and `Transform3D`, but no shared base declares color, opacity or
  x-ray, so the lambda is `auto&` and the three pool lookups stay in one place.
  It returns whether a pool held the UID, so an unknown UID mutates nothing,
  records nothing, and skips `Mutated()`. Each handler captures the before value
  inside the lambda and submits its `TransitionOp` there, so undo is per-property.
- Camera target edits fold into the coupled `CameraTransformOp` (position
  unchanged) so a panel target edit and a viewport drag share one undoable
  "Camera Transform"; FOV records a `CameraFovOp` of its own, and an absolute
  pose write records a `CameraTransformOp` - both on the live path (a script
  setting `Camera.position`) and on replay.

## ShaderController

`ShaderController` edits pooled shaders by UID and stage. Structure-edit helpers are
private to `ShaderController.cpp`; the controller does not resolve scene or graph ownership.
Editor resolves the active default/custom shader for `ShaderEditorView` and routes Create
Shader to the mesh or graph creation contract. Application supplies that view through
`UIContext`; the panel does not resolve scene ownership itself.

`ShaderEditorView` and `RenderGraphView` are public read-only contracts under
`editor/contexts/`. Their data is borrowed for one main-thread refresh. Internal
`ControllerContext` and `OperationContext` stay with controllers and operations,
respectively; their mutable services and replay authority are not UI contracts.

The panel emits user intentions with a captured project epoch and owner assignment.
Editor validates that context and emits concrete UID-based events: `editor::event::ShaderCodeSetRequested`,
`editor::event::ShaderFieldSetRequested`, and the resolved gesture/compile actions. Adding a field resolves
the default value once, then emits `editor::event::ShaderElementSetRequested` with its exact value and index.
The same change events and mutation handlers serve forward edits, undo and redo;
`OperationManager` alone suppresses history recording during replay. Controllers have no
owner or replay-specific dispatch path. Delayed UI intentions cannot follow a later selection
or reach a replacement project. The pooled shader holds current source, structure and compile diagnostics.

| Request | Operation and compile behavior |
| --- | --- |
| Panel code edit | Begin/end captures one typing gesture and records `SetShaderCodeOp` with only before/after source text, keyed by shader UID and stage. |
| Panel structure edit | `SetShaderFieldOp` records one addressed property; `InsertShaderElementOp` records one element and its index. |
| Panel graph edit | Node, input connection and position operations record only the addressed graph element. The controller regenerates code and diagnostics on replay. |
| Panel Compile | Submits `SetPassShaderStageOp` through transactional compilation. Only success updates the compiled resource and publishes to consumers. |
| `editor::intent::SetShaderUnitCode` | Checked assignments reject definite syntax errors before replacing the source. Raw code waits for explicit compilation. |
| `editor::intent::SetShaderUnitStruct` | Pass structure edits reconcile CPU sockets immediately and queue compilation by shader UID and stage. Other pooled shaders compile on request. |

`ShaderController` exposes only event registration. Its pending typing gesture is private
interaction state: the shader UID/stage and starting source text. Editor emits
`editor::event::ShaderEditingFinishRequested` before selection or history changes, and `editor::event::ShaderEditingCancelRequested`
when replacing the project. Only controller handlers submit shader operations through
`IOperationSink`; Editor neither queries controller state nor calls controller helpers.

Panel edits update the pooled CPU shader directly. Code, parsed structure and their display
revision change immediately, including for incomplete or invalid source. Save preserves
those edits without requiring compilation. A successful compile publishes a new GPU shader;
a failed compile leaves the edited CPU shader and last working GPU result intact.

`ShaderUnit::parsed` is authoritative for CPU ports, descriptors, dispatch metadata and
validation, even when the structure is unfinished or compilation has failed. Structure field
changes and additions immediately refresh the graph view. Compatible socket renames reconcile
by role and retain their connections; unsupported interfaces remain editable and appear as
graph diagnostics. These CPU edits do not themselves compile or upload a shader. There is no
parallel compiled-structure cache.
`ShaderData::IsValid()` checks compiled SPIR-V readiness independently of the editable source.
History replay restores editable values without compiling, or restores a compiled artifact
and reconciles its ports.

Editor retains shader creation routing and resource pooling. The graph assignment overrides
only a pass's primary shader when that pass owns several recipes. Before applying a checked
replacement, `ShaderController` checks each built-in consumer's fixed port roles and descriptor
bindings. A compatible rename is allowed; adding a camera input to Compose is not. Geometry
already declares its camera input. Only custom compute passes can extend their interface from
shader declarations, and neural passes from their compiled Python manifest; a compatible
`NeuralPass` compile publishes source plus manifest and reconciles its sockets through the
dynamic port path.

## RenderConfigController

`RenderConfigController` is the single mutation path for the Editor-owned
`RenderConfig`, reached through the `ControllerContext`'s `config` provider so it
never includes Editor internals (registered uniformly via
`RegisterController<T>`). `editor::intent::BeginConfigEdit` captures the config,
`editor::intent::SetRenderConfig` applies live, and `editor::intent::EndConfigEdit` records one
`SetRenderConfigOp`. Discrete edits (checkbox/combo) arrive without a gesture and
record immediately. No-op writes (`before == after`, via `RenderConfig`'s
defaulted `operator==`) are never recorded. `SetRenderConfigOp` is scene-level
(not UID-based) and deliberately non-mergeable (empty `MergeKey`).

## RenderGraphController

A graph edit projects separately pooled `RenderGraphNodeData` definitions into
ordered `RenderGraphData` memberships. Each definition has its own UID and may
belong to only one mutable graph; graph-local names, layout, aliases and edges
belong to the graph. The controller records membership and presentation changes
through operations, so removal and undo preserve the identity of the member.

A topology request describes one user edit. Renaming a node records the old and new names. Connecting an occupied input or scene output emits one `editor::event::GraphProducerSetRequested` event. The controller records a composite with two children that unlink the previous producer and link the new one. One undo restores the previous connection. Reconnecting the same producer leaves history untouched.

The graph controller also handles assigning a pooled shader to a pass node; data nodes have no shader ownership. It checks individual edits before changing the document. A script can temporarily disconnect a required input and reconnect it within the same operation scope. Both graph and shader controllers emit mutation facts and submit history describing the change they have already made.

## GraphEditController

Editor constructs `GraphEditController` with `ControllerContext`. It listens for mutation facts
and operation lifecycle events, not history entries. Reading a socket, validating the CPU graph
or wiring a new input does not compile a shader or publish a graph. Repeated structure edits to
one stage share a pending compilation. Explicit Compile targets that stage; explicit publication
checks all pending stages and returns diagnostics. Otherwise the scope compiles pending stages
at commit. Raw code and computation-graph drafts still require explicit Compile.

`GraphEditController` validates the completed graph and asks `RenderManager` to publish accepted
changes together. A publication requested inside a scope waits for successful completion.
Rejection discards pending publication and releases resources created by the failed transaction.
Script locations on pending structure edits qualify deferred compiler errors and diagnostics;
they are not part of the shader, history or render requests.

See [Editing the render graph](../script/overview.md#editing-the-render-graph) for examples.

## ScriptController

`ScriptController` is the stateless bridge between a script run and the operation
sink. It forwards run boundaries and returns any final validation error through the completion event.

The start event carries the history label the host chose - "Run Script" for a console run,
"Run <file>.py" for a file run.

`ScriptEngineImpl::RunSource` emits `editor::event::ScriptRunStarted` before it executes the
source and `editor::event::ScriptRunFinished` on every exit path, so a raising run still closes
its scope. The scope itself is the operation manager's; see
[Operations](operations.md#one-undo-step-per-script-run).

## TransformGizmoController

`TransformGizmoController` owns the event-driven modal transform via
`GizmoEvents` (arm, constrain, drag, confirm, cancel). It owns nothing and calls
exactly one `TransformGizmo` method per event; it shares no event type with
`CameraController`, and it reads the drag cursor from the event's `position`
rather than from the viewport, so its registration order next to
`CameraController` has no dispatch consequence. The drag writes `Transform3D`
directly and submits nothing; confirm submits exactly one
`SetPositionOp`/`SetRotationOp`/`SetScaleOp` for the whole gesture. Because the
ops are not what notifies, the controller notifies
itself through the shared `neurus::notify` tiers above, never its own `Emit`s:
every drag frame (and the cancel path, which restores the snapshot) is
`ObjectPreviewed`, a confirm is `ObjectMutated`, and a guide that merely appeared
or vanished is `Repaint`. That is what makes a whole G-drag-Esc round trip leave
no trace, and `test/editor/test_transform_gizmo_controller.cpp` pins it (the
tiers are invisible in a screenshot and wrong only much later). For the state
machine and guide geometry, see [Transform gizmo](gizmo.md).

## Producing operations

The operation model, coalescing strategies, and history persistence are
documented in [Operations](operations.md). This section covers only how the
controllers produce operations.

Three controllers use the explicit begin/end gesture pattern (capture "before" on
a begin event, mutate live without recording, record one op on the end event):

- `CameraController`: `editor::event::CameraDragBeginRequested` captures the pose,
  `CameraRotate`/`CameraPush`/`CameraSlide` mutate live, `editor::event::CameraDragEndRequested` records
  one `CameraTransformOp` (no-op if the pose is unchanged). `CameraTransformOp` is
  deliberately non-mergeable (empty `MergeKey`) so each drag is its own undo
  entry. Scroll zoom has no press/release boundary, so it stays on the
  implicit-merge path via the separate `CameraZoomOp` type (mergeable, keyed
  `camera_zoom:<uid>`). Two op types instead of one boolean flag: the gesture
  boundary vs. burst coalescing are distinct behaviors that belong to distinct
  ops.
- `RenderConfigController`: described above.
- `ShaderController` uses the shared panel's code, property and element operations and the
  pooled stage operations described [above](#shadercontroller).

Every controller records through `ctx.ops.Submit`, whether the edit came from a
panel, a gesture or a script. While a script run is open, `OperationManager`
buffers those submits instead of pushing them, so the whole run lands as one
`CompositeOp`; see
[Operations](operations.md#one-undo-step-per-script-run).
