# Shaders

Per-mesh shaders are editable at runtime through the Shader Editor panel or a
Python script. Asset owns passive shader data and source-file IO; the dedicated
CPU Shader module owns parsing, generation, compilation and the high-level
shader bundles. The renderer owns Vulkan shader modules, GPU pipelines and their
descriptor resources.

## Data model

```
src/asset/data/
    ShaderData.hpp/.cpp         UID bundle, stage values and source text IO
    shader/
        ShaderStage.hpp         ShaderType + ShaderTypeFromPath + default paths
        ShaderStruct.hpp/.cpp   parsed GLSL interface and compatibility fields
        ShaderAST.hpp          owned syntax tree and inspectable syntax nodes
        ShaderGraphData.hpp    typed computation graph, declarations and saved layout
        ShaderStructSerialize.hpp  cereal overloads for the IR
        ShaderUnit.hpp          path, code, parsed IR, SPIR-V, version

src/shader/
    RenderShader.hpp/.cpp       ShaderData + vertex/fragment parse/generate
    ComputeShader.hpp/.cpp      ShaderData + compute parse/generate
    ShaderParser, ShaderGenerator, ShaderCompiler, ShaderLibrary
    ShaderAstBackend.hpp/.cpp   glsl-lang bridge and AST emission
    ShaderGraphTranslator.hpp/.cpp  semantic graph import and AST lowering
    BuiltInRenderData.hpp/.cpp  compiled defaults, port catalog and fallback graph
    registrations/
        ShaderRegistration.hpp/.cpp  pooled shader cereal registration
```

`ShaderData` is the pooled identity. A `ShaderUnit` is one stage inside it and
is never pooled on its own. `RenderShader` and `ComputeShader` are the concrete
leaves: the former is the vertex+fragment bundle used by a mesh, the latter is a
single compute bundle. Their behavior belongs to `neurus_shader`, while the
base data and IR remain in `neurus_asset_data`. Asset data and project persistence
do not depend on Shader tooling.

`ShaderData` owns source text loading and path resolution. Reading raw text does
not overwrite editable/generated stage code or trigger compilation. Shader tooling
consumes source text; existing file-loading convenience methods remain
compatibility facades that delegate IO to Asset.

Authoring graph nodes own pooled shaders through `PassShaderRef`;
the Editor retains mutable access to the originals. Publication builds an owned
clone and records each selection as a plain `render::PublishedShader {uid, version}`
value before clearing the clone's references. The render thread never reads
mutable source, parsed IR, bytecode or the pooled objects; it resolves the plain
identities against the GPU cache. Ordinary UID
copy/move stays deleted; no shader data clones or secondary identities are needed.

`render::MakeUploadShaderRequest` copies shader identity, stage SPIR-V and the metadata
needed to reflect Vulkan descriptors and push constants; it carries no ports.
`BuiltInRenderData` and the CPU validator derive image ports with the Vulkan-free
`ExtractPassPorts` to build the default pass contracts, and `ValidatePassShader`
rejects a shader whose port roles, descriptor interface or push constants differ
from the built-in. The Editor runs that CPU validation before publishing. Uploads
execute before the compile request in FIFO order. `UploadManager` constructs
`ShaderGPU` with the uploaded stages and reflection metadata, and `RenderCache`
owns and indexes it. Passes consume cached GPU modules and own their pass-specific
pipelines. The graph uploader then runs the GPU-only guard that the published
version, type and stage set match the resident upload before mapping the runtime
graph.

A same-UID upload changes the GPU cache revision and refreshes dependent
passes/graphs even when topology is unchanged. Resource references and frame
fences preserve earlier GPU resources until their submitted work completes.
Built-in recipes follow the same CPU preparation, uploader, cache and pass path;
null selection does not insert default shaders into the project pool.

```mermaid
flowchart TD
    library["ShaderLibrary::LoadRenderShader(name, vertPath, fragPath)"]
    data["RenderShader : ShaderData<br/>UID + name + stages"]
    unit["ShaderUnit per stage<br/>path + code + parsed IR + SPIR-V + version"]
    upload["render::MakeUploadShaderRequest<br/>owned SPIR-V + Vulkan reflection IR"]
    gpu["UploadManager -> RenderCache<br/>ShaderGPU by UID + cache revision"]
    pipeline["Pass-specific pipelines<br/>consume cached GPU modules"]

    library --> data
    data --> unit
    unit --> upload --> gpu --> pipeline
```

## Parsing and Shader Graph

GLSL parsing and generation use `glsl-lang`, pinned to version 0.8.1 as a
Neurus-Lib submodule at `lib/external/Neurus-Lib/src/glsl-lang`. Neurus-Lib builds the C ABI bridge
from `lib/external/Neurus-Lib/scripts/glsl_lang_bridge` and publishes it in its prebuilt archives.
The Rust library owns parsing and AST serialization; no Rust
pointers or compiler lifetimes escape into Asset, Editor or UI. The resulting
`ShaderAST` contains an owned tree, inspectable syntax nodes, source text and
diagnostics. `ShaderStruct` retains the interface projection used by existing
render-graph validation, resource upload metadata and scripting contracts.

`ShaderGraphData` specializes `Graph<ShaderValueSocket, ShaderComputationNode>`.
It describes typed values and producer/consumer dependencies. A node has stable
identity, operation parameters, function/region ownership and saved layout;
sockets have stable identities and GLSL value types. Neither `ShaderAST` nor
`ShaderGraphData` owns a morphism or compiler service.
The generic `Node<SData, NData>::Clone()` copies one node's payload and sockets
without links; `CloneGraph()` copies the full topology using those node clones.
`ShaderGraphData::NodeValue()` retains a disconnected node clone and stable link
identities for fine-grained undo. Generic node and socket name lookups live in
`Graph<>` and `Node<>`; shader node IDs remain a shader-specific lookup rule.

`ShaderGraphMorphism`, beside `ShaderGraphTranslator`, owns both directional
mapping policies. Generic graph nodes and sockets carry IDs and names, so mapping
does not need shader-specific identity or display-name callbacks. Import resolves
lexical symbols and reaching values; the shader morphism policy normalizes
terminals before mapping the typed flow graph. Saved graphs require the current
schema.
`GraphMorphism` fuses terminal nodes and sockets by stable IDs. Duplicate mapped
edges collapse when both sockets match; conflicting producers and cycles are
checked after the complete graph is mapped. `GraphMultiMorphism` expands grouped
terminals for lowering, with each source socket assigned one expanded socket.
The existing lowerer builds field access and structured AST statements, then
lets glsl-lang emit GLSL. Both morphisms check socket/edge incidence; shader-specific analysis
checks types and scope. The renderer receives only the existing owned compiled artifacts.

The Shader Editor has three views of one stage:

- **Code** edits GLSL text, including incomplete drafts.
- **Shader Graph** edits computation nodes through typed sockets and parameters.
  Input and parameter sources appear before their consumers; output nodes are
  sinks. Functions can be opened separately.
- **Structure** displays stage inputs/outputs, bindings, uniform/storage blocks,
  push constants, structs, function signatures, specialization constants and
  stage settings. It edits semantic fields rather than raw syntax nodes.

Default shaders compile directly from GLSL to SPIR-V and keep only reflected
runtime interface metadata. Before **Create Shader**, all three editor views are
empty. Creating a project pass shader makes its code and structure editable,
while its graph stays absent. In Graph mode, **Create Shader Graph** materializes
the editable AST and computation graph on demand. Mesh shaders generate their
graphs when created. A function call node labels its input sockets with the
callee's parameter names when the definition is available.

Each editable function has one **Input** node and one **Output** node. Input
sockets retain full semantic paths such as `pc.model`, `pc.tint` and vertex
attributes. The Input node shows stage inputs together under a muted presentation
socket and labels push-constant and uniform-buffer groups by instance name,
such as `pc` and `camera`. Member sockets show only the member name, while the
whole-block socket is muted.
Socket colors carry types; the full paths, storage and declaration identities
remain in the saved graph. Literals written directly in expressions are
shown on the consuming input as draggable numeric sliders; a literal assigned
to a named variable remains a separate Constant node. Socket sliders submit
one default-value edit on release after a live drag preview and share the graph's
undo history. The canvas shows three decimals for scalar sliders; exact stored
values remain available in the inspector until edited. Vector and matrix defaults
also remain editable there.
Output sockets receive the values assigned to stage outputs or the function
return. Storage-image loads and stores retain their source order through effect
connections; the loads are evaluated before later stores even when their values
are consumed afterward. A vector swizzle such as `.rgb` becomes **Pick Dimension**;
a writable swizzle becomes **Replace Dimensions**. Local assignment updates the reaching
value instead of introducing a disconnected variable source. Single-use pure
computations in the same control region lower directly into their consumers.
Shared computations fan out and lower to temporary values rather than copied
expression subtrees. Resource reads, function calls, and values crossing
control regions retain explicit evaluation points.
Single-definition local variables retain their source names as tabs attached
above their producing nodes. Select a node and edit **Variable** in the inspector to
rename or clear its tag; the edit participates in shader graph undo. The tag
does not change the node title or graph identity. Values created without a
source name receive `temp*` names only when a separate declaration is needed.
Variables with multiple writes or loop-carried values are left untagged until the graph has
an explicit store representation for them.
Hover over either side of a node and drag to set its width. Dragging the left
side keeps the right side fixed. Socket hit areas keep their connection gesture.
Height follows the sockets and labels. Width is saved with the graph and
undoable as a layout edit; it does not mark shader code dirty.

Straight-line expressions and structured if/else value regions are editable.
Conditional evaluation remains inside its region. Functions whose control flow,
parameter effects or memory operations cannot be safely represented are marked
Code-only with a diagnostic and preserved unchanged during generation. This
includes loops, out/inout helper parameters, and unsupported early-return/effect patterns. Shaderc remains the
final language validator and SPIR-V compiler; the graph is not a whole-program
optimizer.

Press **Shift+A** over the Shader Graph to search for a node and place it at the
cursor. The menu closes when its target changes and does not intercept typing
in a text field. The toolbar also provides the detailed node-creation dialog.

Node addition, removal, connection, defaults, parameters and layout pass through
revision-checked Editor intents. The UI receives immutable graph snapshots.
Stable graph identities and layout are saved with the stage, including incomplete
drafts. Code and graph authoring share undo/redo; code edits rebuild the semantic
graph only when Compile succeeds, while graph edits preserve authored identities.
Code and graph edits mark the stage dirty without parsing, lowering, or running
diagnostics. A graph edit keeps the last compiled code preview until Compile;
failed lowering reports a diagnostic and retains the last working GPU artifact.
Layout edits do not generate or publish shader code. Scalar defaults accept typed
literals; vector/matrix defaults accept one scalar or comma-separated components
(matrix components are column-major; a single matrix scalar initializes its diagonal).
Interface and control-flow anchors are edited through Structure or Code, while
ordinary computation nodes can be added and removed directly.

**Compile** (also **Ctrl+R**) publishes only after graph lowering (when graph-authored), GLSL
compilation and current interface extraction succeed. Failure retains the working
GPU artifact and keeps the stage dirty; the toolbar mutes Compile while the
selected stage is clean. Double-click a function call node to open its callee
graph in the function selector. Structure changes continue to drive CPU render-graph ports before
GPU publication. Undo/redo restores authored graph state as well as code; compile
history restores the corresponding compiled artifact.

AST emission normalizes formatting/comments and expands preprocessor macros.
Unmodified Code-only functions and declarations remain in the baseline AST.
glsl-lang 0.8.1 also has a finite extension registry: an unsupported extension
such as `GL_EXT_debug_printf` leaves the source editable in Code mode, reports a
parse diagnostic and prevents publication with stale interface metadata. Unknown
directives are never stripped to force a successful parse.

## Edit flow

Creation follows the mesh-import split. The UI emits `editor::intent::CreateDefaultMeshShader` (from
the Create Shader button) and a script emits `editor::intent::CreateMeshShader`; both name
a mesh, and each stage side is a source path or a pooled `ShaderData` whose
matching stage is copied; an omitted side uses the default G-buffer source
(`kDefaultVertexPath` / `kDefaultFragmentPath`). The **Editor** creates and
compiles the shader into the pool, then emits
`editor::event::ObjectShaderAddRequested{mesh, shader}`.
**SceneController** resolves both through the read-only pool, links the mesh
and records one `ShaderReplaceOp`. `editor::intent::ImportShader` (the script's
`load_shader`) is the pool-only verb: it imports a shader asset and never
touches a mesh. Remove is a SceneController unlink. `ShaderController` owns
content edits and compilation. Create and compile bump the version, while code
and struct edits wait for an explicit Compile.

The panel receives an active shader view resolved from the selected mesh or graph node.
Its `ShaderEditor*` events capture the owner and shader identity. `ShaderController`
edits the pooled CPU shader directly by UID and stage, including unfinished source and IR.
Explicit Compile commits a successful artifact through the transactional stage operation and
publishes the new GPU version; failure leaves the edited CPU content and existing GPU result intact.
CPU ports, validation, dispatch and upload metadata read the current `ShaderUnit::parsed`
structure, including unfinished edits and edits whose compilation failed. Structure edits
refresh the CPU graph immediately without uploading or compiling: compatible socket renames
retain their connections and unsupported interfaces produce diagnostics. The controller
privately coalesces typing gestures; Editor never uses it as a state service.

On reopen, the saved editable structure remains authoritative for CPU metadata, even when
it differs from the source being compiled. There is no cached compiled structure.

The script path is shader-keyed, so it also reaches a pooled `ComputeShader`:

- `mesh.shader` is a slot: `create(...)` / `remove()` / `attached`, plus
  `vertex` and `fragment` unit views.
- `neurus.shader.load_shader(path, name="")` pools a `RenderShader` (`.vert.glsl`
  or `.frag.glsl`, with the missing side from the default G-buffer pair) or a
  `ComputeShader` (`.comp.glsl`). `.geom.glsl` is rejected.
- `neurus.data.shaders` lists every pooled shader by UID or registered name.
- A `ShaderUnit` view exposes `code`, `parsed` and `compile()`. Reading
  `parsed` returns a copy; mutating it and assigning it back writes the whole
  IR through one `editor::intent::SetShaderUnitStruct` event and one undo op.
- `editor::intent::SetShaderUnitCode`, `editor::intent::SetShaderUnitStruct` and `editor::intent::CompileShaderUnit`
  are resolved by `ShaderData` UID in `ShaderController`. A script run remains
  one undo entry.

Compile resets temporal shadow accumulation. Both compile paths emit
`editor::event::RenderInvalidated`: the panel handler does it in its subscription wrapper after
`OnCompileShader`, and the shader-keyed handler emits it on success. Successful
compilation emits `editor::event::ShaderCompiled` for both render and compute shaders, so the
Editor uploads changed data before republishing graphs referencing the shader.
Mesh startup and successful compilation use the same owned shader upload path.

Explicit compilation failures also emit `NEURUS_ERR` with the shader UID, stage
and diagnostic. The same error remains available through `compileError` and the
request/UI result; failed compilation retains the last successful GPU artifact.

## Persistence

`ShaderData` serializes its name; the concrete leaf serializes the stage map
(`path`/`code`/`parsed` per stage) after its own paths. `RenderShader` adds its
two source paths; `ComputeShader` adds its source path and default-uniform
entries. SPIR-V and versions are runtime state and are rebuilt on load.

The project stores a required `stages` map. A source-backed shader whose
saved stages have empty code re-parses its files. Pooled shader names are re-seeded after a project
load, so `neurus.data.shaders["Name"]` still resolves.

ApplicationCore force-links Shader module registration before project loading.
Asset persistence restores registered resource types through a generic callback;
it does not include concrete shader classes or invoke shader tooling directly.
The existing concrete shader serialization reload/recompile behavior is retained.

`RenderShader::CompileToSpv` also checks the compiled SPIR-V stage interface:
fragment input locations/components must have matching vertex output scalar
types. Compilation or interface failure clears both runtime stage binaries.
Resource loading retains graph-authored drafts and consumer references even when
lowering fails, so the unfinished graph can be reopened. Other failed shaders
are dropped and their consumer references cleared; rendering
uses cached built-ins without registering replacements in the project pool.
The renderer applies the same interface requirements to uploaded stage data
before creating dependent GPU pipelines.

`BuiltInRenderData` uses `ShaderLibrary` to load and compile the recipes in
`PassKinds`. Its private resource pool owns the compiled shaders and fallback
graph, giving them stable UIDs for the lifetime of the catalog. Recipe names
select those shaders independently of project resources.
Default and custom scene passes get their GPU shader modules from `RenderCache`.
Pass reuse depends on the selected shader UID and GPU cache revision. Scene
replacement invalidates project shader and pipeline cache entries because
resource UIDs and compile versions can repeat across files.

Replacing a mesh shader keeps the previous pooled shader so its
`ShaderReplaceOp` can undo the relink. The pool is cleared on project new/open;
a history-aware prune for long live-coding sessions is tracked separately
(issue #72).

## Overlay shaders

The debug and gizmo overlay passes share the `overlay_line` / `overlay_point`
shader pair, and the wireframe uses `debug_wire.frag.glsl`. Their behavior is
described in the Debug overlay and Gizmo pass sections of [Passes](passes.md).


## Authoring emission

A geometry fragment shader exposes RGB emission and strength independently:

```glsl
layout(location = 5) out vec3 gEmissionColor;
layout(location = 6) out float gEmissionStrength;

// Inside main(), after the other G-buffer outputs:
gEmissionColor = vec3(1.0, 0.2, 0.05);
gEmissionStrength = 3.0;
```

Values are linear, and ComposePass adds their product before applying gamma.
Keep both outputs assigned on every fragment path, including zero strength
for non-emissive surfaces. New mesh shaders created from GeometryPass include
both declarations and zero defaults in the editable structure and source.
Graph-assigned shaders must match the full built-in port contract: descriptor
roles and compiled layouts remain fixed, including Geometry.camera. Port names
may change while their roles stay identical; additional built-in shader inputs
are rejected. Only custom compute shaders define additional graph sockets.
