# UI Panels

Dock panels are the widgets hosted inside ADS docks; every scene-facing panel inherits `UIPanel` and syncs itself from the per-frame `UIContext`.

## UIPanel base

`UIPanel` (`src/ui/panels/UIPanel.hpp`) is the common `QWidget` base for all dockable panels, so the dock system can treat them uniformly:

- `PanelType` enum identifies each panel: `Viewport`, `Outliner`, `PropertyPanel`, `RenderConfig`, `ShaderEditor`, `Profiling`, `Log` (plus a `Count` sentinel that is never a panel's type).
- `GetPanelType()` returns the enum for O(1) lookup in the panel registry.
- `PanelName()` provides the human-readable dock title, translated through `I18n` in the `"Dock"` context at call time.
- `PanelId()` / `PanelIdFor(PanelType)` provide the stable serialization key, which is never translated. `PanelId()` is the panel's **identity** - ADS uses the dock's `objectName` as the key when saving and restoring layouts, so these strings are part of the project file format and are treated as frozen. `PanelName()` is **display only** and must never be persisted or used as a lookup key.

- `virtual void Refresh(const UIContext& ctx) = 0` - called by `UIManager::Refresh()` each frame to extract the data a panel needs from the context and update its widgets.
- `virtual void Retranslate()` - re-applies user-visible text in the active language. Panels call it once at the end of their constructor (so the startup language applies) and the framework calls it again on every language change. Panels without translatable text (e.g. `Viewport`) keep the default no-op.

The dock title is stored as a translation *key* (`nameKey`, default derived from `PanelType`); `PanelName()` resolves it through `I18n`. See [i18n](i18n.md) for the translation pipeline.

## Viewport

`Viewport` (`src/ui/panels/Viewport.hpp`) is a `QWidget` that exposes a native window handle, which the Application uses to create the surface:

- Uses `WA_NativeWindow` for its Vulkan surface and `WA_DontCreateNativeAncestors` to keep the surrounding dock containers in Qt's backing store. Splitter motion then needs to resize only the viewport's native child window.
- When a splitter moves a dock at its minimum size, the viewport synchronizes its native child window's position with the dock layout. If the dock is shrinking and the current native window would extend past its edge, Qt's layout applies the new position and size together.
- Uses `WA_PaintOnScreen` with a null Qt paint engine so dock repaints bypass the viewport's raster backing store. Its `paintEvent()` emits `exposed()` to request a Vulkan redraw.
- Is focusable (`Qt::StrongFocus`) to receive keyboard input.
- Owns no Vulkan resources. `hwnd()` returns the native handle; the Application
  creates the `VkSurfaceKHR` from it with `platform::CreateSurface()`.

Signals:

- `resized(width, height, mouseDrag)` reports the logical size and whether the left mouse button is held. Application updates the native drawable and publishes the new camera aspect. The viewport emits `resizeSettled()` after mouse release or 120 ms of quiet for a buttonless resize. Application then requests exact-size attachments and resumes accumulation.
- `mouseMoved`, `mousePressed`, `mouseReleased`, `mouseScrolled` - raw mouse-input intents translated to typed event structs. The viewport tracks its own button state and mouse position internally.
- `deleteRequested(const editor::intent::DeleteSelection&)` on the Delete key - a pure intent; the Editor deletes all selected objects.
- `keyPressed(const editor::intent::KeyPress&)` - only keys the input layer recognises are forwarded, and auto-repeat is filtered at the Qt boundary so a held key arms a modal operator once. This is deliberately not a `QShortcut`: a `Qt::WindowShortcut` on G/R/S/X/Y/Z would steal those letters from the shader editor and from every property spinbox, and cannot filter auto-repeat.
- `focusLost(const editor::intent::ViewportFocusLost&)` - a modal transform gesture is driven by viewport keys and the viewport cursor, so clicking into another panel mid-gesture must abort it rather than leave an invisible operator armed against a widget that no longer receives its keys.
- `focusOutEvent` deliberately ignores `ActiveWindowFocusReason` and `PopupFocusReason`: a modal gesture only pauses for those reasons, and aborting would revert in-progress transforms on an app switch, an IME popup or a notification.

`Refresh()` is pure input forwarding plus Vulkan rendering; the panel holds no scene state. Mouse/Delete events are pure intents - the Editor wraps the active scene and forwards dedicated events to controllers.

## Outliner

`Outliner` (`src/ui/panels/Outliner.hpp`) is a Blender-style vertical list of scene objects; each row shows the object type icon, name, and two visibility toggles (viewport / render). It reads scene data via `UIContext` with no Renderer or Vulkan headers.

- `Refresh()` reads the object UID list from `UIContext` and reconfigures pooled `OutlinerRow`s via `setObject()` / `setVisibilities()` / `setSelectionMode()`. The row pool grows when scene objects exceed pool size and recycles existing rows otherwise; extra rows are hidden, never destroyed.
- `OutlinerRow` emits `editor::intent::ObjectClicked{m_objectUid, mods}`; signal lambdas read the row's `m_objectUid` at emission time, so pooled rows stay correct when recycled to a different object.
- The panel emits `objectClicked(const editor::intent::ObjectClicked&)`, `visibilityChanged(const editor::intent::SetVisibility&)` and `deleteRequested(const editor::intent::DeleteSelection&)` (Delete key).
- `Retranslate()` re-applies the category-group title; `EnsureRowPool()` / `RetranslateRow()` make rows created *after* a language switch carry the translated visibility tooltips.

See [Items](items.md) for `OutlinerRow`.

## PropertyPanel

`PropertyPanel` (`src/ui/panels/PropertyPanel.hpp`) shows a type/name header, an editable transform, and a type-specific subpanel for the active scene object.

- `Refresh()` reads `scene->selections.GetActiveObject()`, stores its integer UID (lazy header update), and displays its name with type icon and populates the Position / Rotation / Scale `Vec3Spin` widgets from its `Transform3D`. The header shows an empty state when nothing is selected.
- It emits granular transform events (`editor::intent::SetPosition`, `editor::intent::SetRotation`, `editor::intent::SetScale`) plus camera/mesh/light/environment/debug property events, all carrying the active object's `int objectUid`; it resolves per-id data via `Scene::GetObjectID`.
- It owns one instance of each property preset (camera, mesh, light, environment, debug), shows exactly one per selection (`ShowTypeSubpanel`), and forwards their signals as typed scene events.
- The debug subpanel is shared by `GO_DL` / `GO_DP` / `GO_DM`: `Refresh()` calls `setObjectId()` **before** the setters (it invalidates the caches) and `setDebugType()` to pick the visible rows. The position list is flattened to xyz triples in the forwarding lambda, since `SceneEvents.hpp` stays glm-free.

**`SetEnabled(false)` must not hide the type subpanels - `ShowTypeSubpanel()` alone decides which one is visible.** `Refresh()` runs every frame and calls `SetEnabled()` *before* `ShowTypeSubpanel()`, so hiding the subpanels inside `SetEnabled(false)` hid the visible one and the next line re-showed it. For an object whose `GetTransform()` is null that hide/show pair fired **every frame**; the transient hide stripped focus from any control in the panel and Qt re-homed it on the `Viewport`, so the color swatch flickered between hoverable and not and the picker never kept focus. Hiding all subpanels when nothing is selected is instead done explicitly on `Refresh()`'s two early-return paths.

### Transformable debug objects

`DebugLine` and `DebugPoints` are transformable like any other scene object. Both inherit `Transform3D` and override `GetTransform()` to return themselves, so the gizmo's G/R/S and the panel's Transform group act on them, and the debug draw builder bakes `GetModelMatrix()` into the world-space overlay payload. Their stored vertex/point list is therefore **local space, relative to the transform**: the Positions table edits local coordinates, and moving the transform moves the whole line/point set. `Sprite` remains the only scene type with no transform.

### Property presets

Presets in `src/ui/presets/` are the GOType-specific subpanels of `PropertyPanel`: `CameraProperties`, `MeshProperties`, `LightProperties`, `EnvironmentProperties` and `DebugProperties`. `PropertyPanel` owns one instance of each, shows exactly one per selection, and forwards their signals as typed scene events.

Every preset follows the same contract:

- A `QWidget` holding **one `QGroupBox`** - no dock, no scene access, no Vulkan.
- `setObjectId(int)` binds the panel and **resets the dirty-check caches**, so the first push after a selection change always writes through even when the new object's value equals the old one's.
- Every `set*()` is **dirty-checked** against a cached value and writes through `blockSignals` / `QSignalBlocker`, because `Refresh()` re-pushes the scene's values every frame and must not fight the widget the user is editing.
- Signals carry `(int objectId, value)`; `PropertyPanel` wraps them into `SceneEvents` structs stamped with the active object id.
- `Retranslate()` re-applies every label via `I18n::instance().translate(...)`.
- Rows that apply to only some subtypes are wrapped in a plain `QWidget*` row and toggled with `setVisible` (spot-cone rows for a spot light; line/point rows for a debug type).
- `CameraProperties` edits target plus FOV; `MeshProperties` a path label plus shadow/material checkboxes; `LightProperties` a type label plus power/radius sliders and a shadow checkbox; `EnvironmentProperties` a path label plus intensity/rotation sliders.

#### DebugProperties

One preset serves all three debug types - `DebugLine`, `DebugPoints` and `DebugMesh` share color / opacity / x-ray, and `setDebugType(int goType)` shows or hides the type-specific rows (line width + stipple; point shape + size + projection mode; mesh path label). Antialiasing is deliberately **not** a row: the debug draw builder derives it per primitive kind (solid line and cube edge = smooth, dashed line = not, sprite = always, wire mesh = never), so there is nothing for the user to set.

Its **position table** is the only place in the panel that edits a *list* rather than scalars:

- Edited **absolutely**: a cell edit, an Add and a Remove all emit the whole list via `positionsChanged`. A structural change cannot be expressed per index, and one event shape keeps undo to a single op.
- An unparseable cell reads back as the coordinate it replaced and emits nothing, so a typo mid-edit cannot teleport a vertex to the origin.
- `m_populating` guards the emit path while `setPositions()` repopulates, so a programmatic fill never looks like a user edit.
- Beyond `kMaxRows` (512) the table shows the first 512 rows, goes `NoEditTriggers` and disables Add/Remove - writing back only the visible rows would silently drop the hidden tail. The count label still reports the true size.
- `DebugMesh` hides the table entirely: its geometry is a pooled `MeshData`, not an editable list.

## RenderConfigPanel

`RenderConfigPanel` (`src/ui/panels/RenderConfigPanel.hpp`) provides live-adjustable render settings organized in collapsible `QGroupBox` sections:

- **Shadows**: Algorithm (None / ShadowMapping / SDFSoftShadow / VSSM), PCF filter mode, bias `ScalarSlider` (0.0-0.1, derived step 0.0001, 4 decimals), temporal sampling mode.
- **Ambient Occlusion**: Algorithm (None / SSAO), kernel size spinbox, radius `ScalarSlider` (0.0-5.0).
- **Lighting**: IBL toggle, translucency toggle, exposure `ScalarSlider` (0.0-5.0).
- **Post-Processing**: Anti-aliasing combo, gamma `ScalarSlider` (1.0-3.0), FXAA sliders.
- **Pipeline**: Pipeline type (Forward / Deferred), SSR mode, samples per frame, sampling count (`QSpinBox`, 1-4096, default 64 - the scene frames accumulated after a restart before the renderer stops).

Each control change emits `configValueChanged(editor::intent::SetRenderConfig)`, wired by the Application to `Editor::SetRenderConfig(cfg)`. A bounded slider edit begin/end (`editBegin` / `editEnd`) bounds one undo entry for continuous slider drags.

> **Not yet exposed (issue #22 follow-up):** `RenderConfig::r_debug_draw` - the master switch for the viewport debug/gizmo overlay - has no control in this panel yet. It defaults to `true` and is only reachable by editing a project file. When adding it, a plain checkbox in a new **Overlay** group is enough: the flag gates *publication*, not graph topology, so toggling it needs no render graph rebuild. The same follow-up covers the missing `GO_DL` / `GO_DP` / `GO_DM` cases in `Icons::ObjectIcon` (they currently fall through to the mesh icon), the Outliner add-menu entries for the three debug object types, and their PropertyPanel panels.

## ProfilingPanel

`ProfilingPanel` (`src/ui/panels/ProfilingPanel.hpp`) shows the per-frame GPU/CPU profile returned by the renderer as a `QTreeWidget` (columns: Pass, CPU (ms), GPU (ms), Draws, Dispatches):

- A bold **Frame** root row summarizes the whole frame (CPU record ms, GPU frame ms, total draws/dispatches).
- One child row per pass shows that pass's CPU/GPU ms and draw/dispatch counts.
- `Refresh()` rebuilds the tree only when the frame totals change; GPU columns show `--` until timestamp readback is ready (device support + fence signal). GPU timestamps lag the CPU data by 1-2 frames by design.
- Displayed timings are smoothed with a per-value exponential moving average so the numbers do not jitter frame to frame; draw/dispatch counts are shown raw.
- Pass rows are pooled and never destroyed, mirroring the Outliner row pool - no per-frame item allocation. Columns are dirty-checked (see the lazy-update convention).
- Profiling is always on; the panel is display-only and reads the Vulkan-free profile POD, with no Vulkan or Renderer headers.

See [Items](items.md) for `ProfilingRow` / `ProfilingHead`.

## ShaderEditorPanel

`ShaderEditorPanel` (`src/ui/panels/ShaderEditorPanel.hpp`) edits the GLSL shader of the active mesh or render-graph pass. Its top toolbar groups three icon buttons for Code, Shader Graph and Structure on the left, Compile and Save at the fixed center, and the available shader-stage buttons on the right. Shader Graph opens by default. The mode buttons dim when no editable shader is present. Create Shader spans a row directly below the toolbar when a shader has not yet been created. A pass shader without a graph shows a full-width **Create Shader Graph** button at the top of Graph mode; mesh shaders create their graph with the shader. The empty editor keeps these controls at the top. Compile is muted for a clean stage; Ctrl+R invokes it for a dirty stage.

For a selected `NeuralPass`, the Editor supplies a neural code view for the same panel. It shows only the Code page with Python highlighting: Structure, Shader Graph and shader-stage controls are hidden. Code edits and Compile use the neural Editor intents; switching back to a GLSL target restores the ordinary controls and highlighting.

- **Code mode**: raw GLSL in a `CodeEditor` widget (line numbers, GLSL syntax highlighting). Text changes emit `codeEdited`.
- **Structure mode**: a `QTreeView` (`ShaderStructModel` + `ShaderFieldDelegate`) showing the parsed `ShaderStruct` IR as a 3-level tree (sections -> fields/structs -> members). Type/name cells are edited inline via `QComboBox` / `QLineEdit` editors and emit `structEdited`.
  - **Shader Graph mode**: a computation-flow node editor whose edits use the same shader history. A function call stays one node in the caller, with input sockets named after its parameters; double-click it to open the callee graph. For editable loops, a shaded Loop Zone surrounds its paired Iteration Input and Iteration Output cards and the nodes in its body, header, and step regions. AST import uses temporary dependency columns to assign initial node coordinates. The graph stores coordinates only; the editor reads them without running a layout. Dragging or resizing one node never repositions the others. Shift+A → Loop Zone creates a pair through one Editor edit. Selecting either boundary offers controls to add or remove a typed carried value, or remove the whole zone. The carried values appear as boundary sockets; loop conditions and steps remain graph expressions inside the zone.

Each section header row and each struct-definition row carries a "+" glyph painted at the row's right edge by `ShaderFieldDelegate` (no per-row index widgets - `QTreeView::setIndexWidget` fought with the frequent model resets and macOS accessibility, swallowing input after a click). Clicking it appends a new entry to that section (or a member field to that struct) and emits `fieldAdded`. A toolbar "-" removes the selected entry. Both "Create Shader" (no shader yet) and "Compile" buttons are available; Compile re-parses/generates/compiles and bumps the shader version so the geometry-pass pipeline rebuilds.

**State preservation across `Refresh()`:** the tree model is rebuilt on every shader version change (`setShaderStruct` -> model reset), which would wipe expansion, selection, column spans and keyboard focus. `populateSections()` captures the expanded rows, current selection and focus before the rebuild and restores them after, then re-applies the spans. Opened sections stay open, closed sections stay closed, the selected row survives edits/adds, and window shortcuts (Ctrl+Z) keep working after a "+" click.

Restoring the tree's keyboard focus after the model reset is load-bearing on macOS: without it the accessibility layer chases the dangling focus and swallows key input.

`Refresh()` uses the same integer-UID pattern as the other scene panels: it keeps the active mesh UID and caches the stage type and shader version for lazy updates, and shows an empty state or the "Create Shader" button as appropriate.

Signals (`createShaderRequested`, `compileRequested`, `codeEdited`, `structEdited`, `fieldAdded`, `editBegin`, `editEnd`) are wired by the Application to the Editor and dispatched to a shader controller. See [Editor events](../editor/events.md).

See [Models](models.md) for `ShaderStructModel` and `ShaderFieldDelegate`.

## LogPanel

`LogPanel` (`src/ui/panels/LogPanel.hpp`) is a realtime log viewer reading the core `LogBuffer` via `UIContext::log` (a typed `const LogBuffer*`, polled in `Refresh()`):

- **Row rendering**: `QListView` + `LogModel` (custom `QAbstractListModel` over the buffer) + `LogFilterProxy` (level filter + case-insensitive search) + `LogDelegate` (severity coloring: red Error, dark gray Info). Virtualized - only visible rows are queried.
- **Counts**: a `QLabel` header "INFO n / ERROR m", dirty-checked in `Refresh()`.
- **Controls**: filter combo (All / Info / Errors), search box, auto-scroll toggle (default on), pause toggle, Clear (resets the core buffer), Export... (`*.log` via `QFileDialog` + `std::ofstream`).
- **Error notifier**: on new `NEURUS_ERR` entries, `LogPanel` emits `errorNotified(delta, firstMessage)`; `UIManager` shows a 3s status-bar message ("N new error(s): <first>"). Throttled - repeated errors accumulate in the delta.
- **Release behavior**: `NEURUS_LOG` compiles out, so only `NEURUS_ERR` lines appear and the count reflects that.

See [Models](models.md) for `LogModel`, `LogFilterProxy` and `LogDelegate`.

## PreferencesDialog

`PreferencesDialog` (`src/ui/panels/PreferencesDialog.hpp`) is opened from **File -> Preferences...** (`Ctrl+,`). It is a pure UI widget:

- **Common**, **Scripting**, **Neural**, **Style** and **Plugins** tabs separate everyday settings, script policy/preload controls, neural execution, appearance editing and installed-plugin management. All five apply edits live.
- It is seeded with plain values (language code, target FPS, appearance, `ScriptPreferencesUi`, preferences-file path) and never touches the app-layer `Preferences` type - the Application is its sole manager.
- It emits `languageChangeRequested(QString)` / `targetFpsChangeRequested(int)` / `scriptPreferencesChanged()`, routed through `UIEvents` so the Application applies the change and persists `~/.neurus/preferences.json`. The script values cover the host sandbox policy and the startup preload list.
- Neural offers Automatic, CPU and CUDA. Opening Preferences queries the selected Vulkan device and the embedded Python runtime. CUDA is disabled in the selector when interop is unavailable; a saved CUDA choice from another machine remains visible and runs on CPU there. Switching backends restarts scene sampling on the render thread.
- All changes apply immediately; the dialog only has Close (no OK/Cancel). `SyncFrom(language, targetFps, script)` re-seeds the controls without emitting. Script text fields are semicolon-separated; an empty root list uses the project directory.
- Theme (Automatic, Light, Dark) and Reduce motion emit `themeChangeRequested` and
  `reducedMotionChangeRequested`. `SyncAppearance(theme, reducedMotion)` updates
  these controls silently. Reset to Defaults restores Automatic and motion enabled.
- The Style palette selector chooses Light or Dark for editing independently
  of the active appearance. Eight rows expose window/base/alternate surfaces,
  text/muted text, border, accent and selection colors through swatches and
  validated `#RRGGBB` fields. `styleColorsChangeRequested(scheme, colors)` routes
  the edited scheme to Application for persistence and Theme for live application.
  Editing an inactive palette does not switch themes.
- The palette reset clears overrides for the currently edited scheme only.
  Reset to Defaults clears both schemes along with the other preferences.
- The Plugins page shows name, provider and version in pooled rows inside an
  inset, internally scrolling list. Each row has a reserved, disabled Update
  control, Open Configuration, an enable switch and Uninstall. State, restart
  requirements and diagnostics appear in tooltips. Install ZIP and Install
  Folder sit below the list on the left, with Validate All and Sync All on the
  right. Plugin operations disable
  conflicting controls while running and write errors to the log. Open
  Configuration opens the saved `config.jsonc` in the user's associated editor;
  the page does not rewrite its comments.
- The render-graph editor's **Shift+A** menu lists enabled providers' typed
  project exports: **Plugins → Provider** inserts exported node resources;
  **Apply Render Graph → Provider** applies exported graph resources. Labels
  come from stable provider-qualified export IDs, not compact pass/graph
  template declarations. Menu selection carries the catalog generation and
  graph target; stale selections fail without a partial edit. Catalog listing
  uses metadata and does not construct shaders or GPU resources. See
  [Plugins](../script/plugins.md).
- It connects to `I18n::languageChanged()` so it retranslates while open.
- The language combo's **row 0 is "System default"**, carrying `"auto"` as item data - `I18n::supportedLanguages()` lists catalogs only, so without that row the shipped default would be unreachable from the UI. It is the only row `Retranslate()` touches; the rest name their own language.
- "Reset to Defaults" resets to `"auto"`, 60 FPS, empty script roots/modules/preload, network/subprocess/ctypes off, a 30 s wall clock and no memory limit - the shipped defaults, not the currently detected system code.

See [overview](overview.md#preferences) for the app-level preferences model and [i18n](i18n.md) for language switching.
