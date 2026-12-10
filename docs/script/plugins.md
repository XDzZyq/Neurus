# Plugins

Plugins are versioned folders or ZIP archives installed under
`~/.neurus/plugins`. A plugin declares scripts, CLI commands, pass templates
and render-graph templates in `pyproject.toml`. Installation copies the package;
Neurus does not execute a plugin's build backend to discover contributions.
Only declared contributions appear in menus, command discovery and template
catalogs. See the [Studio example](../../examples/plugins/studio/pyproject.toml)
for a package containing all four kinds.

## Package and manifest

```text
studio-plugin/
  pyproject.toml
  config.jsonc                 # optional initial user settings
  res/python/__init__.py       # optional package initializer
  res/python/tools.py
  res/shaders/tint.comp.glsl
  passes/tint.json
  render_graphs/preview.json
  tests/test_tools.py
```

`[project]` supplies the distribution `name`, `version`, optional
`requires-python`, and static `dependencies`. `[tool.neurus.plugin]` supplies
`schema-version = 1`, `api-version = 1`, a unique lowercase `namespace`, a
display name and `python-root` (for example `res/python`). The namespace is
separate from the distribution name. Contribution IDs are lowercase and stable
within their kind; `studio:analyze` identifies a command and `studio:tint` a
pass template. Updates retain the namespace and IDs so saved references and
user actions stay meaningful.

Installation parses TOML as data with the managed Python interpreter's standard
`tomllib` (Python 3.11 or newer), validates referenced paths and writes an
immutable package version plus a digest-bound manifest. A folder install copies
the source instead of running from a live development checkout. A ZIP can have
its files at the root or under one wrapper folder. Escaping paths, links,
duplicate normalized names and oversized expansion are rejected.

`config.jsonc` is JSON with line or block comments; trailing commas are not
accepted. The first installation copies it to
`~/.neurus/plugins/<namespace>/config.jsonc`. Updates preserve that user file.
At invocation Neurus reads the saved values and fills missing keys from the
package default without rewriting the user's comments. The `ctx["config"]`
mapping is read-only for the invocation. Configuration cannot add executable
contributions or Python dependencies; change those in `pyproject.toml`.

All plugins share Neurus's existing `lib/.venv`. Install, update, enable and
`sync` resolve the combined requirements with uv and reject incompatible
versions. Discovery never installs dependencies. Explicit requests queued in
Preferences are applied at the next startup before the interpreter acquires its
environment lease.
Packages already imported into a running interpreter, and changes to the
shared environment, require restart. An active session leases that environment;
the Preferences page can queue a change for shutdown/restart when it cannot
apply it immediately. Disabling or uninstalling a plugin leaves shared Python
packages installed because other plugins or Neurus may use them.
An interrupted dependency installation leaves the environment marked unhealthy;
dependent contributions stay unavailable until a successful `sync` verifies it.
Uninstall removes registration and retains configuration and cached package files;
running Python modules may still refer to those files until their host exits.

## Scripts and commands

Declare callable entries as `module:function` relative to `python-root`:

```toml
[[tool.neurus.plugin.scripts]]
id = "prepare_scene"
label = "Prepare Scene"
entry = "tools:prepare_scene"

[[tool.neurus.plugin.commands]]
id = "analyze"
description = "Analyze the current scene"
entry = "tools:analyze"
```

```python
import argparse
import neurus

def prepare_scene(ctx):
    print(ctx["namespace"], ctx["version"])
    # Edit through the public neurus bindings.

def analyze(ctx, argv):
    parser = argparse.ArgumentParser(prog="neurus plugin studio analyze")
    parser.add_argument("--samples", type=int, default=64)
    args = parser.parse_args(argv)
    return {"samples": args.samples, "objects": len(neurus.scene.objects)}
```

The host calls a menu script with `ctx` and a CLI command with `ctx, argv`.
`ctx` is a read-only mapping with `namespace`, `version`, `resource_root`,
`project_root`, `source` (`menu` or `cli`) and merged `config`. `argv` contains
the exact tokens after `--`; the host never interpolates them into Python
source. A callable may return `None` or a bounded JSON-compatible value. The
response separates the result from captured stdout and stderr. `argparse`
help (`SystemExit(0)`) succeeds; a nonzero exit or invalid result is a command
failure, with a traceback for Python exceptions.

Plugin modules import lazily under `neurus_plugins.<namespace>` so relative
imports work and two plugins may each have a `tools.py`. A normal
`__init__.py` runs on first invocation inside the run policy; it is not a
registration hook. Each invocation uses the ordinary script output capture,
host policy and one-entry document undo scope. Menu actions use the trusted UI
path; CLI invocations use the host's external sandbox policy, with the
validated package directory added only as a read root. The CLI cannot widen
network, write, subprocess or ctypes permissions. Long synchronous calls run
on the application main thread; a client timeout does not cancel the call.
Plugins run as trusted installed Python in the shared interpreter; private
module names prevent ordinary naming collisions, not isolation between plugins.

```text
neurus plugin studio analyze --session demo -- --samples 64
neurus plugin studio script:prepare_scene --session demo
neurus plugin studio test --session demo
```

The first form needs a running GUI or headless session. The `--` delimiter
separates host options from plugin arguments. Menu scripts appear under
**Edit -> Scripts -> <Namespace> -> <Label>**. The general Run Script action
remains available for an ordinary Python file or snippet.

## Install, manage and inspect

```text
neurus plugins install ./studio-plugin.zip
neurus plugins install ./studio-plugin/
neurus plugins list
neurus plugins info studio
neurus plugins disable studio
neurus plugins enable studio
neurus plugins update studio ./studio-plugin-v2.zip
neurus plugins uninstall studio
neurus plugins sync
neurus plugins validate ./studio-plugin.zip --static-only --format json
```

These plural `plugins` commands manage packages without a document session.
`list` and `info` read the local registry; add `--session demo` to query a
running application's current catalog. The **Plugins** page in Preferences
offers ZIP/folder installation, enable/disable, update, uninstall, validation,
configuration-file access and dependency sync. It shows requested and
current-session state separately when a restart is pending. A failed install
or update retains the previous registered generation and reports the reason.

## Validation and plugin-owned tests

`plugins validate PATH --static-only` checks package structure, manifest,
configuration and referenced assets without installing dependencies or starting
a host. Full `plugins validate PATH` resolves dependencies, uses a dedicated
temporary host/session and project, checks discovery and declared invocations,
then exercises any declared tests and lifecycle transitions. It reports stages
and each contribution as `passed`, `failed` or `untested`. Full validation is
complete only when none failed or remained untested; incomplete runs retain an
`artifacts_path` for inspection. `--format json` returns this report as a
structured `report` field.

Declare host or ordinary unit tests with stdlib `unittest`:

```toml
[tool.neurus.plugin.tests]
path = "tests"
pattern = "test_*.py"
runner = "unittest"
mode = "host"              # or "unit" for Python-only tests

[[tool.neurus.plugin.validation.cases]]
kind = "command"
id = "analyze"
argv = ["--samples", "64"]
expected-status = "success"
```

Host tests run inside the embedded ScriptEngine and can import `neurus`; unit
tests run in a child process using the same `lib/.venv`. A validation case may
instead name `kind = "script"` (without `argv`) and may set
`expected-status = "failure"`. A case may also set `expected-result` to the
exact JSON-compatible result. For pass or graph coverage, a successful command
case can add `covers = ["pass:tint", "render_graph:preview"]` with
`expected-graph-nodes` and `expected-graph-edges`; the host then checks graph
state, undo/redo and save/reopen. An undeclared contribution or unmatched test
pattern fails manifest validation. The Studio example shows a complete case.

## Pass and render-graph templates

The Application catalog identifies a template by its namespace and
contribution ID, such as `studio:tint`. Templates are data files inside the
installed package. Importing one creates project-owned shader data; the
project does not need the plugin to reopen or edit that imported graph.

## Pass templates

Declare a pass contribution with a package-relative source path:

```toml
[[tool.neurus.plugin.passes]]
id = "tint"
label = "Tint"
source = "passes/tint.json"
```

The v1 pass format uses the existing `CustomComputePass` runtime kind:

```json
{
  "schema_version": 1,
  "kind": "CustomComputePass",
  "shader": { "compute": "res/shaders/tint.comp.glsl" },
  "outputs": {
    "outputImage": {
      "format": "rgba16f",
      "extent": "render",
      "layers": "one"
    }
  }
}
```

The shader path is relative to the plugin package root. Its quoted local
`#include` files are resolved inside that root and embedded in the imported
editable source. Paths that escape the package, missing files, include cycles,
and unsupported shader stages fail before a graph edit is made. An optional
`id` in the pass JSON supplies the initial node name; otherwise the
contribution ID does. Repeated imports gain numeric suffixes. An explicit
node ID from Python must be unique.

Every output socket can declare `format`, `extent`, `layers` and optional
`usage`. The defaults are `render`, `one` and `storage_sampled` respectively.
Formats are `none`, `rgba16f`, `rgba8_srgb`, `rgba8_unorm`, `r8_unorm`,
`r32_uint`, `d32_sfloat` and `r32_sfloat`. Usage values are `logical`,
`color_sampled`, `storage_sampled` and `depth_sampled`; extents are `render`
and `shadow`; layers are `one` and `lights`. The graph validator checks that
these tags agree with the shader's CPU ports.

The graph editor's **Shift+A → Plugins → Namespace → Pass** menu and
`neurus.render.graph.add_template("studio:tint", id="tint")` use the same Editor
import path. Selection is tied to a catalog generation and graph document
revision; an outdated menu selection fails without changing the document.

## Render-graph templates

Declare a render-graph contribution with `source = "render_graphs/preview.json"`
under `[[tool.neurus.plugin.render-graphs]]`. V1 graph JSON is:

```json
{
  "schema_version": 1,
  "shaders": {
    "shared": { "compute": "res/shaders/tint.comp.glsl" }
  },
  "nodes": [
    { "id": "geometry", "kind": "GeometryPass", "x": 0, "y": 0 },
    { "id": "tint", "template": "studio:tint", "x": 300, "y": 0 }
  ],
  "edges": [
    { "from": "geometry", "fromPort": "gPosition", "to": "tint", "toPort": "inputImage" }
  ],
  "outputs": [
    { "name": "color", "node": "tint", "port": "outputImage" }
  ]
}
```

The compact example shows the record shape; a complete renderable graph must
connect every input used by its active nodes and provide compatible tags. The
[Studio Preview example](../../examples/plugins/studio/render_graphs/preview.json)
contains a complete graph with built-in scene passes and a plugin tint pass.
A graph node can
name a built-in `kind`, optionally selecting a graph-local shader ID with
`shader`. It can instead name a `template` contribution from the same plugin.
Local shader IDs are pooled once per imported graph, so nodes that name the
same ID share that shader; importing the graph again creates fresh UIDs.
Nodes can also declare an `outputs` object with the same tags as pass templates.
Edges use node and socket names. The `outputs` array assigns scene outputs
(`color`, `depth`, `object_id`) to producer sockets.

The graph editor's **Shift+A → Apply Render Graph** menu and
`neurus.render.graph.apply_template("studio:preview")` replace the current
authored graph content while preserving its graph resource identity. The Editor
imports shaders, removes old nodes, adds the template's nodes and edges through
the existing graph controller, then validates and publishes through the normal
shader-before-graph path. The edit is one undo step; a rejected graph rolls back
without a history entry. Undo and redo use project resources and work after
the plugin has been disabled or uninstalled.

## Validation fixtures and tests

The [Studio example](../../examples/plugins/studio/pyproject.toml) declares all
four contribution kinds. Its `validation.cases` invoke the `analyze` command
with `argv = ["--exercise-templates"]` and the `prepare_scene` script. The
command applies the preview graph and inserts a second tint pass; its expected
graph state is nine nodes and 18 edges. The host validator checks those counts,
undo/redo and save/reopen through the public CLI and Editor paths. A
`[tool.neurus.plugin.tests]` table points at `tests/test_*.py`, selects the
stdlib `unittest` runner and `mode = "host"`. The host test can import `neurus`
and exercises template APIs in a temporary validation session. `mode = "unit"`
runs ordinary Python-only tests in a child process using the shared
`lib/.venv` and cannot call the embedded `neurus` module.
