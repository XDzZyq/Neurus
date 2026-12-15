# Plugins

Plugins are versioned folders or ZIP archives installed under
`~/.neurus/plugins`. Their `pyproject.toml` declares ordinary project libraries,
menu scripts and CLI commands. Installation treats TOML and `.neurus.json` as
data; it does not execute a build backend or import plugin Python to discover
assets. The current format does **not** support `[[tool.neurus.plugin.passes]]`
or `[[tool.neurus.plugin.render-graphs]]`; those declarations are rejected.

## Package and ordinary project libraries

```text
my-tools/
  pyproject.toml
  assets/library.neurus.json
  assets/shaders/tint.comp.glsl
  assets/shaders/common.glsl
  res/python/tools.py
  config.jsonc                  # optional
  tests/test_tools.py           # optional
```

```toml
[project]
name = "my-tools"
version = "1.0.0"

[tool.neurus.plugin]
schema-version = 1
api-version = 1
provider = "my_tools"

[[tool.neurus.plugin.libraries]]
source = "assets/library.neurus.json"

[[tool.neurus.plugin.commands]]
id = "inspect"
entry = "tools:inspect"
```

The `provider` is a case-preserving Python-compatible identifier, independent
of the distribution name; case-only provider duplicates are rejected. Library
paths are canonical package-relative `.neurus.json` paths. A package can list
several ordinary projects. The manifest does not author resource bodies, UIDs,
export IDs, shader files or graph node data. A library project optionally has
`project.proj_exports.exports`, an array of `{id, uid, type}` records referring
to `project.m_resources.resources_` records by UID and registered archive type.
Absent export metadata means no exports. For an in-repo example of the archive
envelope and its typed resource records, see
[`test/asset/test_project_exports.cpp`](../../test/asset/test_project_exports.cpp);
the installer fixtures live in
[`test/plugin/test_host_installer.py`](../../test/plugin/test_host_installer.py).

An export's public ID is `provider:id` (for example `my_tools:warm`), not the
resource display name, document filename or numeric UID. Local IDs start with
an ASCII letter and contain only ASCII letters, digits and underscores. IDs
share **one case-insensitive space across resource types and all libraries in a
provider**. Duplicate or case-ambiguous IDs are rejected with both source
paths; missing targets and mismatched archive types are rejected. Renaming a
resource does not rename its stable public ID. Author exports through Editor
operations rather than editing UIDs in the archive.

Relative assets in a library resolve from the **declaring document's directory**:
in this layout `shaders/tint.comp.glsl` in `assets/library.neurus.json` resolves
to `assets/shaders/tint.comp.glsl`. A quoted GLSL `#include` resolves from its
containing shader file (`assets/shaders/common.glsl` here), not the package root
or the process working directory. The package root is a containment boundary,
not a fallback search base. Missing files retain their authored path and
document context in diagnostics.

Installer validation reads document metadata and indexes qualified IDs, types,
source paths and UIDs without decoding shader/image resources, compiling GLSL,
creating GPU objects or importing Python modules. The host catalog retains a
pinned immutable parsed source for each library revision, reused on refresh;
the Asset layer loads selected resources through ordinary `Project` component
registration. Catalog discovery does not copy the library's scene, history or
layout into the current editor. This is not an external-reference or live-link
feature; those workflows are not part of this delivery.

## Scripts, commands and configuration

Callable declarations use `module:function` relative to `python-root` (default
`res/python`):

```toml
[[tool.neurus.plugin.scripts]]
id = "inspect_assets"
label = "Inspect Assets"
entry = "tools:inspect_assets"

[[tool.neurus.plugin.commands]]
id = "inspect"
entry = "tools:inspect"
```

Scripts receive `ctx`; commands receive `ctx, argv`. `ctx` contains the
provider, version, resource/project roots, invocation source and merged,
read-only configuration. The tokens after CLI `--` reach `argv` unchanged.
Callables return `None` or a bounded JSON-compatible value; stdout and stderr
are returned separately. Python modules import lazily under
`neurus_plugins.<provider>`, not during catalog indexing. CLI invocations use
the host's external sandbox policy; synchronous calls run on the application
main thread, and a client timeout does not cancel one already running.

```text
neurus plugin my_tools inspect --session demo -- --help
neurus plugin my_tools script:inspect_assets --session demo
neurus plugin my_tools test --session demo
```

Menu scripts appear under **Edit → Scripts → Provider → Label**. Resource
exports are separate from executable commands: `neurus plugin` invokes a
declared command or script, not an arbitrary export ID. In the render-graph
editor, **Shift+A → Plugins → Provider** lists exported
`neurus::RenderGraphNodeData` nodes for insertion, while **Shift+A → Apply
Render Graph → Provider** lists exported `neurus::RenderGraphData` graphs.
These actions and `neurus.render.graph.add_template("my_tools:node")` /
`neurus.render.graph.apply_template("my_tools:graph")` consume typed exports,
not compact template files. A node append copies its resource dependencies,
not connected neighbors. Applying a graph copies its members and restores the
graph’s saved node selection and active node, including an explicit no-active
state. It does not import the library’s scene or undo history. The graph target
and catalog generation are checked before an edit; an invalid action reports
an error instead of publishing a partial graph. Standalone shader exports are
typed resources, not pass-template menu items.

To publish a resource, pass its Python proxy and a local ID. For example,
in a new project with the `Neurus` example provider installed:

```python
import neurus

graph = neurus.render.graph.create()
neurus.assets.mark_export(graph, "preview")
shader = neurus.assets.append_shader("Neurus:tint_shader")
neurus.assets.mark_export(shader, "tint")
```

`append_shader` returns an independent, editable shader. To keep the public
ID but change its target, use `neurus.assets.retarget_export("tint", other_shader)`.
`neurus.assets.unmark_export("tint")` removes the export, not the shader.
Save the project to publish the updated export list.

For a library project that should keep an external shader rather than copy it,
explicitly reference its qualified export ID:

```python
referenced = neurus.assets.reference("Neurus:tint_shader")
print(referenced.uid, referenced.compute.code)  # Reads resolve the external shader.
local = neurus.assets.make_local(referenced)
local.compute.code += "\n// local edit"
```

`reference` returns a shader proxy with a project-local UID; the referenced
shader remains read-only until `make_local` copies it into that same UID. The
existing proxy and any other references to its UID continue to work after
localization. Neither reading nor attempting an edit localizes implicitly.
Both actions go through Editor requests, so missing exports, failed edits and
failed localization raise an error in Python instead of silently changing the
project.

An optional `config.jsonc` supports line and block comments, but not trailing
commas. First installation creates the user file under
`~/.neurus/plugins/<provider>/config.jsonc`; updates preserve it. Values fill
from package defaults on invocation without rewriting user comments. Config
cannot add executable contributions or dependencies. `[project].dependencies`
declares Python distribution requirements; plugins share `lib/.venv`.
Installation, update, enable and sync resolve combined requirements, with
restart/lease restrictions when an active interpreter cannot adopt changes.

## Install, inspect and validate

```text
neurus plugins install ./my-tools/
neurus plugins install ./my-tools.zip
neurus plugins list
neurus plugins info my_tools
neurus plugins disable my_tools
neurus plugins enable my_tools
neurus plugins update my_tools ./my-tools-v2.zip
neurus plugins uninstall my_tools
neurus plugins sync
neurus plugins validate ./my-tools.zip --static-only --format json
```

These plural `plugins` commands manage packages without a document session.
`list` and `info` read the local registry; `--session NAME` queries the running
host's catalog. The **Plugins** Preferences page offers installation,
configuration, enable/disable, validation and sync; its Update control remains
reserved for future downloads. Static validation checks package structure,
libraries, typed export metadata, paths and configuration without installing
dependencies or starting a host. Full validation also resolves dependencies,
uses a dedicated host/session, exercises declared invocations and tests, and
checks lifecycle transitions. Failed or incomplete validation does not publish
an enabled update. The full report includes stage and contribution status and,
on failure, an `artifacts_path`.

Optional plugin-owned tests use stdlib `unittest`:

```toml
[tool.neurus.plugin.tests]
path = "tests"
pattern = "test_*.py"
runner = "unittest"
mode = "host"                 # or "unit" for Python-only tests

[[tool.neurus.plugin.validation.cases]]
kind = "command"
id = "inspect"
argv = []
expected-status = "success"
```

Host-mode tests run inside the embedded ScriptEngine; unit mode uses a child
interpreter. A validation case may name a script (without `argv`) or specify
`expected-status = "failure"` and an exact `expected-result`. Template-specific
`covers`, `expected-graph-nodes` and `expected-graph-edges` fields are no longer
accepted. An undeclared callable or unmatched test pattern fails validation.
