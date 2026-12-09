# Events

Neurus distinguishes public Editor input, internal Editor communication and
renderer work through their namespaces. UI, CLI and Script submit typed input
contracts; Editor dispatches them and internal events through `EventQueue`.
Renderer work travels separately through `render::RenderRequestSink`.

## Overview

UI panels emit Qt signals carrying public Editor payloads. Application bridges
those signals to `Editor::OnUIEvent`, which queues the payload for the next
`Edit()`. Panels may include the public input contracts; Editor has no Qt
dependency. CLI and Script emit their edits synchronously on the main thread.

```mermaid
flowchart TD
    signal["Panel Qt signal<br/>pure input intent"]
    bridge["Application::ConnectUIEvent(Outliner, editor::intent::ObjectClicked)"]
    onui["Editor::OnUIEvent(e)"]
    enqueue["Enqueue<br/>the only deferred step"]
    process["EventQueue::Process() in the next Edit()"]
    handlers["handlers run; every Emit they make runs here too"]

    signal --> bridge --> onui --> enqueue --> process --> handlers
```

The deferral exists only at the UI boundary. Everything the Editor or a
controller emits dispatches synchronously, so an event and its consequences are
complete before the emitting call returns.

### ID-carrying events

Every event in Neurus is ephemeral: emitted synchronously, it is fully handled and
destroyed before the emitting call returns. A UI signal's event is the one that
waits - it is queued by `Enqueue`, dispatched by the next frame's `Edit()`, and
destroyed with the dispatch. Events carry plain integer object UIDs (never raw
`UID*`/`Camera*` pointers). A raw pointer can dangle after
the object is deleted, while a UID is a stable identity that controllers resolve
against the current scene/pool at dispatch time. `UID` is the common base of
`Scene` and `ObjectID`, so the same integer space covers both. Object property
handlers resolve an event's `int objectUid` through `IResourceLookup` (the pool);
shader and scene handlers resolve it against the current Scene; both come from the
`ControllerContext`. See [Controllers](controllers.md). The scene itself is not
carried in events: scene-scoped handlers obtain the current Scene from the
context, so a scene swap on New/Load can never leave an event holding a stale
pointer. This id-based model is what makes pointer-free event payloads safe across
frames, serialization, and undo/redo replay.

### Dispatch paths

Two paths exist, and they differ only in **when** dispatch happens:

1. **Deferred: the UI boundary.** `Editor::OnUIEvent` calls
   `EventQueue::Enqueue`, which stores a thunk. `Editor::Edit()` calls
   `Process()` once per frame, which pops the queue in FIFO order and dispatches
   each event. `Enqueue` exists on the concrete `EventQueue` only - `IEventQueue`,
   the surface controllers and scripts see, offers no way to defer.
2. **Synchronous: everything else.** Every other production emit goes through
   `IEventQueue::Emit`, which runs every handler for that type before it returns.
   Dispatch is depth-first: an event a handler emits completes before that
   handler resumes, so the caller observes the whole consequence chain, not just
   its first hop.

Depth-first dispatch turns a handler cycle from a bounded queue loop into
recursion, so `EventQueue::Dispatch` counts live frames and refuses at
`kMaxDispatchDepth` (64): it logs `NEURUS_ERR` naming the event type and drops
the event, without invoking handlers. `Process()` saves the entry depth, zeroes it
for the drain and restores it afterwards, so one runaway chain cannot poison a
later frame.

### Ordering consequences

Dispatch order is registration order within a type. Two places depend on it, and
both hold because their subscribers sit in the same `Dispatch` call:

- `editor::event::SceneObjectDeleteRequested`: `SceneController` removes the objects first, then
  the Editor's own subscription re-syncs the viewport camera, in the same
  dispatch. Without that order the viewport would hold a dangling pointer until
  the next `Edit()`.
- `editor::intent::SelectObject`, `editor::intent::DeselectObject` and `editor::event::SelectionRestoreRequested`: `SceneController`
  records the operation, then the Editor marks the gizmo dirty.

One pair that shares an event is deliberately order-independent:
`TransformGizmoController` handles `editor::intent::MouseMove` before the Editor does, and
reads the cursor from `e.position` rather than from `EditorViewport::Cursor()`, so
it does not matter that the Editor has not pushed the cursor into the viewport
yet. `CameraController` shares no event type with the gizmo at all - the gizmo
takes `editor::intent::MouseMove`, the camera controller the `Camera*` events the Editor
derives from it - so their registration order has no dispatch consequence either.

Synchronous dispatch prepares and posts renderer requests inside the mutation's
consequence chain. The renderer performs the GPU work later, when it drains the
requests with their published frame. Notification chains terminate (an
`editor::event::RenderInvalidated`, `editor::event::SceneModified` or
`editor::event::LightDataInvalidated` handler emits no further Editor message),
so the depth guard is a backstop rather than a routine outcome.

### Event domains

Namespaces distinguish the three communication contracts. The prefixes below are
relative to `neurus`; domain headers such as `SceneEvents.hpp` and
`ShaderEvents.hpp` continue to group related payloads.

| Path | Naming | Examples |
| --- | --- | --- |
| UI / CLI / Script to Editor | `editor::intent::<Action>` | `SetPosition`, `SelectObject`, `Undo`, `CompileShaderUnit` |
| Editor to Renderer | `render::<Action>Request` | `UploadMeshRequest`, `UpdateLightRequest`, `ResetAccumulationRequest` |
| Within Editor | `editor::event::<FactOrRequest>` | `SceneModified`, `LightingInvalidated`, `GraphCommitRequested`, `SelectionRestoreRequested` |

An edit intent names an action to apply, so `editor::intent::SetPosition` is
handled before the position changes. Internal events distinguish completed facts
(`SceneModified`, `ShaderCompiled`), invalidated state (`RenderInvalidated`,
`LightDataInvalidated`) and work still to perform (`ShaderCodeSetRequested`,
`GraphCommitRequested`). Renderer requests are owned values posted through
`render::RenderRequestSink::Post`; they never enter `EventQueue`.

The namespaces describe the contract rather than an exclusive sender:

- Raw input belongs to the public `editor::intent` contract. Names such as
  `ObjectClicked`, `ViewportFocusLost` and `ViewportExposed` describe received
  input facts; editing actions use imperative names.
- Editor may derive another public intent from input, such as `SelectObject`
  from `ObjectClicked` or `DeleteObjects` from `DeleteSelection`.
- Undo/redo may dispatch public intents again. `SetPositionOp`, for example,
  emits `editor::intent::SetPosition`; the operation system suppresses duplicate
  history recording. Internal absolute mutation requests are also shared by
  forward editing and replay. `SelectionRestoreRequested` specifically restores
  the complete selection during replay.
- `editor::event::ScriptRunStarted` and `ScriptRunFinished` describe lifecycle
  facts even though the Script host emits them.

Dispatch timing is independent of these names: the UI boundary queues input,
while CLI, Script and internal Editor dispatch are synchronous. Operation class
names and persisted history identities are unchanged. Shared helper data,
enums and reply slots such as `ShaderSection`, `GraphDocumentTarget` and
`ObjectCreateResult` remain in `neurus`. The existing CLI/IPC command system
keeps its own command terminology.

## Location

| File | Purpose |
|------|---------|
| `src/editor/events/IEventQueue.hpp` | The only dispatch surface controllers and scripts see: `Subscribe` and synchronous `Emit` - no deferral |
| `src/editor/events/SceneEvents.hpp` | Scene-domain events (selection, transform, visibility, camera/mesh/light/env/debug property changes) - ephemeral, carry `int objectUid` |
| `src/editor/events/EditorEvents.hpp` | Cross-component events only (`editor::event::RenderInvalidated`, `editor::event::EnvironmentChanged`, `editor::event::SceneModified`, `editor::event::LightDataInvalidated`, `editor::event::LightingInvalidated`, `editor::event::SceneObjectGpuUploadRequested`) - pure data, no Qt |
| `src/editor/events/ScriptEvents.hpp` | Script run boundaries (`editor::event::ScriptRunStarted`, `editor::event::ScriptRunFinished`) that bound one run to one undo step |
| `src/editor/events/CameraEvents.hpp` | Internal `editor::event` requests derived from camera input (rotate, push, slide, zoom, resize) |
| `src/editor/events/InputEvents.hpp` | Viewport raw input events (mouse move, press, release, scroll) |
| `src/editor/events/ProjectEvents.hpp` | Project lifecycle events (new, open, save, saveAs) |
| `src/editor/events/AssetEvents.hpp` | Asset import events (mesh import, shader import, camera/light add) |
| `src/editor/events/OperationEvents.hpp` | Undo/redo request events (`editor::intent::Undo`, `editor::intent::Redo`) |
| `src/editor/events/ConfigEvents.hpp` | Render config change events |
| `src/editor/events/ShaderEvents.hpp` | Shader editor events (create, compile, code/struct edit, field add) |
| `src/editor/events/GraphEvents.hpp` | Public graph intents and internal graph mutation/publication requests |
| `src/editor/events/GizmoEvents.hpp` | Modal transform intents (arm, constrain, confirm, cancel) + the shared `GizmoMode`/`GizmoAxis` enums |
| `src/ui/events/UIEvents.hpp` | QObject singleton - Qt signal definitions for UI-to-Editor dispatch |
| `src/editor/events/EventBus.hpp` | The concrete `EventQueue`: `IEventQueue` plus the deferred `Enqueue`/`Process` pair the UI boundary uses (zero Qt dependency) |

## Event structs (pure data)

All event structs live in `src/editor/events/` and carry no Qt headers. They are
plain C++ structs passed by const reference through the system.

### SceneEvents.hpp

Scene-domain events carry plain integer object UIDs (`int objectUid`, 0 = none),
never raw pointers. `UID` is the common base of `Scene` and `ObjectID`, so the
same integer space covers both scene and objects. The scene itself is not carried
in events: scene-scoped handlers obtain the current `Scene` from their
`ControllerContext`. Controllers resolve `objectUid` to the concrete type
(`Mesh*`, `Light*`, `Camera*`, `Environment*`) via the context (typed scene-pool
lookup) and mutate the object directly.

```cpp
namespace neurus {

namespace editor::intent {
// Selection
struct SelectObject {
    int objectUid = 0;          // Selected object UID (0 = background click)
    int modifiers = 0;          // Input::Modifiers bitmask
};

struct DeselectObject {
    int objectUid = 0;          // Object UID to deselect
};

} // namespace editor::intent

namespace editor::event {

// Selection replay (dispatched only by SetSelectionOp on undo/redo): absolute
// selection-set restore by UID. Live selection uses the incremental events above.
struct SelectionRestoreRequested {
    std::vector<int> selectedUids;      // Ordered selected object UIDs
    int              activeUid = 0;     // Active object UID (0 = none)
};

} // namespace editor::event

namespace editor::intent {

// Visibility
struct SetVisibility {
    int objectUid = 0;
    bool viewportVisible = true;
    bool renderVisible   = true;
};

// Transform
struct SetPosition { int objectUid; float posX, posY, posZ; };
struct SetRotation { int objectUid; float rotX, rotY, rotZ; };
struct SetScale    { int objectUid; float sclX, sclY, sclZ; };

// Camera properties
struct SetCameraTarget { int objectUid; float targetX, targetY, targetZ; };
struct SetCameraFov    { int objectUid; float fov; };
// Absolute camera pose (position + target), dispatched by CameraTransformOp on
// undo/redo and by a live script write of Camera.position (live navigation
// carries relative deltas instead).
struct SetCameraPose   { int objectUid; float posX, posY, posZ, tarX, tarY, tarZ; };
// Which SCENE camera the viewport looks through; 0 = none, which hands the view
// back to the viewport's own camera. Scene state, deliberately independent of
// selection. One event for both the PropertyPanel checkbox and SetActiveCameraOp
// replay. The handler activates/deactivates, records the op only when the value
// actually changed; the Editor republishes the active camera after the dispatch
// and emits the editor::event::CameraResizeRequested that frames it.
struct SetActiveCamera { int camUid; };

// Mesh properties
struct SetMeshShadow  { int objectUid; bool enabled; };
struct SetMeshMaterial { int objectUid; bool enabled; };

// Mesh shader (UI intent: the Editor supplies the default G-buffer pair)
struct CreateDefaultMeshShader { int objectUid; };

// Light properties
struct SetLightPower      { int objectUid; float power; };
struct SetLightColor      { int objectUid; float r, g, b; };
struct SetLightRadius     { int objectUid; float radius; };
struct SetLightShadow     { int objectUid; bool enabled; };
struct SetLightCutoff     { int objectUid; float cutoff; };
struct SetLightOuterCutoff { int objectUid; float outerCutoff; };

// Environment properties
struct SetEnvironmentIntensity { int objectUid; float intensity; };
struct SetEnvironmentRotation  { int objectUid; float rotation; };

// Debug object properties - ONE set for all three debug types
struct SetDebugColor   { int objectUid; float r, g, b, a; };  // debug tints are vec4
struct SetDebugOpacity { int objectUid; float opacity; };
struct SetDebugXRay    { int objectUid; bool xray; };
struct SetDebugLineWidth   { int objectUid; float width; };
struct SetDebugLineStipple { int objectUid; bool stipple; };          // smoothing follows it: solid = AA, dashed = none
struct SetDebugPointType      { int objectUid; int pointType; };      // DebugPoints::PointType value
struct SetDebugPointScale     { int objectUid; float scale; };
struct SetDebugProjectionMode { int objectUid; int projectionMode; }; // 0 = screen, 1 = world
struct SetDebugPositions { int objectUid; std::vector<float> xyz; }; // whole list, 3 floats/position

} // namespace editor::intent

namespace editor::event {

// Scene membership (Add / Delete) - UID-carrying (replay-safe; see below)
struct SceneObjectAddRequested { int objectUid; };                          // forward (Editor import) + replay
struct SceneObjectDeleteRequested { std::vector<int> uids; }; // single BATCHED removal path (gesture + replay)

} // namespace editor::event

namespace editor::intent {
struct DeleteObjects { std::vector<int> uids; }; // Delete key + command/script gesture, FORWARD-ONLY

} // namespace editor::intent

// Content creation (script / command requests) - Editor fills the reply slot
struct ObjectCreateResult { int uid; std::string error; };

namespace editor::intent {
struct ImportMesh { std::string path, name; ObjectCreateResult* result; };
struct AddCamera { std::string name; ObjectCreateResult* result; };
struct DuplicateObject { int sourceUid; std::string name; ObjectCreateResult* result; };
} // namespace editor::intent

} // namespace neurus
```

Scene events carry integer UIDs. Scene-domain events follow the system-wide
id-carrying rule: they carry `int objectUid`, never object pointers. The
`ObjectController` resolves a property event's UID through the resource pool
(typed lookup, e.g. `Get<Mesh>`) and mutates the object directly; the
`SceneController` resolves selection and membership against the current Scene.
Neither carries a pointer that could dangle. `Editor::OnUIEvent` just enqueues
them unchanged.

One debug event set, three pools. The debug events above are shared by
`DebugLine`, `DebugPoints` and `DebugMesh` rather than split per type: color,
opacity and x-ray are literally the same property on three unrelated pools, so
the handler resolves the UID against whichever pool holds it (`ObjectController`'s
`ForDebugObject`) instead of the event naming a type. A type-specific knob (line
width, point shape) simply never reaches an object that has no such property; an
unknown UID is ignored and records nothing. Every handler ends in `Mutated()`,
which emits `editor::event::RenderInvalidated` and so marks `DebugDrawBuilder` dirty: a debug
property edit is only visible after a reflatten.

`editor::intent::SetDebugPositions` is absolute: it carries the whole position list, so one
event and one op cover editing a coordinate, adding a row and removing a row
alike (a structural change cannot be expressed per index). It is flattened to xyz
triples because this header stays glm-free; `PropertyPanel` flattens on the way
out and the controller unflattens on the way in, dropping a trailing partial
triple.

Membership events carry UIDs too (no scene payload). Add/Delete is split into
Import (Editor: `Load` the resource into the pool, `OnMeshImport`, `OnCameraAdd`,
`OnLightAdd`, ...) and Add (SceneController: fetch the pooled object by UID and
register it). The membership events carry the object UID because they double as
replay events for the `SceneObjectAddOp` undo operation (see
[Operations](operations.md)): a serialized op replays by UID, and the pool is the
single owner of the object. `SceneObjectAddOp` re-dispatches the originating
add/delete events on replay, so undo/redo runs the same controller handlers as
live edits; the handler's `Submit` is muted by `OperationManager`'s
`Phase::Replaying` guard, so playback does not re-record (the expected "Submit
suppressed during replay" LOG).

`editor::intent::DeleteObjects` is the delete gesture for an explicit UID list. It is
forward-only (the recorded composite replays via `editor::event::SceneObjectDeleteRequested`,
never this gesture event). Two producers, one handler: the Editor subscribes to
the pure `editor::intent::DeleteSelection` intent (Delete key in Outliner/Viewport) and stamps it
with the current selection's UIDs, and a CLI/script command emits it directly.
The `SceneController` removes exactly the listed objects through one batched
`editor::event::SceneObjectDeleteRequested` - the removal runs synchronously inside that emit -
so the batched handler is the single removal path shared by the gesture and by
undo/redo replay (no replay-only handling), and records one composite
(`CompositeOp[SetSelectionOp(before->after), SceneObjectAddOp(uids,false)]`: a
delete of N objects is one op, not N; the selection entry is skipped when the
delete changed nothing, and it comes first so undo restores the exact pre-delete
selection after the objects are re-added). The forward add path records
`CompositeOp[SceneObjectAddOp({u},true), SetSelectionOp(before->{u})]`: add and
select collapse to one undo entry.

Content creation requests (`editor::intent::ImportMesh`, `editor::intent::AddCamera`,
`editor::intent::DuplicateObject`) are the one place an event carries a pointer, and it
is a deliberately non-owning reply slot: the emitter allocates an
`ObjectCreateResult` on its stack, the Editor (which owns the pool) creates the
object, fills it, and the emitter reads it after the synchronous dispatch
returns. It is valid only during that dispatch and may be null, in which case the
outcome is only logged. Creation still lands as the usual
`editor::event::SceneObjectAddRequested`, so the undo entry is unchanged. This is how the script
layer creates content without including or calling the Editor.

### EditorEvents.hpp

Cross-component events only, for things that involve a different component than
the emitter (controller to Editor, Editor to Renderer). Scene-domain events
live in `SceneEvents.hpp`.

```cpp
namespace neurus {

namespace editor::event {
// Cross-component events (controllers -> Editor, Editor -> Renderer)
struct SceneModified {};                       // mark project dirty
struct LightDataInvalidated { int objectUid; };     // single light SSBO update
struct LightingInvalidated {};                     // full light SSBO dict rebuild
struct SceneObjectGpuUploadRequested { int objectUid; };  // on-demand MeshGPU/LightGPU/EnvironmentGPU upload (scene add + shadow toggle)
struct RenderInvalidated {};                    // temporal accumulation reset
} // namespace editor::event

} // namespace neurus
```

### CameraEvents.hpp

```cpp
namespace neurus {

namespace editor::event {
struct CameraRotateRequested  { int camId; float mouse_delta_x, mouse_delta_y; };
struct CameraZoomRequested    { int camId; float scroll_dir; };
struct CameraPushRequested    { int camId; float mouse_delta_x, mouse_delta_y; };
struct CameraSlideRequested   { int camId; float mouse_delta_x, mouse_delta_y; };
struct CameraSpinRequested    { int camId; float mouse_delta_x, mouse_delta_y; };
struct CameraResizeRequested  { int camId; int width; int height; };

// Drag-gesture boundaries - bracket a continuous orbit/pan/dolly manipulation
// so it collapses to ONE undo entry (controller-owned gesture, see
// Controllers). CameraController captures the "before" pose on begin, mutates
// live during the drag WITHOUT recording, and records one CameraTransformOp on
// end.
struct CameraDragBeginRequested { int camId; };
struct CameraDragEndRequested   { int camId; };
} // namespace editor::event

} // namespace neurus
```

Camera events carry the camera's integer UID (never a raw `Camera*`, since the
camera could be deleted mid-drag; a UID stays stable). `CameraController` resolves
`camId` through the resource pool, not the scene's `cam_list`, so the pooled
viewport camera (which is never scene content) is navigated by the same events.
Scroll zoom has no press/release, so it is not bracketed: `editor::event::CameraZoomRequested`
records per-event and relies on `CameraZoomOp::MergeKey()` to coalesce a scroll
burst into one undo step.

### InputEvents.hpp

```cpp
namespace neurus {

namespace editor::intent {
struct MouseMove   { glm::vec2 position, delta; Modifiers mods; bool left/middle/rightHeld; };
struct MousePress  { MouseButton button; glm::vec2 position; Modifiers mods; };
struct MouseRelease{ MouseButton button; glm::vec2 position; Modifiers mods; };
struct MouseScroll { float delta; glm::vec2 position; Modifiers mods; bool ...Held; };

// Keyboard. `key` is an Input::Key, never a raw Qt code, so an unmapped key arrives
// as Key_Unknown and no handler can act on a stray number. Auto-repeat is filtered at
// the Qt boundary (Viewport::keyPressEvent): a modal operator reacts to a press, not
// to the OS repeat rate. There is deliberately no KeyReleaseEvent - nothing is chorded
// on a held key, and the modal operators are press-to-enter / press-to-leave.
struct KeyPress    { Input::Key key; Modifiers mods; };

// A raw viewport fact, not a transform intent, which is why it lives here and not in
// GizmoEvents.hpp: any controller holding a modal state machine must abandon it when the
// user clicks into another panel.
struct ViewportFocusLost { };

// Pure UI->Editor intents (no scene pointer - the Editor wraps them):
struct ObjectClicked    { int objectUid; int modifiers; };  // Outliner row click
struct DeleteSelection  { };                                 // Delete key (Outliner/Viewport)
} // namespace editor::intent

} // namespace neurus
```

### ConfigEvents.hpp

```cpp
namespace neurus {

namespace editor::intent {
// Whole-config change (UI panel emits it; SetRenderConfigOp replays it).
struct SetRenderConfig { RenderConfig config; };

// Slider-drag boundaries - same controller-owned gesture pattern as the camera
// drag (see Controllers). RenderConfigController captures the "before" config on
// begin, applies intermediate values live WITHOUT recording, and records one
// SetRenderConfigOp on end. Discrete edits (checkbox, combo box) arrive with no
// gesture and are recorded immediately, one op each.
struct BeginConfigEdit {};
struct EndConfigEdit   {};
} // namespace editor::intent

} // namespace neurus
```

### ShaderEvents.hpp

The shader pipeline separates captured UI intentions from resolved internal
edits. Public `editor::intent` payloads use a `ShaderEditorTarget` for panel
actions, a mesh UID for mesh shader assignment, or a shader UID for pooled stage
edits. Internal `editor::event` mutation requests identify the pooled shader and
stage. `ShaderSection` identifies the edited `ShaderStruct` container.
`editor::intent::ImportShader` lives in `AssetEvents.hpp` because it imports a
pooled asset without naming a mesh.

```cpp
namespace neurus {
enum class ShaderSection : int {
    Attributes = 0, PassOutputs = 1, Inputs = 2, Outputs = 3,
    Uniforms = 4, StructDefs = 5, Functions = 6, PushConstants = 7
};

namespace editor::intent {

struct CreateMeshShader  { int objectUid;
                                std::string vertexPath, fragmentPath;      // empty = default G-buffer source
                                int vertexSourceUid, fragmentSourceUid; };  // 0 = use the path
// User intentions carry the captured UI context; Editor resolves the concrete shader edit.
struct CreateEditorShader { ShaderEditorTarget target; };
struct SetEditorShaderCode { ShaderEditorTarget target; ShaderType stage; std::string code; };
struct SetEditorShaderField { ShaderEditorTarget target; ShaderType stage; ShaderSection section;
                                  int fieldIndex, subFieldIndex; std::string field, value; };
struct AddEditorShaderField { ShaderEditorTarget target; ShaderType stage; ShaderSection section;
                                int subFieldIndex; };
struct BeginEditorShaderEdit { ShaderEditorTarget target; ShaderType stage; };
struct EndEditorShaderEdit { ShaderEditorTarget target; ShaderType stage; };
struct CompileEditorShader { ShaderEditorTarget target; ShaderType stage; bool fromStructure; };

} // namespace editor::intent

namespace editor::event {

// Concrete changes, shared by forward editing and history, identify pooled shader UID and stage.
struct ShaderCodeSetRequested { int shaderUid; ShaderType stage; std::string code; };
struct ShaderFieldSetRequested { int shaderUid; ShaderType stage; ShaderSection section;
                                  int fieldIndex, subFieldIndex; std::string field;
                                  ShaderFieldValue value; };
struct ShaderElementSetRequested { int shaderUid; ShaderType stage; ShaderSection section;
                                    int parentIndex, index; ShaderElement element; bool insert; };
// Editor lifecycle intentions; the controller keeps gesture state private.
struct ShaderEditingFinishRequested {};
struct ShaderEditingCancelRequested {};
struct ShaderCompiled { int shaderObjectId; bool uploaded; };
struct ObjectShaderSetRequested { int objectUid; int shaderId; }; // shaderId zero unassigns
} // namespace editor::event

} // namespace neurus
```

`ShaderController` handles both panel and pooled scripting requests. Panel edits operate on
the pooled CPU shader identified by shader UID and stage. Editor validates each user
intention's project epoch and owner assignment before emitting the concrete change. The controller receives only
shader UID, stage and edit values, independently of scene or graph ownership. Editor also
routes creation to the existing mesh or graph creation request.
Creating a pass shader exposes source and structure without an editable AST or
computation graph. `CreateEditorShaderGraph` requests graph creation for the
selected shader; the controller derives missing stage graphs from source and
records their presence for undo and redo. Mesh shader creation builds its graphs
immediately.

A bounded code gesture records one `SetShaderCodeOp`. Property changes record
`SetShaderFieldOp`, preserving only the addressed value (including paired type metadata).
Additions record `InsertShaderElementOp`, preserving the exact element and insertion index;
`parentIndex` is -1 for a top-level list or the struct index for a member list. Forward editing
and history use the same concrete mutation handlers without compiling. Shader Graph edits
use addressed node, connection and position operations. Their replay events carry only
the targeted graph value. Code edits record only source text. Code and graph edits
mark the stage dirty; Compile performs AST analysis, graph lowering, diagnostics and
source generation. An existing graph is read-only while a code draft awaits Compile.
Code edits do not create a pass graph. Structure
edits refresh CPU graph feedback immediately when a graph exists:
compatible socket renames retain connections, while unsupported interfaces appear as
diagnostics. Ports and metadata read the current CPU
structure even after a failed compile. Only the operation system distinguishes replay to
suppress duplicate history. Explicit Compile uses the
existing transactional stage operation, publishing only on success and preserving the last
working GPU shader on failure while retaining the edited CPU source and structure. Successful compilation supports undo/redo. Synchronous pooled
`editor::intent::SetShaderUnitCode`, `SetShaderUnitStruct` and `CompileShaderUnit`
retain their existing scripting semantics. See [Operations](operations.md).

### GizmoEvents.hpp

Intents for the modal transform gesture (Editor keystroke to
`TransformGizmoController`). `GizmoMode` and `GizmoAxis` live here rather than in
`TransformGizmo.hpp`: an event header must not depend on the controller's types, and
both enums are shared vocabulary between the events, the state machine and the
draw builder.

```cpp
namespace neurus {
enum class GizmoMode { None = 0, Move, Rotate, Scale };   // G / R / S
enum class GizmoAxis { None = 0, X, Y, Z }; // X / Y / Z, None = screen space

namespace editor::intent {

struct SetGizmoMode { int objectUid; GizmoMode mode; };  // only this one carries a uid
struct SetGizmoAxis { GizmoAxis axis; };
struct ConfirmGizmo     { };   // LMB or Return
struct CancelGizmo     { };   // Esc, RMB, or viewport focus loss
} // namespace editor::intent

} // namespace neurus
```

`GizmoAxis::None` is a live state, not an absent one. It means the view plane for
Move, uniform for Scale and the view axis for Rotate, both the state a bare
G/R/S leaves behind and the state `W` returns to. So `W` emits
`editor::intent::SetGizmoAxis{GizmoAxis::None}`; there is no separate "unconstrain" event.

Every branch of the Editor's key handler emits unconditionally. Nothing in the
Editor reads gizmo state to decide whether to emit, and the controller drops what
it cannot use. This is not defensive coding: both key events arrive through the
deferred UI boundary, `Process()` pops them one at a time in FIFO order, and a
mode handler's synchronous work is complete before the axis event is popped, so a
gate in the Editor would silently swallow an axis key that arrived in the same
frame as its mode key.

Cursor motion is not a gizmo event. The controller subscribes to the existing
`editor::intent::MouseMove` and ignores it while nothing is armed, reading `e.position`
rather than `EditorViewport::Cursor()`: the Editor's own subscription is what
pushes the cursor into the viewport, and dispatch is registration-ordered, so
reading it back would consume a one-frame-stale cursor if the two subscriptions
were ever registered the other way round.

Only the gesture-opening event carries a uid, following `CameraEvents.hpp`. The
later events need none: the controller already holds the target it latched when
the gesture began, which is also why changing the Outliner selection mid-gesture
does not move the gesture. See [Transform gizmo](gizmo.md).

## UIEvents (Qt signal bus)

A QObject singleton providing typed Qt signals. Panels connect to these signals
directly; the Editor never touches them, the bridge is in Application.

```cpp
class UIEvents : public QObject {
    Q_OBJECT
public:
    static UIEvents& instance();
};

// Profiling is always collected while the app runs: DeferredRenderer populates
// a FrameProfile every frame (no toggle) and DrawFrame() returns it. Application
// assembles the UIContext each frame (Editor never produces it), setting
// UIContext::profile to the returned FrameProfile (no UIEvents signal, no Editor
// copy).
//
// Panel signals (defined on the panel itself, not UIEvents):
//   Outliner::objectClicked(const editor::intent::ObjectClicked& e)
//   Outliner::visibilityChanged(const editor::intent::SetVisibility& e)
//   RenderConfigPanel::configValueChanged(const editor::intent::SetRenderConfig& e)
//   Viewport::mouseMoved(const editor::intent::MouseMove& e)
//   ...
```

## EventQueue (typed dispatcher, no Qt)

Header-only, zero Qt dependency, Editor-internal: `src/render/` never includes it,
and the Renderer is reached through `RenderContext` and the Editor's upload calls,
never through an event. Two surfaces share one implementation:

- `IEventQueue` (`src/editor/events/IEventQueue.hpp`) is what controllers and
  scripts are given: `Subscribe<TEvent>(handler)` and `Emit<TEvent>(event)`. It
  has no way to defer, so anything a controller or a script emits has been applied
  before the emitting call returns.
- `EventQueue` (`src/editor/events/EventBus.hpp`) adds `Enqueue<TEvent>(event)`,
  `Process(int maxEvents = 1000)` and `PendingCount()`. `Enqueue` is a property of
  the concrete queue, not of the interface, because deferral exists for exactly
  one caller: `Editor::OnUIEvent`.

```cpp
// Subscribe to typed events
eventBus.Subscribe<editor::event::LightDataInvalidated>([](const editor::event::LightDataInvalidated& e) {
    uploadSingleLight(/* resolve e.objectUid via the pool */);
});

// Emit synchronously: every handler has run on return
ctx.events.Emit(editor::intent::SetPosition{uid, x, y, z});

// Defer to the next Process() - the UI boundary only
eventBus.Enqueue(editor::intent::ObjectClicked{uid, modifiers});

// Drain the deferred queue (Editor::Edit(), once per frame)
eventBus.Process();
```

Properties:

- Header-only, zero Qt dependency; safe to include from any layer, but only the
  Editor does
- `Emit` dispatches synchronously and depth-first: a handler's own emits complete
  before it returns, so the caller sees the whole consequence chain
- `Enqueue`/`Process` are a deferred FIFO queue, drained once per frame by
  `Editor::Edit()`; `Process` also drains anything a handler enqueued while it
  ran, up to the `maxEvents` cap
- Synchronous dispatch depth is capped at `EventQueue::kMaxDispatchDepth` (64).
  A handler cycle recurses instead of queueing, so at the limit `Dispatch` logs
  `NEURUS_ERR` naming the event type and drops the event, without invoking
  handlers. `Process()` saves the entry depth, zeroes it for the drain and
  restores it afterwards, so one runaway chain cannot poison later frames
- Not thread-safe; all calls on the main thread

## Template-based event forwarding

The bridge from Qt signals to the Editor's internal `EventQueue` uses two
template helpers in `Application`.

### Step 1 - Panel defines a Qt signal

```cpp title="Outliner.hpp"
signals:
    void objectClicked(const editor::intent::ObjectClicked& e);
    void visibilityChanged(const editor::intent::SetVisibility& e);
    void deleteRequested(const editor::intent::DeleteSelection& e);
```

### Step 2 - Application wires via ConnectUIEvent

```cpp
// Application.hpp
template<typename Panel, typename Event>
void ConnectUIEvent(QObject* sender, void (Panel::*signal)(const Event&))
{
    QObject::connect(
        static_cast<Panel*>(sender), signal,
        [editor = app_editor.get()](const Event& e) {
            editor->OnUIEvent(e);
        });
}

// Application.cpp - one line per panel signal
ConnectUIEvent(outliner, &Outliner::objectClicked);
ConnectUIEvent(outliner, &Outliner::visibilityChanged);
ConnectUIEvent(outliner, &Outliner::deleteRequested);
ConnectUIEvent(viewport, &Viewport::mouseMoved);
ConnectUIEvent(viewport, &Viewport::mouseScrolled);
```

### Step 3 - Editor::OnUIEvent enqueues

```cpp
// Editor.hpp - the only deferred call site in production
template<typename Event>
void OnUIEvent(const Event& e) {
    ed_eventBus.Enqueue<Event>(e);
}
```

### Step 4 - Controller subscribes

```cpp
// SceneController::Init() - selection and membership via free-function handlers
ctx.events.Subscribe<editor::intent::SelectObject>([ctx](const editor::intent::SelectObject& e) {
    OnSelectObject(e, ctx);
});
ctx.events.Subscribe<editor::event::SceneObjectDeleteRequested>([ctx](const editor::event::SceneObjectDeleteRequested& e) {
    OnSceneObjectDeleteRequested(e, ctx);
});
// The forward delete gesture: an explicit UID list (Delete key / command / script)
ctx.events.Subscribe<editor::intent::DeleteObjects>([ctx](const editor::intent::DeleteObjects& e) {
    OnDeleteObjects(e, ctx);
});

// ObjectController::Init() - property writes, resolved through the pool
ctx.events.Subscribe<editor::intent::SetPosition>([ctx](const editor::intent::SetPosition& e) {
    OnSetPosition(e, ctx);
});

// Editor::Initialize() - handles cross-component GPU-sync events
ed_eventBus.Subscribe<editor::event::LightDataInvalidated>([this](const editor::event::LightDataInvalidated& e) {
    auto light = ed_resources->Get<Light>(e.objectUid);
    if (!light) return;
    // Snapshot CPU values; the renderer converts and rewrites the SSBO entry.
    ed_renderer->Post(render::UpdateLightRequest{e.objectUid, render::MakeLightSnapshot(*light)});
});
ed_eventBus.Subscribe<editor::event::LightingInvalidated>([this](const editor::event::LightingInvalidated&) {
    UploadLighting();
});
ed_eventBus.Subscribe<editor::event::SceneModified>([this](const editor::event::SceneModified&) {
    ed_dirty = true;
});
```

## Data flow summary

```mermaid
flowchart TD
    input["User input (QML / Qt widgets)"]
    panel["UI panel signal"]
    bridge["ConnectUIEvent&lt;T&gt;<br/>the wiring point"]
    onui["Editor::OnUIEvent&lt;T&gt;<br/>deferred here"]
    process["Process()<br/>once per frame"]
    handlers["controllers + Editor<br/>the business logic"]

    input --> panel --> bridge --> onui --> process --> handlers
```

Everything below `OnUIEvent` is synchronous: a handler that emits another event
runs that event's handlers before it returns, so the diagram is a call tree, not
a second queue.

## Adding a new event

1. Choose the contract: public `editor::intent`, internal `editor::event`, or
   a renderer request in `render_api/`. Use an action, fact, invalidation or
   request name according to its meaning.
2. Place an Editor payload in the matching domain header under
   `src/editor/events/` (pure data, no Qt includes). Keep shared helper types
   outside the message namespaces.
3. For UI input, emit the public payload through a panel signal and connect it
   in Application with `ConnectUIEvent`. CLI and Script use synchronous dispatch.
4. Subscribe in the owning Editor component with `Subscribe<T>()`. Controllers
   record edits through `IOperationSink`; only Editor posts renderer requests.

## editor::event::RenderInvalidated

```cpp
namespace neurus {

namespace editor::event {
struct RenderInvalidated
{
};
} // namespace editor::event

} // namespace neurus
```

An empty marker event emitted whenever the scene state changes in a way that
invalidates temporal accumulation (camera movement, light/object transform,
visibility toggle, config change, project load, asset import, environment change,
shader create/compile). Camera movement events are emitted by `CameraController`
after each frame handler (Zoom, Rotate, Push, Slide, Resize). Shader create and
compile events are emitted by `ShaderController` after the shader version bumps.
Scene property writes are handled by `ObjectController`, scene membership by
`SceneController`; both emit `editor::event::RenderInvalidated{}` through the shared
`neurus::notify` helpers after every mutation.

Subscribers listen for this event to reset per-frame history:

- The Editor posts a `render::ResetAccumulationRequest`; the renderer restarts its
  accumulation at the per-frame drain. Every other request restarts it too - only
  `render::RedrawOverlaysRequest` keeps the accumulated image - so the reset request is
  the explicit way to ask for a restart, not the only one.
- Future: SSAO temporal accumulation, SSR temporal accumulation, TAA jitter reset.

## Controller GPU-sync flow

Scene mutations that affect GPU resources follow a three-tier event pattern:

```mermaid
flowchart TD
    handler["Controllers<br/>resolve the UID and mutate"]

    handler --> modified["editor::event::SceneModified"]
    handler --> reset["editor::event::RenderInvalidated"]
    handler --> upload["editor::event::SceneObjectGpuUploadRequested<br/>object added / shadow on"]
    handler --> lightGpu["editor::event::LightDataInvalidated<br/>a light property changed"]
    handler --> rebuild["editor::event::LightingInvalidated<br/>transform or visibility"]

    modified --> dirty["Editor marks the project dirty"]
    reset --> resetRequest["Editor posts render::ResetAccumulationRequest"]
    resetRequest --> accumulation["Renderer resets accumulation at its drain"]

    upload --> uploadHandler["Editor handler<br/>resolves the object"]
    uploadHandler --> uploadRequest["posts the matching render::RenderRequest"]
    uploadRequest --> uploadRun["the renderer runs it skip-if-cached at its drain"]

    lightGpu --> lightHandler["Editor handler<br/>snapshots CPU light values"]
    lightHandler --> updateRequest["posts render::UpdateLightRequest(uid, struct)"]
    updateRequest --> ssbo["the renderer rewrites the single SSBO entry"]

    rebuild --> rebuildHandler["editor::event::LightingInvalidated handler<br/>full light dict"]
    rebuildHandler --> rebuildRequest["posts render::UpdateLightingRequest(full light dict)"]
    rebuildRequest --> ssbos["the renderer rebuilds all light SSBOs"]
```

The key invariant: controllers never touch GPU resources. They mutate scene
objects and emit `EditorEvents`. The Editor turns them into `render::RenderRequest`
values and posts them; the renderer performs every GPU operation at its per-frame
drain. Dispatch inside the editor is synchronous, so a mutation is visible when
its handler returns, and because posts are FIFO the GPU work executes with the
frame that tick publishes. This keeps the controllers stateless and keeps the
renderer the sole GPU submitter.
