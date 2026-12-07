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
        ShaderAst.hpp          owned AST document and inspectable syntax nodes
        ShaderGraph.hpp        core Graph<> with shader node/socket payloads
        ShaderStructSerialize.hpp  cereal overloads for the IR
        ShaderUnit.hpp          path, code, parsed IR, SPIR-V, version

src/shader/
    RenderShader.hpp/.cpp       ShaderData + vertex/fragment parse/generate
    ComputeShader.hpp/.cpp      ShaderData + compute parse/generate
    ShaderParser, ShaderGenerator, ShaderCompiler, ShaderLibrary
    ShaderAstBackend.hpp/.cpp   glsl-lang bridge and checked AST editing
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
Neurus-Lib submodule at `lib/src/glsl-lang`. Neurus-Lib builds the C ABI bridge
from `lib/scripts/glsl_lang_bridge` and publishes it in its prebuilt archives.
The Rust library owns parsing and AST serialization; no Rust
pointers or compiler lifetimes escape into Asset, Editor or UI. The resulting
`ShaderAstDocument` contains an owned tree, inspectable nodes, source text and
diagnostics. `ShaderStruct` retains the interface projection used by existing
render-graph validation, resource upload metadata and scripting contracts.

`ShaderGraph` specializes the shared `Graph<ShaderGraphSocket, ShaderGraphNode>`
model. Its nodes carry AST identity, source, kind and owning function; sockets
identify operand roles. Connections use the graph's owned input/output sockets,
and the graph supports the same dependency traversal and topological sort as
other core graphs. The UI receives an immutable snapshot and submits edits to
Editor rather than mutating that snapshot.

The Shader Editor has three views of one stage:

- **Code** edits the authored GLSL text, including incomplete drafts.
- **Structure** displays the AST hierarchy and edits declarations, functions,
  statements and expressions through their GLSL representation.
- **Shader Graph** displays expressions and operand connections inside a selected
  function. Selecting a node exposes its source for editing. Straight-line
  expressions and `if/else` are represented explicitly; unsupported control flow,
  such as loops, remains an opaque code node with its full AST preserved.

An operand connection substitutes a copy of the source expression into the target
operand. It does not introduce a shared temporary or change evaluation order by
deduplicating expressions. Connections reject cycles, cross-function operands,
assignment-target replacement and expressions whose duplication could introduce
side effects. User-defined function calls are conservatively excluded from
operand copying; their source remains editable. This is an editable syntax graph,
not a whole-program data-flow optimizer.

The glsl-lang AST supplies syntax, not full semantic type checking. **Compile**
still invokes shaderc to validate GLSL and produce SPIR-V. Parsing or editing the
graph never publishes GPU code by itself. The application retains the last
working GPU artifact until explicit compilation and CPU interface parsing both
succeed.

AST emission preserves program structure rather than original formatting or
comments. Preprocessor macros are expanded for AST construction; generating code
after a structure or graph edit can therefore replace macro uses with expanded
expressions. The existing file-loading parse/generate pipeline also normalizes
source on import. Constructs that are not exposed as visual operations remain in
the tree and are emitted along with the edited nodes.

glsl-lang 0.8.1 has a finite built-in extension registry. A valid compiler extension
that is absent from that registry, such as `GL_EXT_debug_printf`, produces a parse
diagnostic and leaves the source editable in Code mode; structure and graph edits
are unavailable for that source. Publishing a new GPU artifact also requires
current CPU interface metadata, so a parser rejection leaves the preceding
metadata and working artifact intact even if shaderc accepts the source. Unknown
directives are never stripped to force parsing to succeed. The low-level shaderc
compiler remains available independently of the AST editor.

Graph node addresses belong to one shader revision. Every structure/graph edit
captures the project, owner, pooled shader, stage and revision. Editor rejects
stale requests, and an invalid source draft disables AST edits until parsing
succeeds again. The source draft and its diagnostics remain editable; parse
failure does not discard the preceding interface metadata. Structure/graph
edits use the same source-edit history as code mode, so undo and redo restore
the source and rebuild the corresponding AST and graph together.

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
Resource loading drops failed shaders and clears consumer references; rendering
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
Graph-assigned shaders must match the full built-in port contract.
