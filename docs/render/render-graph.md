# Render Graph

The deferred pipeline is a document the Editor owns and the renderer uploads onto a runtime DAG. A node is a rendering pass or a data resource source such as Camera, Environment, AreaLightLUT or LightingData. Its sockets declare the resources it consumes and produces; output tags describe image allocation or a logical dependency. The uploader maps the document onto the GPU graph through a `GraphMorphism`, so a node or edge the renderer cannot reproduce is reported instead of silently dropped.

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

`PassKinds` (`src/asset/data/render_graph/PassKinds.hpp`) supplies ports without shader bindings, such as G-Buffer depth, logical shadow dependencies and Lighting's storage-buffer inputs. The built-in catalog merges ports across a kind's shader recipes and adds its declared ports. Provider resources - IBL cubemaps, LTC tables and light SSBOs - connect from data nodes (`DataKinds.hpp`) rather than pass external inputs. `ShaderGPU` carries only the uploaded GPU stages and their reflection metadata; port contracts live on the CPU side and are never read from the render thread.

The default Shadow Depth node (`ShadowDepthPass`) exposes separate `point_shadow`, `sun_shadow` and `spot_shadow` logical outputs, displayed as Point Shadow, Sun Shadow and Spot Shadow. Their distinct locations identify the light-kind roles during shader reconciliation. They connect to `u_ShadowCube`, `u_SunShadowMap` and the declared `spot_shadow` input on Shadow Mapping (`ShadowIntensityPass`). Validation requires each shadow input to use its matching light-kind output. Shadow Mapping keeps the reflected Position input and Shadows image-array output. Point and spot lights share the existing cubemap shader and per-light GPU resources; the extra spot input orders the dependency without adding a shader descriptor or allocating another graph image.

## Validation and upload

`ValidateCPUGraph(document, ports)` (`src/asset/data/render_graph/CPUGraphValidation.hpp`) is Vulkan-free and never throws for a bad document. It reports duplicate node ids, unknown pass kinds, an output with no tag or an inconsistent one, a socket the shader no longer declares, an input that is neither connected nor external, and a cycle. Every entry is a `CPUGraphDiagnostic` naming the node and, when it has one, the port.

The renderer uploads the document through `GraphUploader` (`src/render/render_graph/GraphUploader.hpp`). It retains the published clone and its `{uid, version}` selections and maps them directly with a one-way morphism local to each compile. `Compile(cache)` prepares the runtime graph:

1. Shader uploads populate the GPU cache before graph compilation.
2. The uploader rejects a published clone that still carries a CPU shader reference, then runs the GPU-only guard: every published `{uid, version}` must name a resident upload of the same version, type and stage set as the pass's built-in shader. The CPU port, descriptor and push-constant contracts were checked before publication.
3. The morphism policy maps pass nodes through `PassFactory`, using the selected shader UID or built-in recipe, and maps data nodes to resource providers. Data nodes do not instantiate a `Pass`. The morphism adds each node payload and runtime socket to the graph and connects the mapped sockets.
4. The morphism checks that the mapping is total and preserves edge endpoints. `RenderGraph::Compile()` caches the execution order, execution plan and binding plan.

A failure leaves the previous graph drawing and is reported through `LastGraphReport()`. The renderer tracks a compile key made from the published topology hash and shader cache generation. An upload under the same shader UID refreshes the graph even without a new document, but a changed version needs a matching republished request: the guard rejects a document whose published version no longer matches the resident upload. The public scene outputs select the live subgraph. Connecting Compose directly to scene color bypasses FXAA. Reconnecting the FXAA output restores it. Both edits retain all default nodes and their internal connections.

## The runtime graph

Pass nodes own executable GPU work. Data nodes expose renderer-owned resources
through typed sockets and take part in dependency validation and binding, but
do not dispatch work or create pass profiling entries. Data nodes are
compile-time provider endpoints whose outputs resolve per frame:

- `Camera`: `camera` `CameraUBO` output for the active frame's uniform buffer.
- `Environment`: `irradiance` and `prefiltered` `samplerCube` outputs resolving
  the selected `EnvironmentGPU` textures, or `RenderCache`'s fallback
  environment cube when no environment is selected.
- `AreaLightLUT`: `ltc1` and `ltc2` `sampler2D` outputs resolving the
  `LightingCache` LTC tables.
- `LightingData`: `pointLights`, `sunLights`, `spotLights` and `areaLights`
  `StorageBuffer` outputs resolving the `LightingCache` SSBOs.

Each provider resolves its descriptor directly for the consumer to write,
together with the tracked `Image*`/`Buffer*` used by access planning. Data-node
outputs are not installed in `RenderCache::ResourcePlan`; their concrete
resources participate in the access plan by pointer identity and tracked state.
A provider must leave an external resource in a valid state before execution or
declare the access so the planner can transition or clear it (the fallback
environment cube is cleared through `clearWhenUndefined`). Additional
resource-source kinds belong in the data-node catalog and provider path, not in
the pass factory.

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
graph writes its image bindings and plans the input-sampling and output-storage
barriers from the node's declared port accesses; the pass records only the
dispatch. Its dispatch uses the uploaded shader's local size, with
`local_size_z = 1`, rather than assuming a fixed 16x16 group. Device limits and
storage-format support are checked before accepting the pass.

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
    graph --> plan["RenderGraph::Compile<br/>execution plan + binding plan"]
    plan --> execute["Execute<br/>resolve resources + accesses<br/>write descriptors, plan/emit barriers, Record()"]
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
| `format` | `none` (`logical`), `rgba16f`, `rgba8_srgb`, `rgba8_unorm`, `r8_unorm`, `r32_uint`, `r32_sfloat`, `d32_sfloat` |
| `usage` | `color_sampled`, `storage_sampled`, `depth_sampled`, `logical` |
| `extent` | `render` or `shadow` |
| `layers` | `single` or `lights` |

The four fields are closed sets, so they are enums (`GraphFormat`, `GraphUsage`, `GraphExtent`, `GraphLayers` in `src/asset/data/render_graph/GraphOutputTag.hpp`). `ResourceTag.cpp` is the only place that turns them into Vulkan values.

`RenderCache::PlanResource` records the tag; `GetResource(key, extent)` creates the image lazily at the live extent, so a resize does not recompile. `layers: lights` creates a 4-layer array, and `usage: logical` creates nothing: the shadow depth bundle is an ordering token for per-light maps owned by `LightGPU`, not a cache image.

The scene maps each selected output to a resource key for downstream consumers. The overlay graph keeps its own attachment names and descriptor layout. See [Editing the render graph](../script/overview.md#editing-the-render-graph) for the socket and shader editing API.

## Descriptors and push constants

### Neural pass

`NeuralPass` is a scene graph node whose port contract is the compiled
`NeuralManifest` of its `NeuralShader`. There is no fixed `image`/`camera`/
`outputImage` port table and no Python source parsing: a compiled manifest is
the only valid interface, and a node without one has no valid ports. Adding a
neural node installs the default identity program (`image` -> `outputImage`,
both `rgba16f`/`float16`) with its identity manifest.

#### Manifest, compile and publication

- Pooled `NeuralShader : ShaderData` stores one `ShaderUnit` under
  `ShaderType::NEURAL`: `code` is the editable Python draft, `m_compiledCode`
  is the last explicitly published source, and `neuralManifest` is the ordered
  typed `NeuralManifest` published with it; `spv` and `graph` are unused. The
  manifest participates in shader validation, serialization, versioning and
  registration. Upload carries source and manifest through the same
  `UploadShaderRequest`/`ShaderGPU` path as GLSL shaders (no SPIR-V or Vulkan
  module), and graph requests carry only `{uid, version}`.
- `shader.compile()` raises `CompileNeuralShader`. `ShaderController` calls the
  Editor's `NeuralManifestExtractor` callback, which `ApplicationCore` wires to
  `PythonRuntime::Call("neurus.render.neural.runtime", "describe", source)`.
  `runtime.describe` executes the source in an isolated namespace, requires a
  `NeuralPass` subclass of `Pass`, instantiates it and serializes its ordered
  declarations as JSON without calling `forward`. The Editor parses and
  validates that JSON with `ParseNeuralManifest`; Editor and Shader remain
  Python-free and never inspect Python source or ASTs.
- `SetNeuralCompiledProgramOp` records before/after `NeuralProgram{source,
  manifest}`. Forward compile and undo/redo replay share `ApplyNeuralProgram`,
  which publishes the program and reconciles every graph consumer; `SetNeuralCodeOp`
  records draft source edits separately. A failed extraction or validation
  leaves the previous compiled source, manifest and sockets intact and reports
  the error; a failed socket reconciliation restores the previous program; a
  rejected publication keeps the last working GPU graph and the authored
  draft. Publication rejects uncompiled edits (`IsCompileDirty()`), an invalid
  manifest, or sockets that do not match `NeuralPassPorts` / the resident
  upload, and the uploader repeat-checks version, source, manifest and authored
  sockets on the render side.
- `EffectivePassPorts("NeuralPass")` returns `CPUPorts` built from
  `NeuralPassPorts(manifest)`: image inputs are required
  `sampler2D`/`usampler2D` ports at binding/location 0, camera inputs are
  required `CameraUBO`, buffer inputs are required
  `StorageBuffer`/`UniformBuffer`, and image outputs are `image2D` with the
  manifest's `GraphOutputTag` (`GraphExtent::Render`, `GraphLayers::Single`).
- `ValidateNodeInterface`, `ValidatePassShader`, `DiagnoseShader` and
  `ValidateCPUGraph` validate neural sockets and edges against the manifest.
  `ReconcilePassPorts` uses the dynamic branch: sockets match by exact
  name/type/tag (not by role alias), connected obsolete sockets and selected
  obsolete outputs are preserved as diagnostics, unconnected obsolete sockets
  are removed, new sockets are added, and matching scene-output endpoints and
  display aliases follow their sockets. `GraphEditController` treats draft
  diagnostics on the neural node being compiled or assigned like custom-compute
  drafts; unrelated diagnostics still block publication.

#### Python declaration API

`Pass.__init__` declares the manifest with these methods:

- `def_input(name, *, shape, dtype=None, format=None, usage=None)` declares a
  required image input. `shape` is symbolic with the format's channel count
  (`(H, W, 4)` or `(H, W, 1)`) and symbols must agree across all ports of an
  invocation. `format` selects a graph format from `QueryNeuralFormat`; when
  omitted it is inferred only when unambiguous (`float16` 4-channel ->
  `rgba16f`, `uint8` 4-channel -> `rgba8unorm`, `uint8` 1-channel -> `r8unorm`,
  `uint32` 1-channel -> `r32uint`, `float32` 1-channel -> `r32sfloat`);
  ambiguous or unsupported combinations require `format`. `dtype` is the
  model-facing dtype, defaults to the format's storage dtype, and may be any
  standard dense Torch dtype independent of storage. `usage` defaults from the
  format and must be compatible (`depth_sampled` only for `d32sfloat`;
  `color_sampled`/`storage_sampled` otherwise).
- `def_output(name, *, shape=None, dtype=None, like=None, format=None, usage=None)`
  declares an image output; neural outputs cannot be buffers or cameras.
  `like=` copies the referenced input's model dtype, shape, format and usage
  and cannot be combined with the other spec arguments.
- `def_camera(name="camera")` declares a required `CameraUBO` input; the name
  is any valid identifier, multiple cameras are allowed, and camera inputs
  share the input namespace with images and buffers.
- `def_buffer_input(name, *, type="StorageBuffer", shape, dtype)` declares a
  required read-only `StorageBuffer`/`UniformBuffer` input. `dtype` is the
  actual tensor layout dtype and must be bridge-supported (`float16`, `float32`,
  `float64`, `bfloat16`, `int32`, `int64`, `uint8`, `uint32`, `bool`); buffers
  are copied through Bridge transport buffers and never cast.

| Format | Storage dtype / channels | Input socket | Default output usage |
|---|---|---|---|
| `rgba16f` | `float16`, 4 | `sampler2D` | `storage_sampled` |
| `rgba8unorm` | `uint8`, 4 | `sampler2D` | `storage_sampled` |
| `rgba8srgb` | `uint8`, 4 | `sampler2D` | `color_sampled` |
| `r8unorm` | `uint8`, 1 | `sampler2D` | `storage_sampled` |
| `r32uint` | `uint32`, 1 | `usampler2D` | `storage_sampled` |
| `r32sfloat` | `float32`, 1 | `sampler2D` | `storage_sampled` |
| `d32sfloat` | `float32`, 1 | `sampler2D` | `depth_sampled` |

Names are unique within the shared image/camera/buffer input namespace and must
be valid identifiers other than the executor-reserved `outputs` and
`output_storage_dtypes`; the output namespace is separate, so an input and an
output may share a name.
Image inputs connect to pass-produced physical images of the matching format,
compatible usage, render extent and single layer, with matching sampler type
(`usampler2D` for `r32uint`); unconnected required inputs on an active node are
errors. Camera inputs must connect from a Camera data node's `camera` output;
buffer inputs must connect from a data-node output of the same port type
(`StorageBuffer`/`UniformBuffer`), and only data-node providers are valid
sources. Outputs carry manifest tags and fan out normally; they may feed other
passes, including other neural image inputs when formats match. The Shader
Editor shows only Python code for this node.

#### Per-port execution and Bridge transport

`NeuralPass` stores ordered per-port records from the manifest. Each image port
holds its graph `Image*`, a shared Bridge transport lease
(`std::shared_ptr<bridge::ExternalBuffer>`, acquired through
`RenderCache::AcquireNeuralBuffer` with key `keyPrefix::Input::<name>` or
`keyPrefix::Output::<name>` so multiple neural nodes never share pool keys),
extent, channels, bytes per pixel, format and `TensorSpec`. Each buffer input
holds its tracked source `Buffer*`, descriptor, logical byte size, shared Bridge
transport buffer keyed `keyPrefix::Buffer::<name>`, and `TensorSpec`.

`RenderGraph::Execute` calls `NeuralPass::SetNeuralBackend(neural->selection)`
on both the sequential and parallel execution paths before
`PrepareGraphFrame()`, so every transport buffer acquired through
`RenderCache::AcquireNeuralBuffer()` uses the resolved
`bridge::BackendSelection`.

On the render thread `PrepareGraphFrame()` validates every image port's format,
usage, single layer, render extent and matching extents across ports (including
the depth aspect for `d32sfloat`), computes per-format byte sizes, acquires one
pooled transport buffer per image port, leaves camera input bindings unbound,
and resolves buffer ports. Buffer preparation validates the descriptor and tracked
data-node buffer, resolves `VK_WHOLE_SIZE` against the buffer size and rejects
zero logical bytes; the manifest shape resolves against the logical byte size
(static dimensions must be positive and non-overflowing, exactly one dynamic
symbol is supported, repeated occurrences require an exact integer root, the
byte size must divide by the static unit and yield a positive dimension within
`int64`, and the resolved tensor byte size must equal the logical byte size). A
light SSBO such as `pointLights` therefore resolves `("N", 12)` float32 from
`count * 48` bytes, independent of the buffer's larger capacity. It then
acquires a transport buffer for that logical size. Each input/output binding
carries `ExternalBuffer::View()` and the resolved `TensorSpec`; a failure clears
pending state and rethrows.

`RecordRead` calls `ExternalBuffer::RecordImageToBuffer` for each image input
and `ExternalBuffer::RecordBufferToBuffer` (source buffer at descriptor offset,
logical byte size) for each buffer input; `RecordWrite` calls
`ExternalBuffer::RecordBufferToImage` for every output. Image copies pass a
`bridge::ExternalImageCopyRegion{image, format, aspectMask, extent}` (defaults
`VK_NULL_HANDLE`, `VK_FORMAT_UNDEFINED`, `VK_IMAGE_ASPECT_COLOR_BIT`, `{0, 0}`).
Bridge validates the non-null command buffer and image, nonzero extent, a
supported format whose exact extent × bytes-per-pixel matches the transport
buffer size, and an aspect mask matching the format: depth aspect
(`VK_IMAGE_ASPECT_DEPTH_BIT`) for `d32sfloat` (`VK_FORMAT_D32_SFLOAT`) and color
aspect (`VK_IMAGE_ASPECT_COLOR_BIT`) for color formats. Each image copy records
one tightly packed mip-0 single-layer `vk::BufferImageCopy` for that extent;
buffer copies record one `vkCmdCopyBuffer` of the logical byte size. The graph's
`TransferRead`/`TransferWrite` transitions leave caller images in
`VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL` (inputs) or
`VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL` (outputs) before these calls; Bridge
records no image barriers, only the barriers for its own internal transport
buffers. The pass records no barriers, no image/buffer state and no
`vk::BufferImageCopy` itself. The graph still plans normal-resource ordering
around these calls. Every output must be prepared before `MarkOutputReady()`
permits `RecordWrite`, and `MarkOutputReady()` is called only after inference
succeeds.

`RenderGraph::MakeNeuralRequest` reads `CameraGPU::GetData()` once per request
and copies the active frame matrices into every camera input binding of that
pass; all camera inputs of one pass share that snapshot, and `NeuralPass` owns
no camera state, camera UBO or extra GPU resource. The executor copies the raw
column-major matrices into a CPU float32 DLPack producer shaped `(2, 4, 4)` per
camera input; the runtime always moves it with `.to(device)`, transposes the
two slices and passes `Camera` instances whose row-major `view_proj`/`view`
match the shared `CameraUBO`.

`NeuralPass` declares no accesses for Bridge internal transport buffers. For
each normal source buffer input, `CollectGraphAccesses` adds
`GraphBufferAccess{trackedSource, GraphBufferUsage::TransferRead,
GraphAccessPhase::NeuralRead, GraphAccessTiming::Before}` so the graph
synchronizes the normal SSBO before Bridge copies it, and suppresses the static
`ShaderRead`/`Pass` access plan entry for a NeuralPass buffer input. Image-port
accesses are `GraphPortAccessOverrides` (`TransferRead` in `NeuralRead`,
`TransferWrite` in `NeuralWrite`); the graph plans and emits every image
transition and source-buffer barrier, while Bridge owns the barriers for its
internal buffers. `NeuralPass` emits no `HostRead`/`HostWrite`/`ExternalRead`/
`ExternalWrite` buffer accesses and remains self-managed with no Vulkan
descriptor bindings for its ports (`SelfManagedBindings()` returns `{0}` and
`GetIO()` is empty).

#### Request, executor and runtime

`RenderGraph::Execute` splits each neural node into `NeuralRead` and
`NeuralWrite` phases: the read submission records the image-to-buffer and
buffer-to-buffer copies through Bridge, emits `neuralReadAfter`, submits with
the graph neural timeline and waits on the host; inference runs; the write
command buffer emits `neuralWriteBefore`, records the Bridge copy-back, emits
`neuralWriteAfter` and downstream passes follow.
`MakeNeuralRequest` fills a `render::NeuralPassRequest` with the compiled
source, ordered `inputs` (`name`, `kind` = `Image`/`Camera`/`Buffer`, image
`view`/`TensorSpec`, model dtype, camera snapshot) and ordered `outputs`
(`name`, `view`, `TensorSpec`, model dtype), plus the resolved `selection`,
`preference` and device UUID. A graph may contain multiple `NeuralPass` nodes
with independent connections; each is resolved independently.
`DeferredRenderer` only calls `RenderGraph::Execute` like any other graph and
needs no neural-specific split path.

`NeuralExecutor` validates the request, imports every request view (Bridge
transport buffer views for image/buffer ports) through Neurus-Bridge's C++
`ImportExternalMemory(selection, view, TensorSpec)`, builds the port-layout JSON
(`inputs`: ordered `name`/`kind`/`model_dtype`; `outputs`: ordered
`name`/`model_dtype`/`storage_dtype`), exports each import and each camera CPU
`TensorBuffer` `(2, 4, 4)` float32 as a DLPack capsule, and calls
`PythonRuntime::CallWithDLPack("neurus.render.neural.runtime", "run",
[source, backend, device_index, port_layout_json], producers)`. Producers are
ordered inputs in manifest order (image/buffer imports and camera buffers)
followed by outputs in manifest order. The runtime receives only those four
strings and the producers: it wraps each with `torch.from_dlpack`, validates
device and dtype, converts image inputs only when the storage dtype differs
from the declared model dtype, leaves buffer inputs in their storage layout
without dtype conversion, always moves camera producers `.to(device)` and
decodes `Camera`, validates target image outputs against their expected storage
dtype, and calls `PassExecutor.execute_into` with the named inputs/outputs and
`output_storage_dtypes` so output `.to(target.dtype)` happens only when the
validated model result dtype differs from the target storage dtype. Model
implementations must not retain input or output tensors past the call: their
transport-buffer leases are released when `execute_into` returns. Executor
cache state remains keyed by source/backend/device. Bridge import validates
view kind, backend and size directly; malformed requests or invalid imports
throw `std::invalid_argument` (wrapped with the `NeuralPass:` prefix). Import
leases and exported managed tensors stay alive until after
`bridge::Synchronize(selection)` on both success and failure; a synchronization
error on the success path propagates. There is no CPU pass-through fallback:
any backend resolution, import, runtime, validation or write-back error logs,
calls `NeuralPass::Cancel()`, and rethrows on CPU and CUDA alike, so the frame
is cancelled and the output graph images are never written.

#### Backend selection and transport buffers

The Neural page in Preferences stores `neural_backend`. `DeferredRenderer`
resolves it through the renderer-owned `render::NeuralPassExecutor` callbacks
(`resolveBackend`, `isAvailable`, `run`, `synchronize`,
`synchronizePrevious`): it resolves once on render-graph publication, backend
control or executor wiring and stores the concrete CPU/CUDA
`bridge::BackendSelection`; `RenderGraph` carries that selection into every
neural request and never queries availability. `NeuralExecutor` calls
Neurus-Bridge's stateless `SelectBackend`, cross-checks torch's CUDA device
count and implements the callbacks; `synchronize` waits the current selection
and `synchronizePrevious` waits the evicted selection once before clearing it.

`DeferredRenderer` holds no `VulkanInteropPlan`, storage-mode or
external-handle fields. For a CUDA result it asks only
`RenderCache::SupportsNeuralBackend(resolved)` (delegating to
`ExternalBufferPool::Supports`, which requires transfer-buffer exportability
and a nonzero handle type from `QueryVulkanInterop`); when false it falls back
to CPU with one generic log line. CPU and CUDA both copy images and SSBOs
through Bridge-owned transport buffers; there is no lighting storage-mode
switch or emergency buffer-recreation path. When the resolved selection
changes, the renderer drains in-flight frames, invokes the
evicted/previous-selection synchronization callback while the old pool is still
live, replaces `r_neuralSelection` and calls
`RenderCache::ClearNeuralBuffers()`; a synchronization failure keeps the
previous selection and buffer pool (logged). On a scene-extent resize the
renderer drains in-flight frames, synchronizes the current neural selection,
clears the neural pool and screen-space resources; a synchronization failure
keeps the pool. A saved CUDA choice on an unsupported device resolves to CPU
and remains visible in Preferences; changing the preference restarts scene
sampling through a render-thread control. `VulkanContext` asks Neurus-Bridge
for the interop plan and enables the returned device extensions.

External Vulkan/accelerator timeline semaphore waits and signals are future work;
the current timeline is waited on by the host. Neurus-Bridge owns stateless
backend selection/import services, transport-buffer allocation/mapping/export,
copy recording, internal-buffer barriers and pooling; Neurus owns its normal
Vulkan resources, graph image transitions and normal-resource barriers, command
submission, host waits, pool drain/synchronize/clear and neural dispatch. Metal
has no GPU sharing backend yet and uses CPU host mapping.

A pass no longer hand-writes its set layout. Renderer reflection reads the metadata copied by the shader upload request and merges binding numbers, descriptor kinds, stage masks and array counts into Vulkan bindings, including `PARTIALLY_BOUND` for the light SSBOs. Push-constant ranges derive from the same uploaded metadata. Values stay pass-owned; every current push constant is per-mesh, per-light, per-frame or per-selection. Scene pass constructors consume cached GPU shader modules and own their pipelines; graph mapping never reads mutable CPU shader IR or bytecode.

The graph writes the descriptors. Compilation turns image input sockets and storage-image output sockets into `GraphImageBinding`s and camera edges into buffer bindings. At execution, each camera binding resolves the connected Camera source's active-frame buffer and uses the consumer's declared binding number. Connected data-node image inputs write the provider's pre-resolved descriptor (`PassResources::InputImageDescriptor`) instead of the pass sampler; data-node buffer inputs resolve the provider's buffer descriptor. `WritePassBindings` also adds pass-owned buffers (`CollectGraphBuffers`), which carry only pass-local constants such as SSAO params/noise and the shadow face-VP table. A pass reads its images by port name from `PassFrame::resources`, never by `AttachmentName`.

Two exceptions are explicit:

- `ShadowIntensityPass` allocates one set per shadow-casting light and writes it inside the light loop. The topology sees one output port; `SelfManagedBindings()` keeps the graph away from bindings 0, 1 and 2.
- `GeometryPass` builds per-mesh pipelines from user shaders with their own layouts; the graph writes its connected camera UBO.

## Resource access and barriers

Passes declare what they access; `RenderGraph` owns every layout transition,
fallback clear and ordering edge for frame-executed graph resources. A pass
contributes accesses from four sources:

- port-derived defaults: a connected sampler input reads as `SampledRead`, or
  `DepthSampledRead` for a depth format; a storage-image output writes as
  `StorageWrite`; a `d32_sfloat` output is a `DepthAttachment`; every other
  connected image output is a `ColorAttachment`; logical outputs, untagged
  outputs and `CameraUBO` produce no image access;
- `GraphPortAccessOverrides()`: replaces the default usage or phase for a named
  port and may attach a `clearWhenUndefined` clear value;
- `CollectGraphAccesses(frame, images, buffers)`: appends per-frame extra image
  and buffer accesses outside the pass's regular ports, such as per-light shadow
  maps, overlay attachments and transfer buffers;
- `NeuralPass`: declares per-port accesses split into `NeuralRead` and
  `NeuralWrite` phases. Image ports override the graph image access to
  `TransferRead`/`TransferWrite`; normal source buffer inputs add `TransferRead`
  with `NeuralRead`/Before timing so the graph synchronizes the SSBO before
  Bridge copies it, and suppress the static `ShaderRead`/`Pass` access. Bridge
  internal transport buffers are never graph resources and declare no accesses;
  the pass emits no `HostRead`/`HostWrite`/`ExternalRead`/`ExternalWrite`
  buffer accesses. `PrepareGraphFrame()` acquires transport buffers and
  resolves source buffers before planning.

`GraphAccess.hpp` defines the usage, phase and timing enums and the helpers
that map them to required image/buffer states.

`RenderGraph::Compile()` also compiles and caches a `RenderExecutionPlan` keyed
by logical resource identities (`node/port` keys). It stores the compiled node
slots, static port-derived accesses and overrides, and is invalidated with the
compiled order. `Execute()` does not re-derive port access
from the topology each frame: it resolves the plan's keys to concrete
`Image*`/`Buffer*` resources (including data-node provider outputs), runs
`PrepareGraphFrame`, appends `CollectGraphAccesses` dynamic requests, groups
accesses by phase and calls `PlanGraphBarriers`.

`PlanGraphBarriers` tracks each resource state from `Image::State()` /
`Buffer::State()`, emits a pre-barrier for every write (including same-state
writes), emits each layout transition before the consumer access from the
actual previous state, attaches `clearWhenUndefined` as a clear in
`TransferDst` followed by a transition to the required state, and derives
forward-only `workPredecessors` and `barrierPredecessors` edges. A read that
shares a transition waits on the transition owner through a barrier predecessor
rather than duplicating the transition. Sequential execution emits
`passBefore -> Record -> passAfter` around a normal node; for `NeuralPass` it
emits `neuralReadBefore -> RecordRead -> neuralReadAfter` before the readback
submission ends and `neuralWriteBefore -> RecordWrite -> neuralWriteAfter` in
the restarted write command buffer. `Execute()` calls `CommitGraphBarrierPlan`
to commit final image and buffer states only after every node recorded
successfully. Before a sequential neural pass runs inference, its completed
readback submission also commits the phases already executed (earlier nodes and
that node's read half), so a retry after a request or inference failure keeps
the states the submitted command buffer actually reached; the parallel path
commits final states only on success.

A pass `Record`/`RecordRead`/`RecordWrite` must not call
`Barrier::Transition` for any frame-executed graph resource, nor read
`Image::State()` to decide barrier or layout behavior. Pass-local constants
(SSAO params/noise buffers, the shadow face-VP table) remain pass-owned
descriptor writes. Resources used outside graph execution - one-shot uploads and
the IBL bake, the swapchain present blit, screenshot/readback utilities and
upload helpers - remain utility-owned and keep the tracking barrier helpers.

Overlay passes declare their `RenderCache` attachment accesses explicitly in
`CollectGraphAccesses`; `OverlayCopyPass` attaches `clearWhenUndefined` to its
scene-tail and selection-mask reads, so the graph owns the overlay fallback
clear. `OverlayEngine` performs no pre-graph fallback clear.

## Parallel execution

`RenderGraph::Execute` has a sequential entry (`SequentialExecute`, into the
caller's command buffer) and a parallel entry (`ParallelExecute`, selected when
a `RenderGraph::ParallelExecution` service is supplied). The DeferredRenderer
uses the parallel entry for the scene graph; the overlay graph remains
sequential into the frame command buffer.

The parallel path plans every active pass node on the render thread: resources
are resolved, images allocated, descriptors written, `PrepareGraphFrame` runs,
static plan accesses plus dynamic requests are resolved, `PlanGraphBarriers`
produces phase ops and predecessor edges, and profile sections are reserved in
compiled order. Each pass node then records into its own primary command buffer
on a worker thread driven by `Graph<>::ParallelTraverse`.

The planner's `workPredecessors` and `barrierPredecessors` feed both
`TraversalHook::extraPredecessors` edges and GPU timeline waits. Shared pass
instances and duplicate `NeuralPass` nodes are additionally serialized in
compiled order; all other independent branches may record concurrently, and
resource ordering comes from the planner's predecessor edges rather than a
blanket last-image-writer conflict serialization.

A node with `passBefore` or `neuralReadBefore` phase operations submits a
barrier-only prelude command buffer first. The prelude waits on predecessor work
timelines and signals an intermediate value on the node's timeline; the node's
work command buffer waits on that prelude value. A node with no prelude
operations submits its work directly. Readers that share a transition wait on
the transition owner's prelude value rather than its work value, so read-only
fan-out can run concurrently with the owner's work. `barrierPredecessors` wait
on the predecessor's prelude value (or its work value when the transition is
not a prelude); `workPredecessors` wait on the predecessor's work value.
`neuralWriteBefore`/`neuralWriteAfter` are recorded inline in the restarted
neural write command buffer, while `neuralReadAfter` is recorded after
`RecordRead` before that submission ends.

Each graph node owns a timeline semaphore. A submission waits on the
prerequisite timeline values and signals its own next value. Independent GPU
work may overlap, while dependent work retains graph order.
`Graph<>::TraversalHook` supplies both node filtering (the traversal walks the
generic graph, including data and inactive nodes) and the planner-derived extra
resource-ordering edges. `NeuralPass` nodes submit their read half, wait for
host readback, run inference, and submit the write half before signalling
completion, matching the sequential orchestration.

`RenderGraph::Execute` returns the completion waits (`ExecutionResult::waits`)
for the active nodes, using each node's final work timeline value.
`DeferredRenderer` appends them to its frame submission alongside the swapchain
acquire semaphore, so the overlay, final blit and frame fence observe every
scene pass without stalling the render thread on the GPU.

## Ownership boundary

- The Editor owns the project pool, independent node definitions and nullable active graph and config pointers. `RenderManager` posts `render::MakeCompileRenderGraphRequest` - an owned graph clone with independent definition copies whose node shader references are replaced by a `{uid, version}` map - or a null request for the built-in. A document that fails CPU validation posts nothing, so the previous graph keeps drawing.
- Renderer: owns `PassFactory`, the uploader, the runtime `RenderGraph`, the compiled execution/binding plan, the barrier plan and every GPU resource. It never calls back into the Editor and never reads the Editor's pool.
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
- `test/render/test_render_graph.cpp`, `test_pass_factory.cpp`, `test_pass_bindings.cpp` - port sockets, factory, binding plan, compiled execution-plan caching/invalidation, sequential and parallel barrier emission, final state commit, read-fan-out prelude dependencies, and parallel node submission with timeline completion waits.
- `test/render/test_graph_access.cpp`, `test/render/test_graph_barriers.cpp`, `test/render/test_data_resources.cpp` - access classification, planner transitions/read fan-out/WAW/clear/host-external buffer rules/phase separation and cycle-free edges, and data-node output resolution.
- `test/render/test_render_graph_pipeline.cpp` - the first frame without a project document uses the cached graph of seven rendering passes and four data nodes; explicit documents remain renderable, edited topology is followed, and a bad upload keeps the last good graph.
- `test/render/test_pass_*` - direct pass tests use `RecordPass`, which writes the same graph-owned bindings and runs the barrier planner and phase emission production uses.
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
