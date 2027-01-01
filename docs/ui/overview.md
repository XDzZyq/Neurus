# UI Layer

The Neurus UI layer is a Qt6 Widgets application built on Qt-Advanced-Docking-System (ADS) that presents editor state, hosts the Vulkan viewport, and forwards user intent to lower layers as Qt signals.

## Architecture

The UI is the top of the unidirectional isolation chain:

```mermaid
flowchart TD
    ui["UI Layer - Qt6<br/>no rendering logic"]
    editor["Editor Layer<br/>Scene, config, controllers"]
    renderer["Renderer Layer - Vulkan-HPP<br/>vk::raii"]

    ui -->|"Qt signals / slots"| editor
    editor --> renderer
```

- UI emits signals via `UIEvents`. It never calls the Editor or Renderer directly.
- The Editor translates raw input into typed events through `EventQueue` and dispatches them to Controllers.
- The Renderer receives read-only scene data through `Context` objects and never calls back into the Editor.

Cross-layer communication must go through `UIEvents` (UI to Editor), `EventQueue` (typed events inside the Editor), typed `render::RenderRequest`s (Editor to Renderer), or `Context` objects; the `EventQueue` is not a channel to the Renderer. Direct coupling across layers is forbidden - the Renderer must not include Editor or UI headers, and the UI must not include Renderer headers (it exposes only the viewport's native window handle).

The UI layer owns the main window, the dock layout, and the viewport widget. The viewport exposes a native window handle (`Viewport::hwnd()`); the surface and every other Vulkan object live below the UI.

## UIManager

`UIManager` (`src/ui/UIManager.hpp/cpp`) is the `QMainWindow` subclass at the center of the layer. It owns:

- the ADS dock manager (`ads::CDockManager`),
- the menu bar and its translation registry,
- the panel registry (`std::map<PanelType, QWidget*>` plus `std::map<PanelType, ads::CDockWidget*>`),
- the per-frame `Refresh()` pipeline,
- layout export/apply, retranslation fan-out, and the Preferences dialog.

The Application seeds it with plain values (`UIManager(language, targetFps, scriptSettings, prefsPath)`) - the UI never touches the app-layer `Preferences` type.

`Refresh(const UIContext& ctx)` iterates every registered panel and calls `Refresh(ctx)` on each; it also caches the undo/redo stack labels for the Edit submenus. It is called from the frame loop after the renderer draws, keeping widgets in sync with Editor/Project state.

`GetPanel<T>()` returns a typed pointer to a panel by `PanelClass::kType` (each panel class provides `static constexpr PanelType kType`), and `GetDock(PanelType)` returns the dock widget.

## Dock layout (ADS)

Panels are created in `CreateDocks()` and placed in dock areas:

```
Left:   Outliner
Center: Viewport | Render Graph Editor (tabs)
Right:  Property Panel | Render Config (tabs)
Bottom: Shader Editor | Profiling | Log | Script Console (tabs)
```

- The Viewport is created **first** (an ADS requirement) and added to the left area, with closable disabled.
- The unused Texture Viewer placeholder has been removed. Every remaining dock hosts a registered `UIPanel`.
- Panels use `ads::CDockWidget::ForceNoScrollArea` where a scroll area would fight the hosted content.

The default arrangement reserves most space for the viewport and groups utility
panels into tabs. Existing projects retain their saved arrangement; **View >
Restore Default Layout** adopts the new default.

Docks are created through `UIManager::MakeDock()`, which titles them with the translated `PanelName()` and then overwrites `objectName` with the stable `PanelId()`.

### Render Graph Editor

Choose **View → Open Render Graph Editor**. A project using the built-in graph shows a single **Create Render Graph** button. Clicking it creates a project copy of the built-in passes through Editor history. Undoing creation returns to the button.

The authored graph opens in the panel's `NodeEditor` widget. Each pass shows its named sockets and a render or compute shader icon centered vertically at the right of its header, with equal top, right, and bottom margins. The icon follows the assigned shader, or the pass's built-in shader when none is assigned. Scene Outputs has no shader icon. Wires into the Scene Outputs card identify the producers of `color`, `depth`, and `object_id`. During refresh the panel reads the Editor-owned `RenderGraphData` through `UIContext`. A project epoch and change revision tell the canvas when to refresh its display items. Panning and zooming are local to the dock.

Selecting a pass shows its shader in the Shader Editor and clears scene-object selection. Selecting an object clears graph-node selection. Graph selection is saved with the document and supports undo/redo; switching between the two domains restores both selections in one history step. Selection refreshes do not rebuild the graph or interrupt a node drag.

The canvas follows the application's light or dark palette, with a dotted
background and an accent highlight for selected nodes and connections. Socket
fills and wires retain distinct semantic colors for images, arrays, cubemaps,
vectors, scalars, integers, depth and logical resources. Both `vecN` and `dvecN`
use the color for their channel count. Unknown types use the ink color. Each wire
follows its source socket's type; Scene Outputs sockets inherit their producer's
type. Selection adds an accent halo without hiding the type color. Cards show
the node name above the pass kind. `shader_editor.qss` expands central theme
tokens into the canvas's `qproperty-*` declarations. A live theme change refreshes
these values and invalidates the cached background.

Right-click a pass card, socket or socket label and choose **Rename…** to set its display alias. **Reset Name**, or an empty name, restores the original label. Aliases are saved per node, with separate input and output maps keyed by the original socket names. They support undo/redo and follow socket roles when a custom shader changes its port names. Connections, property editing and diagnostics continue to use the original identifiers. Display aliases do not change the graph topology hash or trigger GPU compilation. The synthetic Scene Outputs card keeps its fixed names.

Hold the middle mouse button and drag to pan. Scroll to zoom around the pointer. Left-drag a pass card to move it. The card and its wires follow the pointer past the panel edge. Release to place it, or press Escape to cancel. The project saves pass positions, and one undo restores the layout before the drag.

The dotted background uses Qt's background cache and a small repeating antialiased dot tile. Zooming rebuilds only that tile, rather than a viewport-sized list of points; panning fills only the exposed region. The tile stays anchored to scene-grid intersections, with a two-pixel logical screen diameter across zoom and DPI settings.

The built-in graph defines initial coordinates alongside its pass declarations in `RenderGraphData.cpp`. Creating an authored graph copies those coordinates. Each drag changes one node, and the canvas displays the saved coordinates directly.

The same declarations provide the initial display aliases: Geometry, Shadow Depth, Shadow Mapping, Ambient Occlusion, Lighting, Composition and Anti-aliasing (FXAA). Shadow Depth has three outputs named Point Shadow, Sun Shadow and Spot Shadow, each connected to the matching input on Shadow Mapping. Shadow Mapping also retains its Position input and Shadows output. Other socket aliases describe the data, such as Base Color, Metallic / Roughness, Occlusion and HDR Color. Creating an authored graph copies these editable names as document text, without translating them; saved aliases are never overwritten by the defaults.

Drag between an output and an input in either direction to connect them. Dropping onto an occupied input replaces its producer in one undo step. Right-click a socket or its label to disconnect a wire. Active pass inputs and scene color require a producer, so drag a replacement wire onto them. External inputs are supplied by the renderer.

To bypass FXAA, drag `compose.outputComposed` onto **Scene Outputs → color**. The FXAA card dims when it leaves the active graph. Drag `fxaa.outputFXAA` back onto **color** to restore it.

### Shader Editor

The Shader Editor consumes `UIContext::activeShader`, which Editor resolves from the active mesh or graph node. The panel does not independently inspect scene selection. Built-in shader source is shown read-only; **Create Shader** copies the owner's default into an editable project resource. The stage selector lists the stages actually present, including COMPUTE for compute passes. For passes with multiple built-in shaders, the editor exposes the primary shader, matching the graph's single custom-shader assignment.

Code and Structure requests go through `ShaderController` and edit the pooled CPU shader
directly. The UI owns cursor, focus and selection state; the controller privately coalesces a
typing gesture into one undo step. Structure field changes and additions each record a
fine-grained operation. Switching nodes, meshes or stages shows their current pooled shader
content. Structure edits also refresh the Render Graph panel immediately: compatible socket
renames keep connections, and unsupported interfaces produce diagnostics. This feedback uses
the current CPU structure even if compilation fails.

**Compile** validates the edited shader and publishes a successful stage through the existing
upload and pipeline update path. On failure, diagnostics accompany the editable CPU shader
while the last working GPU result continues rendering. Undo/redo of a successful compilation
restores its recorded compiled artifact. Editing code or structure alone does not upload it.

Save preserves current CPU source and structure, including unfinished or invalid edits.
Reopening therefore restores the saved edits; compilation can still report their errors.
There is no separate transient shader draft store. New/Open replaces the document and
cancels the controller's pending typing gesture.

## Viewport embedding

The `Viewport` is a native `QWidget` that gives the Application a window handle for Vulkan presentation. It bypasses Qt's raster backing store and emits `exposed()` from `paintEvent()` so the renderer can redraw a converged frame. Its `resized(width, height, mouseDrag)` signal carries logical dimensions and drag state. The widget emits `resizeSettled()` when the gesture ends. `UIManager::getViewportHwnd()`, `getViewportWidth()` and `getViewportHeight()` expose the handle and dimensions to the Application.

`CreateDocks()` requests surface recreation through `UIEvents::requestUIRecreation()` with the new native handle.

## Layout persistence

Dock layout is **project state**, not app state: `UIManager::ExportLayout()` / `ApplyLayout()` produce and consume one opaque blob (base64 window geometry + `\n` + base64 ADS dock state), and `asset/components/UIComponent` carries it in the `.neurus.json` project file. The Application owns persistence; the UI layer never touches a path. **View -> Restore Default Layout** re-runs `CreateDocks()`.

**The blob restores window geometry, never the full-screen state.** `saveGeometry()` carries the window *state* alongside the rectangle, and `restoreGeometry()` re-applies it, so a blob saved while the window was full screen started the app full screen. A full-screen `QMainWindow` has no frame - no minimize, maximize or close button, and nothing in the menus to undo it - so the only ways out were `Alt+F4` and File -> Exit. Measured on Windows, the restored window had `WS_CAPTION` / `WS_MINIMIZEBOX` / `WS_MAXIMIZEBOX` / `WS_THICKFRAME` all clear at exactly the monitor size, while the same window with an emptied blob had all four set at 1600x900. `ApplyLayout()` therefore clears a restored full-screen flag (`setWindowState()` rather than `showNormal()`, which would *show* the window from there, before the Application does), and full screen becomes a deliberate state instead - **View -> Full Screen**, F11 via `QKeySequence::FullScreen`. `changeEvent()` keeps that checkable action in step, so the check mark follows the state however it was entered; `setChecked()` with an unchanged value emits nothing, so the two cannot bounce.

**Identity vs display - the rule that keeps layouts portable.** ADS serializes dock state keyed by `objectName`, and `ads::CDockWidget`'s constructor copies the ctor *title* into `objectName`. Once dock titles became translatable, that made the serialization key language-dependent: a layout saved in one language restored to a blank window in another, because every lookup missed. So:

> Display text is translated. Identity keys never are.

- `UIPanel::PanelIdFor(PanelType)` returns a stable ASCII id (`"dock.viewport"`, `"dock.outliner"`, ...). It is independent of the display string as well as of the language - reusing the English msgid would break every saved layout on a UI-string rename.
- Every panel dock MUST be created through `UIManager::MakeDock()`, which titles it with `PanelName()` (translated) and then overwrites `objectName` with `PanelId()`. Centralising this is the point: an omitted `setObjectName` at one of eight call sites is invisible until someone switches language and relaunches.
- Every dock hosts a registered `UIPanel`; removed placeholder docks in older layouts are ignored by ADS.
- `RetranslateAll()` needs no special handling: `setWindowTitle()` does not touch `objectName`, which is exactly the desired split.

**Degradation.** ADS silently skips objectNames it does not recognise and returns `true`, so `restoreState()`'s result cannot detect a foreign or stale blob - only unclaimed docks can. `ApplyLayout()` therefore logs the bool (real XML parse failures) and always follows with `RepairOrphanedDocks()`, which re-docks any dock whose `dockAreaWidget()` is null into a default area. It re-docks the **existing** widgets rather than calling `RestoreDefaultLayout()`: that would re-run `CreateDocks()` and hand out a new Viewport window handle, and `ApplyLayout()` runs before the Application wires its signals, so nothing would rebuild the surface already created from the old handle.

**The checked-in default project carries a layout blob too.** `res/shadow.neurus.json` (loaded at startup by the Application) stores the ADS state under `project.ui` as `geometry_base64 + "\n" + state_base64`, each half a `qCompress` blob. It is a build artifact of whoever last saved it, so it must be verified rather than trusted - a copy saved before the `PanelId` split contained nothing but non-English dock names, which meant an English machine started with an empty window. Decode and check it externally:

```python
import base64, json, re, zlib
blob = json.load(open("res/shadow.neurus.json"))["project"]["ui"]
xml = zlib.decompress(base64.b64decode(blob.split("\n")[1])[4:]).decode()
print(re.findall(r'Name="([^"]+)"', xml))   # every entry must be a dock.* id
```

The app loads and writes back the *build* copy (`build/debug/res/shadow.neurus.json`, refreshed from `res/` by a `copy_directory` step), so re-saving the default layout means copying the result back into `res/` by hand.

## Dock features

- Viewport: closable disabled; the other docks keep closable + movable + floatable.
- ADS uses `OpaqueSplitterResize=true` for live dock resizing and `FocusHighlighting=true` to show which dock has focus.

**Full screen forbids tearing panels off.** A torn-off panel is a separate top-level window, and a separate window cannot be used inside another window's full-screen space: macOS gives ADS's plain `Qt::Window` floating container `NSWindowCollectionBehaviorFullScreenPrimary` and the window server then refuses to let the user move it - the panel appears and is frozen. Full screen is entered from **View -> Full Screen** (F11) or the OS's native full-screen control, so the source of the state is not always ours. `UIManager::changeEvent()` watches `QEvent::WindowStateChange` (the only signal Qt gives for a native full-screen transition) and calls `SetFloatingLocked()` while full screen, after docking any already-floating panel back via `DockFloatingPanels()`.

Only `Floatable` is locked, so dragging a panel to a different *dock position* still works - only the "release outside any dock area" gesture snaps back, because `FloatingDragPreview::createFloatingWidget()` finds no floatable content. The lock is a mask over `CDockWidget::features()`, not a rewrite of the per-widget flags, so leaving full screen restores whatever each panel had. ADS's `notifyFeaturesChanged()` also greys out the undock button and the Detach menu entry, making the restriction visible.

## Menu bar

| Menu | Items |
|------|-------|
| **File** | New, Open..., Save, Save As..., Preferences... (`Ctrl+,`), Exit |
| **View** | Restore Default Layout, Full Screen (`F11`) |
| **Edit** | Scripts (Provider > Script), Undo, Redo, Add (Mesh... / Camera / Light > Point, Sun, Spot) |
| **Tools** | Take Screenshot (`F12`), Screenshot All Passes (`Ctrl+F12`) - written under `<exe dir>/screenshots` |
| **Help** | About Neurus |

Menus live under `src/ui/menu/` and share the `UIMenu : QMenu` base, analogous
to `UIPanel`. UIManager registers menus in a `std::vector<QMenu*>` and refreshes
and retranslates them through the common contract. Qt parent ownership manages
their lifetime. Each menu owns its actions and translation keys; the Scripts and
Undo/Redo menus also own their snapshot state and populate their entries on demand.
Plugin requests use `UIEvents`, as other menu actions do.

## Panel system

All dock panels inherit from `UIPanel` (`src/ui/panels/UIPanel.hpp`):

- `PanelType` enum identifies each panel (`Viewport`, `Outliner`, `PropertyPanel`, `RenderConfig`, `ShaderEditor`, `Profiling`, `Log`).
- `virtual void Refresh(const UIContext& ctx)` - called per-frame to sync panel UI with application state.
- `PanelName()` returns the translated dock title; `PanelId()` returns the stable serialization key.
- `virtual void Retranslate()` re-applies user-visible text on a language change (no-op by default).

See [Panels](panels.md) for each panel, and [Items](items.md), [Models](models.md) and [i18n](i18n.md) for the shared building blocks.

`UIContext` is the UI's view of the frame, two fields wide: `scene` (`const Scene*`) and `config` (`const RenderConfig*`), both queried from the Editor by Application and both plain forward-declared pointers. It deliberately carries no camera and no overlay draw list - a panel has no business naming either - so the UI's view is a property of the type rather than a convention. The render settings are read through `Settings()`, which never returns null: it falls back to `core/RenderConfig.hpp`'s `DefaultRenderConfig()`, the same single default a pass resolves to through `ctx.Frame().Settings()`, so a panel and a pass cannot disagree about an unset value. `scene` must still be checked - `HasScene()` - before dereferencing.

`UIContext` also carries four typed pointers, each forward-declared in `UIContext.hpp`, as the Application's half: `const FrameProfile* profile` (the profile returned by `DeferredRenderer::DrawFrame()`), `const LogBuffer* log`, `const HistoryView* history` and `const ScriptConsoleBuffer* scriptConsole` (the script engine's console buffer). Application fills `scene` and `config` from Editor getters and adds these four each frame, and the `ProfilingPanel` reads `profile` directly to render a real-time per-pass tree. All four are null in a default-constructed `UIContext` - what a widget test builds - so a panel checks before dereferencing.

## Refresh pipeline

1. Application assembles `UIContext` from Editor scene/config getters and the frame-scoped services (profile, log, history, script console).
2. `UIManager::Refresh(ctx)` runs after the renderer draws, caching undo/redo labels and iterating the panel registry.
3. Each `UIPanel::Refresh(ctx)` extracts the data it needs (RenderConfig, Scene, profile, log) and updates its widgets.

Widgets must dirty-check before applying a value, so a per-frame push never fights the control the user is editing. See the [Items](items.md) and [Models](models.md) conventions.

## Preferences

App-level settings (distinct from the per-project `.neurus.json` files) live in `~/.neurus/preferences.json`, persisted with cereal JSON by the `Preferences` struct in `src/app/Preferences.hpp/cpp` - an **Application Layer** concept.

Appearance settings are `theme` (`"auto"`, `"light"`, or `"dark"`) and
`reduced_motion` (default `false`), with separate light and dark color overrides.
Older files without these keys keep the defaults; an unknown theme code falls
back to `"auto"`. Changes apply immediately and persist across restarts.

Preferences has four tabs:

- **Common**: UI language and target frame rate.
- **Scripting**: sandbox permissions, limits and startup imports.
- **Neural**: Automatic, CPU or CUDA execution, with current CUDA availability.
- **Style**: appearance mode, reduced motion, and the light/dark palette editor.

The palette editor selects which scheme to edit independently of the active
appearance. Editing Dark while Light is active preserves the current Light
appearance; the saved colors take effect when Dark becomes active, including an
automatic OS switch. Each row offers a color picker and a `#RRGGBB` field for
window, base, alternate base, text, muted text, border, accent and selection.
Resetting the edited palette clears only that scheme's overrides. **Reset to
Defaults** restores all preferences, including both palettes.

### Appearance and motion

`UIManager` explicitly owns the `Theme` object in `src/ui/utils/Theme.hpp`.
Controls use Qt's Fusion style as a consistent, palette-aware base across platforms.
Automatic mode follows Qt's OS color-scheme notification. An explicit mode sets
Qt's color-scheme preference and the application palette. ADS is pinned to
`FollowApplicationPalette`, so floating docks, menus and dock chrome follow the
same palette as their contents.

Built-in UI colors live in `Theme.cpp`. `ThemePalette(dark, overrides)` applies
validated user colors to the palette, and `ColorsFor(palette)` reads those actual
roles for custom painting. Node surfaces, editor gutters, text, borders and icons
therefore follow palette edits as well as theme switches. GLSL/Python syntax,
severity, axes and node-socket semantic colors retain their scheme defaults.
Active and selection defaults use the scene outline's orange, darkened in Light
mode for readable text; both colors remain editable in Style preferences.
Accent and selection foregrounds are derived independently to remain readable
against the chosen fills. The built-in palettes pass the contrast tests; arbitrary
user text/background combinations can still reduce contrast and can be reset.
The shared `LoadStyleSheet` helper loads embedded styles and expands token
references; native widgets use palette roles. Each icon caches its last tinted
pixmap and checks the current color, state, size and device pixel ratio on reuse.
No process-wide mutable cache is needed. `UiMetrics` defines shared panel spacing and margins.

`Theme::themeChanged` calls `UIManager::RestyleAll`, then each
`UIPanel::Restyle`. There is no per-frame theme work. Theme switches are immediate.
The Viewport's native Vulkan surface never receives an opacity effect or animation.

Outliner visibility feedback and status-message fades use interruptible 120 ms
`OutCubic` transitions. **Reduce motion** makes transitions immediate. Standalone
widgets and windows default to reduced motion for deterministic widget tests;
Application applies the saved preference at startup. Status messages use one
single-shot expiry timer, not a repaint loop.

### Persistence

- Fields: `language` (`"en"` / `"zh_CN"`, or `"auto"` = follow the system UI language),
  `theme`, `reduced_motion`, `style_light_colors`, `style_dark_colors`,
  `target_fps` (0 = unlimited), `neural_backend` (`"auto"`, `"cpu"`, `"cuda"`), and the nested `script`
  object (the startup preload list plus the host sandbox policy external commands
  run under; see [Scripting](../script/overview.md#startup-preload) and
  [execution policy](../script/overview.md#execution-policy-and-the-sandbox)).
- The two style maps hold optional overrides for `window`, `base`,
  `alternateBase`, `text`, `mutedText`, `border`, `active` and `selected`.
  Values must be exact `#RRGGBB` strings. Unknown keys and invalid values are
  ignored; missing entries use the corresponding built-in color.
- The script part is tree-like rather than a flat set of top-level keys:

  ```json
  {
    "language": "en",
    "theme": "auto",
    "reduced_motion": false,
    "target_fps": 60,
    "neural_backend": "auto",
    "script": {
      "preload": ["numpy"],
      "sandbox": {
        "read_roots": [],
        "write_roots": [],
        "blocked_modules": [],
        "allow_network": false,
        "allow_subprocess": false,
        "allow_ctypes": false,
        "time_limit_s": 30,
        "memory_limit_mb": 0
      }
    }
  }
  ```

- **`"auto"` is stored verbatim and stays that way.** `I18n::setLanguage()` resolves the sentinel itself, so nothing on the load path rewrites the preference with a concrete code - resolving it in place would turn "follow the system language" into "pin to whatever the system said at first launch" the moment the file was next written.
- The **Application is the sole manager**: it loads the file before the window is built, applies the saved language and target FPS, saves on every edit, and saves once more on `aboutToQuit` only when the values differ from the loaded ones (`Preferences::operator==`). A run that only reads them, such as a test session, leaves the file untouched.
- **Loading distinguishes missing from corrupt** (`Preferences::LoadResult`), and never mutates the fields on either failure - parsing goes into a scratch copy, so a truncated or schema-drifted file cannot leave values half-applied:
  - `Ok` - values in effect.
  - `Missing` - first run; defaults are in effect and the file is created by the first preference edit.
  - `Corrupt` - the Application logs it, keeps defaults, and calls `Preferences::Backup()` to move the file to `preferences.json.bak`. It must **not** save instead: that would destroy still-recoverable settings, and the move also stops the `aboutToQuit` save from clobbering the evidence.
- **The UI never touches the `Preferences` type.** The Application seeds the window with plain values; the `PreferencesDialog` is a pure UI widget holding only those plain values and emits requests through `UIEvents`. See [Panels](panels.md) for the dialog.

## Patterns

### Loading QSS stylesheets from Qt resources

Panel stylesheets live in `src/ui/qml/`; shared theme styles live in
`res/ui/theme/`. Both are embedded via `qt_add_resources`. Use object names and
semantic properties instead of inline color literals:

```cpp
// 1. Embed in CMakeLists.txt
qt_add_resources(neurus_ui "resources" PREFIX "/" FILES qml/outliner.qss)

// 2. Load through the shared helper, at construction and in Restyle().
parentWidget->setStyleSheet(LoadStyleSheet(":/qml/outliner.qss", parentWidget->palette()));

// 4. In C++, set object names matching QSS ID selectors
childBtn->setObjectName("myButton");  // matches QPushButton#myButton

// 5. Use palette(...) roles or @token@ references in the stylesheet.
// QColor consumers use ColorsFor(widget.palette()).
```

`src/ui/qml/outliner.qss` is the canonical example, using `QPushButton#outlinerNameBtn` and `QPushButton#outlinerToggleBtn` selectors.

### Lazy updates via logical state tracking

Avoid redundant widget operations by storing the last-known state and skipping updates when nothing changed:

```cpp
// DO: dirty-check before applying
if (m_eyeVisible != viewportVisible)
{
    m_eyeBtn->blockSignals(true);
    m_eyeBtn->setChecked(viewportVisible);
    m_eyeBtn->blockSignals(false);
    m_eyeVisible = viewportVisible;
    setEyeBtnColor();
}

// DON'T: always apply, even when identical
m_eyeBtn->setChecked(viewportVisible);
setEyeBtnColor();
```

This applies to any `Refresh()`-based panel - cache the previous value of each widget-modifying input and gate the write behind an equality check.

### Prefer QSS over inline stylesheets

Setting `setStyleSheet()` on individual widgets forces Qt to re-parse the CSS text and re-resolve all selectors, which is measurably slower than QSS class selectors with dynamic properties:

```cpp
// DO: QSS with dynamic property (fast, declarative)
//  .qss: QPushButton#outlinerNameBtn[selectionState="active"] { color: @active@; }
m_nameBtn->setProperty("selectionState", "active");
m_nameBtn->style()->unpolish(m_nameBtn);
m_nameBtn->style()->polish(m_nameBtn);

// DON'T: inline stylesheet (slow, re-parses CSS text each time)
m_nameBtn->setStyleSheet("QPushButton { color: #ff6f00; }");
```

The same principle applies to `setIcon()` on toggle buttons - use `GetIconPair()` to pre-bake On/Off states into a single `QIcon` instead of string-building icon names and calling `GetIcon()` on every toggle.

### Naming convention: `set*` for Refresh-path methods

Widget methods called from `Refresh()` or other per-frame update paths must use Qt-style lowercase naming (e.g. `setObject()`, `setValue()`, `setRowIndex()`) rather than PascalCase. This aligns with Qt's own convention for setter methods (`QSpinBox::setValue()`, `QWidget::setVisible()`) and distinguishes them from application-level PascalCase methods (`BuildTransformEditor()`, `PopulateTransform()`).

New reusable widgets in `src/ui/items/` (and models/delegates/utils) should follow this convention for all public setters that participate in the Refresh pipeline.

## Layer rules

The UI MAY:

- own the `QMainWindow` and the Viewport window;
- emit `UIEvents` signals;
- handle Qt events (resize, close, menu actions);
- manage the ADS dock layout.

The UI MUST NOT:

- directly call Renderer methods (go through `UIEvents`);
- create Vulkan objects beyond the viewport's native window handle;
- mutate scene state directly;
- access GPU resources directly;
- redefine the UI elements that are already in `src/ui/items/`.

## Build integration

```cmake title="src/ui/CMakeLists.txt"
# ADS submodule (static build)
add_subdirectory(lib/external/Neurus-Lib/src/qtadvanceddocking)

# Link targets
target_link_libraries(neurus_ui PUBLIC
    Qt6::Core Qt6::Widgets
    neurus_editor
    ads::qtadvanceddocking-qt6)
target_compile_definitions(neurus_ui PUBLIC ADS_STATIC)
```

`src/ui/CMakeLists.txt` embeds QSS/QML under `/`, SVG icons under `/icons` (files in `res/ui/icons/`), and globs `res/i18n/*.po` into `qt_add_resources` with `CONFIGURE_DEPENDS`.
