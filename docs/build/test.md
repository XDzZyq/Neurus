# Testing

Neurus uses Google Test for both GPU-dependent and non-GPU unit tests, with
reference-image regression as the primary signal for rendered output.

## CPU Boundary Tests

`neurus_cpu_test` runs graph, shader, document and Editor behavior without
linking the renderer, the Vulkan loader, Qt or embedded Python. Shader compilation
uses `neurus_shader` and the CPU shaderc library; passive Asset targets and
`render_api` do not depend on those services. The normal project configure may
locate the Vulkan SDK; this target proves the link boundary, not an SDK-free configure.

```bash
cmake --build build --config Debug --target neurus_cpu_test
ctest --test-dir build -C Debug -R '^Neurus\.CPU\.' --output-on-failure
python scripts/check_layer_boundaries.py
python scripts/test_check_layer_boundaries.py
```

CTest prefixes these cases with `Neurus.CPU.` and also registers the include
check as `Neurus.LayerBoundaries`. Both use the normal build tree; CPU tests run
from its root so `res/` resolves consistently. The include check rejects renderer
internals in asset, Editor, Script and UI code, and enforces Qt/Vulkan-free CPU
layers, including the dedicated CPU Shader module. Shared renderer request/frame
values belong in `src/render_api/`, linked through `neurus_render_api`. This executable complements the full suite and does
not replace GPU or reference-image verification.

CPU cases with the same suite and layer/severity labels share one CTest process.
The grouped command uses an exact positive GoogleTest filter listing every case;
it does not use a suite wildcard. Renderer and RenderAPI cases, and disabled
cases, remain individual CTest entries. CTest's `-R` and `-L` select whole
registrations: a CPU case name generally no longer matches `ctest -R CaseName`.
To run one CPU case directly, use the executable's GoogleTest filter instead:

```bash
(cd build && ./Debug/neurus_cpu_test --gtest_filter='PresetTest.MoveNodeIntoGraph')
ctest --test-dir build -C Debug -R '^Neurus\.CPU\.PresetTest\.'
```

Adjust the executable path to the active build tree and platform (including
`.exe` on Windows). For CPU suite selection use `ctest -R '^Neurus\.CPU\.'`;
layer/severity labels still select registrations without mixing label groups.

After change detection, CI starts the layer-boundary checks, translation checks,
Windows/macOS build matrix and headless Linux build in parallel. The two Python
jobs use a plain checkout. The required `ci-gate` checks all four results.
Documentation-only PRs skip all four jobs and still receive a gate result.

The include checker rejects Application headers in component libraries and
checks UI and Script imports against each consumer's public Editor contracts.
For example, both can use scene event values, UI can read `HistoryView`, and
Script can dispatch through `IEventQueue`. Including `Editor.hpp` or the
concrete event bus from either consumer fails the gate. Review frame ownership
and thread handoffs against the [runtime data flow](../architecture/data-flow.md).

A production source outside `src/editor/operations/` that directly includes
`OperationContext.hpp` fails the boundary check. The context's private
constructor also enforces replay ownership in code that includes an operation
type transitively. A controller that directly includes `OperationManager.hpp`
also fails the check. Controllers can include concrete operation types to describe
edits and submit them through `IOperationSink`. Unit tests for individual
operations use a test-only fixture.

The checker resolves literal project includes against the source directory,
`src/`, and unique header names. It reports forbidden layer dependencies and
Qt/Vulkan includes as `file:line` diagnostics, including Vulkan-bearing
`PlatformSurface.hpp` in UI/CPU code. It checks direct includes, not
macro-generated includes, CMake link dependencies or runtime ownership. Separate
CMake targets and the CPU executable provide additional build/link checks;
architectural review still covers the runtime rules.

## Overview

Neurus uses **Google Test** for both GPU-dependent and non-GPU unit tests. GPU
tests require a Vulkan 1.4-capable device and are excluded from CI; non-GPU tests
(editor layer, events) run on every CI push.

## Test Fixture Hierarchy

**VulkanTestShared (base class for ALL GPU tests).** Location:
`test/shared/TestVulkanShared.hpp`.

Responsibilities:

- Create `vk::raii::Instance` (with surface extensions + debug-utils in Debug)
- Enumerate physical devices, prefer discrete GPU
- Find graphics queue family
- Create `vk::raii::Device` + `SharedQueue` (the mutex-guarded queue wrapper)
- Create `vk::raii::CommandPool` + one-shot command buffers
- Own shared `UploadManager` (`m_uploadManager`) for mesh/light/environment
  uploads
- Provide helpers: `BeginCmd()`, `EndSubmitWait(cmd)`, `ResolveAssetPath()`

```cpp
class VulkanTestShared : public ::testing::Test
{
protected:
    bool HasVulkan() const;
    vk::raii::PhysicalDevice& PhysicalDevice();
    vk::raii::CommandBuffer& BeginCmd();       // Returns a begun one-shot cmd buffer
    void EndSubmitWait(vk::raii::CommandBuffer& cmd);  // Submits + waits that submit
    static std::string ResolveAssetPath(const char* assetRelative);

    bool m_hasVulkan = false;
    std::unique_ptr<vk::raii::Device> m_device;
    std::unique_ptr<neurus::SharedQueue> m_queue;
    uint32_t m_graphicsQueueFamily = 0;
    std::unique_ptr<UploadManager> m_uploadManager;  // Shared upload service
    // ... (full state in header)
};
```

Inheriting tests MUST:

- Call `VulkanTestShared::SetUp()` first in their own `SetUp()` override
- Check `if (!m_hasVulkan) return;` after the base `SetUp()` call
- Call `VulkanTestShared::TearDown()` in their `TearDown()` override
- Use `PhysicalDevice()` for format/limit queries
- Use `BeginCmd()` / `EndSubmitWait(cmd)` for all GPU command sequences

**Override SetUp for special requirements.** Some tests need extensions the base
class doesn't enable. Override `SetUp` completely and re-bootstrap with your
extensions:

```cpp
void SetUp() override
{
    if (!HasVulkan()) return;  // May be true from parent
    // ... custom Instance/Device creation with needed extensions ...
}
```

See `test_scene_wiring.cpp` for an example that enables `VK_KHR_swapchain`.

## Shared Static Helpers

In addition to the protected member methods, `VulkanTestShared` provides static
helper functions/structs for common test operations. These eliminate duplicated
code across test files:

| Helper | Signature | What it does |
|--------|-----------|-------------|
| `TestVertex` struct | `posX/Y/Z, nrmX/Y/Z, uvX/uvY` | 32-byte vertex matching `GeometryPass::BufferLayout` (3 pos + 3 normal + 2 UV floats) |
| `HalfToFloat(uint16_t)` | `static float` | IEEE 754 half-precision (16-bit) to single-precision (32-bit) float conversion |
| `FindMemoryType(pd, typeBits, required)` | `static uint32_t` | Memory type index lookup matching type bits and property flags for staging/buffer allocation |
| `TransitionGbufferToColorAttachment(am, fixture)` | `static void` | Transitions all 4 color attachments (Position/Normal/Albedo/MetallicRoughness) to `eColorAttachmentOptimal` and Depth to `eDepthStencilAttachmentOptimal` |
| `ComputeCameraUBO(Camera&)` | `static CameraUBOData` | Computes view and view-projection matrices from a `Camera` object |
| `MakeTestCamera(w, h)` | `static CameraUBOData` | Creates a default 60 deg FOV camera at `(0,0,2)` looking at origin with given aspect ratio |
| `TestTriangle()` | `static pair<vector<TestVertex>, vector<uint32_t>>` | Returns a 3-vertex triangle (XY plane, facing +Z) + 3 indices, suitable for quick geometry tests |
| `ReadbackHdrOutput(device, pd, queue, qfi, am, w, h)` | `static vector<float>` | Reads back HDRColor RGBA16F attachment to CPU; handles layout transition, staging copy, and half->float conversion |
| `PublishFrame(cache, ctx, out, scene, config?, debugDraw?, gizmoDraw?)` | `static void` | Stands in for both the Editor's per-frame publication and `DeferredRenderer::recordFrame()`: writes the scene's active camera into `RenderCache`'s shared `CameraGPU`, builds the frame through `Editor::BuildSnapshot()` - the same producer production uses - into caller-owned `out`, and points `ctx.snapshot` at it. `out` must outlive `ctx`. The camera is a no-op when no scene camera is activated - which is the default, so activate one (see below) |

All helpers are defined in `test/shared/TestVulkanShared.hpp`. Tests that need a
helper not yet available should add it to the shared header rather than
duplicating it in the local test file.

## Publishing the Frame Before Recording a Pass

`CameraGPU` and `DebugCache` belong to `RenderCache`, and the **frame driver**
(`DeferredRenderer::recordFrame()`) writes them once per frame *before* any pass
records. The scene graph resolves the connected Camera source into Geometry's
camera input and writes its descriptor; standalone pass tests supply that input
through the shared test helper. `DebugPass` binds the camera directly in the
overlay graph. Both passes skip drawing when their camera resource is absent. The
other passes read what is being rendered from `ctx.Frame()` - the owned
`RenderFrameSnapshot` the Editor published - so a pass sees a camera only when
the frame carries one (`ctx.Frame().HasCamera()`).

A test that drives a pass directly *is* both the Editor and the frame driver, so
it must publish a frame first, from storage it owns:

```cpp
RenderFrameSnapshot frame;   // caller-owned; must outlive ctx
VulkanTestShared::PublishFrame(*m_renderCache, ctx, frame, &scene);
m_geometryPass->Record(*cmd, *m_renderCache, ctx);
```

Forget it and the pass records nothing - no validation error, just an empty
attachment and a reference-image diff that points nowhere near the cause.
`PublishFrame` fills the shared `CameraGPU` **and** builds the snapshot through
`Editor::BuildSnapshot()` - the same producer production uses, not a second
builder that could drift from it - so `ctx.Frame()` carries the viewing camera
that `LightingPass`, `SSAOPass`, `ShadowDepthPass` and `ShadowIntensityPass`
read; a UBO-only publish would leave all four skipping their work. Two things
are load-bearing. `frame` is caller-owned storage that must outlive `ctx`,
because `ctx.snapshot` only borrows it - let it fall out of scope and every pass
reads freed memory. And the call goes exactly where `recordFrame()` does -
before the first pass records - since ordering is load-bearing: `ShadowDepthPass`
skips its whole sun cascade when the frame has no camera, and a later publish
cannot fill a shadow map that was never rendered.

**A scene camera has to be activated first.** `PublishFrame` builds the snapshot
from `Scene::GetActiveCamera()`, and **no camera is activated by default** - in
the app the viewport looks through the viewport's own camera, so "none" is the
normal state rather than a failure. A test that builds a scene with `UseCamera()`
and stops there publishes a frame with no camera, and
`LightingPass`/`SSAOPass`/`ShadowDepthPass`/`ShadowIntensityPass` see
`ctx.Frame().HasCamera()` false and skip their work: a blank or shadowless
reference image, not a crash. So pair every `UseCamera()` in a render test with
`scene.ActivateCamera(cam->GetObjectID())` (the shared shadow builders in
`test/shared/TestSimpleShadow.hpp` and `TestMultiShadow.hpp` already do).

Usage example - replace 15+ lines of manual G-Buffer transitions with one call:

```cpp
// Instead of manually transitioning each attachment:
VulkanTestShared::TransitionGbufferToColorAttachment(*m_renderCache, *this);
```

## Writing a GPU Test

Pattern:

1. **Include** the shared fixture header and renderer headers
2. **Inherit** from `VulkanTestShared`
3. **Construct** renderer components (RenderCache, passes, etc.) in `SetUp()`
4. **Test body**:
   a. Load assets (OBJ meshes via `ResolveAssetPath()`)
   b. Create scene objects (Camera, Light, Mesh)
   c. Upload vertex/index buffers with staging -> device-local
   d. Record and submit geometry pass
   e. Upload per-frame data (light SSBO, camera UBO)
   f. Record and submit lighting/compute pass
   g. Capture or verify output

```cpp
#include <gtest/gtest.h>
#include "shared/TestVulkanShared.hpp"
#include "render/passes/RenderCache.hpp"
#include "render/GeometryPass.hpp"
// ... other includes ...

class MyFeatureTest : public VulkanTestShared { /* ... */ };

TEST_F(MyFeatureTest, DoesWhatItShould)
{
    if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan GPU.";
    // ... test logic ...
}
```

## Coordinate Space Conventions for Test Scenes

| Quantity | Space | Format | Notes |
|----------|-------|--------|-------|
| Position attachment | World-space | `R16G16B16A16_SFLOAT` | w=1.0 for rendered pixels, w=0.0 for clear |
| Normal attachment | View-space | `R16G16B16A16_SFLOAT` | w=0.0. Remap `(val+1)*0.5` when saving to PNG |
| Camera position | World-space | `vec3` | Push constant to compute shader |
| Light positions | World-space | `vec3` | In PointLightGpu SSBO |
| View matrix | Camera->World | `mat4` | `glm::lookAt()`, stored in UBO + push constant |
| Projection | Clip-space | `mat4` | `glm::perspective()` (may need depth-range fix) |

## Object Scale and Light Placement

This was the single most impactful debugging lesson from the deferred shading
test:

**Object scale matters.** An OBJ mesh at unit scale (radius ~ 1) seen from
distance 5 at 60 deg FOV fills roughly 36% of the viewport. If smaller coverage
is desired, scale vertex positions:

```cpp
v.posX = s[0] * 0.25f;  // Scale to 25%
```

**Light placement matters.** Inverse-square attenuation (`1/d^2`) is aggressive:

- Light at distance 2 -> attenuation = 1/4 = 25%
- Light at distance 3 -> attenuation = 1/9 = 11%
- Light at distance 5 -> attenuation = 1/25 = 4%

For visible lighting with typical power values (10-100), keep lights within 2-4
units of the geometry surface. A light at `(3,3,3)` with the sphere at origin
gives distance ~ 5.2; moving it to `(2,2,2)` gives distance ~ 3.5.

**Camera position** relative to geometry also changes what portion of the scene
is visible. A camera at `(0,2,5)` looking at origin sees the sphere from
above-front; the visible hemisphere has negative world-space z.

## Sun Shadow Test Patterns

**Depth math validation (`test_sun_shadow_depth.cpp`).** Follows the
`test_shadow_cubemap.cpp` depth validation pattern for orthographic projection.
Key differences from point light cubemap tests:

- **Projection**: Orthographic (`glm::ortho()`) with configurable frustum planes.
  No perspective division needed; depth is linear in world-space z.
- **Depth range**: NDC Z in `[0, 1]` (Vulkan convention). Requires
  `GLM_FORCE_DEPTH_ZERO_TO_ONE` to be defined before GLM includes.
- **No distance/farPlane division**: Unlike cubemap depth which computes
  `gl_FragCoord.z = distance / farPlane`, orthographic depth from `glm::ortho()`
  maps world-space z directly to NDC [0,1] via the projection matrix. No manual
  depth normalization is required in the vertex shader.
- **Push constant**: `SunShadowPushConstants` struct carries `mat4 lightViewProj`
  (view x projection matrix). View matrix is `glm::lookAt()` from light
  position/direction; projection is `glm::ortho()`.
- **Shadow map**: 2D `VK_FORMAT_D32_SFLOAT`, 2048x2048 resolution, accessed via
  `RenderCache::GetShadowMap(lightUID, LightType::SUNLIGHT)`.

**Test pattern**: Place occluder geometry (for example a quad at y=-5, 5 units
forward from the eye at y=-10) filling the ortho field. Compute expected depth
value at the occluder's pixel using the orthographic projection formula:
`Vz = world_y - eye_y = -5 - (-10) = 5` (view-space, left-handed),
`ndc = (Vz - near) / (far - near) = (5 - (-10)) / (30 - (-10)) = 15/40 = 0.375`.
The eye distance (`sun_depth_range = 10`) is decoupled from the far plane
(`sun_shadow_far = 30`) so geometry sits at mid-depth instead of the far
boundary. The fragment shader writes `gl_FragCoord.z` (NDC depth). Read back the
shadow map depth buffer, verify that occluder pixels have the expected depth and
background pixels have the clear value (1.0).

**Sun shadow intensity eval (`test_sun_shadow_intensity.cpp`).** Validates that
the `SunShadowIntensityEval` compute shader samples the sun depth map and writes
per-pixel shadow intensity to the `ShadowIntensity` layered array.

- **Descriptor binding**: non-compare `sampler2D` at binding 0, storage image
  (`image2DArray`, `r8`) at binding 1. Separate descriptor set layout from the
  point/spot cubemap pipeline within `ShadowIntensityPass`.
- **Sampling**: one depth lookup at the UV produced by the light's
  view-projection, offset by `vec2(jitter.xy) * uvRadius`; softness comes from
  accumulating that jittered sample over `r_sampling_count` frames, not from a
  PCF kernel.
- **Shadow comparison**: `ndc.z - bias > shadowDepth`, using orthographic depth
  with no cubemap direction logic; a fragment outside the shadow frustum is lit.
- **Output**: Single `R8_UNORM` value per pixel written to the light's assigned
  layer in the `ShadowIntensity` 2D array.

**Test pattern**: Render occluder geometry into a 2D orthographic shadow map via
`SunShadowDepthPass`. Then run `SunShadowIntensityEval` compute shader over a
full-screen quad. Read back the shadow intensity layer and verify:

- Pixels behind the occluder have intensity > 0 (shadowed).
- Pixels not behind the occluder have intensity = 0 (lit).
- Intensity values are within [0, 1] range (R8_UNORM).

**Extended deferred test (`test_deferred_shading.cpp`).** The deferred shading
integration test includes a sun light alongside point lights. Additional
attachments/checks:

- **Sun light SSBO**: `SunLightGpu` struct at LightingPass binding 6, with
  `direction`, `color`, `intensity`, and shadow parameters.
- **Shadow intensity layer**: Verify the sun light's assigned layer in the
  `ShadowIntensity` array is populated correctly.
- **HDRColor**: Should show visible sun light contribution (directional lighting
  with shadow attenuation on the lit side).

## Mandatory Verification Steps

**Python PIL verification (REQUIRED before committing any reference images).**
Every reference image must be verified with Python before commit. This is not
optional:

```python
from PIL import Image
from collections import Counter

for name in ["Position", "Normal", "Albedo", "MetallicRoughness", "HDRColor"]:
    img = Image.open(f"test/render/reference/deferred/{name}.png")
    pixels = list(img.getdata())
    unique = Counter(pixels)
    non_black = sum(1 for p in pixels if p != (0, 0, 0, 0) and p != (0, 0, 0, 255))

    print(f"{name}: {len(unique)} unique colors, {non_black} non-black pixels")

    # Fail if only 1 unique value (uniform output = broken rendering)
    if len(unique) <= 1:
        raise ValueError(f"{name}: UNIFORM OUTPUT - lighting or geometry likely broken")

    # Fail if zero non-black pixels for geometry passes
    if name in ("Position", "Normal", "Albedo") and non_black == 0:
        raise ValueError(f"{name}: ALL BLACK - geometry not rendered")
```

**VUID check (REQUIRED before pushing a GPU test or renderer change).** Run
the test executable and verify zero `VUID-` violations in output:

```bash
# Run the affected test suite
./build/Debug/neurus_test.exe --gtest_filter="SunShadow*:DeferredShading*" 2>&1 > test_output.txt

# Verify zero VUID violations
grep -c "VUID-" test_output.txt
# Expected: 0

# Also check the main application
$output = & "build/Debug/Neurus.exe" 2>&1; Start-Sleep -Seconds 3
if ($output -match "VUID-") { Write-Host "VALIDATION ERROR DETECTED" }
```

Never skip this check. Validation errors that go unnoticed in the IDE's debug
output window will still crash the application on other machines or driver
versions.

## Reference-Image Regression Testing

**Pattern (first-run -> second-run comparison).** The deferred shading test
(`test_deferred_shading.cpp`) establishes this pattern for GPU output
validation:

1. **First run**: Test enumerates 5 attachments (Position, Normal, Albedo,
   MetallicRoughness, HDRColor). For each, check if `reference/deferred/Name.png`
   exists. If ANY is missing, capture all 5 as PNGs into the reference directory
   and `GTEST_SKIP()`.
2. **Second run**: All reference images exist. Capture attachments as `.tmp`
   PNGs, load both captured and reference, compare pixel-by-pixel with a
   per-channel tolerance of +/-2. FAIL on any mismatch.

**Attachment-to-PNG conversion rules.** Each attachment format maps to RGBA8 PNG
differently:

| Attachment | Format | remapSigned | Conversion |
|------------|--------|-------------|------------|
| Position   | `R16G16B16A16_SFLOAT` | `false` | half->float->clamp[0,1]->U8 |
| Normal     | `R16G16B16A16_SFLOAT` | `true`  | half->float->`(val+1)*0.5`->clamp->U8 |
| Albedo     | `R8G8B8A8_SRGB` | `false` | raw U8 (sRGB-encoded) |
| MetallicRoughness | `R8G8B8A8_Unorm` | `false` | raw U8 |
| HDRColor   | `R16G16B16A16_SFLOAT` | `false` | half->float->clamp[0,1]->U8 |
| SelectionOutline | `R8_UNORM` | `false` | raw U8 (0=no highlight, 255=edge highlight) |
| ComposedOutput | `R16G16B16A16_SFLOAT` | `false` | half->float->clamp[0,1]->U8 (gamma-corrected composed output) |
| OverlayOutput | `R16G16B16A16_SFLOAT` | `false` | half->float->clamp[0,1]->U8 (composed scene with the selection highlight and overlays - what the swapchain blit reads) |

**Background pixels** (no geometry rendered) have:

- Position: `(0,0,0,0)` -> PNG black
- Normal: `(0,0,0,0)` -> PNG (0,0,0) after signed remap -> (127,127,127) after
  `(val+1)*0.5` for zero -> actually background check in ConvertHalfToU8 writes
  alpha=0 for background normal pixels
- Albedo: `(0,0,0,0)` -> PNG black
- MetallicRoughness: `(0,0,0,0)` -> PNG black
- SelectionOutline: `0` -> PNG black (no highlight on clear pixels)
- ComposedOutput: `(0,0,0,0)` -> PNG black
- OverlayOutput: `(0,0,0,0)` -> PNG black

**Generating and verifying reference images:**

```bash
# Delete old references
rm test/render/reference/deferred/*.png

# Run test - generates + skips
make check FILTER="-R DeferredShading"

# Run test again - compares against newly generated references
make check FILTER="-R DeferredShading"
```

**(IMPORTANT) Always verify references with Python** before committing:

```python
from PIL import Image
from collections import Counter

img = Image.open("test/render/reference/deferred/HDRColor.png")
pixels = list(img.getdata())
unique = Counter(pixels)
print(f"Unique values: {len(unique)} out of {len(pixels)}")

# Check: if only 1 unique value, lighting may be broken (should vary across sphere)
```

Key things to check:

- **Position**: should have a visible blob with varying R/G values (B may be 0
  depending on camera orientation). Non-black pixel count = rendered sphere area.
- **Normal**: should have smoothly varying RGB values on sphere pixels. Uniform
  normals suggest a transform bug.
- **Albedo**: white on sphere pixels (255), black (0) on background. If ALL
  pixels are white, the clear isn't working or geometry covers everything.
- **MetallicRoughness**: R=0 (metallic), G=127-128 (roughness 0.5) on sphere,
  black on background. If background shows non-zero, clear isn't working.
- **HDRColor**: should show visible lighting (brighter on the lit side). If
  uniformly dark (~8) everywhere, lighting contribution is zero.
- **`reference/debug/DebugLine_Visible.png`** (64x64, DebugPass): a two-color
  image is the *correct* result here, not a broken one - a white overlay line on
  a black target. Verify by counting: exactly two colors, ~250 white pixels
  forming a 5-row band across the middle. A single unique value means the overlay
  did not rasterize or the whole target was covered.
- **`reference/gizmo/GizmoAxisLine.png`** (64x64, GizmoPass): the same two-color
  image, and **byte-identical** to `DebugLine_Visible.png` - verified with numpy,
  not assumed. That is the expected result, not a copy-paste accident: the two
  overlay passes share `overlay_line.vert.glsl` / `overlay_line.frag.glsl` and the same 16-byte push block,
  and the test submits the same segment against the same camera. The difference
  lives in the depth buffer, which is primed to *near* here, so an identical
  image is the proof that GizmoPass has no depth attachment. Verify the same way
  (exactly two colors, ~250 white pixels, rows 29-33, cols 7-56).

## Running Tests

```bash
# Build tests
cmake --build build --config Debug

# Run all tests
make check

# Run a specific test by name pattern
make check FILTER="-R DeferredShading"

# Run a specific individually registered renderer test case
make check FILTER="-R DeferredShadingTest.GbufferAttachments"

# Run the CPU boundary executable's cases
make check FILTER="-R ^Neurus[.]CPU[.]"

# Run the test executable directly with GTest filters
build/Debug/neurus_test --gtest_filter="DeferredShadingTest.*"
```

### Selecting by layer and severity

Each CTest entry has one `Layer::*` label identifying the subsystem under test and one `Severity::*` label describing the impact of a regression. Repeated `-L` options select their intersection. Use `-N` to preview the matching names before running them.

```sh
ctest --test-dir build -C Debug --print-labels
ctest --test-dir build -C Debug -N -L "^Layer::Editor$" -L "^Severity::High$"
ctest --test-dir build -C Debug -L "^Layer::Editor$" -L "^Severity::High$" --output-on-failure
make check FILTER="-L Severity::Critical"
```

| Severity | Regression impact |
|---|---|
| Critical | Data loss, a broken isolation guarantee, a deadlock, or failure of a primary rendering path |
| High | A major workflow fails or produces incorrect output |
| Medium | A localized feature or input behaves incorrectly |
| Low | Presentation, logging, or diagnostic details degrade |

Assign new Google Test suites in [NeurusTestLabels.cmake](https://github.com/XDzZyq/Neurus/blob/master/cmake/NeurusTestLabels.cmake). Cases inherit the suite's labels. Use a `Suite.Case` entry when a case has a different owner or impact. CTest applies the mapping after discovery through `TEST_INCLUDE_FILES`. The two Python checks receive their labels at registration.

`make check` resolves the single-config `build/debug` tree whenever it exists and
falls back to the multi-config `build/` tree otherwise, running `ctest` in
whichever it selected. On a case-insensitive filesystem `build/Debug` and
`build/debug` are the same directory while `build/CTestTestfile.cmake` is a
separate, older list, so a bare `ctest -C Debug` from `build/` could report stale
results; resolving `build/debug` first avoids that. CI is unaffected - it
configures a fresh multi-config tree and still passes `-C` to select a
configuration.

### Headless Linux

The Linux suite runs without Qt and without a window (the environment comes from
`~/.bashrc` as described in [build.md](build.md#linux-headless)):

```bash
cmake --preset linux
cmake --build build/linux -j 8
cd build/linux && ctest --output-on-failure -j 2
```

`test/shared/test_main_headless.cpp` replaces the Qt runner, and the UI tests,
the Qt application tests and every test whose subject is a QObject (the
`UIEvents` bus, `Input.cpp`, the panels) are not compiled. The GPU tests run
against the real device; `TestWindow` reports an invalid handle so the tests
that need a presentation surface skip, exactly as they do on macOS.

Validation layers come from the SDK, so `VK_ADD_LAYER_PATH` must point at
`$VULKAN_SDK/share/vulkan/explicit_layer.d`; run each suite from `build/linux` so
`res/` and `testdata/` resolve. Reference-image tests still write under
`test/render/reference/` and are compared the same way.

Headless snapshots are taken from the `OverlayOutput` attachment, not from a
swapchain image, so the reference images and the headless capture share the same
source image.

**Filtering test output.** Coupled test output can be hard to parse. Use these
patterns to pinpoint failures:

```bash
# PowerShell: Get only passed/failed summary
cd build; ctest -C Debug --output-on-failure 2>&1 | Select-String -Pattern "tests passed|tests failed"

# PowerShell: Get ALL failing test names (***Failed marker)
cd build; ctest -C Debug --output-on-failure 2>&1 | Select-String -Pattern "\*\*\*Failed"

# PowerShell: Filter to a specific subsystem
cd build; ctest -C Debug -R "SceneWiring|SSAO|Lighting" --output-on-failure 2>&1 | Select-String -Pattern "FAIL|pass|fail"

# PowerShell: Run test binary directly for cleaner output
./build/Debug/neurus_test.exe --gtest_filter="SceneWiring*" 2>&1 | Select-String -Pattern "FAILED|Running|OK|PASSED"

# PowerShell: List failing tests only (gtest summary line)
./build/Debug/neurus_test.exe --gtest_filter="SceneWiring*" 2>&1 | Select-String -Pattern "FAILED.*test"

# Bash/Git Bash: Same patterns but use grep instead of Select-String
cd build && ctest -C Debug --output-on-failure 2>&1 | grep -E "tests (passed|failed)|FAILED"
```

**Test working directory.** CTest runs the test exe with
`WorkingDirectory = CMAKE_BINARY_DIR` (for example `build/`). The `res/` folder
is copied to `CMAKE_BINARY_DIR/res/` by a POST_BUILD step on `neurus_test`.
`ResolveAssetPath()` reads assets directly from CWD (for example
`res/obj/sphere.obj`) without relative-path probing.

## Debugging GPU Test Failures

**HDRColor is black / near-black.** Checklist (in order):

1. **Position attachment early-out**: `posSample.w < 0.5` in the compute shader.
   If Position.w is 0 (clear value), all pixels early-out -> pure black output.
   Check the Position PNG: if it shows a sphere, w should be 1.0 on those pixels.
2. **Light distance**: With inverse-square falloff, a light 5+ units away from
   the surface may contribute only 4% or less of the light power. Move the light
   closer or increase power.
3. **Object scale**: A coarse icosphere (20 triangles, radius ~ 1) can fill most
   of a 256x256 viewport at 60 deg FOV from distance 5. Scale vertices down with
   `pos * 0.25f`.
4. **Descriptor bindings**: Verify that the compute shader's bindings (0-3 for
   G-Buffer samplers, 4 for storage image, 5 for light SSBO) match the
   `DescriptorSetLayout` bindings in
   `LightingPass::CreateDescriptorSetLayout()`.
5. **SSBO data**: Check that the `PointLightGpu` struct in C++ matches the
   `PointLight` struct in GLSL exactly (same offsets, same padding, same total
   size of 48 bytes). Use `static_assert` in C++.
6. **Push constants**: Verify the `LightingPushConstants` struct alignment
   matches the GLSL push constant layout (96 bytes total: int + pad12 + vec4 +
   mat4).
7. **Validation layers**: Run in Debug mode. If no validation errors print, the
   API usage is correct and the issue is algorithmic.

**G-Buffer attachments all uniform.** If Albedo, MetallicRoughness, and HDRColor
show the same values on ALL pixels (both sphere and background), suspect:

1. **Dynamic rendering clear not working**: Verify `vk::AttachmentLoadOp::eClear`
   is being specified and the clear values are correct.
2. **Geometry covers all pixels**: Very coarse meshes (20-triangle icosphere) can
   have large projected triangles. Scale down or move camera back.
3. **Pipeline color blend writes everywhere**: Check no attachment has
   `blendEnable = VK_TRUE` with source factor that bleeds across pixels.

**Validation error debug.** If validation layers print an error:

1. Read the error message to identify the violated VUID.
2. Check the VUID in the Vulkan spec (or search web for the exact error).
3. Fix the root cause - never suppress validation errors with `#ifndef _DEBUG`.

**Runtime validation error capture.** Vulkan validation errors are routed
through a `vk::DebugUtilsMessengerEXT` callback function, NOT directly to stdout
or stderr. This means standard output redirection (`2>&1`) may or may not capture
validation messages depending on how the callback is implemented.

Common validation error patterns:

1. **Wrong image view type**: Creating `VkImageView` with
   `VK_IMAGE_VIEW_TYPE_CUBE` for per-mip sub-resources of a cubemap is invalid -
   each per-mip view covers one array layer (not 6). Use
   `VK_IMAGE_VIEW_TYPE_2D_ARRAY` with `layerCount = 6` instead.
2. **Missing command pool reset flag**: `vk::CommandPoolCreateInfo` without
   `VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT` will trigger
   `VK_ERROR_VALIDATION_FAILED_EXT` if `vkResetCommandBuffer()` is called
   explicitly.

Why validation errors can be invisible:

| Output channel | Visible in terminal? | Captured by `2>&1`? |
|---|---|---|
| `std::cout` from callback | Yes | Yes (stdout) |
| `std::cerr` from callback | Yes | Yes (stderr) |
| File-only logger | No | No |
| Silent/no-op callback | No | No |
| `OutputDebugString` (VS Debug Output window) | No | No |

How to capture validation errors reliably:

1. **Capture the app's output, then drive it through the CLI** - redirect both
   streams when the session starts, and exercise the commands the change touches:

   ```powershell
   $app = Start-Process "build/Debug/Neurus.exe" -ArgumentList "--session","verify" `
     -RedirectStandardOutput build/verify.out -RedirectStandardError build/verify.err -PassThru
   while (-not $app.HasExited) {
     & build/Debug/cli/neurus.exe status verify *> $null
     if ($LASTEXITCODE -eq 0) { break }
     Start-Sleep -Milliseconds 500
   }
   & build/Debug/cli/neurus.exe project new --force --session verify
   & build/Debug/cli/neurus.exe object add --type camera --name VerifyCam --session verify
   & build/Debug/cli/neurus.exe object set --name VerifyCam --position 1,2,3 --session verify
   & build/Debug/cli/neurus.exe snapshot capture --path build/verify.png --session verify
   & build/Debug/cli/neurus.exe close verify --force
   Select-String -Path build/verify.out,build/verify.err -Pattern "VUID-|NEURUS_ERR"
   ```

   The redirect captures both `std::cout` and `std::cerr` from any debug callback,
   and the commands give the renderer real work instead of an idle window.

2. **Verify the debug callback implementation** in `VulkanContext.cpp` or
   `TestVulkanShared.cpp`. The callback should write to `std::cerr`, not
   `std::cout`, so validation messages survive stderr-only captures:

   ```cpp
   static VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(
       VkDebugUtilsMessageSeverityFlagBitsEXT severity,
       VkDebugUtilsMessageTypeFlagsEXT /*type*/,
       const VkDebugUtilsMessengerCallbackDataEXT* data,
       void* /*userData*/) {
       std::cerr << "[VALIDATION] " << data->pMessage << std::endl;
       return VK_FALSE;
   }
   ```

3. **Explicitly verify after fixing** suspected validation issues by replaying
   the same CLI commands against a fresh session and re-reading its log:

   ```powershell
   if (Select-String -Path build/verify.out,build/verify.err -Pattern "VUID-|NEURUS_ERR") {
       Write-Host "VALIDATION ERROR STILL PRESENT"
   }
   ```

4. **Be aware of the IDE pitfall**: Visual Studio's Debug Output window
   (`OutputDebugString`) can receive validation messages through a separate
   channel. The application may appear clean in the IDE while silently violating
   validation rules when run outside it. Always verify from a clean terminal, not
   from within the IDE.

## CI Expectations

- **Non-GPU tests** (editor layer, events): Run on every CI push. Must pass.
- **GPU tests**: Excluded from CI (no Vulkan 1.4 device in GitHub Actions). Must
  pass locally before merging.
- **Reference images**: Committed to the repository. If a PR changes rendered
  output, the reference images must be regenerated and re-committed.

**Regenerating reference images for a PR:**

1. Delete the affected `test/render/reference/*/*.png` files.
2. Run the test twice (first run generates, second run compares).
3. Verify the new references with Python (`PIL.Image` analysis).
4. Commit the new PNGs alongside the code changes.
5. The PR reviewer should verify the visual change is expected.

## GPU Test Patterns (Quick Reference)

These patterns were established during deferred PBR development and apply to all
GPU tests:

- **Inherit `VulkanTestShared`** (`test/shared/TestVulkanShared.hpp`). The base
  class bootstraps Instance -> PhysicalDevice -> Device -> Queue -> CommandPool.
- **Use `BeginCmd()` and `EndSubmitWait(cmd)`** for every GPU command sequence.
  `BeginCmd()` returns a one-shot command buffer; `EndSubmitWait(cmd)` submits
  and waits-idle.
- **Reference-image tests**: "first-run-generates, second-run-compares" pattern.
  First run captures attachments as PNGs to `reference/deferred/` and SKIPs;
  second run compares pixel-by-pixel against those references with +/-2
  tolerance.
- **Attachment format conversions**: HDRColor (`R16G16B16A16_SFLOAT`) converts
  via half->float->clamp->U8. Normal attachments use signed remap `(val+1)*0.5`
  before clamp.
- **Test scene scale**: A sphere OBJ (radius ~ 1) fills ~36% of a 256x256
  viewport at 60 deg FOV from distance 5. Scale vertices with `pos * 0.25f` or
  reposition camera/light as needed.
- **Light placement**: Inverse-square attenuation `1/d^2` is aggressive. Keep
  test lights within 2-4 units of geometry for visible lighting. A light at
  distance 5 produces only ~4% radiance vs distance 2.
- **Debugging black HDRColor**: First check that Position.w > 0 (the early-out in
  the compute shader), then check attenuation distance, light power, and
  descriptor bindings. Don't assume "zero lighting" means the compute shader is
  broken.
- **Verify references with Python** before committing: use `PIL.Image` to check
  uniform values, unique pixel counts, and histogram analysis.
- **Use `UploadManager::UploadMeshData()` + `RenderCache::UseMeshGPU()` instead
  of raw VBO/IBO** in rendering tests.
  Instead of creating `VertexBuffer`/`IndexBuffer` directly (which duplicates GPU
  upload logic and bypasses the `MeshData` path), load geometry through
  `MeshData` and let the upload service build the buffers and the cache hold
  them:

  ```cpp
  // BEFORE (direct buffer creation - only for buffer-specific tests):
  VertexBuffer vbo(device, pd, queue, qfi, vertexData, size, stride, count);
  IndexBuffer  ibo(device, pd, queue, qfi, indexData, isize, icount);

  // AFTER (required for rendering/feature tests):
  auto meshData = std::make_shared<MeshData>();
  meshData->LoadObjFromString(kObjString);  // or LoadObj(path)
  UploadManager upload(device, pd, queue, qfi);
  cache.UseMeshGPU(objectId, upload.UploadMeshData(*meshData));
  // Access GPU resources through the cache, never through a Mesh:
  //   const MeshGPU* gpu = cache.GetMeshGPU(objectId);
  //   gpu->vertexBuffer, gpu->indexBuffer, gpu->vertexCount, gpu->indexCount
  ```

  Tests that already build a `Scene` call
  `VulkanTestShared::EnsureMeshesUploaded(cache, scene, device, pd, queue, qfi)`
  instead, which uploads every mesh and skips the ones already
  resident.

  **Exemption**: `test_buffers.cpp` and `test_vulkan_buffer.cpp` are the unit
  tests for `VertexBuffer`/`IndexBuffer`/`Buffer` hierarchy - they use raw
  buffers by design and are exempt from this rule.

- **"Extract, Don't Duplicate"**: Before writing a helper function in a test
  file, check if `VulkanTestShared` already provides it (see Shared Static
  Helpers above). If a helper is needed across 2+ test files, extract it to
  `TestVulkanShared.hpp` as a static method. Do **not** duplicate vertex structs,
  half-float converters, G-Buffer transition logic, or camera UBO computation -
  they are already centralized.

- **Temporal shadow tests** (`test_temporal_shadow.cpp`): Pure-logic tests that
  do NOT require a GPU. Test Halton sequence generation (Halton2/3/5 produce
  values in [0,1), jitter maps to [-0.5,0.5], and results are deterministic).
  Test `ComputeShadowAlpha` for both FixedEMA (alpha=1/8) and MovingAvg
  (alpha=1/(frameCount+1)) modes, verifying frame 0 always returns alpha=1
  (overwrite). Run in CI.

- **SceneController tests** (`test/editor/test_scene_controller.cpp`): Non-GPU
  tests that drive `SceneController` through the `EventQueue` (events carry `int
  objectUid` payloads; the controller resolves them against the fixture's Scene
  via a `ControllerContext`). Cover selection (select / background-clear /
  shift-add / deselect), visibility flags (light visibility enqueues
  `editor::event::LightingInvalidated`), transform (position/scale; light transform enqueues
  `editor::event::LightingInvalidated`), camera target/FOV, mesh shadow/material, light
  power/radius/shadow/cutoff (power/radius/cutoff enqueue `editor::event::LightDataInvalidated`,
  shadow enqueues `editor::event::LightingInvalidated`), environment intensity/rotation, scene-add
  GPU sync (mesh/light/env add enqueues `editor::event::SceneObjectGpuUploadRequested`, camera
  does not; shadow-enable enqueues it, shadow-disable does not), and dirty
  semantics (`editor::event::SceneModified` on property changes, never on selection).
  Payload-capture variables for `editor::event::LightDataInvalidated` /
  `editor::event::SceneObjectGpuUploadRequested` are plain `int` (the events carry
  `objectUid`). Run in CI.

- **ShaderLinkOp tests** (`test/editor/test_shader_controller.cpp`
  `ShaderCreateUndoTest`, `test/editor/test_operation_serialization.cpp`
  `OperationSerializationTest.ShaderLinkOp_RoundTrip`): Non-GPU tests that verify
  Create Shader is undoable as a pool-preserving membership toggle. A fixture
  mirrors `Editor::Initialize`'s `ShaderLinkRestored` / `ShaderUnlinkRestored`
  subscriptions (pooled mesh + pooled `RenderShader`; the restore events carry
  `int objectUid`); asserts: submit `ShaderLinkOp` -> mesh linked; undo ->
  `o_shader`/`o_shaderId` cleared while the pool keeps the shader; redo -> the
  SAME pooled shader relinked (no new object minted); stale mesh UID no-ops; and
  the op round-trips through a cereal JSON archive. Run in CI.

- **Log Buffer Tests** (`test/core/test_log_buffer.cpp`,
  `test/ui/test_log_model.cpp`): Non-GPU tests that run in CI. `LogBufferTest`
  (core) covers ring capacity + wrap (drops oldest), per-level counts
  (Info/Error) including wrap adjustment, Clear() resets size/counts/seq,
  monotonic seq assignment, thread-safe Append from 2 threads. `LogModelTest`
  (ui) covers rowCount matching the buffer, custom role data
  (Level/Timestamp/Source/Message/Seq), Refresh inserting new rows, Clear reset.
  `LogFilterProxyTest` (ui) covers the level filter (All/InfoOnly/ErrorsOnly),
  case-insensitive search, and level + search combined.

- **Headless raster-pass tests** (`test/render/test_debug_pass.cpp`, issue #22):
  a raster pass that draws into `RenderCache` attachments with `LOAD_OP_LOAD`
  needs **no swapchain, renderer or RenderGraph** - the fixture primes the
  attachments by hand and records the pass over them, so it runs everywhere
  including macOS, where the presentation-based `SceneWiringTest` cases are
  skipped:

  ```cpp
  m_cache = std::make_unique<RenderCache>(*m_device, PhysicalDevice());
  m_pass  = std::make_unique<DebugPass>(*m_device, PhysicalDevice(), 2);
  // Prime: clearColorImage(black) + clearDepthStencilImage(depth) via TransferDst
  // Run:   RenderContext ctx; RenderFrameSnapshot frame;  // frame outlives ctx
  //        PublishFrame(*m_cache, ctx, frame, &scene, &config, &debugDraw);
  //        m_pass->Record(*BeginCmd(), *m_cache, ctx); EndSubmitWait(c);
  ```

  **Isolate one variable per test rather than reading one composite image.** The
  four line tests submit the *same* segment against the *same* camera and differ
  only in depth/x-ray: far depth + depth-tested => drawn (rasterization works);
  near depth + depth-tested => **not** drawn (depth occlusion works); near depth
  + x-ray => drawn (x-ray bypasses depth); empty list => 0 draws and an untouched
  image. Because #1 and #3 produce identical pixels, "x-ray draws" cannot be
  faked by a pass that simply ignores depth - #2 would fail. **Measure position,
  not just area.** Geometry is chosen to be analytically predictable (camera at
  `(0,-5,0)` looking down +Y, up = +Z, so a segment along X through the origin is
  a horizontal band across the middle of a square target), and the assertions
  check the lit row/column extent, not a pixel count alone. **Time the marginal
  cost, not the absolute.** A record-submit-wait round trip is dominated by fixed
  submission and fence latency, so timing the 10,000-segment case alone measures
  the driver. Time 1 segment and 10,000 and assert the *difference* against issue
  #22's 0.5 ms budget - and assert the structural half exactly (10,000 segments
  must still be 2 draw calls). A slightly negative marginal is a pass, not an
  anomaly. **Distinguish a wireframe from a fill by area ratio, not by eye.** The
  wire-mesh test uploads a 4x4 quad OBJ through `UploadManager::UploadMeshData`,
  registers the MeshGPU under an arbitrary cache id, and points a `DebugWireMesh`
  at it. That the result is *edges* is asserted by counting lit pixels against
  the area of their own bounding box: 220 of 2116 (10%) for five thin edges,
  where a filled quad would light nearly all of it. A regression from
  `PolygonMode::eLine` to `eFill` therefore has to fail, which a "something was
  drawn" assertion would not catch. **Assert the target, and assert the image it
  must NOT touch.** The overlay target is `OverlayOutput` in production, so the
  test does not rely on the production choice: `SetTarget()` is retargeted to
  `FXAAOutput`, the other post-chain image.
  `SetTarget_RedirectsTheOverlayToFXAAOutput` primes *both* images black,
  retargets the pass, then measures each: lit pixels on `FXAAOutput`, **exactly
  zero** on `ComposedOutput`. The negative half is the half that matters - a
  regression to a hardcoded target would still light the attachment the positive
  half checks. The geometry and band bounds are shared verbatim with
  `DepthTestedLine_VisibleAgainstFarDepth` so the two tests differ in one variable
  only; equal lit counts then prove one set of pipelines serves either
  attachment, which is what their identical format and usage buy. This is the
  only test that covers `SetTarget()`, so the fixture's `PrimeAttachments` /
  `Measure` take an optional `AttachmentName` rather than hardcoding
  `ComposedOutput`.

- **GizmoPass tests** (`test/render/test_gizmo_pass.cpp`): the same headless
  fixture, aimed at the three ways `GizmoPass` is deliberately *simpler* than
  `DebugPass`. Each claim gets one test and the tests are readable as a contrast
  with the file above. **Prove "no depth attachment" by re-running DebugPass's
  occlusion test and expecting the opposite.**
  `AxisLine_DrawsThroughNearDepth` submits the same segment, the same camera and
  the same fully-near depth prime as
  `DebugPassTest.DepthTestedLine_OccludedByNearDepth`, with **no** `XRay` flag -
  and asserts the line is drawn. A regression that quietly attached the G-Buffer
  depth fails exactly this test and nothing else, and the missing flag is what
  stops it from being the x-ray path under another name. **Null and empty are
  different code paths, so test both.** The snapshot always carries a `gizmoDraw`
  value, so the pass itself has only the empty early-out; the *null* case lives
  in the fixture, which takes the guide by `GizmoDrawList*` and skips the cache
  update when it is null - the "no gesture in progress" state that must cost
  nothing. The test asserts
  `GizmoCache::GetFrameCount() == 0`, which is stronger than a pixel count
  because the cache allocates its first ring slot inside `Update()`. An *empty*
  list is the frame a gesture *ends* on; it must still upload, so the test runs a
  real guide first and then asserts the counts were retired to zero - a skipped
  update would leave stale geometry resident and keep drawing it. **Assert the
  draw count against the payload that would split.** 49 segments + 1 point is the
  real constrained-Rotate guide, and half the segments carry an `XRay` bit.
  `DebugPass` would spend up to six draws on that; `GizmoPass` must spend exactly
  two, because it has no partition to split on and nothing reads the flag. **Test
  draw order with color, not with position.** Depth is off and blending is
  alpha-over, so submission order alone decides what wins where two guides
  overlap. A red axis line plus a white pivot sprite makes the winner readable
  from the green channel: green at the centre => points were submitted last, and
  the line's far end staying pure red => the sprite is not silently oversized.
  **A black prime cannot catch a LOAD_OP_CLEAR.** `GizmoPass` draws into the
  finished image, so clearing would discard the whole render - but cleared black
  and loaded black are the same pixels. `LoadOpLoad_PreservesTheShadedImage`
  primes the target to 0.25 grey and checks two corners survive, which is why
  `PrimeAttachments` takes a clear color as well as an `AttachmentName`.

- **Overlay blend tests** (`test/render/test_overlay_blend.cpp`): headless GPU
  test of the copy that makes an overlay-only frame possible. It primes the scene
  tail and the R8 mask, runs one `OverlayCopyPass`, and asserts the blended
  texels, the *exactly* copied texels where the mask is 0, and that the scene tail
  itself is untouched. **A pass that wrote the tail in place would pass once**, so
  `RedrawingTwiceIsIdempotent` is the test that catches it: the highlight would
  accumulate into a solid block on the second run. `SetSourceMovesTheCopyInput`
  pins the FXAA-on/off source choice, and `GetIO()` is asserted to name the tail
  and the mask as reads and `OverlayOutput` as its only write.

- **DebugDrawBuilder tests** (`test/editor/test_debug_draw_builder.cpp`, issue
  #22): non-GPU tests that pin the three CPU-side contracts `DebugPass` trusts
  but cannot check - the x-ray **partition** (`xraySegmentStart` /
  `xrayPointStart` become draw ranges, so an off-by-one draws x-ray geometry
  depth-tested while every draw and pixel count still looks plausible), the
  **revision** (exactly one `Touch()` per rebuild; `DebugPass` skips its upload
  on a matching revision, so a missing Touch freezes the overlay and a double
  Touch re-uploads every frame), and **world-space baking**. Also covers
  dirty-flag lifecycle, `PackDebugColor`'s `0xAABBGGRR` layout and clamping,
  opacity folded into the packed alpha, and the `PointType::CUBE` -> 12-edge
  decomposition - the last checked *geometrically* (every edge axis-aligned, one
  side long, 4 per axis, corners on the cube surface) rather than by index. Run
  in CI.

  > `Scene::ResPool` is an `unordered_map`, so the order of primitives from
  > *different* objects is unspecified. Assert over counts, boundary values, or
  > predicates keyed off the boundary itself
  > (`EXPECT_EQ(Has(flags, XRay), i >= xraySegmentStart)`) - never an absolute
  > index, which would make the suite flaky across libstdc++/libc++ or a
  > hash-seed change.

- **Prove a passing suite is not vacuous by mutating the source.** Green tests on
  their own prove nothing (the project rule: *do not cheat yourself*). Back the
  implementation up outside the repo, inject realistic defects, and confirm that
  *exactly the intended* tests fail - for `DebugDrawBuilder` that was: drop
  `m_xraySegments.clear()`, move the boundary assignments *after* the `insert`
  calls, and drop `m_list.Touch()` => 8 targeted failures. Then restore and
  **verify with `diff` that the source is byte-identical** before rebuilding.

- **Editor overlay redraw tests** (`test/editor/test_editor_overlay_redraw.cpp`):
  non-GPU, run in CI. Pins the Editor's half of the overlay contract against a
  recording `render::RenderRequestSink`, because both failure directions are silent on
  screen: a selection change and a deselection each post exactly one
  `render::RedrawOverlaysRequest` and **no** `render::ResetAccumulationRequest` (not posting
  leaves the outline stuck after convergence; posting a reset would discard the
  converged image for a click), an idle tick posts nothing (a redraw every tick
  would re-present forever), and arming the gizmo posts a reset *and* a redraw.

- **Frame mailbox and render-thread tests** (`test/render/test_frame_mailbox.cpp`,
  `test/render/test_render_thread.cpp`): headless, no GPU, every wait bounded and
  resolved on a condition variable or future rather than a sleep. The mailbox
  tests cover the acquisition contract - `Wait`/`Reuse`/`Idle`, `Repeat` carrying
  no new frame, `Invalidate` dropping the pending frame and forcing `Reuse` and
  `Idle` to wait for a fresh publish - plus the status priority
  (Stopped > Interrupted > Frame, with `Repeat` as the no-frame fallback) and the
  enqueue-then-signal ordering. The
  render-thread tests drive the loop with a fake renderer and pin the new
  behaviour directly: `ConvergedAccumulationDrawsExactlyTheSamplingCount`,
  `APostedRequestRestartsAccumulation`,
  `AnOverlayRedrawDrawsOnceMoreWithoutRestartingAccumulation`,
  `AFramePublishedBeforeAPostIsNeverDrawnAfterIt`, and
  `ADrawThatProducedNothingWaitsInsteadOfSpinning` (a Retry must not busy-spin),
  plus `PickIsAnsweredWhileTheRendererIsIdle`.

- **Render request queue tests** (`test/render/test_render_request_queue.cpp`):
  headless (no GPU) tests of the Editor-to-renderer handoff contract. Cover strict
  FIFO within a batch (checked index-by-index so a reorder or a stack reversal
  fails rather than passing on "all requests came back"), whole-batch swap-out
  (`TakeAll()` leaves with the storage, so a `Post()` arriving mid-execution lands
  in the next batch, asserted structurally), and move-through (capture a request's
  SPIR-V `data()` pointer before posting and assert the drained request reports
  the same address - true only if the payload was stolen end to end rather than
  copied). Run in CI.

- **Render request executor tests** (`test/render/test_render_request_executor.cpp`):
  offscreen GPU coverage for `RenderRequestExecutor` - the handlers that used to
  live in the Editor, now proven against a real device. The fixture builds exactly
  what `DeferredRenderer` hands the executor (`RenderCache` with a `LightingCache`,
  `UploadManager`, `GeometryPass`), which `DeferredRenderer` itself cannot do
  headless. Each test drives a request the way the per-frame drain does and asserts
  the GPU-side effect: residency flipping absent -> present, FIFO surviving a scene
  drop mid-batch, a sun light getting a depth map and no colour cubemap where a
  point light gets both, a `regenerate` replacing the found cubemap vs an
  idempotent upload leaving it, a pipeline request carrying its own SPIR-V so a
  recompile cannot retroactively change which version it builds, and a single-light
  SSBO rewrite landing on the uid an earlier full rebuild indexed. Requires a
  Vulkan 1.4 GPU; skipped in CI without one.

## Common Pitfalls

| Pitfall | Symptom | Fix |
|---------|---------|-----|
| Object too large | Geometry fills entire viewport, G-Buffer uniform | `pos * 0.25f` |
| Light too far | HDRColor = ambient only (8,8,8) | Move light to dist 2-4 |
| Light radius too small | Attenuation too strong | Set `light_radius = 10.0f` |
| Push constants misaligned | Shader reads garbage | Check struct alignment |
| SSBO struct mismatch | Light data corrupted | `static_assert(sizeof == 48)` |
| Missing depth-range define | Wrong clip-space Z range | Add `GLM_FORCE_DEPTH_ZERO_TO_ONE` |
| Wrong normal space | Lighting doesn't match geometry | VS stores view-space, compute transforms back |
| First-run reference stale | Test passed against old reference | Delete PNGs, regenerate, verify |
| No `VK_EXT_DEBUG_UTILS` | Deferred validation errors | Include in Debug builds |
| Manual Vulkan bootstrap | Test file has its own Instance/Device/Queue/CommandPool setup (~70 lines) | Inherit `VulkanTestShared` base class |
| Raw VBO/IBO in rendering test | Test creates `VertexBuffer`/`IndexBuffer` directly | Use `UploadManager::UploadMeshData()` + `RenderCache::UseMeshGPU()` (or `EnsureMeshesUploaded` for a scene) |
| Duplicated `TestVertex` struct | `struct TestVertex { ... }` defined locally in test file | Use `TestVertex` from `TestVulkanShared.hpp` |
| Duplicated helper functions | `HalfToFloat`, `TransitionGbufferToColorAttachment`, `FindMemoryType` repeated across files | Use static helpers from `VulkanTestShared` |
| Placeholder/stub test file | File with single `GTEST_SKIP` test | Delete from CMakeLists.txt; do NOT write new test logic unless planned |
| **Stale reference from wrong cwd** | Reference images appear at `D:\Projects\test\render\reference\` instead of `test/render/reference/` | Running the test binary directly from outside the CTest working directory causes resource path resolution to differ (resources are copied to `CMAKE_BINARY_DIR/res/`) - always use `ctest -C Debug` from `build/`; if running the test binary directly, `cd build` first. Clean stale directories with `Remove-Item -Recurse -Force test/` at the project root. |

## Development Cycle Checklist

Every subagent, feature implementation, or bugfix MUST complete ALL of the
following steps before declaring the task done. Partial completion is NOT
acceptable - skip none of these steps.

1. **Build -> 0 errors**

   ```bash
   cmake --build build --config Debug
   ```

   No compilation errors, no linker errors. Warnings should be addressed or
   justified.

2. **Run `Neurus.exe` -> check terminal output**

   ```powershell
   $output = & "build/Debug/Neurus.exe" 2>&1; Start-Sleep -Seconds 3; Write-Host $output
   ```

   Scan for:
   - `VUID-` validation violations
   - `[VALIDATION]` prefixed errors from the debug messenger
   - Crashes (access violations, segfaults)
   - Unexpected `NEURUS_ERR` log lines

3. **Run tests related to the task**

   ```bash
   make check FILTER="-R <related_test_name>"
   ```

   Verify the test that is associated with the task FIRST. Otherwise, it will
   waste too much time on running the whole test suite.

4. **Run tests -> 100% all pass**

   ```bash
   make check
   ```

   ALL tests must pass. Do not ignore failures; fix them or update reference
   images if the change is intentional.

5. **Verify feature works visually**
   - Screenshots: check that `TakeScreenshotAllAttachments()` exports all
     relevant attachments. They are written under `<exe dir>/screenshots`
     (the executable's directory, not the process working directory), and the
     saved path is logged.
   - Visual check: the rendered viewport shows the expected result (lighting,
     shadows, geometry, etc.).
   - Manual viewport interaction and resize testing are handled by the user.

6. **No stubs, TODOs, or placeholders remain**
   - No `// TODO`, `// FIXME`, `// STUB`, or placeholder comments left behind in
     the changed files.
   - No hardcoded magic numbers without documentation.
   - No commented-out code blocks unless explicitly justified.

7. **Feature workflow** - For new rendering features, follow the four-wave
   implementation pattern (Foundation -> Core -> Integration -> Tests/Docs) with
   per-wave verification.

## Command Session End-to-End

The CPU-only suites under `test/command`, `test/app` and `test/session` cover
framing, the registry, the protocol, the dispatcher and the close policy. The
full lifecycle needs the windowed application and a GPU, so verify it manually:

```bash
make build

# Start a named background session and wait for readiness.
build/Debug/cli/neurus open res/default.neurus.json --name e2e-check

# The registry entry exists under ~/.neurus/sessions/e2e-check.json.
build/Debug/cli/neurus list
build/Debug/cli/neurus status e2e-check
build/Debug/cli/neurus --format json status e2e-check

# Close it and confirm the entry and process disappear.
build/Debug/cli/neurus close e2e-check
```

Additional checks:

- Run `neurus close` with no name while two sessions are live: it must print
  `AMBIGUOUS_SESSION`, exit 3, and leave both running.
- `neurus close --all` must close every live session.
- Edit the scene, then `neurus close <name>`: it must refuse with
  `DIRTY_PROJECT`. `--save` must persist and close; `--force` must discard.
- Closing the terminal must leave the session running.
- Launching `Neurus.exe` directly must create no registry entry and open no
  listener.

A windowed snapshot needs a presented image from the current swapchain generation.
Before the first presentation, or immediately after target recreation, capture
reports that no frame has been presented instead of reading an undefined image.
A CLI smoke test should wait for a rendered frame before requesting its capture.
