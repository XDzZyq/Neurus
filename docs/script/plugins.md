# Plugins

Plugins are versioned folders or ZIP archives installed under
`~/.neurus/plugins`. A plugin declares scripts, CLI commands, pass templates
and render-graph templates in `pyproject.toml`. Installation copies the package;
Neurus does not execute a plugin's build backend to discover contributions.
Only declared contributions appear in menus, command discovery and template
catalogs. See the [official Tint plugin](https://github.com/XDzZyq/Neurus-Plugins/blob/519486d1380f1a4954a6886fd1c9f74b36c8b08f/tint/pyproject.toml)
for a package containing all four kinds.

## Package and manifest

```text
tint/
  pyproject.toml
  config.jsonc                 # optional initial user settings
  res/python/__init__.py       # optional package initializer
  res/python/tools.py
  res/shaders/tint.comp.glsl
  passes/tint.json
  render_graphs/preview.neurus.json
  tests/test_tools.py
```

`[project]` supplies the distribution `name`, `version`, optional
`requires-python`, and static `dependencies`. `[tool.neurus.plugin]` supplies
`schema-version = 1`, `api-version = 1`, a unique case-preserving `provider` (for example `Neurus`), a
display name and `python-root` (for example `res/python`). The provider is
separate from the distribution name. Contribution IDs are lowercase and stable
within their kind; `Neurus:preview` identifies a command and `Neurus:tint` a
pass template. Updates retain the provider and IDs so saved references and
user actions stay meaningful. Provider names are case-sensitive Python identifiers;
case-only duplicates are rejected for portable installation. Internally the provider
is the namespace used for module isolation and qualified contribution IDs.

Installation parses TOML as data with the managed Python interpreter's standard
`tomllib` (Python 3.11 or newer), validates referenced paths and writes an
immutable package version plus a digest-bound manifest. A folder install copies
the source instead of running from a live development checkout. A ZIP can have
its files at the root or under one wrapper folder. Escaping paths, links,
duplicate normalized names and oversized expansion are rejected.
The host-owned helper ships as `res/plugin/host_installer.py` beside the runtime
executables; package management does not read it from the development `scripts/`
directory.

`config.jsonc` is JSON with line or block comments; trailing commas are not
accepted. The first installation copies it to
`~/.neurus/plugins/<provider>/config.jsonc`. Updates preserve that user file.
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
id = "add_tint"
label = "Add Tint Pass"
entry = "tools:add_tint"

[[tool.neurus.plugin.commands]]
id = "preview"
description = "Apply the tint preview render graph"
entry = "tools:preview"
```

```python
import argparse
import neurus

def add_tint(ctx):
    node = neurus.render.graph.add_template("Neurus:tint")
    return {"node": node.name}

def preview(ctx, argv):
    parser = argparse.ArgumentParser(prog="neurus plugin Neurus preview")
    parser.parse_args(argv)
    graph = neurus.render.graph.apply_template("Neurus:preview")
    return {"graph_nodes": len(graph.nodes)}
```

The host calls a menu script with `ctx` and a CLI command with `ctx, argv`.
`ctx` is a read-only mapping with `provider`, `version`, `resource_root`,
`project_root`, `source` (`menu` or `cli`) and merged `config`. `argv` contains
the exact tokens after `--`; the host never interpolates them into Python
source. A callable may return `None` or a bounded JSON-compatible value. The
response separates the result from captured stdout and stderr. `argparse`
help (`SystemExit(0)`) succeeds; a nonzero exit or invalid result is a command
failure, with a traceback for Python exceptions.

Plugin modules import lazily under `neurus_plugins.<provider>` so relative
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
neurus plugin Neurus preview --session demo -- --help
neurus plugin Neurus script:add_tint --session demo
neurus plugin Neurus test --session demo
```

The first form needs a running GUI or headless session. The `--` delimiter
separates host options from plugin arguments. Menu scripts appear under
**Edit -> Scripts -> <Provider> -> <Label>**. The general Run Script action
remains available for an ordinary Python file or snippet.

## Install, manage and inspect

```text
neurus plugins install ./tint.zip
neurus plugins install ./tint/
neurus plugins list
neurus plugins info Neurus
neurus plugins disable Neurus
neurus plugins enable Neurus
neurus plugins update Neurus ./tint-v2.zip
neurus plugins uninstall Neurus
neurus plugins sync
neurus plugins validate ./tint.zip --static-only --format json
```

These plural `plugins` commands manage packages without a document session.
`list` and `info` read the local registry; add `--session demo` to query a
running application's current catalog. The **Plugins** page in Preferences
offers ZIP/folder installation and pooled rows with name, provider, version,
settings, an enable switch, and uninstall. The Update icon is reserved for future
provider downloads and remains disabled; local package updates use the CLI.
Rows have subtle dividers inside a
scrollable inset list. The footer keeps the two install buttons on the left and
Validate All and Sync All on the right. Install, update, and enable run full validation before publishing
enabled state. Failed or incomplete validation leaves the previous registry and
configuration intact. Queued actions retain their request and diagnostic until
validation succeeds; full validation needs a working renderer.
Rows update only when their values change and expose pending-restart diagnostics
in tooltips. Operation failures go to the normal log panel. A failed install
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
id = "preview"
argv = []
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
pattern fails manifest validation. The official Tint plugin shows a complete case.

## Pass and render-graph templates

The Application catalog identifies a contribution by its provider and
contribution ID, such as `Neurus:tint`. Sources are data files inside the
installed package. An imported pass or graph becomes project-owned; the
project does not need the plugin to reopen or edit it.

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

The graph editor's **Shift+A → Plugins → Provider → Pass** menu and
`neurus.render.graph.add_template("Neurus:tint", id="tint")` use the same Editor
import path through typed Editor intents. Application wires the catalog
dependency and forwards UI events. Editor resolves the provider and contribution;
Asset decodes the compact pass source and resolves paths relative to the owning
package. Editor imports shader resources before sending ordinary graph intents
through controllers and operations.
Selection is tied to a catalog generation and graph document
revision; an outdated menu selection fails without changing the document.

## Render-graph templates

Declare a render-graph contribution under `[[tool.neurus.plugin.render-graphs]]`:

```toml
[[tool.neurus.plugin.render-graphs]]
id = "preview"
label = "Tint Preview"
source = "render_graphs/preview.neurus.json"
```

The source is an ordinary `.neurus.json` project resource document, saved by
Neurus with `project.m_resources.next_uid`, `project.m_resources.resources_`,
and `project.proj_render_graph.uid`. The selected UID must refer to a
`neurus::RenderGraphData` resource record. Its `data.topology` uses the same
`RenderGraphRecord` serialization as a project save, including saved sockets,
edges and scene outputs. Other records use the normal registered resource
format (`key`, `type`, `data`) and supply the graph's dependency closure,
including shared shaders. Keep only the selected graph and resources it needs
in this source file; ordinary scene objects and unrelated project state are
unnecessary.

Import loads the selected graph and its dependency closure from the source pool,
allocates fresh destination UIDs, then remaps references through one
source-to-destination UID map. Unrelated resources are not imported.
Two nodes referring to the same source shader still share one imported shader.
Importing the graph again creates an independent set of project resources.
Both plugin and ordinary project loading use
`LoadResourcePool(const AssetPath& document)` or the same underlying Project reader.
The asset reference carries the plugin root, even when the graph document lives
under `render_graphs/`. No resource class has a plugin-specific preparation path.
Referenced files are copied during import. Saving persists owned files under
`<project filename>.assets/` alongside the project, including shader include
dependencies; keep that directory with the saved project.
Static package validation checks the archive wrapper and selected graph record;
the host must deserialize and validate graph semantics before publishing the
edit. There is no separate graph `schema_version`, local `shaders` map, or
`template` node syntax.

The graph editor's **Shift+A → Apply Render Graph** menu and
`neurus.render.graph.apply_template("Neurus:preview")` replace the current
authored graph content while preserving its graph resource identity. The edit
is one undo step; a rejected graph rolls back without a history entry. Undo
and redo use project resources and work after the plugin has been disabled or
uninstalled.

## Validation fixtures and tests

The [official Tint plugin](https://github.com/XDzZyq/Neurus-Plugins/blob/519486d1380f1a4954a6886fd1c9f74b36c8b08f/tint/pyproject.toml) declares all
four contribution kinds. Its `validation.cases` invoke the `preview` command
with `argv = []` and the `add_tint` script. The command applies the preview
graph; its expected graph state is eight nodes and 18 edges. The script and host
test also exercise independent pass insertion. The host validator checks those counts,
undo/redo and save/reopen through the public CLI and Editor paths. A
`[tool.neurus.plugin.tests]` table points at `tests/test_*.py`, selects the
stdlib `unittest` runner and `mode = "host"`. The host test can import `neurus`
and exercises template APIs in a temporary validation session. `mode = "unit"`
runs ordinary Python-only tests in a child process using the shared
`lib/.venv` and cannot call the embedded `neurus` module.
