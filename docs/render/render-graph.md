# Render Graph

The deferred pipeline is a document the Editor owns and the renderer uploads onto a runtime DAG. A node is a rendering pass or a resource source such as Camera. Its sockets declare the resources it consumes and produces; output tags describe image allocation or a logical dependency. The uploader maps the document onto the GPU graph through a `GraphMorphism`, so a node or edge the renderer cannot reproduce is reported instead of silently dropped.

## The document

Node aliases, socket aliases and graph selection use `archive::Optional` to load
missing fields with empty defaults. Topology and shader references retain their
normal loading rules. Present malformed display metadata is rejected.

The CPU document, `RenderGraphData`, derives from `UID` and `Graph<CPUPort, CPUNode>`. The editor keeps the authored graph in the resource pool. The built-in default and published snapshots use the same type and stay outside the pool.

- a node payload, `CPUNode`, holds the pass kind, a `PassShaderRef` and the graph-editor position and width. `Graph::Node::name` is the document id. Hover over either card side and drag to change its width; the layout edit is undoable and does not compile the graph.
- a socket payload, `CPUPort`, mirrors one shader port (name, direction, GLSL type, binding, location), and an output additionally carries a `GraphOutputTag`;
- an edge is an ordinary `Graph` connection, so there is no string reference between nodes. The saved form keys each edge by node name and port.

`GraphOutputTag` (`src/asset/data/render_graph/GraphOutputTag.hpp`) is the closed set described in [Resources](#resources).

`RenderManager` holds a nullable `ResourceRef<RenderGraphData>` selecting the active graph. Without an authored graph, the effective topology comes from `BuiltInRenderData`. Reading the graph leaves the pointer null. Calling `neurus.render.graph.create()` copies the built-in topology into the pool and selects it. Rendering passes initially use built-in shaders; the Camera source has no shader.

The pool stores each authored graph's nodes, input and output sockets, output tags, edges and selected scene outputs in its `topology` record. `GraphComponent` saves the active UID in `proj_render_graph`, omitting that key when the pointer is null. `RenderGraphData` restores the saved sockets and connections, resolves shader UIDs through the pool, and reports missing shaders or discrepancies between saved sockets and shader declarations. A shader diagnostic preserves the saved topology. `GraphComponent` selects the graph by UID. The editor prepares it for rendering at the end of loading. See [Project Serialization](../asset/project-serialization.md#optional-config-and-render-graph).

`RenderManager::ResetConfig()` clears the stored config pointer. `ResetGraph()`
clears the stored graph pointer while preserving config. New-scene creation calls
both explicitly. During project loading, present config fields are restored with
per-field defaults; an absent config stays null. `FinishLoad()` publishes the selected graph or
uses the built-in graph when there is no selection. Read-only queries and rendering never materialize
project defaults. Explicit edits create stored data, and undo can restore absence.

Explicit project shaders remain pooled, and live nodes own references to them. Publication builds an owned, unpooled clone and records each node's selection as a plain `render::PublishedShader {uid, version}` value in `render::CompileRenderGraphRequest::shaders`, then clears every clone node's shader reference so no pooled `ResourceRef` reaches the render thread. The project selection keeps its original UID. CPU preparation deduplicates selected shaders by UID and posts owned `render::MakeUploadShaderRequest` payloads before graph compilation. The renderer resolves the published UIDs against the GPU cache and rejects a selection whose resident version, type or stage set fell behind the upload. Null shader selections follow built-in recipes through CPU preparation, upload and caching. Rendering never calls back into the Editor or changes which project values are serialized.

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
3. The morphism policy uses `PassFactory` to obtain a pass instance from the selected shader UID or the built-in recipe. It returns a pass body for each node and a runtime port for each socket. The morphism adds those payloads to the graph and connects the mapped sockets.
4. The morphism checks that the mapping is total and preserves edge endpoints. `RenderGraph::Compile()` caches the execution order and binding plan.

A failure leaves the previous graph drawing and is reported through `LastGraphReport()`. The renderer tracks a compile key made from the published topology hash and shader cache generation. An upload under the same shader UID refreshes the graph even without a new document, but a changed version needs a matching republished request: the guard rejects a document whose published version no longer matches the resident upload. The public scene outputs select the live subgraph. Connecting Compose directly to scene color bypasses FXAA. Reconnecting the FXAA output restores it. Both edits retain all eight default nodes and their internal connections.

## The runtime graph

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
Use **Shift+A → Camera** or `g.add("Camera", id="another_camera")` to create a
source. Camera nodes have no shader or GPU dispatch; each exposes the active
frame camera. An active pass with a disconnected camera input cannot publish,
and camera buffers cannot connect to image sockets or scene outputs. The graph
writes the buffer descriptor only for a valid connection. No script upload is
needed. The buffer contains the current frame's `projection * view` and `view`,
including camera movement and viewport aspect changes. Matrices
are column-major float32, at byte offsets 0 and 64. Arrays, row-major matrices,
different offsets and other uniform blocks are rejected before publication.

Saved graph records without a version are read as version 1 and upgraded to
version 2 by adding the Camera source and geometry camera sockets and edges.
Existing node names, ordering and connections are preserved; a unique source
name is chosen when `camera` is occupied. Custom pass inputs remain explicit
authoring choices. Version 2 records and individual node history restores preserve
intentionally disconnected camera sockets so they can be diagnosed and repaired.

### Screen-space reflection example

`res/shaders/compute/ssr.comp.glsl` is a working custom compute effect that uses
both CameraUBO matrices. Install it in a default graph with
`res/scripts/ssr.py`. The script creates an editable `ssr` node and publishes all
connections in one undo step:

```mermaid
flowchart LR
    camera[Camera] -->|camera: CameraUBO, binding 7| ssr[SSR custom compute]
    geometry[Geometry] -->|position, normal, material, albedo| ssr
    lighting[Lighting] -->|linear HDR color| ssr
    ssr -->|reflected HDR color| compose[Compose]
    compose --> fxaa[FXAA]
```

| SSR input | Producer | Binding |
|---|---|---|
| `sceneColor` | `lighting.outputImage` | 0 |
| `worldPosition` | `geometry.gPosition` | 1 |
| `viewNormal` | `geometry.gNormal` | 2 |
| `metallicRoughness` | `geometry.gMetallicRoughness` | 3 |
| `albedo` | `geometry.gAlbedo` | 4 |
| `camera` | `camera.camera` | 7 |

The `outputImage` storage image at binding 5 feeds `compose.gHDRColor`, before
gamma correction. The shader reflects the camera-to-surface direction about
the view-space normal, rotates the ray into world space with `camera.view`,
and projects samples using `camera.viewProj`. It compares ray depth against
visible G-buffer positions, refines front-to-back crossings, and blends sampled
HDR radiance using Fresnel and confidence. Background pixels and missed rays
retain their input color and alpha. Camera motion, FOV and viewport changes
update the connected buffer each frame without recompilation.

For a visible demonstration, start this checkout's app with `--session ssr-check`
and run these commands from the repository root:

```text
neurus --session ssr-check project new --force
neurus --session ssr-check script run --file res/scripts/ssr_scene.py
neurus --session ssr-check script run --file res/scripts/ssr.py
```

The scene script hides existing meshes, adds a floor with metallic 1.0 and
roughness 0.06, a red panel and
blue sphere, and configures a camera and the default project's lighting. Its
edits are undoable. To compare without SSR while keeping the node, reconnect
`lighting.outputImage` to `compose.gHDRColor`; reconnect `ssr.outputImage` to
restore it. Move `SSR Camera`, change its FOV or resize the viewport to check
that the reflections follow the camera. The automated GPU test also compares
reflected regions with independent ray/plane intersections after these changes.

This is a bounded single-layer SSR example: 96 march steps, six crossing
refinements and a maximum ray length of 12 world units. It rejects self-hits and
back faces, and fades near screen edges, rough surfaces and the distance limit.
It cannot recover off-screen or occluded surfaces; thin geometry can be missed,
and no temporal filtering or rough-reflection convolution is provided. It
samples lighting before Compose adds emission, so it does not reflect that
later emission contribution. Quality constants are editable in the shader.
Activation is controlled by graph wiring; the existing `render set --ssr`
configuration values do not install or enable this example.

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

A pass no longer hand-writes its set layout. Renderer reflection reads the metadata copied by the shader upload request and merges binding numbers, descriptor kinds, stage masks and array counts into Vulkan bindings, including `PARTIALLY_BOUND` for the light SSBOs. Push-constant ranges derive from the same uploaded metadata. Values stay pass-owned; every current push constant is per-mesh, per-light, per-frame or per-selection. Scene pass constructors consume cached GPU shader modules and own their pipelines; graph mapping never reads mutable CPU shader IR or bytecode.

The graph writes the descriptors. Compilation turns image input sockets and storage-image output sockets into `GraphImageBinding`s and camera edges into buffer bindings. At execution, each camera binding resolves the connected Camera source's active-frame buffer and uses the consumer's declared binding number. `WritePassBindings` also adds pass-owned buffers (`CollectGraphBuffers`) and external images (`CollectGraphExternalImages`). A pass reads its images by port name from `PassFrame::resources`, never by `AttachmentName`.

Two exceptions are explicit:

- `ShadowIntensityPass` allocates one set per shadow-casting light and writes it inside the light loop. The topology sees one output port; `SelfManagedBindings()` keeps the graph away from bindings 0, 1 and 2.
- `GeometryPass` builds per-mesh pipelines from user shaders with their own layouts; the graph writes its connected camera UBO.

Barriers remain pass-owned: a pass transitions the resources it is about to use and leaves its outputs in its own write state. Graph-owned barriers are out of scope.

## Ownership boundary

- The Editor owns the project pool and the nullable active graph and config pointers. `RenderManager` posts `render::MakeCompileRenderGraphRequest` - an owned clone whose node shader references are replaced by a `{uid, version}` map - or a null request for the built-in. A document that fails CPU validation posts nothing, so the previous graph keeps drawing.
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
- `test/render/test_render_graph.cpp`, `test_pass_factory.cpp`, `test_pass_bindings.cpp` - port sockets, factory, binding plan.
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
- The RenderGraph drives the profiler around each pass: `BeginFrame` then (`BeginPass`/`EndPass`)* then `EndFrame`. Passes stay unaware of GPU profiling. One `BeginFrame`/`EndFrame` pair covers both graphs, so overlay sections follow scene sections in query order and in the profile's pass list; `Resolve()` reads back the slot about to be reused (after its fence signals) non-blockingly, so results lag CPU data by 1-2 frames by design.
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
