# Scripting

Neurus embeds a CPython runtime so editor actions are scriptable at runtime,
modelled on Blender's `bpy`. This document covers the script layer: where it
sits, what it exposes, and how to run a script.

See [plugin render templates](plugins.md) for pass and graph contribution
formats and their Python entry points.

## Layer placement

`src/script/` sits on the **Editor** layer and never includes Renderer or UI
headers. It exposes scene and editor state to Python for reading and writing,
and routes every mutation through the editor's typed events rather than touching
state directly. It never includes or holds the Editor: content creation is also
requested through typed events. The isolation boundary is enforced by a test
(`test/script/test_script_isolation.cpp`).

- **`ScriptEngine`** (`src/script/ScriptEngine.hpp`) owns the interpreter. Its
  public header is Python-free (PIMPL), so the rest of the codebase never sees a
  pybind11 or CPython type.
- **`ScriptContext`** (`src/script/ScriptContext.hpp`) is the read-only document
  view: borrowed `const Scene*`, `const RenderConfig*` and
  `const IResourceLookup*` pointers. The active camera and the selection are read
  live from the scene, so neither is snapshotted here; names resolve through the
  resource pool. `Editor::UpdateScriptContext()` fills it per run; the engine
  publishes it for that run and clears it afterwards.
- **`ScriptView`** (`src/script/ScriptView.hpp`) is the engine-owned view
  injected into every collection and proxy when it is constructed. It is a plain
  pair of pointers with no accessors; each proxy resolves its own object through
  `view->ctx` on every access. The view's address is stable for the interpreter's
  lifetime, so a proxy can outlive its run without dangling.
- **Bindings** (`src/script/bindings/`) register the embedded `neurus` module
  once.

`Application` owns the engine and is the only place Python is started, wired
through the Script Console panel and the Tools menu.

## The `neurus` module

The module is split by subject, not by layer:

- `neurus.data` - the resource pool, independent of scene membership:
  - `neurus.data.objects` - every pooled `ObjectID`, iterable and keyed by UID
    only (a name spans several object types, so a string key is ambiguous). Data
    resources (`MeshData`, `ImageData`, `Shader`) are not objects and are not
    listed. Iteration and `len()` load every deferred record they visit; a
    record that fails to load is dropped.
  - `neurus.data.cameras`, `.lights`, `.meshes`, `.environments` - the whole
    resource pool filtered to one type, keyed by UID or registered name; a name
    lookup returns the typed proxy. Iteration and `len()` likewise load the
    deferred records they visit.
  - `neurus.data.scene` - the **same module object** as `neurus.scene`, not a
    second proxy, so `neurus.data.scene.meshes` reads naturally.
- `neurus.scene` - the scene currently being edited:
  - `.meshes`, `.cameras`, `.lights`, `.environments` - the same typed proxies
    restricted to objects the scene uses; a pooled object detached from the
    scene (undo history) is not listed.
  - `.objects` - every object the scene uses, keyed by UID only.
  - `.active_camera()` - the active camera proxy, or `None` when none is active.
  - `.selection()` - the selected objects as a list of `Object` proxies.
  - `.import_mesh(path, name="")`, `.add_camera(name="")` and
    `.duplicate(object, name="")` create scene content and return typed proxies,
    through typed editor events rather than a call into the Editor.
  - `.select(objects, additive=False)`, `.clear_selection()` and
    `.delete(objects)` edit selection and scene membership.
- `neurus.render.config` - the render settings (`gamma`, `pipeline`, ...).
- `neurus.render.graph` - the active scene graph. Its `uid` is `None` while the project uses the built-in topology. `create()` creates a pooled copy on first use and returns the active graph on subsequent calls.

```python
import neurus
for o in neurus.data.objects:
    print(o.name, o.transform.position)

ground = neurus.data.meshes["Ground"]
print(ground.name, ground.position, ground.rotation, ground.scale)
print("in scene:", len(neurus.scene.meshes))
print("active:", neurus.scene.active_camera())
print("selected:", [o.name for o in neurus.scene.selection()])
print("gamma", neurus.render.config.gamma)
```

### Editing the render graph

Read the effective graph through `neurus.render.graph`. Its `nodes` dictionary maps graph-local names to pass or data nodes. `node.uid` is the persistent node-definition UID for an editable graph; an unmaterialized built-in graph uses local snapshot node identities, not pooled definitions. `node.category` is `"pass"` or `"data"`; `node.kind` identifies the concrete kind, such as `GeometryPass` or `Camera`. `edges` lists connections between nodes. The `color`, `depth` and `object_id` entries in `outputs` are scene destinations. Read `socket.source` to find the connected producer and `graph.validate()` for diagnostics with `node`, `port` and `message` fields. Reading a built-in graph leaves its graph UID unset.

Create the editable graph once, then select a different producer for the scene color. The existing FXAA node and its input wire stay available for later use.

```python
import neurus

g = neurus.render.graph.create()
compose = g.nodes["compose"]
g.connect(compose.outputs["outputComposed"], g.outputs["color"])
```

To enable FXAA again, connect `g.nodes["fxaa"].outputs["outputFXAA"]` to `g.outputs["color"]`. A connection replaces any previous producer. Use `disconnect(destination)` to clear a connection. Use `add(kind, id="...")`, `rename(old, new)` and `remove(id)` to change nodes. Pooled node handles resolve by UID, so a rename keeps their identity; look up the new dictionary key after renaming. Removed nodes and handles from a previous project are stale, and cannot mutate a replacement document. Reacquire sockets when their declarations change.

A pass node's `shader` is `None` while it uses the built-in recipe. `create_shader()` copies the recipe's primary shader into the project pool, assigns it and returns the pooled shader. Calling it again returns the assigned shader. Assign another compatible pooled shader to share edits across nodes, or assign `None` to restore the built-in. Data nodes always report `shader is None` and reject shader assignment or creation. For example, this script tints geometry red while preserving the background.

```python
import neurus

compose = neurus.render.graph.create().nodes["compose"]
shader = compose.create_shader()
shader.compute.code = shader.compute.code.replace(
    "vec4(composed, 1.)", "vec4(composed * vec3(1.0, 0.05, 0.05), 1.0)"
)
shader.compute.compile()
```

Assigning stage `code` updates the CPU source and graph sockets immediately when
the source parses, while retaining the last compiled artifact. Call
`shader.compute.compile()` explicitly after editing code. A definite GLSL syntax
error raises `RuntimeError` at assignment without changing the source or sockets.
Constructs the editor parser cannot recognize are left for compilation. Incomplete
text entered in the editor remains editable. Assigning `parsed`
requests structure compilation as part of the current script group. A compatible
shader port rename carries connected wires, output tags and scene endpoints with
it. To edit an output's allocation tag, read `tag = socket.tag`, change a field
such as `tag.extent` using a `neurus.render.GraphExtent` value, then assign
`socket.tag = tag`.

An active custom node can acquire a new input in one script: assign its source,
connect the new socket in `node.inputs`, compile the stage, then call
`diagnostics = graph.publish()`. The returned list contains `node`, `port`, and
`message` fields; an empty list means the compiled document is ready for
publication when the script completes successfully. A rejected publication keeps
the editable source and sockets and the last working GPU graph. Publication never
sends an intermediate graph while the script is still running. Script groups
with topology or compilation changes still require a valid final graph; source
drafts alone may remain incomplete. `graph.validate()` remains available for
inspection without requesting publication.

Related graph and pass-shader writes in a script share one undo entry. A script can add a pass and wire its sockets in any order that produces a valid final graph. A script exception, invalid shader or invalid final graph discards topology and compilation transactions. Ordinary source drafts remain editable with matching sockets and the previous bytecode, including text written after an intermediate compile. Undo and redo restore the retained edits together.

Add a custom compute node with `CustomComputePass`. It starts with an identity
shader recipe and no pooled shader asset:

```python
g = neurus.render.graph.create()
effect = g.add("CustomComputePass", id="custom")
g.connect(g.nodes["fxaa"].outputs["outputFXAA"], effect.inputs["inputImage"])
g.connect(effect.outputs["outputImage"], g.outputs["color"])
assert effect.shader is None

# Create the editable shader only when needed.
shader = effect.create_shader()
```

Custom compute shaders may declare set-0 `sampler2D` inputs and `writeonly
image2D` outputs in `rgba16f` or `rgba8`, at render extent with one layer. Their
optional `CameraUBO` input must be connected to a Camera node's `camera` output
before publication, for example
`g.connect(g.nodes["camera"].outputs["camera"], effect.inputs["camera"])`.
The input name follows the uniform block instance name. Their
ports follow their own shader declarations, and their dispatch follows the
compiled local size (`local_size_z = 1`). See
[custom compute nodes](../render/render-graph.md#custom-compute-nodes) for the
resource and validation contract.

To run a neural pass, add `NeuralPass`; it starts with an identity Python pass
(`image` -> `outputImage`, `rgba16f`/`float16`) and its compiled identity
manifest. A neural node's graph sockets come from the `NeuralManifest` stored
with its pooled `NeuralShader`, not from any fixed port name or Python source
parsing. `shader.code` edits the Python draft; `shader.compile()` instantiates
`NeuralPass` in Python through `runtime.describe`, extracts and validates its
ordered declarations, updates the node's sockets, and publishes the compiled
source plus manifest. Undo/redo restores both and reconciles sockets. A failed
compile keeps the previous compiled source, manifest and sockets; publication
with uncompiled edits or a changed or missing compiled manifest is rejected,
and a connected obsolete socket stays as a diagnostic until it is rewired or
disconnected. A `NeuralPass` node is created with its compiled identity neural
shader already assigned; reassigning `shader` requires another compiled
`NeuralShader` (a shaderless neural node cannot use `create_shader()`).
Its `Pass` inherits `torch.nn.Module`, and the Shader Editor shows only Python
code for this node.

Declare ports in `Pass.__init__`:

- `def_input(name, *, shape, dtype=None, format=None, usage=None)` declares a
  required image input. `format` is one of `rgba16f`, `rgba8unorm`,
  `rgba8srgb`, `r8unorm`, `r32uint`, `r32sfloat`, `d32sfloat`; without one it
  is inferred only when unambiguous (`float16` 4-channel -> `rgba16f`, `uint8`
  4-channel -> `rgba8unorm`, `uint8` 1-channel -> `r8unorm`, `uint32`
  1-channel -> `r32uint`, `float32` 1-channel -> `r32sfloat`). Shapes are
  symbolic with the format's channel count (`(H, W, 4)` or `(H, W, 1)`), and
  symbols must agree across ports. `dtype` is the model-facing dtype, defaults
  to the format's storage dtype, and may be any standard dense Torch dtype
  independent of storage; conversion happens only when the dtypes differ.
  `usage` defaults from the format (`storage_sampled`, `color_sampled` for
  `rgba8srgb`, `depth_sampled` for `d32sfloat`) and must be compatible.
- `def_output(name, *, shape=None, dtype=None, like=None, format=None, usage=None)`
  declares an image output; outputs cannot be buffers or cameras. `like=`
  copies an input's full spec, format and usage and cannot be combined with
  other spec arguments.
- `def_camera(name="camera")` declares a required `CameraUBO` input. The name
  is any valid identifier and multiple cameras are allowed; `forward` receives
  `Camera(nn.Module)` with row-major float32 4x4 `view_proj` and `view`
  buffers matching the shared `CameraUBO`. C++ copies the active frame camera
  matrices from `CameraGPU::GetData()` into a CPU float32 DLPack producer
  shaped `(2, 4, 4)` per camera input; the runtime always moves it with
  `.to(device)` and builds `Camera` from transposed views. Connect each camera
  input from a Camera data node's `camera` output:
  `g.connect(g.nodes["camera"].outputs["camera"], neural.inputs["camera"])`.
- `def_buffer_input(name, *, type="StorageBuffer", shape, dtype)` declares a
  required read-only `StorageBuffer` or `UniformBuffer` input. `dtype` is the
  actual tensor layout dtype and must be bridge-supported (`float16`, `float32`,
  `float64`, `bfloat16`, `int32`, `int64`, `uint8`, `uint32`, `bool`); buffer
  inputs are copied into Bridge transport buffers and passed with no dtype
  conversion.
  Connect it from a data-node output of the same type, for example
  `g.connect(g.nodes["lighting_data"].outputs["pointLights"], neural.inputs["points"])`.
  The shape resolves from the logical buffer byte size at execution: static
  dimensions are checked and one dynamic symbol is inferred (for lights,
  `("N", 12)` float32 matches 48-byte point/sun structs and `("N", 16)` matches
  64-byte spot/area structs). Zero logical bytes (no lights) reject the input.

Image, camera and buffer inputs share one name namespace; outputs have a
separate namespace, so an input and an output may share a name. Port names must
be valid identifiers and cannot be `outputs` or `output_storage_dtypes`, which
are reserved for executor arguments. An image input
needs a pass-produced render-sized single-layer image with matching format and
compatible usage; a `CameraUBO` input only accepts a Camera node's `camera`
output; a buffer input only accepts a data-node output of the same type.
Unconnected declared inputs block publication of an active node. Outputs carry
manifest tags and may fan out; unconnected declared outputs are still allocated
and computed when the node is active. See
[Neural pass](../render/render-graph.md#neural-pass) for the manifest,
reconciliation and edge rules.

Install the optional runtime packages into Neurus's managed `lib/.venv` before
running a neural graph:

```powershell
uv pip install --python lib/.venv/Scripts/python.exe torch
uv pip install --python lib/.venv/Scripts/python.exe -e lib/src/Neurus-Bridge
```

Use the platform's `lib/.venv/bin/python` path on macOS or Linux. The CPU
backend does not require a CUDA build of PyTorch.

A multi-port graph with two named image inputs, a named camera, a
LightingData StorageBuffer input and two named image outputs (one wired to
scene color, the extra output unconnected):

```python
g = neurus.render.graph.create()
neural = g.add("NeuralPass", id="neural")
shader = neural.shader
shader.code = '''from neurus.render.neural import Pass
import torch

class NeuralPass(Pass):
    def __init__(self):
        super().__init__()
        self.def_input("base", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")
        self.def_input("aux", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")
        self.def_camera("camera")
        self.def_buffer_input("points", type="StorageBuffer", shape=("N", 12), dtype=torch.float32)
        self.def_output("outputImage", like="base")
        self.def_output("residual", like="base")
        self.nn = torch.nn.Sequential(
            torch.nn.Linear(4, 8), torch.nn.ReLU(), torch.nn.Linear(8, 4)
        )

    def forward(self, base, aux, camera, points):
        mixed = (
            base * 0.5
            + aux * 0.2
            + points[:, 3].mean() * 0.01
            + camera.view_proj[0, 1] * 0.05
        )
        output = torch.cat((mixed[..., :3], base[..., 3:]), dim=-1)
        return {
            "outputImage": output.contiguous(),
            "residual": self.nn(mixed).contiguous(),
        }
'''
shader.compile()
g.connect(g.nodes["fxaa"].outputs["outputFXAA"], neural.inputs["base"])
g.connect(g.nodes["geometry"].outputs["gPosition"], neural.inputs["aux"])
g.connect(g.nodes["camera"].outputs["camera"], neural.inputs["camera"])
g.connect(g.nodes["lighting_data"].outputs["pointLights"], neural.inputs["points"])
g.connect(neural.outputs["outputImage"], g.outputs["color"])
diagnostics = g.publish()
assert not diagnostics, diagnostics
```

`shader.compile()` extracts declarations through `ApplicationCore`'s
`NeuralManifestExtractor`, which calls `neurus.render.neural.runtime.describe`
via `PythonRuntime::Call`; Editor and Shader never parse Python source or ASTs.
`runtime.describe` runs the source in isolation, requires a `NeuralPass`
subclass of `Pass`, instantiates it and serializes the ordered declarations as
JSON without calling `forward`.

`NeuralExecutor` (a separate component consuming the Script layer's generic
`PythonRuntime` contract) dispatches neural passes. DeferredRenderer resolves
the preference eagerly when an Editor render request, executor install or
backend control arrives, and passes the resolved selection into the graph.
`NeuralPassExecutor` exposes `resolveBackend`, `isAvailable`, `run`,
`synchronize` and `synchronizePrevious` callbacks. For each
`NeuralPassRequest` (compiled source, ordered `Image`/`Camera`/`Buffer` inputs
with Bridge transport-buffer views, `TensorSpec`, model dtype and camera
snapshot, ordered image outputs, selection/preference/deviceUUID),
`NeuralExecutor` imports the views through C++ `ImportExternalMemory` (Bridge
import validates kind, backend and size), builds the port-layout JSON, and
calls `neurus.render.neural.runtime.run` via
`PythonRuntime::CallWithDLPack` with four strings (source, backend,
device_index, port_layout_json) and ordered DLPack producers (inputs in
manifest order, then outputs). The runtime wraps producers with
`torch.from_dlpack`, converts image inputs only when the storage dtype differs
from the model dtype, leaves buffer inputs in their storage layout without
dtype conversion, always moves camera producers to the target device,
validates outputs, and calls `PassExecutor.execute_into`, converting outputs
only when the result dtype differs from the target storage dtype. C++ keeps
every import lease and managed tensor alive through `bridge::Synchronize` on
success or failure and owns synchronization before Vulkan reuses buffers.
`std::invalid_argument` is preserved for malformed requests and invalid
imports. The runtime never sees raw OS handles or selects backends. Any
inference, import, validation or write-back failure logs, cancels the frame
and rethrows on both CPU and CUDA; there is no CPU pass-through fallback.

Every image and SSBO port is copied through Bridge-owned transport buffers;
there is no zero-copy SSBO or image path. Bridge chooses the path internally
from the backend selection: CPU uses mapped coherent host-visible transfer
buffers (`HostPointer`), while CUDA uses dedicated device-local exportable
transfer buffers (`OpaqueHandle`) requiring Vulkan external-memory and
transfer-buffer export support. Renderer lighting SSBOs stay normal
device-local buffers, and the graph declares `TransferRead` on a normal source
buffer before Bridge copies it. `RenderCache` owns the Bridge
`ExternalBufferPool` and exposes `SupportsNeuralBackend`,
`AcquireNeuralBuffer` and `ClearNeuralBuffers`; matching entries are reused and
replaced entries are retained until clear. Switching the resolved backend
drains in-flight frames, synchronizes the evicted/previous selection while the
old pool is live, replaces the selection and clears the neural pool; the
previous selection and pool are retained if synchronization fails. A scene
extent resize drains frames and synchronizes the current selection, then clears
the neural pool and screen-space resources; if synchronization fails, the
neural pool is retained while screen-space resources still clean. The graph
owns image transitions
and normal-resource barriers (`NeuralRead`/`NeuralWrite`), Bridge owns
internal-buffer barriers and copies, and `NeuralPass` owns no GPU allocations
and no descriptor bindings for its ports. See
[Neural pass](../render/render-graph.md#neural-pass) for execution,
synchronization and backend-switch detail. A graph may contain multiple neural
nodes with independent connections.

Model implementations must not retain the input or output tensors passed to
`forward`: their transport-buffer leases are released when `execute_into`
returns. Neural passes cannot emit buffer outputs, both image and buffer ports
use copy-based Bridge transport (no zero-copy import), and data-node sampler
textures (IBL cubemaps, LTC tables) are not neural inputs yet. Metal has no GPU
sharing backend yet and uses CPU host mapping; external timeline semaphore
waits and signals are future work.

Preferences -> Neural can force CPU or select CUDA; Automatic uses CUDA when
available and otherwise uses CPU. The selector enables CUDA when
`Neural().IsAvailable(CUDA, uuid)` finds a matching device; a selected CUDA
preference whose Vulkan device lacks required transfer export is rejected by
the renderer through `SupportsNeuralBackend` and falls back to CPU.

`Pass`, `Camera`, `TensorSpec`, `PassExecutor`, and the runtime helpers
(`describe`, `run`) live in Neurus's `res/python/neurus/render/neural/`.
Neurus-Bridge supplies stateless backend selection, the native DLPack storage
connector, and the Vulkan transport-buffer allocation/export/copy/pool API plus
CPU/CUDA import API. The
`neural-python` CI job runs the pass contract tests in
`test/script/test_neural_pass.py` with CPU PyTorch. Runnable samples are
`samples/neural/render_graph_mlp.py` (multi-port graph with camera and SSBO
inputs) and `samples/neural/cpu_pass.py` (direct `PassExecutor` parity with
multiple inputs/outputs, camera and SSBO).

`active_camera` and `selection` are **functions**, not properties: each call
reads the live scene, so a value can never be captured and go stale.

`Mesh`, `Light`, `Camera` and `Environment` proxies derive from both
`neurus.data.Object` (`uid`, `name`, `type`, `visible`, `transform`) and
`neurus.data.Transform3D` (`position`, `rotation`, `scale`), so a typed lookup
exposes both facets. A camera overrides `position`/`rotation` because its
transform is a look-at pose, and the environment's `rotation` is its
environment-map angle.

Camera inspection exposes `target` (world-space look-at point), `up` (the
camera's orthonormal up direction in world space), `view`, `projection` and
`aspect` as read-only properties. `up` is derived from the view matrix; the
look-at construction uses world `+Z` as its reference up. `rotation` is stored
Euler data and does not describe the look-at orientation. `fov` is the vertical
field of view in degrees. `aspect` is the camera's current width divided by
height; the active camera follows viewport resize.

`view` and `projection` are tuples of four **rows**, each a tuple of four
numbers. Multiply them by column vectors, in the order `projection * view *
world_position`. These are the camera's live rendering matrices, including
the projection's Vulkan Y flip. After dividing clip XYZ by clip W, top-left
image UV is `(0.5 * ndc.x + 0.5, 0.5 * ndc.y + 0.5)`; do not flip Y again.

```python
camera = neurus.scene.active_camera()
def transform(rows, value):
    return tuple(sum(row[i] * value[i] for i in range(4)) for row in rows)
clip = transform(camera.projection, transform(camera.view, (1.0, 2.0, 0.0, 1.0)))
if clip[3] > 0:
    uv = tuple(0.5 * clip[i] / clip[3] + 0.5 for i in range(2))
```

Meshes expose read-only `mesh_path` (the stored source OBJ path, or `""` for
procedural/missing geometry) and `bounds`. `bounds` is a world-space AABB as
`((min_x, min_y, min_z), (max_x, max_y, max_z))`, or `None` for empty geometry.
It is computed from the mesh vertices and current model transform, including
rotation and negative/nonuniform scale, so placement scripts need not reparse
OBJ files. Asset origins and dimensions are preserved on import; see
[OBJ coordinates](../core/coordinate-system.md#obj-files).

Every property is resolved live on access; nothing is cached. The engine
publishes a document only for the duration of a run. The pool-wide collections
need only the resource pool (no scene): they are empty, and a lookup returns
`None`, when the run has no resource lookup. The scene collections need only the
scene: they are non-empty when the scene has objects even if the run has no
resource lookup, and their proxies raise rather than resolving. A pool name
lookup returns `None` when the name is absent or belongs to another object type;
a scene name lookup additionally returns `None` when the name is unknown to the
pool or the object is pooled but not part of the scene.

Names come from the resource registry, not the scene: uniqueness is per concrete
object type, and a collision is suffixed (`.001`, `.002`, ...), so the name keys
are stable. See [Resource names](../core/uid-and-resources.md#resource-names).
The editor's pooled viewport camera is registered as `ViewportCamera`, so it
appears in `neurus.data.cameras` but not in `neurus.scene.cameras`.

`__getitem__` and `__contains__` agree on every collection: a UID or name that a
lookup resolves is also what `in` reports, and `objects` is UID-only in both.

## Writes

Setters write the live object. A setter resolves its target through the run's
resource pool, builds the exact typed editor event for the property, and emits it
through `ScriptDispatch::Emit`, the single funnel into the editor's synchronous
dispatch:

```mermaid
flowchart TD
    setter["mesh.position = (2, 2, 2)"] --> resolve["resolve the UID<br/>raises if gone"]
    resolve --> event["editor::intent::SetPosition(objectUid, posX, posY, posZ)"]
    event --> emit["IEventQueue::Emit"]
    emit --> handler["ObjectController::OnSetPosition"]
    handler --> mutate["mutates the object's Transform3D"]
    handler --> operation["submits one SetPositionOp to the OperationManager"]
    handler --> notify["emits editor::event::SceneModified + RenderReset,<br/>plus editor::event::LightingInvalidated"]
```

Dispatch is synchronous and depth-first, so every handler has run before the
setter returns: a write is visible on the very next Python statement, and a loop
can read back each value it assigns.

```python
mesh = neurus.data.meshes["Ground"]
mesh.position = (1, 2, 3)
print(mesh.position)            # (1.0, 2.0, 3.0) - already applied
```

Names, visibility, deletion and selection are writable too, each through the
same typed-event path:

```python
mesh.name = "Ground A"          # rename, one undo entry
mesh.viewport_visible = False
mesh.render_visible = True
mesh.delete()                   # remove from the scene, one undo entry

neurus.scene.select(mesh)
neurus.scene.select([mesh], additive=True)
neurus.scene.clear_selection()
neurus.scene.delete([mesh, other])
```

`visible` sets both flags at once; `viewport_visible` and `render_visible` set
them independently. Deletion removes scene membership only: the pooled object
stays alive for undo, and a later write through a stale proxy raises.

`select` reuses the live click event rather than a separate set-write event: the
first UID replaces the selection, every later one adds with Shift, and the last
UID becomes active - the same set a click gesture builds. `clear_selection()`
emits the same event with UID 0 (a background click). Each event records its own
selection entry, and the run's script scope folds them into one undo step.

### Creating content

`neurus.scene` creates meshes and cameras through the same editor path as the
CLI and the panels. It does so with typed editor events, not a call into the
Editor: the binding emits `editor::intent::ImportMesh` / `editor::intent::AddCamera` /
`editor::intent::DuplicateObject` with a borrowed result slot, the Editor (which owns
the resource pool) creates the object and fills the slot during the synchronous
dispatch, and the binding returns the typed proxy:

```python
import neurus

mesh = neurus.scene.import_mesh("res/obj/plane.obj", "Ground")
camera = neurus.scene.add_camera("Shot Camera")
copy = neurus.scene.duplicate(mesh, "Ground Copy")

camera.position = (0, -8, 3)
camera.is_active = True
```

A missing or geometry-less mesh file raises `RuntimeError` instead of adding an
empty object. `duplicate` accepts meshes, cameras and lights, preserving a
light's type, transform, visibility and lighting properties. Create new lights
through the CLI's `object add` or the Add menu.
`import_mesh`, `add_camera` and `duplicate` land as one undo entry per script run.

### Application-level operations stay out of Python

Project save and snapshot capture are application-layer operations, not
document mutations, so the module does not expose them. Scripts do not reach the
Application at all: there is no `neurus.project`, no `neurus.snapshot`, and no
application host behind the run. Undo, redo, history inspection, save, open and
snapshot stay application-level operations; use the CLI or the UI for those.

Writability is a property of the resource pool, not of scene membership: a pooled
object that is not in the scene - an object held by undo history, or the pooled
viewport camera - is writable too, as long as a setter names it. A target that
has left the pool keeps its Python proxy, but the next write raises
`RuntimeError`, because the setter resolves the UID before it emits:

```python
mesh = neurus.data.meshes["Ground"]
# ... the object is removed from the pool
mesh.position = (0, 0, 0)       # RuntimeError: ... refers to a missing object
```

`Camera.is_active` is the exception: it names no object, it chooses which scene
camera the viewport looks through, so there is no target to resolve - and the
`SceneController` keeps refusing a camera the scene does not use.

`neurus.ReadOnlyError` no longer exists: there is no read-only mode left to
report, and an engine with no editor attached raises `RuntimeError` instead of
dropping the write silently.

### One undo step per run

A scripted write is recorded like a panel edit, so scripted changes undo and redo
like any other action. `ScriptEngineImpl::RunSource` brackets each run with
`editor::event::ScriptRunStarted` and `editor::event::ScriptRunFinished`; `ScriptController` forwards both to
the operation sink's `BeginScriptScope()` / `EndScriptScope()`, and
`OperationManager` implements them by buffering every operation the run records
and committing the buffer as one `ScriptRunOp`. The run supplies that entry's
History label: a console run shows "Run Script", a file run shows "Run <file>.py".
One `Ctrl+Z` therefore removes the whole run, not its last statement. A run that
raises still closes its scope, so the writes before the error stay as one entry; a
run that changed nothing records no entry at all. See
[Operations](../editor/operations.md#one-undo-step-per-script-run).

Scripts run on the GUI thread inside the frame loop, before `Editor::Edit()`, and
`RunSource` holds the GIL for the whole run. Controller work and the GPU uploads
a write triggers therefore execute under the GIL as well: the model is
single-threaded, and a script's cost is frame time like any other editor work.

## Shaders

`mesh.shader` is a stable slot, and the Python binding unit is a `ShaderUnit`
view into a pooled `ShaderData`:

```python
import neurus

mesh = neurus.scene.meshes["Ground"]

# Main form: import the stage you care about, then create the mesh shader.
frag = neurus.shader.load_shader("res/shaders/render/gbuffer.frag.glsl")
mesh.shader.create(fragment=frag)       # vertex comes from the default G-buffer vertex

# A source path is the same shader content, imported inline.
mesh.shader.create(fragment="res/shaders/render/gbuffer.frag.glsl")

# Both sides explicitly, or the default pair.
mesh.shader.create("res/shaders/render/gbuffer.vert.glsl",
                   "res/shaders/render/gbuffer.frag.glsl")
mesh.shader.create()                    # default G-buffer pair

frag.code = open("my.frag.glsl").read() # edit before creating from it
frag.compile()
mesh.shader.create(fragment=frag)

neurus.shader.load_shader("res/shaders/render/gbuffer.frag.glsl", name="MyFrag")
mesh.shader.create(fragment=neurus.data.shaders["MyFrag"])

frag = mesh.shader.fragment
frag.code = frag.code                                     # unchanged: no op recorded
ir = frag.parsed                                          # ShaderStruct copy
ir.functions.append(neurus.shader.Function(name="helper", return_type="float",
                                           body="return 1.0;"))
frag.parsed = ir                                          # one undo op
frag.compile(by="struct")                             # regenerate + compile
mesh.shader.remove()
```

- `mesh.shader` exposes `.attached`, `.create(...)`, `.remove()`, `.vertex`
  and `.fragment`.
- `create()` forms: no argument (default pair), one path (stage inferred from
  the extension), two positional `(vertex, fragment)`, or `vertex=` /
  `fragment=`. Each side is a path or a pooled `Shader`; a pooled shader
  contributes its matching stage. A `.comp.glsl` source cannot attach to a mesh.
- A side given as a path is shorthand for `load_shader(path)` followed by
  `create(...=<pooled>)`: the produced shader has the same stage content either
  way, but the path form does not leave the imported shader in the pool.
- A side `create()` does not name uses the default G-buffer source for that
  stage (`neurus.shader.DEFAULT_VERTEX` / `DEFAULT_FRAGMENT`).
- `load_shader` pools a `RenderShader` (`.vert.glsl` / `.frag.glsl`) or a `ComputeShader`
  (`.comp.glsl`). A `.frag.glsl` load uses the default G-buffer vertex; a `.vert.glsl` load
  uses the default fragment. The default name is the path as given.
- `neurus.data.shaders` lists pooled shaders by UID or registered name. Iteration
  and `len()` load every deferred shader they visit. Invalid file-backed shaders
  fail their usability check; inline compute shaders retain editable source and
  structure even when compilation fails, so an assigned custom pass can be repaired.
- A `ShaderUnit` exposes `.stage`, `.code`, `.parsed` and
  `.compile(by="code")`. `by="code"` parses the text into the IR before
  compiling; `by="struct"` regenerates GLSL from the IR. `.parsed` returns a
  copy; assign it back to write the whole IR. No version or SPIR-V is exposed.
- Explicit and end-of-run compilation errors include the compiler message and the
  Python `file:line` of edits to that shader stage in the current run. Replacing
  `.code` supersedes earlier locations. Retrying in another run does not reuse
  the original script's location.
- A pooled shader is copied stage-by-stage at `create`; editing the source
  later does not change a mesh shader that was already created from it.
- All writes go through typed events, so a script run is one undo entry.
  Creation/replacement is one `ShaderReplaceOp`; compile is non-undoable.
- A compatible pooled compute shader can be assigned to a compute pass through its `shader` property.
- Shader code, IR and pooled names survive project save/reload.

## Environment

The interpreter is the **base** CPython that the managed environment is built on,
embedded with an isolated `PyConfig` pinned to that base prefix. The virtual
environment under `lib/.venv` (a `uv` environment owned by the `Neurus-Lib`
submodule) is attached at runtime so its site-packages are importable; that is
how a heavier package such as PyTorch is added. Preload it so its first import
does not land inside a frame.

- Provision the environment with `make update`.
- Override the environment path at configure time with
  `-DNEURUS_PYTHON_ENV=<path>` (the value is baked into the generated
  `neurus_python_config.hpp`).
- If the environment is missing, the interpreter still starts isolated against
  its base install.

## Imports, warm starts and hot reload

A heavy package such as PyTorch pays its first import while it runs, and that
cost lands inside a frame: the viewport stalls until the import returns. Startup
preload and hot reload remove that stall and make edited project modules
iterable without restarting the application.

### Startup preload

The Application preloads packages after the interpreter is ready and **before
the first frame**, so the cost is paid once at launch instead of on the first
script that needs the package. The list comes from exactly one source, in this
precedence:

1. `--preload NAME` on the application, repeatable and comma-separated.
2. `script.preload` in `~/.neurus/preferences.json` (a JSON array of names).
3. `NEURUS_SCRIPT_PRELOAD`, comma- or semicolon-separated.

**File -> Preferences -> Script Preload** edits the persisted list. A change is
saved immediately and applies on the next launch. `neurus open --preload NAME`
forwards the values to the spawned application as repeated `--preload`
arguments, so a background session starts warm as well.

Each result is logged and appended to the Script Console:

```text
preload json: 0.012s (loaded)
preload torch: 0.000s (cached)
preload missing_pkg failed: Traceback (most recent call last): ...
```

A failure is reported and never aborts startup: the editor opens with the
packages it could import.

`script info` reports the resident modules as `modules` (`name`, `origin`,
`seconds`, `project`, `cached`) plus `module_count` and `modules_truncated`.
The list is bounded - 200 entries in the command reply, 500 in the engine - so a
long session cannot inflate the reply.

### Import recording

The engine installs a private `sys.meta_path` finder when the interpreter
starts. It delegates to the other finders and wraps each module's loader in a
timing loader, recording the module name, its origin (`spec.origin` or
`__file__`), the wall-clock import time and the source mtime (`st_mtime_ns`).
The helper namespace is a dict held by the engine, not a module in `sys.modules`,
so user code cannot import or patch it.

A spec whose loader has no `exec_module` (a namespace package) is recorded with
zero seconds. Nested imports are recorded too, in load order.

### Hot reload

Reload roots are the directories whose modules may be re-executed:

- The project directory (parent of the open project file), or the process
  current directory when no project is open. This is set at startup and again
  after New/Open.
- For `RunFile` and `neurus script run --file`, the script's own directory for
  that run.

A run first walks the recorded modules in load order. A module is reloaded with
`importlib.reload` only when its origin is under a root, its file exists, and
its current `st_mtime_ns` is newer than the recorded value. Third-party modules
and the standard library are never reloaded, even when their files change. A
module whose mtime is unchanged is not reloaded, so a second run of unchanged
code does not re-execute its top-level code.

A successful reload is announced on the console and the run that triggered it
continues:

```text
reloaded module mymod in 0.004s
```

A failed reload names the module, is logged as an error and appended to the
console, and the new source is not executed: a broken module never runs a
half-stale mix of old and new code. Reloading happens inside the run's script
scope, so top-level writes it makes fold into the same undo step as the run.

### CLI timeout

`neurus script ...` defaults `--timeout` to 300 seconds, absorbing a first cold
import of a heavy package. Preload is the primary fix; the longer default is a
safety margin. An explicit `--timeout` always wins, and other command families
keep their own default (10 seconds).

## Running a script

Two surfaces drive the engine:

- **Script Console** (bottom dock) - paste a snippet and press `Ctrl+Enter`, or
  use **Run File...**.
- **Tools -> Run Script** - pick a `.py` file; the console dock is raised.

Output (`print`, tracebacks) appears in the console. Errors also reach the Log
panel as `NEURUS_ERR`, and never crash the host.

The console refreshes its text only when the output buffer changes, including
when it becomes empty, preserving selection and scroll position while idle.
**Clear** hides the currently displayed history without deleting the engine's
buffer; later output remains visible. Observing an engine buffer reset also resets
the panel's hidden-history cutoff.

`stdout` is normal output; `stderr` is diagnostic output and does not by itself
fail a run. A Python exception is different: the engine records it as an error
and the CLI reports `SCRIPT_ERROR`. The engine's checked run API lets the CLI
make that distinction, so a script that only logs to `stderr` still exits
successfully.

The CLI also exposes the same engine as a document driver:

```text
neurus script run --code "print('hello')"
neurus script run -f script.py
neurus script eval "1 + 2"
neurus script info
neurus script console --tail 20
neurus script clear
```

`script eval` is expression-only; use `script run` for assignments, imports and
multi-line statements.

## Installed plugin callables

Installed plugin scripts appear under Edit -> Scripts and call a declared
`function(ctx)`. Plugin CLI commands call `function(ctx, argv)`, where `argv`
is a list of exact tokens after `--`. `ctx` is a dictionary containing
`namespace`, `version`, `resource_root`, `project_root`, `source` and merged
`config`. Plugin code imports under `neurus_plugins.<namespace>`, with relative
imports supported. It runs through the same capture, policy and one-entry undo
scope as ordinary scripts. Return `None` or a JSON-compatible value. See
[plugin installation and templates](plugins.md) for the manifest and package
contract.

## Execution policy and the sandbox

The host owns exactly one sandbox policy. The two execution paths are:

- **UI runs are trusted** - the Script Console and Tools -> Run Script execute
  the user's own source with no restriction. There is no sandbox toggle in the
  Script Console, because the sandbox exists to contain untrusted source, not to
  restrict the person editing the project.
- **External runs are sandboxed** - every `neurus script run` / `script eval`
  command from the CLI, and any future agent entry point, executes under the
  host policy. The CLI cannot choose trusted mode and cannot override a policy
  field.

The policy is persisted in `~/.neurus/preferences.json` and edited in
**File -> Preferences -> Script Sandbox**:

| Field | Meaning |
|-------|---------|
| Read roots | Semicolon-separated directories the run may read. Empty uses the project directory. |
| Write roots | Semicolon-separated directories the run may write. Empty uses the project directory. |
| Blocked modules | Semicolon-separated module names the run may not import. |
| Allow network | Whether a sandboxed run may open sockets. |
| Allow subprocess | Whether a sandboxed run may create processes. |
| Allow ctypes | Whether a sandboxed run may use `ctypes`. |
| Time limit (s) | Wall-clock limit; `0` means unlimited. |
| Memory limit (MB) | Address-space limit; `0` means unlimited. |

`ScriptPolicy` (`src/script/ScriptPolicy.hpp`) is the Python-free value that
describes one run. `Preferences::MakeScriptPolicy(projectRoot)` builds the
external-run policy from the persisted fields; an empty root list falls back to
the project directory. `ScriptPolicy::Trusted()` is the UI-run default. A policy
is copied per run: the caller keeps ownership of what it passed.

`script info` reports the effective host policy in its `sandbox` object. It is
the same policy every external command uses, not a record of the last run.

### Enforcement points

The sandbox installs one `sys.addaudithook` hook plus an import gate in a
private dict at engine initialization. It never enters `sys.modules`.

- `open` (path, mode, flags): integer descriptors pass; reads must resolve under
  a read root, writes under a write root. `os.listdir`, `os.scandir` and
  `os.chdir` are read checks; `os.mkdir`, `os.rmdir`, `os.remove`,
  `os.chmod`, `os.chown`, `os.utime` and `os.truncate` are write checks.
  `os.rename`, `os.replace`, `os.link` and `os.symlink` check both arguments.
- Path matching uses `os.path.realpath` + `os.path.normcase` +
  `os.path.commonpath`. Another drive, a relative path with a `dir_fd`, or a
  path that cannot be normalized is a denial, not a pass.
- The interpreter's own installation (`sys.prefix`, `sys.base_prefix` and the
  entries of `sys.path`) is implicitly readable, so importing a stdlib module
  inside a sandboxed run still works. That widens reads only: writes and the
  permission flags are never widened.
- `subprocess.Popen`, `os.system`, `os.exec*`, `os.spawn*`, `os.posix_spawn`,
  `os.fork`, `os.forkpty` and `pty.spawn` are refused when subprocess creation
  is off.
- Socket connect/bind/sendto and name lookups are refused when network access is
  off; `import socket` itself stays available so a script can be written once
  and granted network later.
- Every `ctypes.*` audit event is refused when ctypes is off.
- A blocked module is refused by both a `sys.meta_path` finder and a
  `builtins.__import__` wrapper, so an already-cached module is refused too.
- The wall-clock watchdog runs outside the interpreter, acquires the GIL at the
  deadline and raises an asynchronous `_SandboxTimeout` in the running thread.
  The engine clears any pending injection after every run, so a late timeout
  cannot interrupt the next one.
- The memory limit uses Python's `resource.setrlimit(RLIMIT_AS)` where the
  platform provides it and restores the previous limit afterwards. It is
  process-wide because the interpreter has no per-run allocation cap; where it
  is unavailable the run continues unbounded and the engine logs that once.

Denials raise one of `neurus._SandboxViolation` (a `PermissionError`),
`neurus._SandboxImportViolation` (an `ImportError`) or
`neurus._SandboxTimeout`. Each message names its rule, for example
`sandbox: write outside allowed roots (rule: write_roots)`. The engine maps them
to `ScriptRunStatus::SandboxViolation` and `ScriptRunStatus::Timeout`; the
command layer reports `SCRIPT_SANDBOX_VIOLATION` or a `SCRIPT_ERROR` with
`reason: timeout`; the CLI exits `7` for the former.

### Threat model

This is a guardrail, not a security boundary. The hook runs in the same
interpreter and the same process as the code it judges: a determined script can
walk the interpreter's own objects, reach the policy record through a reference
it guesses, or block inside a C call that ignores asynchronous exceptions. Only
Python-level operations are audited; a document operation the editor performs on
the script's behalf, such as `neurus.scene.import_mesh`, reads the file through
the editor's C++ path and is not a filesystem check. The sandbox protects
against an accidental `open` of the wrong path, an accidental `subprocess` or
socket, and a runaway loop - the mistakes a normal editing session makes.

The hardening milestone is a child-process execution mode: a separate CPython
process with an OS-level sandbox, where a kill is a kill and a crash cannot take
the editor down. That mode is not implemented yet; `ScriptPolicy` and the run
status values are the seam it will plug into.
