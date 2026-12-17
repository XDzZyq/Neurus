# Render Graph

The deferred pipeline is a document the Editor owns and the renderer uploads onto a runtime DAG. A node is a rendering pass or a resource source such as Camera. Its sockets declare the resources it consumes and produces; output tags describe image allocation or a logical dependency. The uploader maps the document onto the GPU graph through a `GraphMorphism`, so a node or edge the renderer cannot reproduce is reported instead of silently dropped.

## The document

Node aliases, socket aliases and graph selection use `archive::Optional` to load
missing fields with empty defaults. Topology and shader references retain their
normal loading rules. Present malformed display metadata is rejected.

The CPU document, `RenderGraphData`, derives from `UID` and `Graph<CPUPort, CPUNode>`. The editor keeps the authored graph in the resource pool. The built-in default and published snapshots use the same type and stay outside the pool.

- a standalone, pooled `RenderGraphNodeData : UID` owns its **resource name**, either a `PassNode` (pass kind and shader selection) or a `DataNode` (resource-source kind), and the declared input/output sockets (including output tags). Only pass nodes can select or create shaders. Definitions can exist outside a graph.
- an ordered membership in `RenderGraphData` refers to a node definition by UID. The graph owns a **separate graph-local name**, position, width, display/socket aliases, connections, scene outputs and ordered selection. Its editable `CPUNode` projection combines definition payload with graph-local presentation. `Graph::Node::name` is the graph-local script ID: renaming it does not rename the pooled resource. Hover over either card side and drag to change its width; the layout edit is undoable and does not compile the graph.
- a socket payload, `CPUPort`, mirrors one shader port (name, direction, GLSL type, binding, location), and an output additionally carries a `GraphOutputTag`;
- an edge is an ordinary `Graph` connection in memory. Version 4 saves edge endpoints as `(node UID, port name)`, not graph-local node names.

`GraphOutputTag` (`src/asset/data/render_graph/GraphOutputTag.hpp`) is the closed set described in [Resources](#resources).

`RenderManager` holds a nullable `ResourceRef<RenderGraphData>` selecting the active graph. Without an authored graph, the effective topology comes from `BuiltInRenderData`. Reading the graph leaves the pointer null. Calling `neurus.render.graph.create()` copies the built-in topology into the pool and selects it. Rendering passes initially use built-in shaders; the Camera source has no shader.

The pool stores authored node definitions separately from graph resources. A graph's version 4 `topology` record contains ordered `nodes` entries with `uid`, graph-local `name`, layout and aliases; `edges` with node UIDs and port names; `outputs` with node UID and port; and `selectedNodes` (ordered UIDs) plus `activeNode` (UID, or zero). Selection order is independent of membership order. `GraphComponent` saves the active graph UID in `proj_render_graph`, omitting that key when the pointer is null. Restoring a graph resolves each member definition through the pool, rejects missing or duplicate node UIDs and multiple graph ownership, reconstructs sockets and connections and reports discrepancies between saved node sockets and shader declarations. A shader diagnostic preserves the saved topology. `GraphComponent` selects the graph by UID. The editor prepares it for rendering at the end of loading. See [Project Serialization](../asset/project-serialization.md#optional-config-and-render-graph).

On graph restoration or import, node UID remapping also covers **both** endpoints of every edge, every scene-output node, ordered selection and active node. Graph-local names remain useful to scripts and the editor but are not the persisted edge identity. One mutable pooled node definition can belong to at most one graph; mounting it again requires a distinct node UID. Node membership and connected edges are undoable, and replay retains the node definition needed to restore a removed member. Addressed graph history resolves mounted nodes by UID, so a graph-local rename does not redirect a later position, alias, connection or shader replay to another node. Graph-selection history stores ordered node UIDs and an active UID separately from membership order. A graph snapshot owns independent copies of its definitions instead of sharing mutable pooled node state.

The Editor has a typed `DuplicateRenderGraphNode` intent: it creates a new independent node definition and an unconnected membership, copying sockets and presentation but not incident connections. By default the pass keeps a reference to the same pooled shader, so edits to that shader can affect both nodes. With `deepCopyShader`, an assigned shader is copied to a new pooled resource instead; a pass using only a built-in recipe still has no project shader to copy. This intent is an Editor contract, not a claim that a Duplicate action is exposed in the current graph UI or Python API.

`RenderManager::ResetConfig()` clears the stored config pointer. `ResetGraph()`
clears the stored graph pointer while preserving config. New-scene creation calls
both explicitly. During project loading, present config fields are restored with
per-field defaults; an absent config stays null. `FinishLoad()` publishes the selected graph or
uses the built-in graph when there is no selection. Read-only queries and rendering never materialize
project defaults. Explicit edits create stored data, and undo can restore absence.

Explicit project shaders remain pooled, and live nodes own references to them. Publication builds an owned, unpooled graph clone with independently owned node definitions and records each node's shader selection as a plain `render::PublishedShader {uid, version}` value in `render::CompileRenderGraphRequest::shaders`, then clears every clone node's shader reference so no pooled `ResourceRef` reaches the render thread. The project selection keeps its original UID. CPU preparation deduplicates selected shaders by UID and posts owned `render::MakeUploadShaderRequest` payloads before graph compilation. The renderer resolves the published UIDs against the GPU cache and rejects a selection whose resident version, type or stage set fell behind the upload. Null shader selections follow built-in recipes through CPU preparation, upload and caching. Rendering never calls back into the Editor or changes which project values are serialized.

The editor checks the pass contract - port roles, descriptor and push-constant interface - when assigning a shader and when publishing a graph, and it owns that CPU validation: the document `ValidateCPUGraph` run and the per-node `ValidatePassShader` calls happen before any request is posted. For specialized built-in passes, if the selected shader is missing or incompatible during publication, the editor reconciles socket names with built-in port roles on the snapshot and validates the result before upload. The renderer repeats only the GPU-resident checks the CPU cannot see: the uploaded shader must match the published version, type and stage set.

## Ports from the shader

`BuiltInRenderData` owns the compiled default shaders by recipe and exposes their pass contracts through `IPortSource`. Defaults compile their GLSL directly to SPIR-V. Lightweight SPIR-V reflection fills only the runtime interface fields needed for ports, descriptor layouts, push constants and dispatch; no editable AST or computation graph is built. `ExtractPassPorts` reads those fields for defaults and the authored `ShaderStruct` for project shaders:

- graphics: a fragment stage's `layout(location = N) out` entries become output ports;
- bound `sampler*` uniforms become input ports and bound `image*` uniforms become output ports;
- Geometry and custom compute `CameraUBO` declarations become typed input ports named by their instance, or by the block name when it has no instance;
- other UBOs, SSBOs, plain uniforms and non-image arrays are not ports;
- vertex attributes and inter-stage varyings are never ports.

`PassKinds` (`src/asset/data/render_graph/PassKinds.hpp`) supplies ports without shader bindings, such as G-Buffer depth and logical shadow dependencies, and the external inputs, currently the two IBL cubemaps. The built-in catalog merges ports across a kind's shader recipes and adds its declared ports. `ShaderGPU` carries only the uploaded GPU stages and their reflection metadata; port contracts live on the CPU side and are never read from the render thread.

The default Shadow Depth node (`ShadowDepthPass`) exposes separate `point_shadow`, `sun_shadow` and `spot_shadow` logical outputs, displayed as Point Shadow, Sun Shadow and Spot Shadow. Their distinct locations identify the light-kind roles during shader reconciliation. They connect to `u_ShadowCube`, `u_SunShadowMap` and the declared `spot_shadow` input on Shadow Mapping (`ShadowIntensityPass`). Validation requires each shadow input to use its matching light-kind output. Shadow Mapping keeps the reflected Position input and Shadows image-array output. Point and spot lights share the existing cubemap shader and per-light GPU resources; the extra spot input orders the dependency without adding a shader descriptor or allocating another graph image.

## Validation and upload

`ValidateCPUGraph(document, ports)` (`src/asset/data/render_graph/CPUGraphValidation.hpp`) is Vulkan-free and never throws for a bad document. It reports duplicate node ids, unknown pass kinds, an output with no tag or an inconsistent one, a socket the shader no longer declares, an input that is neither connected nor external, and a cycle. Every entry is a `CPUGraphDiagnostic` naming the node and, when it has one, the port.

The renderer uploads the document through `GraphUploader` (`src/render/render_graph/GraphUploader.hpp`). It retains the published clone and its `{uid, version}` selections and maps them directly with a one-way morphism local to each compile. `Compile(cache)` prepares the runtime graph:

1. Shader uploads populate the GPU cache before graph compilation.
2. The uploader rejects a published clone that still carries a CPU shader reference, then runs the GPU-only guard: every published `{uid, version}` must name a resident upload of the same version, type and stage set as the pass's built-in shader. The CPU port, descriptor and push-constant contracts were checked before publication.
3. The morphism policy maps pass nodes through `PassFactory`, using the selected shader UID or built-in recipe, and maps data nodes to resource providers. Data nodes do not instantiate a `Pass`. The morphism adds each node payload and runtime socket to the graph and connects the mapped sockets.
4. The morphism checks that the mapping is total and preserves edge endpoints. `RenderGraph::Compile()` caches the execution order and binding plan.

A failure leaves the previous graph drawing and is reported through `LastGraphReport()`. The renderer tracks a compile key made from the published topology hash and shader cache generation. An upload under the same shader UID refreshes the graph even without a new document, but a changed version needs a matching republished request: the guard rejects a document whose published version no longer matches the resident upload. The public scene outputs select the live subgraph. Connecting Compose directly to scene color bypasses FXAA. Reconnecting the FXAA output restores it. Both edits retain all eight default nodes and their internal connections.

## The runtime graph

Pass nodes own executable GPU work. Data nodes expose renderer-owned resources
through typed sockets and take part in dependency validation and binding, but
do not dispatch work or create pass profiling entries. Camera is a data source
for the active frame's uniform buffer. Additional resource-source kinds belong
in the data-node catalog and provider path, not in the pass factory.

### Custom compute nodes

In the Render Graph panel, **Shift+A** opens the add popup. **Empty Pass** adds a
`CustomComputePass` with one `inputImage` socket and one `outputImage` socket.
The first add also creates the project graph when it is still using the implicit
default. Opening the popup does not create project data. An unconnected node is
inactive and leaves the current render unchanged.

An Empty Pass has no project shader asset. Its engine-owned `custom_compute`
recipe reads each input texel and writes the same RGBA value into a separate
`rgba16f` image. Connect `fxaa.outputFXAA` to its input, then its output to
`Scene Outputs.color`, to insert an identity compute dispatch before the final
output. Select the node and click **Create Shader** in the Shader Editor to make
an editable copy. Source, structure, explicit compilation and undo use the same
Editor contracts as the existing compute passes.

The custom kind uses the existing document, publication, morphism, resource cache
and pass interfaces. Its sockets come from its shader's own declarations rather
than matching a specialized built-in pass's fixed roles. Supported descriptors
are set-0 `sampler2D` inputs and `writeonly image2D` outputs with `rgba16f` or
`rgba8` format qualifiers. Images use render extent and a single layer. Output
tags must match their shader formats and use `storage_sampled`. The optional
`CameraUBO` input connected to a Camera node below is also supported. Other buffers, push
constants, descriptor arrays, storage-image reads and other image dimensions
are unsupported and produce diagnostics. Existing specialized passes retain
their own interfaces.

Connections establish producer-before-consumer order; output tags determine
allocation; the shader interface determines descriptor bindings and image
access. Each custom node owns its pipeline and per-frame descriptor sets. The
graph writes its image bindings, and the pass transitions its inputs for sampling
and its outputs for storage writes through the existing barrier helpers. Its
dispatch uses the uploaded shader's local size, with `local_size_z = 1`, rather
than assuming a fixed 16x16 group. Device limits and storage-format support are
checked before accepting the pass.

The initial identity shader bounds-checks invocations and copies texels without
filtering or color conversion. Editable shaders must likewise guard partial
workgroups. Each output has a distinct resource key; inputs may share a
producer, but custom outputs do not alias their inputs. Resize follows the
existing render-extent allocation path.

Invalid custom shaders and incompatible graph edits keep the last successfully
published graph. They never silently replace an assigned effect with the
identity shader. Only an absent shader assignment selects the identity recipe.
Custom image bindings must match the compiled descriptors in both directions;
adding a declaration requires compilation before publication. Shader compilation
preserves unused bindings even with optimization enabled, so valid unused inputs
retain their declared graph sockets. Artifacts missing declared bindings require
explicit shader compilation before publication.
Editable invalid shader structure remains available for correction, with graph
diagnostics. Resource allocation retains the existing lazy cache behavior.
Interactive wiring can repair an incompatible custom structure draft while the
last valid graph renders. Disconnecting an obsolete socket removes that socket
in the same history entry; undo restores it before restoring the wire. Temporary
shader socket removal preserves display aliases for undo. Removing a custom node
or clearing its shader records the shader reference and socket declarations, so
undo restores even an invalid draft without requiring it to compile. New shader
assignments still require validation. Script groups require a valid final graph.

Assigning source code refreshes parseable CPU socket declarations immediately;
it does not replace the compiled shader. To add a required input on an active
node, assign the source, wire the new input, then explicitly compile, all in one
script. No bypass is required. Incomplete source remains editable, with the last
parseable sockets available until corrected. History replays source and sockets
together, while compilation owns the artifact it replaces.

`graph.publish()` returns diagnostics for the current document and uncompiled
source drafts. An empty result requests publication at the successful script
boundary. It never publishes a partial document before the script finishes, and
a subsequent script exception cancels the request. A rejected request leaves
the CPU source/socket draft available for repair and the last valid GPU graph
drawing. Existing automatic publication for valid topology and compile changes
also occurs at that boundary; source-only drafts can remain incomplete.

`RenderGraph` is `Graph<PassPort, PassBody>` (`src/render/render_graph/RenderGraph.hpp`):

- `PassFactory` resolves the node's shader UID through `RenderCache`, constructs pass-specific pipelines from GPU modules, with independent descriptor state for each node. Runtime graph/resource references retain resources needed by submitted work.
- `AddPass(pass, ports, externals, id)` materializes one socket per port and keeps the document id in `PassBody::id` for resource keys. An overlay pass, which has no shader ports, keeps its historical `PassIO` sockets and is marked as a legacy node with external inputs.
- `Connect(producer, fromPort, consumer, toPort)` is port to port. The overlay compatibility overload forwards to the same call with `AttachmentNameToString()`.
- `Compile()` rejects an unconnected input unless the node declared it external, then caches the topological order of nodes reachable upstream from the selected outputs. It builds descriptor bindings directly from the runtime sockets.

```mermaid
flowchart LR
    doc["RenderGraphData clone<br/>render::PublishedShader {uid, version}"] --> validate["Editor<br/>ValidateCPUGraph + ValidatePassShader"]
    catalog["BuiltInRenderData<br/>IPortSource"] --> validate
    validate --> upload["GraphUploader::Compile<br/>GPU-only guard + GraphMorphism::Map"]
    catalog --> upload
    cache["RenderCache<br/>uploaded ShaderGPU + metadata"] --> factory["PassFactory<br/>GPU modules → pass pipelines"]
    factory --> upload
    upload --> graph["RenderGraph<br/>PassPort sockets"]
    graph --> plan["RenderGraph::Compile<br/>image binding plan"]
    plan --> execute["Execute<br/>write descriptors, Record()"]
    execute --> frame["FrameProfile"]
```

The mapping policy copies each authored `CPUPort` into a runtime `RenderGraph::PassPort`. Runtime sockets keep the authored names for edges and resource keys. Their payload keeps the canonical pass names used for descriptor binding. The policy callbacks receive a source node or socket and return a mapped payload. `GraphMorphism::Map(source)` creates target elements with those payloads and copies their source labels. It tracks correspondence by object identity and connects the mapped sockets. Each edge maps directly to the target graph's connection. The input socket owns the connection record, so its address survives graph moves. Rebuild the correspondence after rewiring or removing mapped sockets. The mapper retains only its construction policy. The uploader calls `mapping.images.Validate(source)` while both graphs are alive to check that every source element has an image and each connection joins the mapped sockets. It then moves the validated target into the runtime graph. The upload plans one cache resource per tagged output, keyed by `ResourceKey(node, port)`.

`OverlayEngine` keeps a second `RenderGraph` for the selection outline, copy, debug and gizmo passes. It runs after the scene graph and consumes the selected scene color, depth and object-ID resources. Picking uses the same object-ID selection.

## Camera-dependent custom effects

A custom compute shader may declare one camera uniform at any unused binding
in descriptor set 0. Its block name, member names, order and binary layout must
match this declaration (the instance name may differ):

```glsl
layout(std140, set = 0, binding = 7) uniform CameraUBO
{
    mat4 viewProj;
    mat4 view;
} camera;
```

The **Camera** resource node exposes the frame's active camera as a `camera`
output of type `CameraUBO`. The declaration above adds a `camera` input to the
custom pass, named after the block instance. Connect the output to that input
to bind the uniform at the declared binding:

```python
g.connect(g.nodes["camera"].outputs["camera"], effect.inputs["camera"])
shader.compute.compile()
assert not g.publish()
```

The built-in graph includes a Camera node connected to `geometry.camera`.
Built-in passes retain their fixed catalog sockets and descriptor interfaces;
adding a camera or other resource socket to another built-in pass shader is
rejected. Only custom compute passes define additional shader-owned sockets.
Use **Shift+A → Camera** or `g.add("Camera", id="another_camera")` to create a
source. Camera nodes have no shader or GPU dispatch; each exposes the active
frame camera. An active pass with a disconnected camera input cannot publish,
and camera buffers cannot connect to image sockets or scene outputs. An invalid
link is rejected at the edit call before changing an occupied input or adding
history; a temporary disconnect remains editable. The graph
writes the buffer descriptor only for a valid connection. No script upload is
needed. The buffer contains the current frame's `projection * view` and `view`,
including camera movement and viewport aspect changes. Matrices
are column-major float32, at byte offsets 0 and 64. Arrays, row-major matrices,
different offsets and other uniform blocks are rejected before publication.

Saved node **definitions** store either a `pass` kind with an optional shader or a
`data` kind without a shader. Camera definitions store `data: "Camera"`. A node
with both payloads, or a data node with a shader, is rejected. Version 4 graph
members reference those definitions by UID; graphs must already contain their
Camera memberships, sockets and explicit connections. Loading restores the
recorded topology without adding nodes, sockets or edges and preserves
disconnected drafts.

## G-buffer and screen coordinates

The standard geometry pass writes these channels:

| Output | Meaning |
|---|---|
| `gPosition` | World XYZ, W = 1 on geometry; cleared background has W = 0. |
| `gNormal` | Normalized view-space XYZ, W = 0. View space is right-handed, with -Z forward and +Z toward the camera. |
| `gAlbedo` | Base color and alpha; sRGB attachment reads are decoded to linear values by sampling. Default is white. |
| `gMetallicRoughness` | R = metallic, G = roughness; default `(0, 0.5)`. |
| `gObjectID` | Unsigned object identifier used for picking. |
| `gEmissionColor` / `gEmissionStrength` | Linear emission color and scalar strength. Defaults are zero. |
| `depth` | Vulkan depth in `[0, 1]`. |

Camera FOV is **vertical**, in degrees. The engine projection already flips Y
for Vulkan, so project world positions to top-left-origin texture UV with:

```glsl
vec4 clip = camera.viewProj * vec4(worldPosition, 1.0);
vec3 ndc = clip.xyz / clip.w;
vec2 uv = ndc.xy * 0.5 + 0.5;
```

Check `clip.w > 0` and the UV/depth bounds before sampling. Do not apply another
Y flip to this matrix. The formula `uv.y = 0.5 - 0.5 * ndc.y` applies when starting
from an **unflipped** projection instead. Convert view-space normals to world
space with `transpose(mat3(camera.view))` when comparing them to world positions.
The [camera script API](../script/overview.md) exposes the same view and projection.

## Sampling and snapshot timing

`sampling_count` is the number of scene frames accumulated after a restart
(minimum 1, default 64). Scene, camera and render-setting changes restart that
sequence. The renderer stops scene sampling at the budget; overlay redraws do
not add samples. `sample_pf` is a retained configuration field and currently
does not change the renderer's sample count or dispatch work.

`snapshot capture` waits for the image file to be written, but does not wait for
the accumulation budget to finish or guarantee a new scene frame after the last
command. It captures the renderer's current output. The GUI output size follows
the viewport, including resize, and the final image includes enabled overlays.
Disable `debug_draw` and clear selection when an overlay-free capture is wanted.
For probes immediately after an edit, allow scene frames to render before
capturing; a successful capture alone is not a convergence signal.

The current `RenderConfig` shadow-bias default is `0.02`; saved projects may
override it. `history.can_undo` describes the operation stack, while session
`dirty` records unsaved document or UI-layout changes. Emptying undo history
does not establish a saved baseline; saving the project does.

## Resources

The graph plans one logical resource per used output tag, keyed by `ResourceKey(node, port)`:

| Field | Values |
|---|---|
| `format` | `none` (`logical`), `rgba16f`, `rgba8_srgb`, `rgba8_unorm`, `r8_unorm`, `r32_uint`, `d32_sfloat` |
| `usage` | `color_sampled`, `storage_sampled`, `depth_sampled`, `logical` |
| `extent` | `render` or `shadow` |
| `layers` | `single` or `lights` |

The four fields are closed sets, so they are enums (`GraphFormat`, `GraphUsage`, `GraphExtent`, `GraphLayers` in `src/asset/data/render_graph/GraphOutputTag.hpp`). `ResourceTag.cpp` is the only place that turns them into Vulkan values.

`RenderCache::PlanResource` records the tag; `GetResource(key, extent)` creates the image lazily at the live extent, so a resize does not recompile. `layers: lights` creates a 4-layer array, and `usage: logical` creates nothing: the shadow depth bundle is an ordering token for per-light maps owned by `LightGPU`, not a cache image.

The scene maps each selected output to a resource key for downstream consumers. The overlay graph keeps its own attachment names and descriptor layout. See [Editing the render graph](../script/overview.md#editing-the-render-graph) for the socket and shader editing API.

## Descriptors and push constants

### Neural pass

`NeuralPass` is a scene graph node with a fixed `image` input,
`outputImage` output and an optional `camera` input of type `CameraUBO`. Both
image ports are render-sized, single-layer RGBA16F images. The optional camera
port connects from a Camera node's `camera` output like Geometry and custom
compute camera bindings; leaving it unconnected keeps existing graphs valid.
Its pooled `NeuralShader : ShaderData` stores one `ShaderUnit` under
`ShaderType::NEURAL`: `code` is the editable draft and `m_compiledCode` is the
last explicitly published source; `spv` and `graph` are unused for now. The
Editor uploads it through the same `UploadShaderRequest`/`ShaderGPU` path as
GLSL shaders, carrying the frozen compiled source as a plain string (no SPIR-V
or Vulkan module), and the graph request records only `{uid, version}`.
`NeuralPass` holds the uploaded shader handle rather than copying source. The
Shader Editor shows only Python code for this node.

A connected camera is opt-in in Python with `self.def_camera()` (the port name
is fixed to `"camera"`), which makes the module's `forward` receive a
`Camera(nn.Module)` after the image input. `Camera` exposes row-major float32
4x4 `view_proj` and `view` buffers, so `camera.view_proj @ v` matches GLSL
`viewProj * v` and `camera.view @ v` matches `view * v`; buffers follow
`.to(device)` and carry no trainable parameters. Connecting the graph camera
without `def_camera`, or declaring `def_camera()` without a connected graph
camera, fails explicitly. Render graph execution resolves the connected camera
input dynamically from `CameraGPU::GetData()` each frame and passes the matrices
with the neural request; `NeuralPass` owns no camera state and no additional
camera UBO or GPU resource is allocated. `NeuralExecutor` forwards the matrices
to the runtime, which builds `Camera` on the target device and passes it
through `PassExecutor.execute_into`.

`RenderGraph::Execute` records passes in topological order. At each `NeuralPass`
it records the image-to-buffer copy, ends and submits the current command buffer
with the graph's neural timeline signal, waits for that value on the host, runs
the neural pass, then resets and re-begins the frame command buffer for the
copy-back and downstream passes. A graph may contain any number of
`NeuralPass` nodes with independent connections; each owns its own pooled
external buffers and is resolved independently. `DeferredRenderer` only calls
`RenderGraph::Execute` like any other graph and needs no neural-specific split
path.
`VulkanContext` asks Neurus-Bridge for the Vulkan interop plan and enables the
returned device extensions. `NeuralPass` owns no GPU allocations: `RenderCache`
provides a keyed external-memory buffer pool exposing either a host-visible
`CPUBuffer` (mapped pointer, `ExternalMemoryKind::HostPointer`) or a
device-local exportable `InteropBuffer` (`ExternalMemoryKind::OpaqueHandle`).
Neurus-Bridge owns exported-handle lifetime through
`neurus::bridge::ExternalBuffer`; its stateless backend service resolves the
requested preference to a concrete CPU or CUDA selection and maps the tagged
external memory into CPU or CUDA DLPack tensors. The host waits for accelerator
completion before the second Vulkan submission. On CUDA, pixel data never
crosses GPU-to-CPU memory, but the host waits between submissions; on CPU the
same external-memory path uses the permanently mapped host buffer.

The Neural page in Preferences stores `neural_backend`. DeferredRenderer resolves
that preference eagerly through the renderer-owned `NeuralPassExecutor`
callbacks declared in `render_api/NeuralPassExecutor.hpp`: when the Editor
publishes a render graph request or a backend preference control arrives, it
resolves the concrete CPU/CUDA `BackendSelection` once and stores it; the
RenderGraph carries that resolved selection into each neural request and never
queries backend availability itself. The Application wires the callbacks to the
separate `NeuralExecutor` component. `NeuralExecutor` calls Neurus-Bridge's
stateless `SelectBackend` service directly (and caches torch's CUDA device
capability through the scripting runtime once), then uses the Script layer's
generic `PythonRuntime` to invoke `neurus.render.neural.runtime`. It caches only
the `PassExecutor`/model per source, backend and device, and runs
`PassExecutor.execute_into` on imported input/output tensors. Per-call imported
tensors synchronize before release. CUDA requires Vulkan external-memory support
and a matching device UUID; CPU works without it. A saved GPU choice on an
unsupported device uses CPU and remains visible in Preferences. Changing the
choice restarts scene sampling through a render-thread control.

The `PassExecutor` validates the H x W x 4 `float16` result. The write-half
command buffer copies the result into `outputImage`; downstream passes and
overlays follow in graph order and carry the normal frame fence and present
signal. CPU execution errors are logged and the input image is passed through
for that frame. GPU transfer errors stop the frame so unsynchronized GPU
storage is not reused.

External Vulkan/accelerator timeline semaphore waits and signals are future work;
the current timeline is waited on by the host. Neurus-Bridge provides stateless
backend selection/import services and handle lifetime; pass contracts, image
packing, Vulkan allocation, graph execution and neural dispatch remain in
Neurus. Metal has no GPU sharing backend yet and uses CPU host mapping.

A pass no longer hand-writes its set layout. Renderer reflection reads the metadata copied by the shader upload request and merges binding numbers, descriptor kinds, stage masks and array counts into Vulkan bindings, including `PARTIALLY_BOUND` for the light SSBOs. Push-constant ranges derive from the same uploaded metadata. Values stay pass-owned; every current push constant is per-mesh, per-light, per-frame or per-selection. Scene pass constructors consume cached GPU shader modules and own their pipelines; graph mapping never reads mutable CPU shader IR or bytecode.

The graph writes the descriptors. Compilation turns image input sockets and storage-image output sockets into `GraphImageBinding`s and camera edges into buffer bindings. At execution, each camera binding resolves the connected Camera source's active-frame buffer and uses the consumer's declared binding number. `WritePassBindings` also adds pass-owned buffers (`CollectGraphBuffers`) and external images (`CollectGraphExternalImages`). A pass reads its images by port name from `PassFrame::resources`, never by `AttachmentName`.

Two exceptions are explicit:

- `ShadowIntensityPass` allocates one set per shadow-casting light and writes it inside the light loop. The topology sees one output port; `SelfManagedBindings()` keeps the graph away from bindings 0, 1 and 2.
- `GeometryPass` builds per-mesh pipelines from user shaders with their own layouts; the graph writes its connected camera UBO.

Barriers remain pass-owned: a pass transitions the resources it is about to use and leaves its outputs in its own write state. Graph-owned barriers are out of scope.

## Parallel execution

`RenderGraph::Execute` has a sequential entry (`SequentialExecute`, into the
caller's command buffer) and a parallel entry (`ParallelExecute`, selected when
a `RenderGraph::ParallelExecution` service is supplied). The DeferredRenderer
uses the parallel entry for the scene graph; the overlay graph remains
sequential into the frame command buffer.

The parallel path plans every active pass node on the render thread: resources
are resolved, images allocated, descriptors written, and profile sections
reserved in compiled order. Each pass node then records into its own primary
command buffer on a worker thread driven by `Graph<>::ParallelTraverse`. Pass
nodes with shared pass instances or shared image resources are serialized in
compiled order through the traversal hook's extra-predecessor edges, so
pass-owned barriers and image layout state stay deterministic; duplicate
`NeuralPass` nodes are serialized as well. All other independent branches may
record concurrently.

Each graph node owns a timeline semaphore. A node submission waits on the
timeline values of its direct graph producers and conflict predecessors, then
signals its own next value. Independent GPU work may overlap, while dependent
work retains graph order. `Graph<>::TraversalHook` supplies both node filtering
(the traversal walks the generic graph, including data and inactive nodes) and
the extra resource-ordering edges. `NeuralPass` nodes submit their read half,
wait for host readback, run inference, and submit the write half before
signalling completion, matching the sequential orchestration.

`RenderGraph::Execute` returns the completion waits (`ExecutionResult::waits`)
for the active nodes. `DeferredRenderer` appends them to its frame submission
alongside the swapchain acquire semaphore, so the overlay, final blit and frame
fence observe every scene pass without stalling the render thread on the GPU.

## Ownership boundary

- The Editor owns the project pool, independent node definitions and nullable active graph and config pointers. `RenderManager` posts `render::MakeCompileRenderGraphRequest` - an owned graph clone with independent definition copies whose node shader references are replaced by a `{uid, version}` map - or a null request for the built-in. A document that fails CPU validation posts nothing, so the previous graph keeps drawing.
- Renderer: owns `PassFactory`, the uploader, the runtime `RenderGraph`, the compiled binding plan and every GPU resource. It never calls back into the Editor and never reads the Editor's pool.
- Overlay: still uses `AttachmentName` and `PassIO`; it is not part of the document yet.
- `RenderConfig` is copied into every published frame and supplies per-frame pass parameters; it no longer decides the graph topology, and the graph document never lives in `RenderConfig` or `RenderFrameSnapshot`.

Built-in recipes and CPU preparation stay outside project state. Defaults follow
the same upload/cache/pass path as authored shaders. `UploadManager` constructs
`ShaderGPU`; `RenderCache` owns/indexes it. Reuploading a UID changes its cache
revision and refreshes dependent passes and graphs. Resource references and
frame fences retain old GPU resources until work completes. Scene replacement
invalidates project-specific caches because another file may reuse shader UIDs.

## Tests

- `test/asset/test_render_graph_data.cpp`, `test/core/test_graph_clone.cpp` - the document type and the deep copy undo and publishing rely on.
- `test/core/test_graph_morphism.cpp` - totality, incidence preservation and the mapping policy.
- `test/asset/test_render_graph_document.cpp` - the default document, round trip, input derivation and every named validation failure.
- `test/asset/test_pass_ports.cpp`, `test/asset/test_shader_data.cpp` - ports from real shaders, the pass-kind table and CPU shader data.
- `test/render/test_shader_reflection.cpp` - binding and push-range reflection from every main shader.
- `test/render/test_render_cache_resources.cpp` - tag-planned images, logical resources, legacy aliases.
- `test/render/test_graph_uploader.cpp` - null resolves the cached default, repeated null requests do not invalidate it, explicit empty graphs remain distinct, a published request survives the source pool and document, and unknown passes and unuploaded or version-mismatched shaders have named failures; stale sockets are rejected by the CPU validator.
- `test/core/test_graph.cpp` - traversal hooks: node filtering and extra-predecessor ordering, validation and cycles.
- `test/render/test_render_graph.cpp`, `test_pass_factory.cpp`, `test_pass_bindings.cpp` - port sockets, factory, binding plan, and parallel node submission with timeline completion waits.
- `test/render/test_render_graph_pipeline.cpp` - the first frame without a project document uses the cached graph of seven rendering passes and a Camera resource source; explicit documents remain renderable, edited topology is followed, and a bad upload keeps the last good graph.
- `test/render/test_pass_*` - direct pass tests now use `RecordPass`, which writes the same graph-owned bindings production writes.
- `test/asset/test_graph_component.cpp`, `test/editor/test_editor_render_graph.cpp` - persistence, plain published shader identity, topology publication, invalid documents posting nothing, and upload-before-map ordering.

## Profiling

Per-frame profiling answers whether the renderer is **CPU-bound** (command recording) or **GPU-bound** before any parallel-rendering work (issue #33).

**Always on**: profiling is unconditional. `DeferredRenderer` owns a `GPUProfiler` and a `FrameProfile` and populates them every frame - there is no enable/disable toggle. `Application::InitRenderer()` needs no profiling call; `DrawFrame()` always returns a live `FrameProfile`.

**What is measured** (`FrameProfile` in `ProfilingData.hpp`):

- `cpuRecordMs` - total command-recording wall time across both graphs (scene, then overlay).
- Per pass: `cpuMs` (around each `Record()` in `RenderGraph::Execute`), `gpuMs` (timestamp queries), `drawCalls`, `dispatches`.
- Frame totals: `drawCalls`, `dispatches`, `passCount`, `gpuTotalMs`.

**GPU timestamps** (`GPUProfiler`, section-based):

- One `vk::QueryPool` of `kMaxFramesInFlight * (2 + 2 * kMaxPasses)` timestamps; per frame slot: frame begin@0, frame end@1, pass i begin@2+2*i, end@3+2*i.
- `GPUProfiler::BeginFrame()` clears the slot sections and marks the query reset + frame-begin timestamp pending; `WriteFrameBegin(cmd)` records both idempotently into the first command buffer submitted for the frame. Sequential graphs use `BeginPass`/`EndPass`; parallel graphs reserve sections in compiled order on the main thread (`ReservePass`) and write their begin/end timestamps concurrently from per-node command buffers (`WritePassBegin`/`WritePassEnd`). `EndFrame(cmd)` records the frame end in the main command buffer. Passes stay unaware of GPU profiling. One begin/end pair covers both graphs, so overlay sections follow scene sections in query order and in the profile's pass list; `Resolve()` reads back the slot about to be reused (after its fence signals) non-blockingly, so results lag CPU data by 1-2 frames by design.
- The pool is created only when `timestampComputeAndGraphics` and the graphics queue family's `timestampValidBits` allow it; otherwise `Available()==false` and the Profiling panel/log show CPU data only.

**Counters**: each pass reports its own draw/dispatch counts by returning a `PassStats { drawCalls, dispatches }` from `Record()` - passes are stateless with respect to profiling (no members, no reset). `RenderContext` carries no profiling data - it stays an immutable per-frame snapshot. `RenderGraph::Execute` aggregates the returned `PassStats` into each `PassProfile` and sums them into the frame totals.

**Surface**: `DeferredRenderer::DrawFrame()` returns the `FrameProfile`; the Application layer assembles the `UIContext` each frame (the Editor never produces it) and sets `UIContext::profile` to the returned profile (a typed `const FrameProfile*`, forward-declared in `UIContext.hpp`). The ProfilingPanel reads it directly and renders the per-pass timings as a tree (frame totals + per-pass rows).


### Emission ports in saved graphs

The geometry outputs `gEmissionColor` (RGBA16F) and `gEmissionStrength`
(R32F) feed the corresponding ComposePass samplers. The `R32Sfloat` format
is appended to the serialized format enum, preserving older numeric values;
Python graph authoring exposes it as `r32_sfloat`.

Saved graphs must include both emission outputs and their connections to
ComposePass. Regenerate graphs saved with the older interface.
