# Operations

Neurus implements undo/redo as event-replay (the group-theoretic "Design B"),
living in `src/editor/operations/`.

## Overview

A live edit starts with a typed request. The controller makes the requested
change to the CPU document and calls `IOperationSink::Submit` with a description
of its effect. For example, replacing an input connection records the unlink
and link as two children of one history entry.

The operation system owns the history stacks and the open scope's buffer. Only
`OperationManager` can construct a production `OperationContext`. Undo, redo,
and rollback call `Operation::Apply` inside the operation system. Each
operation emits a typed event through that context. Its handler resolves the
target and updates the document. During undo and redo the manager suppresses
recording so that successful replay moves one entry to the destination stack.

`Undo()` and `Redo()` return a `ReplayResult`. Only `Applied` is a successful
history command. `Refused` leaves the entry and revision unchanged so the user
can resolve an ownership conflict and retry. `Failed` drops the broken entry
and advances the revision. Both outcomes are reported as command errors.

`OperationManager` is independent of document domains: it neither includes graph
or shader types nor inspects concrete operation fields. Synchronous lifecycle
events announce scope start, preparation, completion and compensation. Domain
owners may reject preparation before a history entry is recorded. Operations
declare only a generic failure policy: retain a completed edit, roll it back,
or reapply a retained absolute value after compensation. Composite operations
combine those policies; all compensation still runs under the manager's replay
guard.

Editor owns `GraphEditController`, which collects graph and shader mutation
facts, validates the completed graph and coordinates publication at those lifecycle
boundaries. It never traverses operations. A pending `ShaderDraft` holds the compile
mode and transient script origin, keyed by shader UID and stage. Only the
`ShaderStageTransition` containing the before/after snapshots and socket-change
flag is shared with `SetPassShaderStageOp`. Compilation completes the final snapshot
in place. Intervening topology edits keep earlier transitions in order so redo can
create a socket before connecting it and undo can disconnect it before removal.
Resource-creation facts identify allocations to release on rejection.

The controller-side wiring that produces operations (gesture begin/end,
per-controller specifics) lives in [Controllers](controllers.md); this page
covers the operation model, coalescing rules, and persistence.

## One undo step per script run

A script run is a burst of ordinary writes: each one reaches its controller and
`Submit` exactly like a panel edit. Left alone, that would fragment a run into one
undo entry per property set, so the manager tracks the recording phase explicitly:

```cpp
enum class Phase { Idle, Replaying, Script };
```

`Idle` records normally. `Replaying` drops `Submit` (undo/redo re-runs the same
handlers). `Script` appends `Submit` to a buffer instead of the undo stack, and it
does so before the merge logic, so a write inside a run never folds into an entry
that already exists - nothing merges across a run boundary.

The run boundary is carried by two events. `ScriptEngineImpl::RunSource` emits
`editor::event::ScriptRunStarted` before it executes the source and `editor::event::ScriptRunFinished` on every
exit path; `ScriptController` forwards both to `BeginScriptScope()` and
`EndScriptScope()`:

- `BeginScriptScope` logs and returns when a phase is already active - a nested or
  overlapping scope has no meaningful owner - and only otherwise clears the buffer
  and enters `Phase::Script`. A refused call is not harmless: every later `Submit`
  keeps buffering into the still-open scope, so the next successful
  `EndScriptScope` commits two runs as a single undo step.
- Pass structure edits expose CPU sockets immediately. Reads and wiring do not trigger compilation. `GraphEditController` compiles each pending stage once at scope completion unless explicitly compiled earlier. Code and computation-graph drafts wait for explicit Compile. `graph.publish()` checks pending stages and returns diagnostics, but publication waits for successful scope completion.
- If a request or final validation fails, the operation manager compensates atomic edits in reverse order and reapplies retained source values under its replay guard. The caller receives the failure even if the script caught an earlier request error. Rollback completion clears pending work and transient diagnostics before another scope starts.
- For a failed script scope that localized or imported a closure, compensation tracks the operation's full affected UID set. Edits dependent on the discarded closure are reversed before its identity or membership is restored; unrelated ordinary edits remain undoable. A failed compensation is reported rather than silently treated as a successful rollback.
- After validation, `EndScriptScope` wraps the remaining operations in a
  `ScriptRunOp` and records it as one undo entry. The history name, redo handling,
  and undo-depth cap follow the same rules as a standalone edit.
- An empty run records nothing, so a run that only reads cannot leave an entry
  that makes `Ctrl+Z` appear to do nothing.
- A run that raises still closes its scope. Graph topology and pass-stage snapshots roll back. Retained source edits and completed ordinary scene edits stay together as one undo entry.
- `Clear()` drops any buffered script operations along with both stacks.

The buffered operations are not replayed from the buffer: the committed
`ScriptRunOp` is an ordinary history entry, so undo and redo replay it like any
other composite. It carries the run name as its label, defaulting to "Run Script"
when the host supplied none, and serializes that name with the edits, so the
label is the same in the undo list, the redo list and after a save/reload. See also the write path in
[Scripting](../script/overview.md#one-undo-step-per-run).

## Operation model

- Operations are absolute state-sets (before/after endpoints by UID), not deltas:
  safe to replay across intervening changes and to no-op on stale UIDs.
- `TransitionOp<Derived, TEvent, Value>` (CRTP) covers per-object value edits;
  `Inverse()` swaps before/after. `MergeKey()`/`MergeFrom()` coalesce a continuous
  manipulation (such as a camera drag) into one undo entry.
- Replay is ID-only: ops re-dispatch via `MakeEvent(int objectUid, const Value&)`,
  producing events whose `int objectUid` field binds directly from the stored UID.
  Operations never resolve objects themselves; the receiving controller handler
  resolves the UID against the current scene/pool via its `ControllerContext` at
  replay time, so stale ids no-op in the handler (matching the old `ctx.Resolve`
  behavior). The manager therefore needs no scene or resource access.
- `Operation::PreservesRedo()` (default false): a branching edit clears the redo
  stack. Selection ops (`SetSelectionOp`) override it to `true` so navigating the
  selection appends to undo without discarding a pending redo, which is safe
  because ops are absolute. Selection is scene-level SET state, so it replays via
  the absolute `editor::event::SelectionRestoreRequested` event + `Selections::RestoreState`. Its endpoint
  includes scene object UIDs and the graph UID, selected node UIDs in order and active node UID.
  Selecting a node clears object selection and selecting an object clears graph selection;
  one undo restores both domains atomically. Live selection is also persisted independently
  of history by `SceneComponent` (object UIDs) and `RenderGraphRecord` (ordered node UIDs and active UID),
  so a reopened project restores its selection even with an empty
  undo/redo history.
- `SetActiveCameraOp` (`SceneOperations.hpp`) makes "look through this camera"
  undoable. Like `SetSelectionOp` it is scene-level (not per-object) state, so it
  derives from `Operation` directly rather than from `TransitionOp`, stores the
  before/after camera UIDs (`0` = no scene camera, which hands the view back to
  the viewport's own camera), and `Apply()` does
  `Emit(editor::intent::SetActiveCamera{after})`, the same event the PropertyPanel
  checkbox emits, so there is no replay-only path. `Inverse()` swaps the
  endpoints. It does not override `PreservesRedo()`: changing the view camera is a
  real edit that branches history, unlike selection. The handler records it only
  when the value actually changed, so a checkbox toggled to the state it already
  holds is not an undo entry. The activation UID itself is persisted independently
  of history by `SceneComponent`, so a reopened project looks through the camera
  it was saved with even with an empty undo stack.
- `CompositeOp` (in `Operation.hpp`, a general-purpose core op) composes any
  sequence of `Operation`s into one undo entry. Group-theoretic inverse: it replays
  the sequence in forward order, and `Inverse()` returns a composite of the
  reversed, individually-inverted operations (`o = h*g*f` implies
  `o^-1 = f^-1 * g^-1 * h^-1`), so inversion is an involution. It serializes its
  contained ops polymorphically (same pattern as the manager stacks).
- Render graph operations describe the affected node, connection, output tag or shader assignment. A connection records graph-local source and destination socket names **and** their node UIDs; replay resolves the mounted UID to the current local name. Replacing a producer is a composite with two children in execution order, unlink the old producer and link the new one. Undo inverts these children in reverse order. That composite is one history entry for a standalone request and one child of a script's history entry when grouped. Rename, layout, alias, socket, output-tag and shader operations likewise retain node UID so subsequent replay survives a graph-local rename without retargeting another node.
- Graph node definitions are pooled `RenderGraphNodeData` resources with names independent of graph-local member names. `GraphNodeOp` stores a member's node UID, graph-local presentation and insertion index; undoing removal can remount the retained definition at its original position without changing its resource name. Removing a selected node records a `GraphSelectionOp` with before/after scene-object UIDs, ordered graph-node UIDs and active UID, as well as its connection and membership edits; undo restores the member before its selection and links. Graph selection order is independent of member order. Version 4 persistence and restoration remap edge endpoints, scene outputs, selection and active node by node UID.
- Applying an imported graph to an existing document retains the destination graph UID. Its operation scope first records clearing the old scene/graph selection, then removes old members and mounts imported members and connections, then records the imported ordered selection and active UID. Undo reverses these steps and restores the original selection; a failed scope rolls back rather than leaving an intermediate selection. `editor::intent::DuplicateRenderGraphNode` creates an independent, unconnected member and definition; its default shader reference is shared, while `deepCopyShader` copies an assigned shader as another resource. This is an Editor intent, not a documented graph UI or script duplication command.
- Plugin **Append** imports an editable, independently owned copy from the project's pinned provider session; a stale explicit catalog selection is rejected. **Reference** instead retains a qualified external identity on its typed root and marks its imported closure read-only. Both use canonical source identities to avoid duplicating shared dependencies. **Make Local** clears the identity without changing the UIDs. Its operation stores the affected closure UIDs, materializes deferred saved members when needed and can restore reference-only state after reopening. The generic Reference operation carries a serializable closure archive: undo removes the original reference; redo reconstructs the same UIDs without consulting the provider. Failed scopes compensate dependent operations before discarding their owning import or localization.
- Render graph events live in `GraphEvents.hpp`. Queued UI requests own their values and carry the displayed document's project epoch, graph UID and revision. Synchronous requests support borrowed reply slots. Mutation events provide the absolute values used by both controllers and history replay.
- `editor::intent::MoveGraphDocumentNode` identifies one graph and one node with destination coordinates. `SetGraphNodePositionOp` records that node's before and after position. Applying or replaying the edit marks the project dirty and refreshes the canvas without recompiling the render graph.
- `SceneObjectAddOp` (membership toggle) makes Add/Delete undoable. It stores the
  object UID plus an `add` flag: `Apply()`
  re-dispatches the originating events `editor::event::SceneObjectAddRequested` /
  `editor::event::SceneObjectDeleteRequested`, so replay runs the same controller handler as a
  live edit; the handler's `Submit` is muted by `Phase::Replaying`, so playback
  does not re-record (the expected "Submit suppressed during replay" LOG).
  `Inverse()` flips the flag: the inverse of Add is Delete and vice versa. Delete
  never removes the pooled resource, it only drops the scene reference, so undo
  re-registers from the pool without any reload from disk, and the operation
  survives project save/load (pool + history both persist).
  - Design note: user intentions may expand into several concrete edits. History
    re-emits those concrete events through the same mutation handlers as forward
    editing; `OperationManager` suppresses their `Submit` calls during replay.
    Do not encode undo/redo in event names or introduce a separate mutation path.
- Debug object ops (`SceneOperations.hpp`): nine `TransitionOp`s covering the debug
  property events: `SetDebugColorOp` (`glm::vec4`), `SetDebugOpacityOp`,
  `SetDebugXRayOp`, `SetDebugLineWidthOp`, `SetDebugStippleOp`,
  `SetDebugPointTypeOp`, `SetDebugPointScaleOp`, `SetDebugProjectionModeOp` and
  `SetDebugPositionsOp`. Like the events they replay, they are type-agnostic: one
  op set serves `DebugLine`, `DebugPoints` and `DebugMesh`, and the handler
  resolves the UID against whichever pool holds it. `SetDebugPositionsOp` stores
  the whole `std::vector<glm::vec3>` before/after (the op layer may use glm; the
  event may not, so `MakeEvent` flattens to xyz triples), so a cell edit, an Add
  and a Remove are all the same absolute op, and each is one undo entry.

## Bounded undo depth

`OperationManager` caps the undo stack at `kDefaultMaxUndoDepth` (256) entries;
the ctor takes an optional `maxUndoDepth` override (0 = unbounded). `Submit` and
`RestoreHistory` call `EnforceUndoLimit()`, which evicts the oldest entries
(front of `op_undo`) once the cap is exceeded, bounding memory over long sessions.
Redo is bounded implicitly: its entries only ever originate from undo pops.

## Coalescing gestures into one undo entry

A continuous manipulation (a slider drag, a camera orbit) fires a stream of value
changes but must collapse to a single undo entry. Three strategies exist:

- Implicit merge (`MergeKey`): the op declares a non-empty `MergeKey()`;
  `OperationManager::Submit` folds a same-key edit into the undo-stack top. Used
  where there is no natural press/release boundary: scroll zoom (`CameraZoomOp`,
  keyed `camera_zoom:<uid>`) records per-event and merges.
- Controller-owned gesture (explicit begin/end): the controller holds a small
  gesture state, captures the "before" endpoint on a begin event, mutates live
  during the drag without recording, and records one op on the end event. Used
  where the UI has a real press/release boundary. This needs no changes to
  `OperationManager` or `IOperationSink`; the boundaries are ordinary typed events
  flowing through the same controller chain.
- Composite (one gesture to many primitive ops): where one gesture spans several
  distinct edits, the controller records a single `CompositeOp` holding the
  primitive sequence. Scene add records
  `CompositeOp[SceneObjectAddOp({u},true), SetSelectionOp(before->{u})]` (add and
  select = one undo entry); scene delete records
  `CompositeOp[SetSelectionOp(before->after), SceneObjectAddOp(uids,false)]`
  (remove the listed objects in one batched op = one undo entry; the selection
  entry is retained even when deletion leaves selection unchanged, and it comes first so undo
  restores the exact pre-delete selection after the objects are re-added).
  Undo replays the reversed, inverted sequence.

For the concrete controller wiring (`CameraController`, `RenderConfigController`,
`ShaderController`), see [Controllers](controllers.md).

`TransformGizmoController` is the controller-owned-gesture pattern at its purest:
`Arm` captures the before-state, every `Drag` writes `Transform3D` directly and
records nothing, and confirm submits exactly one `SetPositionOp`/`SetRotationOp`/
`SetScaleOp` for the whole gesture, or none at all when the value is unchanged,
which is also what makes a cancelled gesture leave no entry behind. Routing the
drag through `editor::intent::SetPosition`/`editor::intent::SetRotation`/`editor::intent::SetScale` instead would
record roughly 60 entries per second: `ObjectController` submits on every one of
those events, and those three ops declare no `MergeKey()`, so nothing would
coalesce. The cost of bypassing `ObjectController` is that this controller must
emit `editor::event::SceneModified` + `editor::event::RenderInvalidated` itself, plus `editor::event::LightDataInvalidated` for a
light, whose GPU position lives in an SSBO the transform write does not touch.

For mesh shader creation, Editor pools the compiled resource and emits
`editor::event::ObjectShaderAddRequested`. SceneController applies `editor::event::ObjectShaderSetRequested` for creation, removal
and history, recording the assignment with `ShaderReplaceOp`: undo restores the previous reference, and redo relinks the
pooled shader without re-importing it. Graph shader creation uses the existing
graph assignment operation. Panel compilation is undoable through `SetPassShaderStageOp`.

Editor resolves the shared Shader Editor panel's mesh or graph owner and forwards edits by
shader UID and stage. `ShaderController` edits that pooled CPU shader directly. Its pending
typing gesture is private controller state, completed by `editor::event::ShaderEditingFinishRequested` before
selection/history changes and discarded by `editor::event::ShaderEditingCancelRequested` on project replacement.
Only controller handlers submit shader operations through `IOperationSink`.
`ShaderEditOperations.hpp` records the edited content, keyed by pooled shader UID and stage:

- `SetShaderCodeOp` stores before/after source text. A focus-bounded typing gesture
  stores only its starting text and records one operation when it finishes.
- `SetShaderFieldOp` stores a section, element/member indices, property name and
  before/after property values. Type edits retain the enum and original spelling together,
  including an empty spelling, without capturing the enclosing declaration or structure.
- `InsertShaderElementOp` stores a container address, insertion index and exact element.
  Its inverse removes that element; redo reinserts the saved value without generating defaults.
  For structure edits without a graph, these addressed operations also preserve
  the exact before and after GLSL text so undo restores comments and formatting.
- `SetShaderGraphPresenceOp` stores the shader UID, affected stages and presence flag.
  The controller builds each graph from source when the operation creates it.
- `ShaderGraphNodeOp` stores one addressed computation node, its sockets and incident
  links for membership or parameter edits. `ShaderGraphConnectionOp` stores one input
  edge and its inferred types. `SetShaderGraphNodePositionOp` stores one node position.
  Replay changes only the addressed graph value. Compile lowers the authored graph,
  reports diagnostics and updates generated source after successful validation.

`editor::event::ShaderCodeSetRequested`, `editor::event::ShaderFieldSetRequested` and `editor::event::ShaderElementSetRequested`
apply both forward edits and history through the same controller handlers without compiling
or publishing. `OperationManager` suppresses history recording during replay; the controller
does not distinguish undo/redo from a forward change. Unchanged edits and invalid field
addresses produce no operation.
Code replay leaves the previous AST and graph unavailable for editing until Compile
rebuilds them; graph topology is not captured in a code operation.
Discrete structure edits record immediately and refresh CPU graph feedback, including during
undo/redo. Compatible socket renames retain connections; invalid interfaces remain visible as
diagnostics. Source and structure are persisted as part of
the pooled shader, including uncompiled or invalid edits. Explicit Compile submits a
`SetPassShaderStageOp` through the existing transactional stage compilation path. Failure
leaves CPU edits available for correction and keeps the existing GPU shader unchanged.
Successful compile is undoable: the operation preserves exact before/after SPIR-V and
the precompile dirty marker alongside editable stage content in serialized history. CPU metadata always comes from the restored
editable structure; history stores no parallel interface snapshot.
Recompiling the precompile source would be incorrect because it may be invalid or may differ
from the bytecode that was rendering. Replay restores the recorded artifact and advances the
display revision; it does not substitute an independent draft buffer.
For a graph shader, `GraphEditController` republishes the graph's shader-version identity together with
the upload even when the shader's sockets are unchanged, including during undo/redo.

Undoing a first successful compile restores the absence of an artifact exactly. Graph passes
then use their built-in shader, and meshes use their default pipeline; no empty bytecode is uploaded.

`archive::Optional` handles missing `beforeSpv` and `afterSpv` fields with empty
artifacts. Replay restores that uncompiled state without compiling the saved source.
Present malformed artifacts reject the history. Optional graph UID, selected-node
and active-node fields in object-selection endpoints default to no graph selection.
There is no separate history migration or format-version compatibility path.

## Persisting the history stacks

The undo/redo stacks are saved into the project file via `HistoryComponent`
(`src/editor/components/HistoryComponent.hpp/cpp`), a `project::Serializable` adapter
keyed `"m_history"` that wraps `OperationManager`. `Save` writes the `undo`/`redo`
vectors of `std::unique_ptr<Operation>`; `Load` decodes them and calls
`OperationManager::RestoreHistory`. `Application::BuildProject` registers it last,
after Scene/Config/UI, so a legacy file with no `m_history` node still loads:
`HistoryComponent::Load` catches the cereal exception and clears the stacks rather
than throwing.

Operations serialize polymorphically through cereal, mirroring scene objects
(`src/scene/registrations/TypeRegistration.cpp`). Each op has a default ctor and a
templated `serialize`; concrete types are registered in
`src/editor/operations/registrations/OperationRegistration.cpp` via
`CEREAL_REGISTER_TYPE` + `CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, ...)`.
Two non-obvious requirements when adding a new op to that file:

- The registration TU must `#include <cereal/archives/json.hpp>` before the
  macros, otherwise the type binds to no archive and save throws "Trying to save
  an unregistered polymorphic type" at runtime despite compiling cleanly.
- Ops live in a static lib, so the registration TU is dead-stripped unless
  force-linked: `CEREAL_REGISTER_DYNAMIC_INIT(neurus_operations)` in the `.cpp`
  plus `CEREAL_FORCE_DYNAMIC_INIT(neurus_operations)` (in
  `operations/registrations/OperationRegistration.hpp`) included at every
  serialization site.

Why no `polymorphic_name` on scene objects but yes on ops? cereal only writes a
type name when a pointer's runtime type differs from its declared static type.
Scene pools hold concrete-typed pointers (`shared_ptr<Camera>`, etc.), so cereal
takes the exact-type fast path (`polymorphic_id` sentinel `0x40000000`, no name).
Operation stacks hold `unique_ptr<Operation>` (abstract base) with derived runtime
types, so cereal records `polymorphic_name` for dispatch on load.

Because scene pools are concrete-typed, `TypeRegistration.cpp` is never odr-used
and is currently dropped from the final binaries by the static linker; the project
round-trip tests pass without it. It is kept as the registration reference for
scene types; if scene objects are ever serialized through `shared_ptr<ObjectID>`
base pointers, it will need the same
`CEREAL_REGISTER_DYNAMIC_INIT`/`CEREAL_FORCE_DYNAMIC_INIT` treatment as the ops.

## Adding a new operation

1. Handle the live request in its controller and submit a record of the change. Implement replay using a typed event. Give the operation a default constructor and a templated `serialize` method.
2. Add the two registration lines in
   `operations/registrations/OperationRegistration.cpp`
   (`CEREAL_REGISTER_TYPE` + `CEREAL_REGISTER_POLYMORPHIC_RELATION`).

No manual type-tag or factory is needed.
