# Lessons Learned

Encountered issues and the rules they produced. Each entry is a **symptom** and
the **rule** that prevents it. Design detail behind these lives in
[`docs/`](../../docs/README.md).

## Build and tooling

- **UI builds on Windows but macOS cannot find `vulkan/vulkan_raii.hpp`.**
  The SDK environment can hide a Vulkan-bearing platform include in UI code.
  Rule: native handles use `platform/NativeWindow.hpp`; `PlatformSurface.hpp`
  stays at the GPU boundary. UI is Vulkan-free in the layer checker.
- **Linux cannot link pass reflection helpers that Windows resolves.** A helper
  needed by a pass constructor lived in an earlier renderer archive. Rule:
  compile shader layout reflection into `neurus_render_passes`, alongside its
  callers, rather than relying on archive rescans or adding a target cycle.
- **A `ctest` run reports tests passed but nothing executed.** A multi-config
  build tree has no tests without `-C`. Rule: always name the config -
  `cd build && ctest -C Debug --output-on-failure` - and read an unexpected suite
  total as "wrong tree", not "tests disappeared". See
  [tips.instructions.md](tips.instructions.md).
- **Reference images appear outside the tree** (for example
  `D:\Projects\test\render\reference\`). Rule: run tests through CTest so the
  working directory is `CMAKE_BINARY_DIR`, where `res/` is copied. Never launch
  the test binary by hand from another directory.
- **`error C1128: number of sections exceeded object file format limit`.** Rule:
  `/bigobj` is already applied to every MSVC translation unit; when a TU trips
  C1128 again, split that TU - do not add the flag.
- **SIGSEGV at `0x1` on the Debug leg only after a dependency change.** An
  `qtadvanceddocking` archive linked against a different Qt's inline templates.
  Rule: the prebuilt ADS archive is used only when its `build_info.txt`
  `qt_version` and `cxx_standard` match this build exactly; rebuild (re-stamp) the
  archive whenever Qt changes.
- **Warnings that appear only on the Release leg.** `NEURUS_LOG` compiles to
  nothing in Release, and the validation messenger is built in
  `if constexpr (kEnableValidation)`, so a catch variable or the debug callback
  used only there becomes unused (MSVC C4101 on the variable, C4505 on the
  function). Rule: mark the variable or function `[[maybe_unused]]` rather than
  restructuring the code, and build Release as well as Debug before calling a
  leg warning-free.
- **MSVC C4456 on a parser branch that redeclares the shared `word` buffer.**
  `ShaderParser::ParseShaderCode` keeps one `std::string word` for every branch,
  and an inner `std::string word;` shadows it. Rule: `word.clear()` before the
  branch reads, so the buffer starts empty exactly as a fresh string would.

## Validation and synchronization

- **No validation output despite a bug.** Validation goes through the
  debug-utils callback, and the IDE's Debug Output window is a separate channel.
  Rule: capture with `2>&1` and grep for `VUID-`; never trust a clean IDE.
- **A sync hazard with zero core validation errors.** Layouts can be consistent
  while ordering is wrong. Rule: after touching barriers or submit scopes, re-run
  with
  `VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT`.
- **Per-frame-random tearing of an overlay on MoltenVK, no validation error.**
  A producer pre-transitioned its output to the state it guessed the next
  consumer wanted, so the consumer's barrier covered no writes. Rule: a pass
  transitions the images it is about to *use* and leaves its own outputs in its
  own write state (`ShaderWrite`); the consumer orders against it.
- **Two threads submit to the same queue: a validation threading error, or a
  MoltenVK crash inside `vkQueueSubmit`.** Vulkan requires external
  synchronisation on a queue handle, and two wrappers around the same handle
  give it two mutexes - the same as no mutex. Rule: reach a queue only through
  `SharedQueue`, one per handle (`VulkanContext` hands out the same object when
  graphics and transfer return one `VkQueue`); never call a raw `vk::Queue`
  method or `device.waitIdle()` directly.
- **A discard transition hazards against the previous reader.**
  `Undefined`/`Invalid` must use `eAllCommands`, never `eTopOfPipe`, as a source
  stage.
- **`vulkaninfo` lists only `llvmpipe` on a machine with a working NVIDIA GPU.**
  The image has the compute userland but not the graphics userland:
  `/etc/vulkan/icd.d/nvidia_icd.json` points at `libGLX_nvidia.so.0`, which is
  absent, so that ICD cannot initialize
  (`vk_icdNegotiateLoaderICDInterfaceVersion` returns
  `VK_ERROR_INITIALIZATION_FAILED`). Rule: install the driver's graphics
  libraries **matching the loaded kernel module**
  (`NVIDIA-Linux-x86_64-<same-version>.run --no-kernel-module`); a newer
  userspace than the module, or Ubuntu's transitional `libnvidia-gl-*` stubs,
  cannot work.
- **`vkCreateInstance` returns `VK_ERROR_INCOMPATIBLE_DRIVER` on a server whose
  GPU is fine.** The loader is older than the requested `VK_API_VERSION_1_4`
  (Ubuntu 22.04 ships 1.3.204). Rule: put the SDK's 1.4 loader directory
  (`$VULKAN_SDK/lib/VulkanLoader/lib`) on `LD_LIBRARY_PATH` - and nothing else
  from the SDK's `lib/`, or its shaderc shadows the released prebuilt - and keep
  the 1.3 retry in `VulkanContext::CreateInstance`. See
  [docs/build/build.md](../../docs/build/build.md#linux-headless).
- **A headless capture writes a black PNG, or validation reports a layout
  mismatch inside `Screenshot`.** `Screenshot::CaptureSwapchain` hardcodes
  `PRESENT_SRC` in both barriers, and a headless frame never presented anything.
  Rule: offscreen captures read `OverlayOutput` through the tracked image state
  (`Screenshot::CaptureAttachment` / `Image::ReadImageData`), and a capture
  before any drawn frame fails loudly instead of reading an empty attachment.
- **`VK_EXT_headless_surface` is not a portability answer.** NVIDIA 550 does not
  advertise it, so a "keep the swapchain, drop the window" design does not run
  without an X server. Rule: the presentation seam is `OutputTarget`
  (`SwapchainTarget` / `OffscreenTarget`), and the headless path acquires
  nothing.
- **`cereal` dynamic-init anchor link errors when adding an executable.**
  `neurus_asset` includes the registration header for the `neurus_operations`
  anchor, whose definition lives in `neurus_editor`; a single-pass GNU linker
  that sees the editor archive before the asset archive leaves the symbol
  undefined. Rule: order `neurus_asset` before `neurus_editor` on the link line,
  as `neurus_headless` does.
- **A Vulkan test asserts a platform surface extension exists.** The headless
  platform requires none, so the assertion fails on a correct build. Rule: assert
  that every `platform::RequiredInstanceExtensions()` entry is advertised, not
  that a named surface extension is there.

## Renderer threading and resource lifetime

- **One frame drawn with lights or meshes that do not match its snapshot.** A
  request that ran ahead of its snapshot changes the GPU state the frame draws
  with (a light SSBO, a mesh entry) while the snapshot still describes the older
  state, so the image disagrees with the panel and the edit can be undone by the
  next draw. Rule: requests reach the renderer only with their published frame -
  `RenderThread::Post` appends to the posting queue and `Publish` moves it into
  the frame it hands over - so never execute a request from `Post`. A frame
  displaced before the render thread took it, or dropped by `Invalidate()`, hands
  its requests to the next publish in posting order, so nothing is lost and no
  request runs against an older snapshot than its own tick.
- **Use-after-free of a mesh or an environment entry that is replaced or
  removed.** Regenerating an environment over a resident entry, or dropping the
  scene's entries, would free GPU buffers a submitted frame still reads. A mesh
  upload over a resident id is a no-op (`render::UploadMeshRequest` returns early), so a
  mesh entry is only ever removed with the scene. Rule: never write an uploaded
  `MeshGPU`/`EnvironmentGPU`. Install a new table entry instead
  (`RenderCache::UseMeshGPU` / `UseEnvironmentGPU` install a fresh
  `shared_ptr<const MeshTable>`/`EnvironmentTable`) and let each frame keep the
  table it drew with until its fence is seen signalled. That is why those handlers
  need no drain, while a pipeline replace, light-SSBO growth and the scene drop
  still do.

## Correctness and "do not cheat yourself"

- **A uniform, all-black or all-white reference image "passes".** Rule: verify
  every reference with Python PIL before committing - fail on <= 1 unique colour
  or on zero non-black pixels for a geometry pass.
- **A green suite that proves nothing.** Rule: back the implementation up
  outside the repo, inject realistic defects, confirm that exactly the intended
  tests fail, then restore and `diff` the source to byte-identical before
  rebuilding.

## GPU test scenes

- **HDRColor is black.** Check, in order: `Position.w > 0` (the compute early-out),
  light distance (inverse-square falloff), light power, then descriptor bindings.
  Do not assume the compute shader is broken.
- **G-Buffer attachments are uniform everywhere.** The object is too large or the
  camera too far - scale vertices (`pos * 0.25f`) or move the camera back.
- **A pass draws nothing and reports no error.** A test that drives a pass
  directly must publish a frame first
  (`VulkanTestShared::PublishFrame(cache, ctx, out, scene, ...)`) from
  caller-owned `out` that outlives `ctx`, and a scene camera must be activated
  (`scene.ActivateCamera(...)`) - no camera is active by default. Two ways to get
  silence instead of a compile error: publish no frame and every pass reads the
  empty `ctx.Frame()` - zero draws, black image; or publish a frame with no
  active camera and the lighting and shadow passes skip on
  `ctx.Frame().HasCamera()`. Build the snapshot through the production
  `Editor::BuildSnapshot()`, never a hand-rolled one, or the suite validates
  passes against a frame production never builds.
- **Shadow depth is off by 2x / clip-space Z is wrong.** Define
  `GLM_FORCE_DEPTH_ZERO_TO_ONE` before any GLM include.
- **Shadow intensity is zero everywhere.** Enable comparison mode on the shadow
  sampler (`VK_COMPARE_OP_LESS_OR_EQUAL`).
- **Push constants or SSBO data read as garbage.** Keep the C++ struct
  byte-for-byte with the GLSL declaration; `static_assert` the size and check
  `offsetof` for every field.
- **Metal logs `Impacting Interactivity` and loses the device under `-j4`.**
  The GPU watchdog reclaims a process the window server cannot service for
  seconds, and a validation-instrumented four-way run can submit enough GPU work
  at once to cross that line. Rule: keep each GPU submit short; a rerun that
  passes is the accepted evidence for an `UploadEnvironment_*` watchdog hit, not
  a longer timeout or a smaller test set.

## Temporal accumulation

- **Accumulation attributed to the wrong pass.** The EMA
  `mix(prev, sample, alpha)` lives in the shadow-intensity compute shaders
  (`shadow_eval.comp.glsl`, `sun_shadow_eval.comp.glsl`), i.e. `ShadowIntensityPass` - not
  `ComposePass`, which applies gamma and draws the checkerboard using the camera projection.

## Editor and viewport

- **The gizmo handle keeps the previous camera's scale / a camera change does not
  move it.** The guide is a fixed pixel budget, so the camera is an input. Rule: a
  camera change must `MarkGizmoDirty()`.
- **The view snaps or dangles after activating, deactivating or deleting a
  camera.** Those land inside `EventQueue::Process()`. Rule: sync the view camera
  before and after `Process()`, and again after the delete subscription has run.
- **A cancelled gesture leaves the document needing a save.** Rule: a drag frame
  (and the cancel path) is `ObjectPreviewed` with no `editor::event::SceneModified`; only a
  confirm is `ObjectMutated`. `editor::event::SceneModified` is one-way.
- **A just-opened project reads dirty with no edits.** The layout half of
  `Application::IsDirty()` compares `ExportLayout()` with the saved blob, and two
  things move the layout without any edit: `restoreGeometry()` normalises a
  geometry saved on another screen, and `QMainWindow::statusBar()` creates the
  status bar on first use, so the first error notification shrank the dock area
  and refit every splitter. Rule: rebase `app_savedUiState` on `ExportLayout()`
  after `ApplyLayout()` and again on the first frame tick, never on the file
  blob, and create window chrome (status bar, toolbars) up front, not lazily.

## Process and environment

- **Asset path tests pass locally but fail on Windows CI.** Compare native
  `std::filesystem::path` components directly; `.string()` uses the system code
  page and can throw on Unicode names. Use UTF-8 explicitly for stored strings
  and diagnostics. When checking file identity, use `std::filesystem::equivalent`
  so short Windows aliases and canonical paths compare correctly. Include a
  supplementary Unicode character in path regressions to catch locale dependence.

- **"Access denied" / file-in-use when launching `Neurus.exe` or a test.** Two
  agents built or ran at once. Rule: only the master builds, and only one agent
  runs `ctest` or a Neurus session at a time; subagents compile-check only and
  never invoke the build system.
- **Another agent's in-progress edits vanish.** Rule: never use `git stash` while
  others are editing.
- **Replacement characters appear where non-ASCII used to be in source.** Rule:
  never use PowerShell `Set-Content -Force`; use the native `write`/`edit` tools,
  which preserve UTF-8.
- **Neurus CI fails at the dependency step right after a `lib/external/Neurus-Lib`
  submodule bump.** CI downloads the prebuilt libraries from the matching
  Neurus-Lib release, so a push that references a Neurus-Lib commit whose release
  does not exist yet makes that download fail. Rule: when
  `lib/external/Neurus-Lib` is modified or its pointer moved, push Neurus-Lib
  first, wait for its build/release workflow to succeed, and only then push
  Neurus (see
  [git-workflow.instructions.md](git-workflow.instructions.md)).
- **`neurus open` on macOS waits for the full timeout on an app that already
  died.** `kill(pid, 0)` succeeds on an unreaped zombie, and a failed `execv` in
  the forked child is invisible to the parent. Rule: `IsProcessAlive` reaps its
  own exited child with `waitpid(WNOHANG)` first, and `SpawnDetached` uses
  `posix_spawn`, which returns the exec error synchronously, matching
  `CreateProcess`.
- **The detached app holds the CLI's files open on macOS.** A plain fork/exec
  passes every descriptor without `O_CLOEXEC` to the app. Rule: spawn with
  `POSIX_SPAWN_CLOEXEC_DEFAULT` and open only stdin/stdout/stderr explicitly.
- **`neurus use` binding is lost under `sh -c` or a script on macOS.** A
  parent-pid identity changes with every wrapper. Rule: key the macOS fallback
  identity on the POSIX session and its leader's start time. Each agent shell
  tool call usually starts a new session, so a binding made in one call is not
  seen by the next; pass `--session` or `NEURUS_TERMINAL_ID` in harnesses.
- **An e2e session rewrites the user's `~/.neurus/preferences.json`.**
  `NEURUS_SESSIONS_DIR` redirects only the registry. Rule: the Application saves
  preferences at shutdown only when they changed since load.

## Documentation build

- **`mkdocs build` dies on `FileNotFoundError: site/assets/.doxy/<project>/xml/index.xml`.**
  Not a doxygen fault - doxygen run standalone over `src/` succeeds every time.
  mkdoxy 1.2.8 does not check its own subprocess: `doxyrun.py` `run()` discards
  stderr and ignores the return code, so an intermittent doxygen failure passes
  silently and the build dies later reading the missing index. Measured near one
  clean run in four. `mkdocs` cleans `site/` at the start of every build, so the
  bad state does not persist and a plain re-run usually succeeds. Rule: keep the
  single retry in `make doc` and `docs_build.yml`; do not mistake it for a
  config error in `mkdocs.yml`. If it does wedge, `rm -rf site .mkdoxy docs/Neurus`.
- **`mkdocs build --strict` fails on a link to generated output.**
  `validation.links.not_found` defaults to a warning, which `--strict` promotes
  to an error, so a markdown link to a gitignored artifact such as
  `docs/graphify.html` breaks every build where that artifact is absent. Rule:
  link generated files with a raw `<a href>`, which MkDocs leaves unvalidated.
  Remember it is also left unrewritten, so the path must be URL-relative to the
  rendered page, not source-relative.
- **The structure graph publishes as a few hundred community blobs instead of
  symbols, with names like `string` or `SceneController.cpp`.**
  `graphify extract` alone was run. Rule: always follow it with
  `python scripts/post_rebuild_cleanup.py`, which strips noise nodes, merges
  duplicates, prunes tiny communities and applies the curated names. Without it
  the graph also exceeds graphify's 5000-node viz ceiling and silently degrades
  to a community-only aggregate.
