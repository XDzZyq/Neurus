# Render Passes

Neurus renders deferred PBR through a fixed chain of compute and raster passes, from shadow depth through lighting to the scene image, then a separate overlay graph over that image.

## Pipeline order

The pipeline is orchestrated by two RenderGraphs. `DeferredRenderer::r_mainGraph` is the scene graph, built from the published `RenderGraphData`. Each scene pass declares its ports from its shader, `ValidateCPUGraph()` names every document problem, and `GraphUploader::Compile()` maps the nodes and connections onto the runtime DAG through a `GraphMorphism` local to each compile. Passes declare graph resource access through ports, `GraphPortAccessOverrides()` and `CollectGraphAccesses()`; `NeuralPass` also declares `NeuralRead`/`NeuralWrite` phases. `OverlayEngine` owns the overlay graph, which draws the selection outline, debug primitives and gizmo over whatever image the scene graph ends with; it still declares its I/O through `Pass::GetIO()` and `AttachmentName`.

The scene graph maps every authored pass and executes those that contribute to the selected color, depth or object-ID output. A topology edit or a new revision of a selected shader rebuilds the runtime graph. The separate overlay graph reads the selected color and uses depth and object ID for depth-tested overlays and selection outlines when available. Passes declare what they read and write; the graph plans every barrier, fallback clear and ordering edge and writes its descriptors. See [Render Graph](render-graph.md).

The two graphs exchange data only through `RenderCache` attachments, never in place: the overlay copy reads the scene tail, so the converged scene image survives every overlay redraw.

Shadow resources: the per-light depth bundle is a `logical` output tag, an ordering token for maps owned by `LightGPU`. `ShadowDepthPass` and `ShadowIntensityPass` declare their per-light shadow depth and color image accesses through a shared target helper used by both declaration and recording. The shadow intensity is a planned image (`r8_unorm`, `layers: lights`); `GetShadowIntensityArray()` returns it when the default document is compiled, and the legacy lazy array otherwise.

```mermaid
%%{init: {"flowchart": {"wrappingWidth": 320}}}%%
flowchart TD
    subgraph scene["Scene graph - DeferredRenderer::r_mainGraph"]
        direction TD
        shadow["ShadowDepthPass<br/>cubemap (point/spot), ortho (sun)"]
        geometry["GeometryPass<br/>G-Buffer MRT + IDBuffer + Depth"]
        ssao["SSAOPass<br/>AO into an R8 attachment"]
        intensity["ShadowIntensityPass<br/>jittered eval, EMA over the budget"]
        lighting["LightingPass<br/>G-Buffer + AO + shadows -> HDRColor"]
        compose["ComposePass<br/>emission + gamma"]
        fxaa["FXAAPass<br/>only when AA is FXAA"]
        tail["scene tail<br/>ComposedOutput | FXAAOutput"]

        shadow --> geometry --> ssao --> intensity --> lighting --> compose
        compose -->|"no FXAA"| tail
        compose --> fxaa
        fxaa -->|"FXAA"| tail
    end
```

```mermaid
flowchart TD
    subgraph overlay["Overlay graph - OverlayEngine, its own RenderGraph"]
        direction TD
        outline["SelectionOutlinePass<br/>IDBuffer edges -> R8 mask"]
        copy["OverlayCopyPass<br/>scene tail + selection mask"]
        debug["DebugPass<br/>lines, points, wireframes"]
        gizmo["GizmoPass<br/>x-ray guides"]
        blit["Blit to the swapchain<br/>OverlayOutput -> vkCmdBlitImage"]

        outline --> copy --> debug --> gizmo --> blit
    end
```

A **Sample** frame executes both graphs; an **Overlay** frame executes the overlay graph alone over the image the last sample left; an **Idle** frame does neither and acquires no image. See [Temporal Accumulation](temporal.md) for the budget that decides which.

The pass base types live in `passes/Pass.hpp` and `passes/ComputePass.hpp`; the overlay graph and its copy pass live in `overlay/OverlayEngine.hpp`. Each pass reports its own draw/dispatch counts by returning `PassStats` from `Record()`.

### Overlay ordering

The overlays are not part of the scene graph, and that is the point: they draw after the scene's tail, so an overlay-only change never re-runs a scene pass, and no overlay is touched by FXAA. Every overlay primitive that can be antialiased already is, analytically and from real coverage (`overlay_line.frag.glsl` fades one pixel in from the quad edge using the true width, `overlay_point.frag.glsl` fades an exact p-norm distance through `fwidth()`). A luma filter can only re-blur a gradient that was already correct, drag overlay color into neighbouring scene pixels, and soften the hard dash ends that the debug builder deliberately leaves un-`Smooth`ed on a stippled line. The cost is wireframe, whose `PolygonMode::eLine` edges have no distance-to-edge to fade and so were the only primitives FXAA genuinely helped - accepted, since a `DebugMesh` overlay is a diagnostic, not a shipped image. The selection outline is in the same position now: it used to be blended by `ComposePass` and therefore anti-aliased by FXAA, and it is now blended by the copy *after* tone mapping and gamma, like the other overlays.

`OverlayEngine` fixes the `DebugPass` and `GizmoPass` targets at construction (`OverlayOutput`); only the copy's source follows the document, through `OverlayEngine::SetSceneTail()` from the tail the uploaded document chose. The two scene tails stay concrete attachment names rather than an alias shared by both, because the overlay graph still matches producer and consumer sockets by `AttachmentName` and an unwired input is treated as external - which would silently leave the copy unordered. `GetIO()` therefore always declares concrete names the overlay graph can validate. The blit source is `OverlayEngine::OutputAttachment()`, not a pass accessor: the overlay image is the end of the frame whichever overlay pass drew last.

## Shadow depth pass

The shadow depth pass renders per-light depth into `RenderCache` via `GetShadowMap(uid, lightType)`:

- **Point light**: a cubemap geometry pass (6 faces, multiview), far plane `Light::point_shadow_far` (10).
- **Spot light**: the same cubemap path as a point light, with `Light::spot_shadow_far` (100) as its far plane. The cone does not clip the depth pass; `pbr_lighting.comp.glsl` weights the shaded result by `smoothstep(outerCutoff, innerCutoff, dot(dir, -L))` instead, so one shadow map serves the whole sphere and the lobe is pure shading.
- **Sun light**: a 2D orthographic geometry pass (2048x2048, single view).

### Point and spot light shadow projection

- **Format**: `D32_SFLOAT`, 1024x1024 per face, six layers of one `2D_ARRAY` sampled as a cubemap.
- **Geometry pass**: all six faces in a single multiview render pass; `LightPushData` carries the light position and the far plane, and the vertex shader picks the face matrix from `gl_ViewIndex`. Depth is stored as `distance / farPlane` - linear, not clip-space.
- **Far plane**: `Light::point_shadow_far` (10) for a point light, `Light::spot_shadow_far` (100) for a spot light. The eval shader divides by the same constant, so the two agree by construction.
- **Evaluation**: `shadow_eval.comp.glsl` takes one non-compare `samplerCube` lookup per pixel and compares `distance / farPlane - bias` against it. There is no PCF kernel: the softness comes from the temporal accumulation - a 3D jitter on the light position, EMA-blended over `r_sampling_count` frames. See [Temporal Accumulation](temporal.md).
- **Spot cone**: neither the depth pass nor the eval sees the cone. `pbr_lighting.comp.glsl` multiplies the spot lobe by `smoothstep(outerCutoff, innerCutoff, dot(dir, -L))`, so one cubemap serves the whole sphere and the cone is pure shading.
- **Layer budget**: the `ShadowIntensity` array has `RenderCache::MAX_SHADOW_LAYERS` (4) layers shared by point, spot, area and sun lights. Only visible, rendered lights with `use_shadow = true` are eligible. Existing eligible casters retain their layers; pending casters fill the lowest free slots in ascending UID order, independent of light type. Disabling shadows, hiding or removing a light releases its slot. This priority is runtime state and is rebuilt by UID on project load. Overflow lights receive `shadowMapIndex = -1`, remain lit without shadows, and skip both shadow depth and intensity work. The log reports how many eligible lights exceeded the budget.
- **Sun exclusion**: this loop skips sun lights (`LightType::SUNLIGHT`), which the second pipeline and the separate sun orthographic path handle.

### Sun light shadow projection

- **Projection**: orthographic (`glm::ortho()`) with configurable left/right/bottom/top planes and near/far planes.
- **Depth range**: NDC Z in `[0, 1]` (Vulkan convention, requires `GLM_FORCE_DEPTH_ZERO_TO_ONE`).
- **Frustum parameters** (`Light.hpp` static constexpr):
  - `sun_shadow_field = 2.5` - XY half-extent (5x5 unit area centered on camera target)
  - `sun_shadow_near = -10` - near plane (view-space, behind eye)
  - `sun_shadow_far = 30` - far plane (view-space, extended past geometry so depth is not crammed at NDC Z=1.0)
  - `sun_depth_range = 10` - eye distance from ortho center (decoupled from far plane so geometry sits at mid-depth)
- **Eye placement**: `eye = center - sunDir * sun_depth_range` (NOT `* farPlane`, which would place geometry at the far boundary).
- **Push constant**: `SunShadowPushConstants` carries `mat4 lightViewProj` (view x projection).
- **Shadow map resolution**: 2048x2048, `VK_FORMAT_D32_SFLOAT`.
- **Evaluation**: `sun_shadow_eval.comp.glsl` projects the world position into the sun's light space, jitters the UV, and takes one non-compare `sampler2D` lookup, comparing `ndc.z - bias` against the stored depth. Softness comes from the temporal accumulation, not from a PCF kernel.
- **Shadow intensity**: written to the per-light layer in the `ShadowIntensity` 2D array via the `SunShadowIntensityEval` compute shader.
- **Shadow bias**: depth bias read from `RenderConfig::r_shadow_bias` (default 0.02) via `ctx.Frame().Settings()`. The pass states no fallback of its own - it used to hardcode `0.0005f` when no config was published, 40x off the declared default.
- **Algorithm selection**: `RenderConfig::r_shadow` (`ShadowAlg`) reaches the frame through the snapshot, but no pass branches on it yet - the implemented path is `ShadowMapping`, and every light that sets `useShadow` renders through it.

## SSAO pass

- **AO value**: 1.0 = fully occluded (black), 0.0 = no occlusion (lit).
- **Sampling**: hemisphere samples in view-space, random rotation via a 16x16 noise texture.
- **Output**: `VK_FORMAT_R8_UNORM` attachment (`AttachmentName::SSAO`).
- **Lighting**: the ambient term is multiplied by `(1.0 - ao)` so occluded areas receive less ambient light.
- **Radius**: default 0.15 (appropriate for the [-1, 1] scene scale).

## Lighting pass

`LightingPass` is one full-screen compute dispatch that turns the G-Buffer into
`HDRColor`. The shader keeps point, sun, spot, area and IBL contributions in five
functions. In Shader Graph mode, `main()` shows five call nodes; select a function
to inspect or edit its lighting computation and loops.

- **Bindings**: 0-3 are the G-Buffer (`Position`, `Normal`, `Albedo`,
  `MetallicRoughness`), 4 is the `HDRColor` storage image, 7 is `SSAO`, 10 is the
  shadow intensity array, 8 and 9 are the IBL diffuse and specular cubemaps, and
  5 / 6 / 11 / 12 are the point, sun, spot and area light SSBOs from
  `RenderCache::GetLightingCache()`. The four SSBO bindings are
  `PARTIALLY_BOUND`, so an empty light list leaves them unwritten while a zero
  count keeps the shader from reading them. The cubemaps come from the
  `Environment` data node and the LTC tables (`U_LTC1`/`U_LTC2`) from the
  `AreaLightLUT` data node; `LightingData` supplies the four light SSBOs.
  `LightingPass` declares `clearWhenUndefined` overrides on its `U_Irradiance`/
  `U_Prefiltered` (black), `U_AO` (white) and `U_ShadowArray` (black) reads, so
  the graph clears any still-Undefined fallback image.

- **Push constants**: the four light counts, camera position, the view matrix,
  inverse view-projection for the skybox ray, and the `iblEnabled` and
  transparent-background flags.
- **IBL is sampled here, not in a pass of its own.** `IBLPass::Generate()` is a
  one-shot upload utility that builds the diffuse irradiance and specular
  prefiltered cubemaps when an environment is uploaded; its `Record()` is a
  no-op and the scene graph never contains it. The `Environment` data node
  resolves the selected environment's cubemaps, or `RenderCache`'s fallback
  cube when none is selected, for bindings 8 and 9; the graph owns any fallback
  clear.

## Selection outline pass

- **Where it runs**: first in the overlay graph, over the converged scene. It reads the `IDBuffer` the last sample wrote, so it needs no scene pass to redraw an outline.
- **IDBuffer**: reads the `VK_FORMAT_R32_UINT` attachment at binding 0, written by `GeometryPass` (stores `objectId` as a 32-bit unsigned integer per pixel).
- **Edge detection**: 3x3 Laplacian-style kernel over neighbouring IDBuffer pixels. A pixel is highlighted when at least one neighbour has a different `objectId` AND the center pixel's `objectId` matches `activeObjectId` (push constant).
- **Output**: `VK_FORMAT_R8_UNORM` attachment (`AttachmentName::SelectionOutline`) at binding 1. Highlighted pixels = 255 (edge of selected object); all others = 0. `OverlayCopyPass` consumes it.
- **Push constant**: `uint32_t activeObjectId` - read inside `Record()` from `ctx.Frame().activeObjectId`, the value the producer resolved from the scene's `selections.GetActiveObject()`. This was the renderer's last live dereference of a scene `ObjectID` pointer; the snapshot carries the id as a value instead. When `activeObjectId == 0` (nothing selected), the shader early-outs (no highlight is written).

## Overlay copy pass

`OverlayCopyPass` (`overlay/OverlayEngine.hpp`, shader `compute/overlay_copy.comp.glsl`) seeds `OverlayOutput` from the scene tail and blends the selection highlight onto it. It is the pass that makes an overlay-only frame possible: the converged scene image is never written in place, so a redraw always starts from a clean copy rather than from whatever the previous overlay frame left on screen.

- **Bindings**: scene tail at binding 0 (combined image sampler), the R8 outline mask at binding 1, `OverlayOutput` at binding 2 (storage image, `R16G16B16A16_SFLOAT`).
- **One dispatch, not two**: copy and blend are the same pixel-wise operation, and splitting them would mean sampling `OverlayOutput` while storing to it - a feedback loop Vulkan leaves undefined. The shader is a no-op `mix` for mask value 0, so unselected pixels copy exactly.
- **Source**: `SetSource()` picks `ComposedOutput`, or `FXAAOutput` when FXAA is on. `OverlayEngine::SetSceneTail()` sets it from the tail the uploaded document chose and re-registers the pass, because the source name is part of `GetIO()`.
- **Ordering**: declares the tail and mask as `SampledRead` accesses and `OverlayOutput` as a `StorageWrite`, with `clearWhenUndefined` (black) on the tail and mask, then dispatches `ceil(w/16) x ceil(h/16)` groups. The graph plans the input/output barriers and clears the tail and mask when the overlay graph runs before any scene sample; `OverlayEngine` performs no pre-graph fallback clear. `OverlayOutput` is declared `StorageWrite`, so the planner orders the downstream `ColorAttachment` writer (`DebugPass` or `GizmoPass`) with the required write dependency on this dispatch.
- **Highlight**: orange `rgb(1.0, 0.55, 0.0)` at 50% alpha, blended after tone mapping and gamma - so the outline is not anti-aliased by FXAA and can be redrawn without a scene pass. This is the blend `ComposePass` used to perform.

## Compose pass

- **Inputs**: reads `HDRColor` (binding 0, `R16G16B16A16_SFLOAT`). The selection outline is not an input; it belongs to the overlay graph.
- Transparent pixels show a camera-centered checkerboard. Compose maps each sample through the active camera's projection so the squares follow the field of view even while rendering into a padded target.
- **Tone map / gamma**: the only tone mapping today is gamma correction -
  `pow(color, 1.0 / gamma)` where `gamma` is read from `RenderConfig::r_gamma`
  (default 1.0) via the push constant `float gamma`. A filmic curve, if added,
  belongs here.
- **Output**: `ComposedOutput` (`R16G16B16A16_SFLOAT`) at binding 1, consumed by `FXAAPass` when AA is on, and by `OverlayCopyPass` as the scene tail when it is off.
- **Not the end of the frame**: Compose is the last scene pass. Everything layered on top of the shaded image - outline included - is the overlay graph's job.

## Debug overlay pass

`DebugPass` is a raster pass that draws the scene's `DebugLine` / `DebugPoints` / `DebugMesh` objects (issue #22). It is not to be confused with the selection outline pass above, which is a compute pass that outlines the *selected* object from the IDBuffer.

- **Gate**: `RenderConfig::r_debug_draw`. The pass stays in the overlay graph unconditionally; the producer leaves the frame's `debugDraw` empty with `HasDebugDraw()` false when the toggle is off and `Record()` returns before touching any image. Toggling the overlay therefore costs **no graph rebuild**.
- **Target**: `p_target`, set by `SetTarget()` and read back by `GetTarget()` - `OverlayOutput` under `OverlayEngine` (what production does), `ComposedOutput` by default so a pass constructed directly still has a valid target. Drawn with `LOAD_OP_LOAD` so the copied scene image survives underneath. The pass declares `p_target` as a `ColorAttachment` access (and `Depth` as `DepthAttachment`) in `CollectGraphAccesses`; the graph emits the `ShaderWrite -> ColorAttachment` barrier that orders the overlay against `OverlayCopyPass`, including the write-after-write dependency when another `ColorAttachment` writer precedes it. Getting this wrong tears the overlay per-tile on MoltenVK with zero validation errors. `SetTarget()` must be called **before** `RenderGraph::AddPass()`, which caches `GetIO()`; `OverlayEngine` is the only caller that matters. Any color attachment sharing `ComposedOutput`'s format and usage works, so one set of pipelines serves either and no second pipeline variant exists.
- **Depth**: reads the G-Buffer `Depth` with `LOAD_OP_LOAD`, `depthTestEnable` on and **`depthWriteEnable` off**. Debug geometry is occluded by solid objects but never occludes anything, including other debug geometry.
- **Three pipelines, one layout** (`p_pipelines[0..2]`): lines, points, wireframe.
  - Lines are `eTriangleList`: 6 vertices per segment expanded into a screen-space quad by `overlay_line.vert.glsl`. Wide-line rasterization is deliberately *not* used - Metal caps `lineWidth` at 1.0, so `VK_EXT_line_rasterization` would silently degrade on macOS.
  - Points are `ePointList` with `gl_PointSize`; the shape is masked from `gl_PointCoord`. `gl_PointSize` is clamped to the device's `pointSizeRange[1]`, queried once and pushed as `DebugPushConstants::maxPointSizePx` (exceeding it is undefined behaviour).
  - Wireframe is `PolygonMode::eLine` over the DebugMesh's **existing** MeshGPU vertex/index buffers, so wireframe geometry is never duplicated or re-uploaded. That MeshGPU has to exist first: the pass skips any `DebugWireMesh` whose `meshObjectId` resolves to no cached buffers, so the Editor must upload it. A wireframe that simply does not appear is almost always a missing upload, not a pipeline bug.
- **X-ray is dynamic state, not a fourth pipeline**: `vk::DynamicState::eDepthTestEnable` is flipped between the depth-tested and x-ray halves of the partitioned `DebugDrawList`. The whole frame is at most **6 draws** (3 kinds x 2 depth modes), independent of primitive count - that is the structural half of issue #22's budget and `test_debug_pass.cpp` asserts it exactly (10,000 segments means 2 draws).
- **Blending**: alpha-over, no culling. Debug geometry is two-sided by nature.
- **Upload is revision-gated, and the pass does not do it**: debug producers are stateful, so the list is usually byte-identical to last frame's. The geometry lives in `RenderCache`'s `DebugCache`, not in the pass: `DeferredRenderer::recordFrame()` calls `RenderCache::UpdateDebugDraw(frameIndex, list)` once per frame, before any pass records, and a slot whose `uploadedRevision` already matches `DebugDrawList::revision` **skips the memcpy entirely**. `uploadedRevision` starts at `UINT64_MAX`, not 0, because a list legitimately at revision 0 would otherwise never upload.
- **Capacity grows with the geometry**: `DebugCache` sizes each slot's `CPUBuffer` pair in powers of two from 4 KiB, so nothing is clamped or dropped. Growth swaps the `VkBuffer` handle, which is why `DebugPass::Record()` re-writes bindings 0-2 from the cache **every frame** - the same thing `LightingPass` does for the light SSBOs, and legal for the same reason: the frame being recorded has already waited on its fence. A slot is only ever written for a frame that is not in flight.
- **Camera**: the pass binds `RenderCache::GetCameraGPU()`, the renderer's single camera UBO (`{viewProj, view}`, the block `gbuffer.vert.glsl` declares), written once per frame by `recordFrame()`. `GeometryPass` binds the same buffer; neither owns one. `CameraGPU` also keeps the **projection matrix on the CPU** (`GetProjection()`) without uploading it: `DebugPass` converts a world-space size to pixels with `proj[1][1]`, and that factor cannot be recovered from `viewProj` once the view rotation is folded in (column-major: `(proj*view)[1][1]` sums over `k`).

### Smoothing

Smoothing is derived, never authored - and on by default. Nothing stores a smooth bit: no scene property, no event, no op, no checkbox. The debug builder is the one place that decides it, per primitive kind: a solid line and every cube edge get `DebugFlag::Smooth`, a **stippled** line does not (antialiasing would soften the hard ends a dash is made of), point sprites always do (their shape mask is an analytic distance, so a rhombus or circle is visibly stepped without it), and a `DebugMesh` wireframe never does - `PolygonMode::eLine` gives the fragment stage no distance to fade, so `debug_wire.frag.glsl` has no branch on the flag.

Hiding a debug object means not flattening it. `DebugDrawList` has no per-primitive enable bit, so the builder drops objects whose `is_viewport && is_rendered` is false, before the x-ray partition is computed.

## Gizmo pass

`GizmoPass` draws transform handles and light/camera wireframes (black when
unselected, selection-orange when selected). Editor's
`GizmoDrawBuilder` combines the derived scene shapes from `SceneGizmoGeometry`
with transform guides in one owned `GizmoDrawList`; scene shapes precede the
handles. `DebugPass` above continues to draw the scene's `DebugLine`,
`DebugPoints` and `DebugMesh` objects. See [light and camera wireframes](../editor/gizmo.md#light-and-camera-wireframes)
for shape and visibility rules.

- **Position: last in the frame**, after `DebugPass`, into the same overlay image with `LOAD_OP_LOAD` (`OverlayOutput` under `OverlayEngine` - the same `SetTarget()` contract, defaulting to `ComposedOutput`). `OverlayEngine::RebuildGraph()` therefore adds an **explicit** `Connect(debugNode, OverlayOutput, gizmoNode)` edge: this pass declares no depth socket, so unlike `DebugPass` it shares no other resource with the chain and its topological position would otherwise be unconstrained. Two consecutive raster passes writing one attachment need no new barrier code - the graph planner emits a barrier for every write including same-state writes, so a `ColorAttachment -> ColorAttachment` write after `DebugPass` still carries the write-after-write dependency. The pass declares its target as a `ColorAttachment` access in `CollectGraphAccesses`.
- **The blit source is `OverlayEngine::OutputAttachment()`**, not `GizmoPass::GetTarget()`: `OverlayOutput` is the end of the frame whether or not either overlay pass drew anything. `Record()` either draws into the target or does not touch it; the graph plans the accesses for whichever overlay writers are active, and the swapchain blit (a non-graph utility) transitions `OverlayOutput` to `TransferSrc` either way.
- **Three deliberate simplifications against `DebugPass`:**
  1. **No depth attachment at all.** A constraint line the object hides is a line that cannot be read, so every guide is unconditionally x-ray. That removes `SetDepthFormat`, `SetDepthStencil` and the `eDepthTestEnable` dynamic state, and `beginRendering` passes a null depth attachment. `GetIO()` names only the target, read and written in place - the one place this pass visibly diverges.
  2. **No x-ray partition.** X-ray is the only thing `DebugDrawList`'s partition exists for, so `GizmoDrawList` stores no `xraySegmentStart` and the pass issues exactly **two** draws (segments, then points) regardless of primitive count. Draw order alone decides what lands on top, with depth off and alpha-over blending.
  3. **No wire pipeline.** A guide is lines plus one point sprite; there is no `MeshGPU` in the picture, hence no vertex layout, no `drawIndexed` and no 72-byte push block.
- **Shared shaders, separate payload**: the two pipelines are built over the same `overlay_line` / `overlay_point` pair `DebugPass` uses, because the hard parts - screen-space quad expansion for a constant *pixel* line width (MoltenVK caps `lineWidth` at 1.0) and analytic edge antialiasing - are already solved and tested there. The descriptor layout and the 16-byte push block are copied unchanged; `ShaderLibrary`'s first argument is a log tag rather than a cache key, so `"GizmoLine"` and `"DebugLine"` coexist over one file.
- **The pass uploads nothing.** Geometry lives in `RenderCache`'s `GizmoCache` and the camera in its `CameraGPU`, both written once per frame by `DeferredRenderer::recordFrame()` before any pass records. `Record()` re-points this frame's descriptor set at the cache's current handles every frame, since growth swaps the `VkBuffer`.
- **Always in the graph, no `RenderConfig` gate.** It returns early on a null or empty payload, so entering and leaving a modal never recompiles the DAG - the precedent `DebugPass` already sets.
- **All three simplifications are pinned by tests** (`test/render/test_gizmo_pass.cpp`), and the sharpest one is a deliberate mirror: `AxisLine_DrawsThroughNearDepth` submits the same segment, camera and near-primed depth buffer as `DebugPassTest.DepthTestedLine_OccludedByNearDepth` and expects the opposite result, with no `XRay` flag to explain it away. Its reference PNG is byte-identical to `DebugPass`'s, which is the shared-shader claim made falsifiable rather than a copy-paste accident.

## FXAA pass

- **Algorithm**: NVIDIA FXAA 3.11, ported from the cuda-vision full-iteration approach.
- **Pipeline**: two compute dispatches per frame: edge detection (Sobel gradient, subpixel offset) then edge-line iteration (march along the edge, check 3 rows per step: center/upper/lower) then endpoint interpolation then bilinear resample.
- **Direction**: the Sobel gradient magnitude determines horizontal (`abs(gy) >= abs(gx)`) vs vertical edge.
- **Offset**: subpixel offset in `[-0.5, 0.5]` computed as `(neighborLo-center)/(neighborLo-neighborHi) - 0.5`.
- **Edge march**: iterates along the edge line (left/right for horizontal, up/down for vertical), up to 32 steps per direction. FLIP: center pixel luma differs from the starting luma (crossed edge). END: off-axis neighbour has the same luma as the starting luma (left edge region). BOUND: out of image bounds.
- **Endpoint interpolation**: endpoint offsets assigned by stop code (END -> 0, FLIP -> +/-0.5, otherwise -> original offset). Final offset = `mix(leftOff, rightOff, leftSteps/(leftSteps+rightSteps))`.
- **Resample**: bilinear `texture()` at the subpixel coordinate offset by `finalOffset * rcpFrame` along the edge normal.
- **Sampler**: bilinear (`VK_FILTER_LINEAR`) for sub-pixel accuracy; falls back to nearest if the `R16G16B16A16_SFLOAT` format does not support `VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT`.
- **Config**: `RenderConfig::r_fxaa_subpix` (strength, default 0.75), `r_fxaa_edge_threshold` (default 0.166), `r_fxaa_edge_threshold_min` (default 0.0833).
- **Gating**: none. FXAA is a normal node in the scene document and records every frame; the config's `r_aa` no longer removes it, so the pass never costs a graph rebuild.
- **Input is the scene alone**: FXAA sits at the end of the scene graph and hands its output to the overlay copy, so it never sees the selection outline, the debug overlay or the gizmo. That is deliberate - see "Overlay ordering" above. It also means the document's tail decides the copy's source, which is why `OverlayEngine::SetSceneTail()` follows the compiled graph.

## Neural pass

`NeuralPass` is a document pass whose ports come from its compiled
`NeuralManifest`: arbitrary named image inputs/outputs using the graph image
formats, named `CameraUBO` inputs and read-only `StorageBuffer`/`UniformBuffer`
inputs from data nodes. It has no fixed `image`/`outputImage` contract and no
descriptor bindings for its ports (`GetIO()` is empty and
`SelfManagedBindings()` returns `{0}`). `GraphUploader`/`PassFactory` construct
it from the uploaded `ShaderGPU` and its manifest; the graph resolves and
validates its sockets, resources and edges from that manifest.

Its execution is per port and graph-owned:

- `RenderGraph::Execute` calls `NeuralPass::SetNeuralBackend(selection)` on
  both sequential and parallel paths before `PrepareGraphFrame()`, so pooled
  transport buffers are acquired for the resolved `bridge::BackendSelection`.
- `PrepareGraphFrame()` runs on the render thread during resource planning and
  validates and prepares every image and buffer port, acquiring pooled Bridge
  transport buffers and clearing pending state; camera inputs stay unbound
  there. `RenderGraph::MakeNeuralRequest` reads the active
  `CameraGPU::GetData()` snapshot once per request and shares it across that
  pass's camera bindings.
- Image ports acquire per-port pooled Bridge transport buffers through
  `RenderCache::AcquireNeuralBuffer` and record per-port copies through
  `ExternalBuffer::RecordImageToBuffer` (inputs, `NeuralRead`) and
  `ExternalBuffer::RecordBufferToImage` (outputs, `NeuralWrite`), passing
  `ExternalImageCopyRegion{image, format, aspectMask, extent}` (defaults
  `VK_NULL_HANDLE`, `VK_FORMAT_UNDEFINED`, `VK_IMAGE_ASPECT_COLOR_BIT`,
  `{0, 0}`). Bridge validates the format/extent/aspect (color aspect for color
  formats, depth aspect for `D32_SFLOAT`), records one tightly packed
  single-layer `VkBufferImageCopy` for that extent, and owns the internal
  transport-buffer barriers; the graph plans the normal `TransferRead`/
  `TransferWrite` image transitions to `TRANSFER_SRC_OPTIMAL`/
  `TRANSFER_DST_OPTIMAL` before recording, so the caller leaves each image in
  the layout the copy requires.
- Buffer inputs are copied from the tracked data-node `Buffer`'s logical
  descriptor range through a pooled Bridge transport buffer
  (`RecordBufferToBuffer`). The graph declares `TransferRead` on the normal
  source buffer with `NeuralRead`/Before timing and suppresses the static
  `ShaderRead`/`Pass` access; Bridge owns the transport-buffer barriers. Shape
  symbols resolve from the logical descriptor byte range.
- `NeuralPassRequest` carries ordered image/camera/buffer inputs and image
  outputs to `NeuralExecutor`; `PassExecutor`/runtime validate and convert
  image model-vs-storage dtypes only when they differ, while buffer inputs are
  passed in their storage layout without dtype conversion. All outputs must be
  ready before `RecordWrite` copies any result.
- Any inference, import, validation or write-back failure logs, cancels the
  pass/frame and rethrows on CPU and CUDA; there is no CPU pass-through
  fallback.

See [Neural pass](render-graph.md#neural-pass) for the manifest, DSL,
reconciliation, execution and backend/transport contract.

## Configuration

`RenderConfig` (`src/core/RenderConfig.hpp`) is user-facing config owned by the Editor, reached by passes through `ctx.Frame().Settings()`:

- **Algorithm selection**: `r_pipeline` (Forward/Deferred), `r_aa`, `r_ao`, `r_shadow`, `r_ssr`.
- **Quality parameters**: `r_gamma`, `r_ao_ksize`, `r_ao_radius`, `r_shadow_bias` (0.02), `r_sample_pf`, `r_sampling_count` (64 - scene samples accumulated after a restart before the renderer stops; clamped to at least 1).
- **Overlay toggle**: `r_debug_draw` / `RequiresDebugDraw()` - gates *publication*, not graph topology (see the Debug overlay pass above). It is written **last** in `serialize()`, and like every other `RenderConfig` field it is read through `archive::Optional`, because a project file saved before the field existed would otherwise make `ConfigComponent::Load` discard the whole config and reset the user's gamma, AO and shadow settings. Absence leaves the member at its in-class `= true`; nothing in the load path restates that value. **Any field added to `RenderConfig` from now on goes in the same `Optional` call, with its default only in the member initializer.**
- **Serialized** via cereal for project save/load.
- **Live-update**: passes read `ctx.Frame().Settings()` each frame - no cast, and never null: with no published config it resolves to `DefaultRenderConfig()` (`src/core/RenderConfig.hpp`), so the in-class member initializers are the only place a default is written. **A pass must not spell a fallback literal of its own** (`cfg ? cfg->x : 0.0005f` is how the shadow bias came to differ 40x from the declaration). Scalar param changes take effect on the next `DrawFrame()`.
- **Shadow bias flow**: `RenderConfigPanel` slider -> `configValueChanged` -> `Editor::SetRenderConfig` -> copied into the frame by `BuildSnapshot()` -> `ShadowIntensityPass` reads `ctx.Frame().Settings().r_shadow_bias`.


## Geometry emission and composition

Geometry writes seven color targets plus depth. The existing position, normal,
albedo, metallic/roughness and object ID outputs keep locations 0-4. Emission
adds `gEmissionColor` (`vec3`, location 5) and `gEmissionStrength` (`float`,
location 6). Color uses an RGBA16F image with unused alpha for portable color
attachment support; strength uses a separate R32F image. Both clear to zero,
and the built-in material writes zero emission.

The default graph connects these two outputs directly to ComposePass bindings
2 and 3. Compose adds `max(color, 0) * max(strength, 0)` to the lit linear HDR
RGB before gamma correction. Emission is therefore independent of direct
lighting, AO and shadows. Background pixels retain the existing checkerboard
or environment behavior. This channel does not make a mesh illuminate other
objects. Attachment screenshots include both emission images; scalar PNG
previews clamp strength to [0, 1], while GPU readback preserves float values.
