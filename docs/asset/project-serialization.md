# Project Serialization

Project persistence is a pure registration-based serializer plus a fixed set of components, one per concern, that the Application registers in a load-bearing order.

## Project

`src/asset/Project.hpp` defines `project::Project`:

- It owns no data - no project path, no dirty flag, no concrete type knowledge.
- Callers register `Serializable` components via `Register<T>(args...)`, which constructs each component and stores it as `unique_ptr<Serializable>`, returning a reference.
- `Save(path)` writes registered components through cereal under the `"project"` node. Optional components omit their keys when their stored pointers are null.
- `Load(path)` parses the project object with `nlohmann::ordered_json`, then gives each registered component an isolated one-key JSON object through `LoadJson`. Missing keys receive an empty object. A failed component cannot move another component's archive cursor.
- `Clear()` destroys all components.
- It depends on cereal, nlohmann JSON and `Serializable.hpp`; it does not depend on concrete component types.

The Application owns the project path and builds a transient `Project` per save/open, registering the components below. The generic helper machinery lives in [Serialization](../core/serialization.md).

## Serializable

`src/asset/Serializable.hpp` defines the component interface:

- `Key()` returns the archive node name.
- `Save(cereal::JSONOutputArchive&)` writes the component's live stored data.
- `Load(cereal::JSONInputArchive&)` reads an isolated cereal object.
- `LoadJson(const std::string&)` is the project-load entry point. Its default implementation opens an isolated cereal archive and calls `Load`; components may override it to validate JSON types or recover individual entries before cereal reads them.

Components retain their own fallback policy. Invalid whole-project JSON or an invalid `"project"` root fails project loading; component recovery applies after that root has been parsed.

## Components and registration order

Registration order determines component processing order. The resource pool must load before scene references; graph records are applied by the Editor after the restored pool is available.

```mermaid
flowchart LR
    resources["1 - ResourceComponent<br/>the UID pool"]
    scene["2 - SceneComponent<br/>the Scene"]
    config["3 - ConfigComponent<br/>optional config"]
    graph["4 - GraphComponent<br/>optional active graph UID"]
    ui["5 - UIComponent<br/>layout blob"]
    history["6 - HistoryComponent<br/>undo/redo stacks"]
    editor["7 - EditorComponent<br/>viewport camera UID"]

    resources -->|"the pool must be restored first"| scene --> config --> graph --> ui --> history --> editor
```

| Order | Component | Key | Wraps |
| :-: |---|---|---|
| 1 | `ResourceComponent` | `m_resources` | The `ResourceManager` UID pool |
| 2 | `SceneComponent` | `m_scene` | The `Scene` |
| 3 | `ConfigComponent` | `proj_config` | Nullable `shared_ptr<RenderConfig>` |
| 4 | `GraphComponent` | `proj_render_graph` | Active graph UID in the resource pool |
| 5 | `UIComponent` | `ui` | An opaque UI-state string |
| 6 | `HistoryComponent` | `m_history` | The undo/redo stacks |
| 7 | `EditorComponent` | `m_editor` | The viewport camera's pool UID |

`ResourceComponent` is registered **first** so every pooled UID is indexed before the scene or active graph requests dependencies. `HistoryComponent` and `EditorComponent` are registered last, in that order, so legacy files without their nodes load cleanly: `HistoryComponent` clears the stacks instead of throwing, and `EditorComponent` leaves its uid at `0`, which makes the finish-load step mint a fresh viewport camera.

Components borrow their owners' data or shared-pointer slots; the serializer does not own application state. Application composition force-links concrete shader registrations. The Editor-owned history and viewport adapters live under `src/editor/components/`, keeping Asset independent of Editor implementation.

## Scene persistence

`SceneComponent` reads membership, selection and camera IDs into a local record. It restores the scene in this order.

- Selection is held at runtime as `const ObjectID*` pointers but written as UIDs (`selectedUids` plus `activeUid`), mirroring `SelectionState`. On load the UIDs are resolved back to pointers via `Scene::GetObjectID()` after restoring scene membership.
- The selection block is optional: legacy files without it load with an empty selection.
- A positive `activeCamUid` activates that scene camera. Zero or an absent field selects the viewport camera.

See [Scene Objects](../scene/objects.md) and [Serialization](../core/serialization.md).

## Resource pool persistence

`ResourceComponent` saves each pooled resource as a record with a UID (`key`), a registered concrete type name (`type`), and cereal-serialized fields (`data`), plus `next_uid`, the manager's allocator at save time. `next_uid` must be an integer at least one greater than the highest saved key; the open raises the new pool's allocator to it, so a key removed or rejected before the save is never handed out again. On open the reader reserves every indexed UID. The first lookup calls the registered default constructor. The pool attaches the reserved key before reading the fields. Each pooled resource input archive carries its own pool reference. As cereal reads each resource UID, the reference uses that pool to load its target on demand. The scene, viewport camera and active graph request their dependencies through the pool. Unrelated resources stay deferred until a caller requests or enumerates them. An unreadable record fails the project open instead of being skipped: a missing or non-object `m_resources`, a missing or non-array `resources_`, a missing, non-integer or too-low `next_uid`, a record that is not an object, a legacy `{key, value}` record, an unknown type, an invalid key or payload, and a duplicate UID all abort the load, and the error names the record index. The pool is rebuilt only after every record validates, so a failed open leaves the previous pool intact. Shaders whose content cannot restore or compile are dropped when first loaded.

The pool reader uses registered type metadata for names and validation. Each object declares its own references. Render graphs also register a completion step during deserialization to rebuild their connections once pooled dependencies are available. The application supplies the pass catalog at load time. It provides built-in ports and reference shaders for CPU graph validation.

Mesh and debug-mesh geometry, environment images, and mesh shaders use typed `ResourceRef` fields. The pool resolves each reference to a registered object. Missing mesh or image files leave the pooled data object with empty content and its original source path and UID, which survive another save. A reference to an absent pool entry resolves to null. Shader references fall back to the default when their target is missing or incompatible. Surviving names are restored deterministically by UID. See [UID and Resources](../core/uid-and-resources.md) and [Data Resources](data-resources.md).

For example, `archive::OptionalRef(ar, "o_shaderId", o_shader)` writes the shader UID and restores its shared object. An empty shader omits the key. Both readers collect bindings as cereal reads the object. The indexed reader resolves them before publishing that object. The direct cereal pool reader resolves them after all objects are registered, so a mesh can precede its shader in the file.

References in scene membership lists, graph records and viewport settings can be read before their targets are available. These records carry the UID until the corresponding scene, graph or viewport is restored. Graph undo records also keep the UID so replay resolves the shader against the current project pool.

### Saving a mixed pool

Project save walks the registry's UIDs. For a live entry it writes the object's current fields. For a deferred entry it writes the owned record and applies its current registered name. Each entry carries its own type name, so a retained record can be written independently. Removing an object from the scene leaves its resource entry available for undo and save. Save As can write the document after the original project file has been moved or deleted. External assets continue to use the normal asset path resolver.

### Copying resources between pools

`ImportResources(destination, source, rootUid)` returns the copied root UID, a
source-to-destination UID map and `createdUids` for every destination-owned member.
It uses registered resource serializers to copy the dependency closure, preserving
shared references within that call. Pinned plugin imports canonicalize external
aliases by their defining document and local UID, not the consumer's alias UID. Each call
allocates fresh destination identities and unique names. Deferred source objects
may materialize through normal loading; existing destination objects are unchanged.
Missing dependencies encountered during copying, dependency cycles and unusable
copies fail the import and remove its newly registered entries. IDs already
allocated during a failed import are not reused.

`ResourceManager` remains a type-erased object pool; it does not own an asset store
or expose file-loading/import APIs. `LoadResourcePool(const AssetPath& document)`
constructs a pool through the same `Project` and `ResourceComponent` readers used
for normal projects. An `AssetPath` carries its authored path and storage context,
so the factory needs no separate root argument. Deferred construction retains
that context without depending on the loader's lifetime.

Mesh, image and shader source fields use `AssetPath`, still serialized as strings.
The shared resource archives bind or export those references. Resource types use
their ordinary decoding and compilation paths, with no plugin preparation hooks.
Confined stores reject absolute paths and escapes. Bound project paths resolve
relative to the declaring document, with no resource-directory or working-directory
fallback; explicit built-ins use their declared root. Shader includes resolve
relative to the containing shader file through the same reader for projects and
plugin libraries.

Import copies referenced files and their discovered dependencies into independent
storage. Project save persists bound assets beside the document under
`<document filename>.assets/`; move that directory together with the project.
The optional `asset_dependencies` records preserve relative file dependencies such
as shader includes across reopen and Save As. Existing unbound file references
retain their established serialization. For deferred resources, contextual export
constructs a temporary snapshot through the same reader in metadata-only mode, without decoding mesh/image content or compiling shaders; unreadable records are
retained rather than erased. Plain archive saves retain the original deferred
payloads directly.

Editor tracks imported resources in the current operation scope and cleans them
up after graph rollback if that scope fails; committed resources remain available
for undo and redo.

### Typed external records and ownership

An explicit Reference saves an ordinary typed pool record such as
`{"key": 102, "type": "neurus::RenderGraphNodeData", "external": "Neurus:tint"}`
instead of a local `data` body. `ResourceRef<T>` fields still carry the project's
integer UID. On demand, the pinned session checks the declared type and resolves
the qualified ID against its immutable provider-document snapshot; it keeps the
source asset store alive for deferred reads. New scenes and project loads establish
new sessions. A catalog refresh cannot silently change the provider generation
used by an open project; a scene started before installation can bind on first use.
Library authors must declare the owner of each cross-provider external record in
`[tool.neurus.plugin.dependencies]` as a provider-to-version-range mapping. This
is separate from Python `[project].dependencies`. Missing, disabled or
incompatible providers block library activation before a resource is requested;
resource-reference cycles are detected separately during demand. An ordinary
project may author external records without a plugin manifest. A pinned open
project keeps its original document and asset store across a compatible provider
update; a new session can bind the new revision. No provider Python code is
embedded by copying resource data.

Reference imports an owned, UID-remapped dependency closure. While the root has
its external identity, its resolution-only members are read-only and omitted from
the local resource records. Make Local keeps the root and member UIDs but clears
that identity, making the owned bodies editable and serializable. Undo restores
reference-only persistence; redo restores the local bodies. Save As carries
reachable owned files and dependencies rather than depending on provider files
after localization. See [Editor Operations](../editor/operations.md).

## Optional config and render graph

A missing, null or unusable whole config stays null and is omitted on save. A present config is constructed with declared defaults, then valid fields are restored independently; malformed fields keep their defaults without discarding valid neighbors. Read-only queries use effective defaults without creating project data. Explicit edits materialize stored config, and undo can restore absence.

`GraphComponent` writes the active graph selection as `"proj_render_graph": {"uid": 42}`. The corresponding `RenderGraphData` entry under `m_resources` owns the `topology` record containing the nodes, input and output sockets, output tags, edges and selected scene outputs. The `outputs` array records the name of each scene destination and its producer node and port. A graph lookup restores saved sockets and their connections, resolves shader UIDs, and reports mismatches between saved sockets and the custom shader declarations. The pool indexes an inactive graph by UID and reads its topology on first lookup. If the topology is malformed, that lookup drops the entry. `GraphComponent` then looks up the active UID in the restored pool. The editor checks compatibility with built-in passes when preparing the graph for publication. Missing or incompatible shaders fall back to built-ins, and saved connections are reconciled by port role in the published graph. A null node shader omits its `shader` field on save.

An optional `ExportComponent` writes `proj_exports.exports` records containing
`id`, `uid` and registered archive `type`. It references ordinary pool records
without duplicating their bodies. An absent component means no exports. IDs are
stable across display-name changes, validated case-insensitively and scoped to
one provider across all its libraries. The installer lists canonical source
paths in `[[tool.neurus.plugin.libraries]]`, indexes typed exports from each
ordinary project, and rejects conflicting IDs, missing UIDs and wrong types.
The host retains a pinned, immutable parsed source so catalog refresh does not
reparse the project. Import uses normal component registration and the shared
resource copy path rather than a graph-template reader. An exported node's
reachable dependencies do not include connected neighbor nodes; an exported
graph includes its member nodes. Project and plugin sources use the same
document-relative path model. See [Plugins](../script/plugins.md).

An absent graph key, unusable graph or unresolved active UID leaves the graph pointer null. A read or render uses the cached built-in topology and preserves the missing key on save. See [Render Graph](../render/render-graph.md).

## UIComponent: opaque layout blob

`UIComponent` wraps an opaque UI-state string produced and consumed entirely by the UI layer (`UIManager::ExportLayout()` / `ApplyLayout()`). It bundles the main-window geometry plus the ADS dock-manager state. The asset and Application layers treat it as an opaque string, which keeps the component Qt-free.

## HistoryComponent: undo/redo stacks

`HistoryComponent` wraps a non-owning `OperationManager` pointer. Save writes both stacks as arrays of polymorphic `Operation` pointers (cereal auto-emits each op's concrete type); Load reconstructs them and hands them back with `RestoreHistory()`. Every undo/redo `Operation`'s own fields stay strict on load, because a half-read op replays a `m_before` nobody ever had. See [Serialization](../core/serialization.md).

## EditorComponent: viewport camera identity

`EditorComponent` carries exactly one field today: the pool UID of the **viewport camera** - the camera the viewport looks through unless a scene camera is activated.

- The camera *object* needs no adapter, because it is pooled and `ResourceComponent` serializes the pool wholesale. Only the viewport's claim on which pooled camera is its own has to be recorded. Without it the identity is lost and the viewpoint snaps back to the default framing on every open.
- It binds to `EditorViewport`, not to the Editor, which has no camera API.
- The viewport camera is stored under `viewportCamUid`.

See [Viewport](../editor/viewport.md).

## Layering

The asset layer is Vulkan-free: no Vulkan includes appear in public headers, and format queries use `PixelFormat` rather than raw `vk::Format` values. Asset code may load and parse asset files, provide CPU-side data structs, and query pixel-format metadata; it must not issue draw calls, create pipelines or shader modules, manage the swapchain or presentation, or store application-level state.

Asset persistence has no reverse dependency on Editor or CPU shader tooling. History and viewport adapters belong to the Editor; concrete shader registration belongs to Shader and is composed by Application. Built-in CPU data and GPU caches remain separate from nullable project data. See [Layers](../architecture/layers.md).
