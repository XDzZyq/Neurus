# GPU Resources

`RenderCache` owns the renderer's cross-frame mutable GPU resources, keeping GPU ownership separate from the Vulkan-free scene and asset layers.

## RenderCache

`RenderCache` owns cross-frame mutable GPU resources beyond framebuffer attachments. These resources separate GPU ownership from the Vulkan-free scene and asset layers.

**Scene-scoped eviction.** Mesh, environment and light entries - plus the shadow-layer / SSBO-index maps and the shadow intensity array derived from them - are dropped together by `RenderCache::RemoveSceneResources()`. The renderer calls it when it executes a `render::DropSceneResourcesRequest`, which the Editor posts whenever it replaces the scene (from `BeginLoad()` and `NewScene()`); the executor drains the in-flight frames first, since the entries own `vk::raii` resources the last frame may still read. Keying by object UID makes this necessary rather than tidy: the resource factory restores the UID from its pool key, so an entry left behind by the previous scene shadows whatever returns under the same id. FIFO ordering is what makes the drop safe across a replacement - the Editor posts the drop before the new scene's upload requests, so the old cache is evicted before the new scene uploads. Screen-space attachments, the pipeline cache and the `LightingCache` survive it - they are recreated lazily, versioned, or owned by `UploadManager` rather than by the scene.

## Shader GPU resources

CPU `render::MakeUploadShaderRequest` copies a shader UID, compile version, primary type,
and per-stage `render::ShaderStageUpload{spv, parsed}` values. `UploadManager` constructs
`ShaderGPU` modules carrying the uploaded stages and reflection metadata;
`RenderCache` owns and indexes them. Port contracts stay on the CPU side and are
never read from the render thread. This copy isolates queued uploads from
subsequent Editor edits. No source code or source paths cross the upload boundary.

Shader uploads precede graph compilation and pipeline selection in the FIFO.
`render::EnsurePipelineRequest` selects an uploaded shader by identity and version;
passes use cached GPU modules and own pass-specific pipelines. A published graph
carries plain `{uid, version}` identities for selected shaders; the mapper
resolves them against the cache and the uploader's GPU-only guard confirms the
resident upload still matches the published identity. It may read/write cache
resources as part of one-way graph mapping.

Reuploading the same UID changes the GPU cache revision and refreshes dependent
passes/graphs even when graph topology is unchanged. Cache/resource references
and frame fences preserve older resources while submitted work uses them.
Defaults follow built-in recipes through CPU preparation, upload, cache and pass
construction. These renderer resources never become serialized project objects.

## Upload reference paths

Trace the path that matches the proposed upload before choosing a request type
or deciding who owns its payload.

| Use case | CPU producer and handoff | Render-side consumer |
| --- | --- | --- |
| Upload one resource | `PostMeshUpload` in `src/editor/Editor.cpp` posts `render::UploadMeshRequest` with the object UID and a `shared_ptr<const MeshData>`. The request keeps the geometry alive through the handoff. | `RenderRequestExecutor::handle(const render::UploadMeshRequest&)` checks residency, uploads the geometry through `UploadManager` and stores the result in `RenderCache`. |
| Publish a graph with shader dependencies | `RenderManager::Publish` validates the authored document on the CPU, builds an owned clone through `render::MakeCompileRenderGraphRequest`, posts a shader upload for each distinct referenced shader UID, then posts that compile request. Each shader request owns its bytecode and metadata; the compile request owns its clone and a plain `{uid, version}` map. | `RenderRequestProcessor` passes the request to `GraphUploader`. When compiling, the mapper resolves the published shader identities against the GPU cache populated by the preceding uploads and rejects a mismatch in version, type or stage set. |

## Render request path

The renderer is the sole GPU submitter: the Editor touches no `VkQueue`, waits
on none of them and writes none of the `RenderCache` resource maps. Everything it
used to do to them directly - upload a mesh, allocate a light's shadow maps,
(re)generate IBL, rewrite the light SSBOs, warm a per-mesh pipeline, drop the
outgoing scene, reset accumulation - is posted instead as a typed
`render::RenderRequest` value and executed by the renderer on the thread that submits.

Request values and `render::RenderRequestSink` live in the Qt-free, Vulkan-free
`render_api` target. Light updates carry owned `LightSnapshot` values;
`RenderRequestExecutor` converts them through `UploadManager` into GPU buffer
layouts on the render side. The Editor neither includes `UploadManager` nor
constructs renderer lighting structs.

- **Queue and drain.** The Editor holds a `render::RenderRequestSink*` (Post only).
  With `RenderThread` driving the renderer, `Post` appends to the thread's posting
  queue and the request rides the next published frame (ordering below); the loop
  hands it to `DeferredRenderer::Post(render::RenderRequest&&)`, which forwards to
  `RenderRequestProcessor::Post`. The processor owns the mutex-guarded FIFO
  (`BatchQueue<render::RenderRequest>`) and the executor.
  `DrawFrame()` calls `Drain()` once, which takes the whole batch
  with `TakeAll()` *after* the frame-slot fence wait and *before* swapchain
  acquire (and before the no-camera early-out). The processor applies the two
  renderer-state requests itself - `render::ResetAccumulationRequest` and
  `render::RedrawOverlaysRequest` - and passes every GPU request to
  `RenderRequestExecutor`, which runs it against the device, cache,
  `UploadManager` and `GeometryPass`. Every GPU request restarts accumulation
  (`r_iteration = 0`) before it reaches the executor, so the next frame samples
  from scratch. `render::RedrawOverlaysRequest` is the one exception - it marks the
  overlays stale and keeps the converged scene image, which is the whole reason
  it exists. Requests posted inside one `Editor::Edit()` therefore execute for
  that tick, with no one-frame delay while the render thread keeps up.

- **Which handlers drain.** A handler that frees or replaces memory a recorded
  frame may still read drains every in-flight frame fence first
  (`DeferredRenderer::DrainInFlightFrames`, injected into the executor; it waits
  each fence with `kFenceTimeoutNs` and idles the graphics queue if the wait
  fails). That is the pipeline replacement in `render::EnsurePipelineRequest`, light-SSBO
  growth in `UpdateLighting` (a kind's count exceeds its allocation, so
  `ArrayBuffer::Upload` resizes the old buffer away; a first allocation destroys
  nothing), and the scene drop - so none of the three depends on the frame count.
  Uploads and readbacks wait their own submits, so the frames are the only other
  work a resource can be in. A mesh or environment entry that is replaced or
  removed needs no drain (a mesh upload over a resident id is a no-op, so a mesh
  entry only goes away with the scene): the mesh and environment tables hold
  `shared_ptr<const MeshGPU>` / `shared_ptr<const EnvironmentGPU>`, the cache
  installs a fresh table instead of mutating the old, and each submitted frame
  keeps the table it drew with
  (`DeferredRenderer::HeldTables`) until its fence is seen signalled. The
  in-place camera, light and SSAO UBO/SSBO rewrites do not drain either; they
  rely on the frame-slot fence wait that precedes the drain, which only covers
  the slot the next frame would reuse and so holds only with one frame in flight.

- **FIFO ordering is a contract.** Within a batch, append order is execution
  order. An upload posted after `render::DropSceneResourcesRequest` lands in the new
  scene; one posted before it is discarded with the old one. This is exactly what
  makes a scene replacement safe (see scene-scoped eviction above).

- **The payload rule.** Requests own the content the renderer reads. Shader
  uploads carry copied SPIR-V and reflection metadata; pipeline selection uses
  the already-uploaded shader UID and version. A published graph is an owned clone
  with no CPU shader references: its selected shaders travel as plain
  `{uid, version}` values, and the render thread resolves them against the cache
  instead of reading mutable code, IR, bytecode or pooled CPU versions. Requests
  never capture Editor callables or dereference mutable scene objects on the render
  thread.

- **Ordering against frames on the render thread.** A request does not reach the
  renderer when the Editor makes it. `RenderThread::Post` appends to a posting
  queue and returns - no wake and no invalidate, because a request is a command
  for the next frame, not a reason to redraw or discard one already available -
  and the tick's `RenderThread::Publish` moves that queue into the
  `PublishedFrame` it hands to the mailbox (`{snapshot, requests}`). The loop
  hands the frame's requests to the renderer before it draws that frame, and
  `DrawFrame` drains them after its own fence wait, so a request executes with
  the snapshot of its own tick or a newer one, never an older one. The loop
  clears the requests it handed over, so a frame reused to finish an accumulation
  run posts none. Nothing is lost on the way: the mailbox is latest-wins for
  snapshots only, so a frame displaced by a newer publish - or dropped by
  `Invalidate()` (resize, surface change) - leaves its requests behind, and the
  next publish puts them in front of its own in posting order. This is what keeps
  "Edit -> Upload -> Reset -> Render" intact without the main thread ever waiting.
  A request posted after the publish only runs before the *next* frame, which is
  exactly the boundary `Post` and `Publish` establish under the posting lock.

- **Waiting is decided by the work, not the tick.** Once accumulation has
  converged there may be nothing to draw for many published frames, so
  `RenderThread` asks `IFrameRenderer::NextWork()` before it waits: `Sample`
  reuses the snapshot already held (`AcquireMode::Reuse`), `Overlay` and `Retry`
  wait for a new one, and `Idle` parks on the mailbox, ignoring request-free
  publishes until a control message or a request-carrying frame arrives (a frame
  with requests is taken even in Idle, or the edit it carries would never
  execute). Resize and surface change invalidate the held frame
  (they restart accumulation); pick and screenshot only wake the loop, since they
  read what was drawn last.

> The `UploadManager` is owned by the Application and borrowed by the executor
> via `DeferredRenderer::SetUploadManager()`. Because the executor is built in the
> renderer's constructor, before the `UploadManager` exists, a mesh/light/environment
> request posted before that call is logged once and skipped.

## Attachments

All screen-space attachments (Position, Normal, Albedo, MetallicRoughness, Depth, HDRColor, SSAO, SelectionOutline, ComposedOutput, FXAAOutput, OverlayOutput) are created lazily via `RenderCache::GetAttachment(name, extent)` on first use.

Per-light shadow maps are managed via `RenderCache::GetShadowMap(lightUID, lightType)`:

- `LightType::POINTLIGHT` - cubemap (6-layer 2D_ARRAY, D32_SFLOAT, 1024x1024 per face)
- `LightType::SUNLIGHT` - 2D orthographic (D32_SFLOAT, 2048x2048)

Spot-light shadows follow the point-light cubemap path and share the same shadow-map atlas.

The shadow intensity array (R8_UNORM, layered 2D_ARRAY) is created via `RenderCache::GetShadowIntensityArray(extent)`. `UpdateLighting` assigns its four layers only to eligible casters, retaining existing assignments and filling free slots by UID. `GetShadowIntensityLayer(lightUID, extent)` looks up that assignment; its lazy allocation fallback is limited to standalone pass contexts before any lighting upload. `LightUpload::castsShadow` travels beside the GPU struct, preserving the SSBO layout. Non-casters and overflow lights have `shadowMapIndex = -1`.

| Attachment | Format | Clear Value | Purpose |
|---|---|---|---|
| Position | R32G32B32A32_SFLOAT | (0,0,0,0) | World-space position, w=1 for rendered pixels |
| Normal | R32G32B32A32_SFLOAT | (0,0,0,0) | View-space normal |
| Albedo | R8G8B8A8_SRGB | (0,0,0,0) | Base color |
| MetallicRoughness | R8G8B8A8_UNORM | (0,0,0,0) | R=metallic, G=roughness |
| Depth | D32_SFLOAT | 1.0 | Depth buffer |
| HDRColor | R16G16B16A16_SFLOAT | (0,0,0,0) | Lighting output |
| SSAO | R8_UNORM | 0 (no occlusion) | Screen-space ambient occlusion |
| SSR | R16G16B16A16_SFLOAT | (0,0,0,0) | Screen-space reflections (planned) |
| SelectionOutline | R8_UNORM | 0 | Selected-object edge highlight (SelectionOutlinePass output) |
| ComposedOutput | R16G16B16A16_SFLOAT | (0,0,0,0) | Tonemapped scene (ComposePass output); FXAA's input, or the overlay copy's source when FXAA is off |
| FXAAOutput | R16G16B16A16_SFLOAT | (0,0,0,0) | FXAA anti-aliased scene (FXAAPass output); the overlay copy's source when FXAA is on |
| FXAAOffsets | R16G16_SFLOAT | (0,0) | FXAA edge subpixel offsets (RG16F, 2-channel, sampled+storage) |
| OverlayOutput | R16G16B16A16_SFLOAT | (0,0,0,0) | Scene tail copy + selection highlight + overlays (OverlayCopyPass output, then DebugPass/GizmoPass in place); the swapchain blit source |
| ShadowMap | D32_SFLOAT | 1.0 | Per-light shadow depth (RenderCache-owned). Cubemap (6-layer 2D_ARRAY, 1024x1024) for point lights; 2D (2048x2048) for sun lights |
| ShadowIntensity | R8_UNORM | 0 (no shadow) | Layered 2D_ARRAY, one layer per shadow-casting light (RenderCache-owned) |

## MeshGPU

`MeshGPU` (`src/render/resources/MeshGPU.hpp`) holds device-local `VertexBuffer` + `IndexBuffer` for a mesh, plus vertex/index counts.

- Uploaded by `UploadManager::UploadMeshData()` and registered with `RenderCache::UseMeshGPU(objectId, std::move(meshGPU))`, which installs a fresh `shared_ptr<const MeshTable>` with the entry added. `render::UploadMeshRequest` carries the `MeshData`; the request executor is the caller.
- Read through `RenderCache::GetMeshGPU(objectId)`, a const lookup that returns a borrowed pointer or nullptr from the live table. It stays valid only until the table is next written; the table the frame holds (see `DeferredRenderer::HeldTables`) is what keeps the entry it recorded against alive after a replace.
- `RenderCache::RemoveMeshGPU(objectId)` and `RenderCache::Clean()` install a table without the entry. Neither destroys the `MeshGPU`: any table a submitted frame still holds keeps it alive, and the last of them releases it.
- The scene layer never owns GPU buffers, and nothing in it uploads: the Editor posts one `render::UploadMeshRequest` per mesh it needs resident.

### MeshPushConstants

`MeshPushConstants` (`src/render/resources/MeshGPU.hpp`) is the per-mesh push-constant block sent to the vertex shader (128 bytes total). It carries two mat4s: `model` (local-to-world transform) and `normalMatrix`.

## EnvironmentGPU

`EnvironmentGPU` (`src/render/resources/EnvironmentGPU.hpp`) holds diffuse irradiance and specular prefiltered cubemap `Texture` objects (each wraps `Image` + sampler + descriptor).

- Uploaded by `UploadManager::UploadEnvironment(std::shared_ptr<const ImageData>)`, which bakes both cubemaps, and registered with `RenderCache::UseEnvironmentGPU(envId, std::move(envGPU))` - a fresh `shared_ptr<const EnvironmentTable>` with the entry added or replaced. No drain is needed for the replace: the frames already submitted keep the old table alive until their fences.
- Read per-frame by `LightingPass` via `RenderCache::GetEnvironmentGPU(envId)`, which reads the live table at record time; the table the frame holds (see `DeferredRenderer::HeldTables`) is what keeps the entry it recorded against alive after a replace.
- `RenderCache::RemoveEnvironmentGPU(envId)` installs a table without the entry; the cubemaps live on in any table a submitted frame still holds.
- The `Environment` data node resolves its `irradiance`/`prefiltered` outputs to the selected environment's cubemap textures, or to `RenderCache::GetFallbackEnvironmentCube()` when no environment is selected. The fallback cube is owned by `RenderCache`; `LightingPass` declares `clearWhenUndefined` on its fallback-image reads so the graph clears the cube if it is still Undefined.

## Storage buffers

Renderer storage buffers are ordinary Vulkan `Buffer` subclasses
(`src/render/buffers/`): `CPUBuffer` is a permanently mapped host-visible
coherent allocation, and `GPUBuffer` is device-local with staging. There is no
storage-mode switch, external-memory view or allocation generation on `Buffer`;
renderer storage buffers are normal device-local or host-visible resources.

`ArrayBuffer<T>` owns one lazily created device-local `GPUBuffer` and adds
`eTransferSrc | eTransferDst` to its usage flags so every array can serve as a
copy source or destination:

- `ArrayBuffer<T>::Upload` grows the capacity through `Resize` when the new
  element count exceeds it, then writes in place; `Update` overwrites one
  element; `Resize` copies old contents to a new backing and releases the old
  one at zero size. `size()` is the logical element count and `capacity()` the
  allocated element count; `gpuBuffer()` and `buffer()` expose the tracked
  backing or null before allocation.
- In-place writes (`Upload`/`Update`) preserve the backing allocation. Resize or
  backing recreation swaps the `VkBuffer` handle, so consumers resolve the
  tracked buffer again each frame instead of caching a descriptor across
  resizes.
- Logical ranges may be smaller than the driver allocation. Data-node providers
  resolve a logical descriptor range (`count * sizeof(struct)` for light SSBOs)
  while graph tracking names the whole tracked `Buffer`.

## Neural transport buffers

Neural inputs and outputs do not use renderer `Buffer` subclasses. `RenderCache`
owns `std::unique_ptr<bridge::ExternalBufferPool>` (`rc_neuralBuffers`),
constructed from the cache's raw device and physical-device handles, and exposes
a thin wrapper:

- `RenderCache::SupportsNeuralBackend(selection)` asks
  `bridge::ExternalBufferPool::Supports(selection)`. CPU selections with device
  index 0 are supported; invalid backend/index selections return false. CUDA is
  supported only when the backend is `CUDA`, the device index is non-negative,
  and the physical device reports transfer-buffer exportability
  (`QueryVulkanInterop(physicalDevice).externalMemory` and a nonzero
  `externalHandleType`); unsupported CUDA selections return false. This is the
  single gate for CUDA transport capability.
- `RenderCache::AcquireNeuralBuffer(key, size, selection)` calls the pool's
  `Acquire`. A matching key, byte size and backend selection reuses the pooled
  `std::shared_ptr<bridge::ExternalBuffer>` and generation; a mismatch allocates
  a new buffer with a monotonic nonzero generation, replaces the entry and
  retains the replaced allocation in retired storage until `Clear()`. Outstanding
  shared-pointer leases stay valid after replacement and clear.
- `RenderCache::ClearNeuralBuffers()` calls the pool's `Clear()`. The caller
  must have drained in-flight frames and synchronized accelerator imports;
  `CleanScreenSpace()` leaves the pool intact, and `Clean()` clears the pooled
  entries through `ClearNeuralBuffers()` as part of full teardown while keeping
  the pool object.

Bridge owns the transport path and allocation internally from the
`BackendSelection`: CPU selections allocate mapped coherent host-visible
transfer buffers (`TRANSFER_SRC | TRANSFER_DST`) exposed as `HostPointer` views;
CUDA selections allocate dedicated device-local exportable transfer buffers
with the plan's handle type exposed as `OpaqueHandle` views and close the
exported handle on destruction. `ExternalBuffer` records tightly packed copies
and the barriers for its internal buffer into a caller-supplied command buffer;
it never records image barriers, queue submissions or host waits. Neurus owns
the normal `VkImage`/`VkBuffer` resources, graph layout transitions and
normal-resource barriers, command submission, host waits, and the drain,
synchronize and clear lifecycle.

The renderer drains in-flight frames and synchronizes the neural backend before
clearing the pool on a scene-extent resize or a backend-selection change. A
synchronization failure retains the previous selection and pool rather than
freeing live handles (a resize still cleans screen-space resources).
`DeferredRenderer` holds no `VulkanInteropPlan`, storage-mode or
external-handle fields; CUDA resolution queries only `SupportsNeuralBackend`.

## LightingCache

`LightingCache` (`src/render/resources/LightingCache.hpp`) manages the point, sun, spot and area light SSBOs as four normal device-local `ArrayBuffer<T>` instances (each backed by a `GPUBuffer`), plus the two LTC lookup textures (`GetLTC(1)`/`GetLTC(2)`).

- Built by `UploadManager` (it needs a queue) and handed over with `RenderCache::SetLightingCache(std::unique_ptr<LightingCache>)`, so `RenderCache` never has to store a queue/qfi of its own.
- Updated via `RenderCache::UpdateLighting(lightDict)` - accepts per-light `LightUpload` values keyed by light UID. Each light kind owns an `ArrayBuffer`; the full `Update*Lights` rebuild uploads the supplied vector into the SSBO (an empty vector sets the logical count to zero and may retain capacity), and the single-element `Update*Light` writes one SSBO element through the mapped staging path. `LightingCache` retains no host-side light vectors.
- `Get*SSBO()` returns each light array as a normal `const GPUBuffer*` (null before allocation or when uninitialised). `Get*LightCount()`/`Get*LightCapacity()` report logical and allocated element counts; a zero logical count still resolves no `LightingData` output.
- `RenderCache::GetLightingCache()` returns the `LightingCache` for per-frame SSBO binding by `LightingPass`.
- The `LightingData` data node exposes `pointLights`, `sunLights`, `spotLights` and `areaLights` as `StorageBuffer` outputs resolving these normal SSBOs; `AreaLightLUT` exposes `ltc1` and `ltc2` as `sampler2D` outputs resolving the LTC textures.
- Also defines `PointLightStruct`, `SunLightStruct` (std140-compatible, 48 bytes), `SpotLightStruct` and `AreaLightStruct` (64 bytes), and `LightingPushConstants` (176 bytes) - byte-for-byte matches with the GLSL shaders.

Per-member std140/std430 offset tables for the light structs were dropped; only the total sizes are `static_assert`-guarded, so member-by-member offsets now live only on the GLSL side (worth re-documenting).

## Data nodes

Data nodes are compile-time provider endpoints in the render graph whose output
values resolve per frame through `ResolveDataOutput()`
(`src/render/render_graph/DataResources.cpp`):

| Kind | Outputs | Provider |
|---|---|---|
| `Camera` | `camera` (`CameraUBO`) | `CameraGPU` active-frame uniform buffer |
| `Environment` | `irradiance`, `prefiltered` (`samplerCube`) | `EnvironmentGPU` textures, or the fallback environment cube |
| `AreaLightLUT` | `ltc1`, `ltc2` (`sampler2D`) | `LightingCache` LTC tables |
| `LightingData` | `pointLights`, `sunLights`, `spotLights`, `areaLights` (`StorageBuffer`) | `LightingCache` normal SSBOs |

Resolving an output returns the descriptor the consumer writes plus the tracked
`Image*`/`Buffer*` that participates in graph access planning (null for
untracked handles such as the camera UBO). `DataOutputResolution` carries only
those descriptor and tracked fields; there is no external-memory view or
allocation generation. `LightingData` resolves each light kind from `Get*SSBO()`
and its logical light count: the descriptor range is `count * sizeof(struct)`
(the live light payload, not the buffer's larger capacity), and the output is
invalid when the tracked buffer is missing or the logical light count/byte size
is zero. `ResolvePassResources` passes descriptor and tracked buffer into
`PassResources::SetInputBuffer`; `InputBufferResource` retains the tracked
`Buffer*` for consumers such as `NeuralPass`, which copies the logical range
through its pooled Bridge transport buffer.

Data-node outputs are not graph-allocated images and are not installed in
`RenderCache::ResourcePlan`; their concrete resources participate in the access
plan by pointer identity and tracked state. A provider must leave its resource
in a valid state before execution or declare its access so the planner can
transition or clear it, as the fallback environment cube does through
`clearWhenUndefined`.

## CameraGPU

`CameraGPU` (`src/render/resources/CameraGPU.hpp`) is the renderer's **single** camera UBO: `CameraUBOData{viewProj, view}` (128 bytes, matching the `CameraUBO` block in `gbuffer.vert.glsl` and `debug_*.vert.glsl`).

- Constructed **eagerly** in `RenderCache`'s constructor - it needs no queue - so `GetCameraGPU()` returns a reference and is never null.
- Written once per frame by `DeferredRenderer::recordFrame()` via `RenderCache::UpdateCamera(proj, view)`, *before* any pass records. Passes only bind it; a pass that wrote it would make the result depend on pass order.
- Keeps `proj` on the CPU behind `GetProjection()` without uploading it (see the Debug overlay pass in [Passes](passes.md) for why `viewProj[1][1]` is not a substitute).
- `IsValid()` is false until the first `UpdateCamera()`. `GeometryPass` and `DebugPass` both bail out of `Record()` on a false, which is also why a **test** that drives either pass directly must publish a frame first - use `VulkanTestShared::PublishFrame(cache, ctx, out, scene)`, which writes the camera UBO as part of publishing the frame.
- `CameraUBOData` must be declared identically in `gbuffer.vert.glsl`, `overlay_line.vert.glsl`, `overlay_point.vert.glsl` and `debug_wire.vert.glsl` - they share the one UBO.
- `Update` keeps `proj` separate from `view` because a consumer needs `proj[1][1]` to convert a world-space size to pixels; that value is unrecoverable from `viewProj`.

## DebugCache

`DebugCache` (`src/render/resources/DebugCache.hpp`) is a per-frame-slot `CPUBuffer` pair (segments + point sprites) holding the flattened `DebugDrawList`, plus the partition boundaries and counts `DebugPass` draws from.

- Also eager in `RenderCache`'s constructor, but allocates nothing until the first `UpdateDebugDraw()`; the slot vector self-sizes on `frameIndex`, so no `framesInFlight` count is threaded through the renderer.
- Written once per frame by `recordFrame()` via `RenderCache::UpdateDebugDraw(frameIndex, list)`; revision-gated, so an unchanged list copies nothing.
- `GetFrame(frameIndex)` returns a `FrameView` of borrowed pointers + counts. Null buffers mean no `UpdateDebugDraw()` has run for that slot, and `DebugPass` returns without touching an image.

## GizmoCache

`GizmoCache` (`src/render/resources/GizmoCache.hpp`) is a structural sibling of `DebugCache`: the same per-frame-slot `CPUBuffer` pair (segments + point sprites) and the same `EnsureCapacity` with its 4096-byte floor, holding the flattened `GizmoDrawList` that `GizmoPass` draws from. The floor is load-bearing, not incidental - it is what guarantees both buffers are non-null once `Update()` has run, and a null `VkBuffer` is not something a descriptor may name.

- Written once per frame by `recordFrame()` via `RenderCache::UpdateGizmoDraw(frameIndex, frame.gizmoDraw)`, unconditionally: the snapshot always carries a gizmo list (empty when nothing is armed), so there is no pointer to guard on.
- **No revision gate** (unlike `DebugCache`): a live gesture rebuilds its guide on every cursor *or camera* move, and when no gesture is live nothing is drawn at all, so `GizmoDrawList` carries no revision counter and `Update()` copies unconditionally - a few dozen arc chords is less than the compare is worth reasoning about.
- **No x-ray partition**, for the reason in the Gizmo pass section of [Passes](passes.md): with depth off for the whole pass there is no `xraySegmentStart`/`xrayPointStart` to record or clamp.
- The unconditional copy is load-bearing and tested two ways: an **empty** list - the frame a gesture ends on - must still update and retire the counts to zero, or the finished guide stays resident and keeps drawing; the pass test also drives a **null** payload through its fixture (which skips the update, standing in for a slot never uploaded) to prove the ring allocates nothing until `Update()` runs.

## Image state and barriers

### ImageState and Barrier convention

All image layout transitions **MUST** go through `Barrier::Transition()`, never raw `vk::ImageMemoryBarrier` / `vk::ImageMemoryBarrier2`:

```cpp
// DO: use Barrier
Barrier::Transition(cmdBuf, myImage, ImageState::ColorShaderRead);

// DON'T: raw Vulkan barriers on Image objects
// vk::ImageMemoryBarrier2 barrier(...); cmd.pipelineBarrier2(...);
```

- `Image` tracks its logical state via `ImageState m_state`.
- `Barrier::Transition(cmd, image, after)` reads `image.State()` as the "before" layout, emits a `vkCmdPipelineBarrier2`, and updates `m_state` to `after`.
- `Barrier::Transition(cmd, image, after, subresourceRange)` does the same but with an explicit subresource range - it does **not** update `m_state` (the caller must manage state for partial transitions).
- `Barrier::Transition(cmd, image, before, after)` (and the corresponding `Buffer` overload) uses explicit states and does **not** read or update tracked state. Graph execution uses these explicit overloads; `Barrier::SetState(image/buffer, state)` commits final tracked state without emitting a barrier, and `RenderGraph::Execute` calls it through `CommitGraphBarrierPlan` after recording succeeds.
- Raw `vk::ImageMemoryBarrier2` is acceptable **only** for:
  - Raw `VkImage` handles not wrapped in `Image` (e.g. swapchain images)
  - Same-layout memory barriers (`eGeneral -> eGeneral`) within compute passes

**Access masks carry the read bits, not just the write bits.** `ColorAttachment` and `DepthAttachment` map to `...AttachmentWrite | ...AttachmentRead`, because an attachment reached with `VK_ATTACHMENT_LOAD_OP_LOAD` (DebugPass draws over its target) or consumed by the depth test without depth writes (DebugPass again) *reads* the image through the attachment stage - a write-only `dstAccessMask` leaves the previous writer's data unavailable to the load, which on a tiler shows up as stale tiles blended into the frame. Passes that only clear-and-write are unaffected by the wider mask.

**Graph frame resources are graph-owned.** A pass `Record`, `RecordRead` or `RecordWrite` must not call `Barrier::Transition` for any frame-executed graph resource, nor read `Image::State()` to decide barrier or layout behavior. Passes declare ports, per-port overrides (`GraphPortAccessOverrides()`) and extra image/buffer accesses (`CollectGraphAccesses()`); `RenderGraph` resolves those declarations, plans every `before -> after` transition, fallback clear and ordering edge (`GraphBarrierPlan.hpp`), and commits the final tracked states after all recording succeeds. The planner always emits a transition before the consumer access from the resource's actual tracked state, never as a producer epilogue; `clearWhenUndefined` on a still-Undefined read becomes `current -> TransferDst` with a clear followed by `TransferDst -> requiredState`.

This contract exists because the old pass-owned epilogue transitions were fragile. `Barrier::Transition` derives `srcAccessMask` from the state the image is currently in, so a producer that pre-transitioned an output to a guessed consumer state (for example `TransferSrc` "ready for the blit") gave the consumer's own barrier a source scope that named none of the producer's writes; on MoltenVK the compute and render encoders overlapped and every frame kept a different random subset of overlay tiles, with zero validation errors. The graph planner emits a barrier for every write, including same-state writes, which preserves write-after-write ordering between consecutive writers, including the same-state `DebugPass` -> `GizmoPass` pair, without pass-side transition code. Note that validation does not catch access-scope bugs - the layouts are all consistent - so synchronization validation plus a coloured `LOAD_OP_CLEAR` probe remains the way to find them.

**Resources outside graph execution remain utility-owned.** One-shot uploads and the IBL bake, the swapchain present blit, screenshot/readback helpers and image/buffer load/save utilities use the tracking barrier overloads and manage their own state (saving and restoring it when they borrow a graph resource). Pass-local constants that are not graph resources - SSAO params/noise buffers and the shadow face-VP table - remain pass-owned descriptor writes through `CollectGraphBuffers`.

**`Undefined`/`Invalid` use `eAllCommands`, never `eTopOfPipe`, as a source stage.** They only ever appear as the "before" state of a discard transition, so the access mask stays empty - but `eTopOfPipe` in a `srcStageMask` creates no execution dependency at all, which leaves a discard transition unordered against whoever last read the image. The concrete case is the swapchain image: it is transitioned `Undefined -> TransferDst` for the final blit while the presentation engine may still be reading it. For the same reason the submit waits the acquire semaphore at `eColorAttachmentOutput | eTransfer` - the first use of a swapchain image on this path is a transfer, not a color-attachment write. Both were caught by synchronization validation (`SYNC-HAZARD-WRITE-AFTER-READ` at `vkQueueSubmit`); re-run it with `VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT` after touching barriers or submit scopes.

### ImageState::Invalid convention

- `ImageState::Invalid` signals an image whose GPU creation failed (e.g. missing source data, unsupported format). The image has no valid GPU resources.
- `Barrier::Transition` maps `Invalid` to `Undefined` layout (a safe no-op barrier).
- `Image::FromImageData()` returns `std::shared_ptr<Image>` - on failure, returns a shared_ptr containing an empty Image with `ImageState::Invalid`.
- Callers should check `image.State() != ImageState::Invalid` before using the image.
- A default-constructed `Image` is empty (all handles null, `Undefined` state); factory functions set `Invalid` explicitly on failure.

## Retired types

`GeometryRenderItem` (removed) previously mixed CPU (`MeshData`) and GPU (`VertexBuffer`, `IndexBuffer`) concerns in one struct. It was removed as part of CPU/GPU isolation refactoring. GPU resources now live in `MeshGPU`; CPU data stays in `MeshData`.
