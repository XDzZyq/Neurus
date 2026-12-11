"""Host-owned, stdlib-only plugin package and registry helper.

This helper parses third-party TOML as data. It never imports package code or
runs a package build backend. Every public operation emits one bounded JSON
object to stdout; diagnostics and subprocess output stay in the JSON result.
"""

from __future__ import annotations

import argparse
import contextlib
import ctypes
import fnmatch
import hashlib
import importlib.metadata
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import tomllib
import zipfile

MAX_FILES = 10_000
MAX_BYTES = 256 * 1024 * 1024
MAX_MANIFEST = 1024 * 1024
IDENTIFIER = re.compile(r"^[a-z][a-z0-9_]*$")
PROVIDER_IDENTIFIER = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
MODULE_ENTRY = re.compile(r"^[a-zA-Z_]\w*(?:\.[a-zA-Z_]\w*)*:[a-zA-Z_]\w*$")
VERSION = re.compile(r"^[0-9]+(?:\.[0-9]+)*(?:[a-zA-Z0-9._+-]*)$")
WINDOWS_DEVICES = {"con", "prn", "aux", "nul"} | {f"com{i}" for i in range(1, 10)} | \
                  {f"lpt{i}" for i in range(1, 10)}


class PluginError(Exception):
    def __init__(self, code: str, message: str, report: dict | None = None):
        super().__init__(message)
        self.code = code
        self.report = report


def fail(code: str, message: str) -> None:
    raise PluginError(code, message)


def output(ok: bool, code: str = "ok", message: str = "", **fields: object) -> dict:
    return {"ok": ok, "code": code, "message": message, **fields}


def read_json(path: Path, default: dict) -> dict:
    if not path.exists():
        return default
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeError, json.JSONDecodeError) as error:
        fail("invalid_registry", f"Cannot read {path}: {error}")
    if not isinstance(value, dict):
        fail("invalid_registry", f"Expected a JSON object in {path}")
    return value


def write_json_atomic(path: Path, value: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=path.parent,
                                     prefix=".registry-", delete=False) as stream:
        temp = Path(stream.name)
        json.dump(value, stream, indent=2, sort_keys=True)
        stream.write("\n")
        stream.flush()
        os.fsync(stream.fileno())
    try:
        os.replace(temp, path)
    finally:
        temp.unlink(missing_ok=True)


def alive(pid: int) -> bool:
    if pid <= 0:
        return False
    if os.name == "nt":
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.OpenProcess.argtypes = (ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32)
        kernel.OpenProcess.restype = ctypes.c_void_p
        kernel.WaitForSingleObject.argtypes = (ctypes.c_void_p, ctypes.c_uint32)
        kernel.WaitForSingleObject.restype = ctypes.c_uint32
        kernel.CloseHandle.argtypes = (ctypes.c_void_p,)
        kernel.CloseHandle.restype = ctypes.c_int
        handle = kernel.OpenProcess(0x00100000, 0, pid)
        if not handle:
            return ctypes.get_last_error() == 5
        try:
            return kernel.WaitForSingleObject(handle, 0) != 0
        finally:
            kernel.CloseHandle(handle)
    try:
        os.kill(pid, 0)
        return True
    except PermissionError:
        return True
    except OSError:
        return False


@contextlib.contextmanager
def directory_lock(path: Path):
    path.parent.mkdir(parents=True, exist_ok=True)
    for _ in range(100):
        try:
            path.mkdir()
            (path / "owner.json").write_text(json.dumps({"pid": os.getpid(),
                                                           "time": time.time()}), encoding="utf-8")
            break
        except FileExistsError:
            owner = read_json(path / "owner.json", {})
            if (time.time() - owner.get("time", time.time()) > 60
                    and not alive(int(owner.get("pid", 0)))):
                shutil.rmtree(path)
                continue
            time.sleep(0.1)
    else:
        fail("locked", f"Timed out waiting for {path}")
    try:
        yield
    finally:
        shutil.rmtree(path)


def safe_relative(raw: str) -> PurePosixPath:
    if not raw or "\\" in raw or "\x00" in raw or raw.startswith("/"):
        fail("invalid_path", f"Invalid package path: {raw!r}")
    if re.match(r"^[a-zA-Z]:", raw):
        fail("invalid_path", f"Drive path in package: {raw!r}")
    path = PurePosixPath(raw)
    parts = raw.split("/")
    if any(part in ("", ".", "..") for part in parts):
        fail("invalid_path", f"Non-canonical package path: {raw!r}")
    for part in parts:
        if (":" in part or part.endswith((".", " ")) or
                part.split(".", 1)[0].casefold() in WINDOWS_DEVICES):
            fail("invalid_path", f"Non-portable package path: {raw!r}")
    return path


def package_files(source: Path) -> tuple[list[tuple[str, bytes]], str]:
    files: list[tuple[str, bytes]] = []
    total = 0
    if source.is_dir():
        root = source.resolve(strict=True)
        for path in root.rglob("*"):
            if path.is_symlink() or (hasattr(path, "is_junction") and path.is_junction()):
                fail("invalid_path", f"Package link is forbidden: {path}")
            if path.is_dir():
                continue
            if not path.is_file():
                fail("invalid_path", f"Unsupported package entry: {path}")
            relative = path.relative_to(root).as_posix()
            safe_relative(relative)
            size = path.stat().st_size
            total += size
            if total > MAX_BYTES or len(files) >= MAX_FILES:
                fail("package_too_large", "Package exceeds file or size limit")
            files.append((relative, path.read_bytes()))
    elif source.is_file() and zipfile.is_zipfile(source):
        with zipfile.ZipFile(source) as archive:
            for entry in archive.infolist():
                raw = entry.filename.rstrip("/")
                if not raw:
                    continue
                safe_relative(raw)
                mode = entry.external_attr >> 16
                if stat.S_ISLNK(mode):
                    fail("invalid_path", f"Archive link is forbidden: {raw}")
                if entry.is_dir():
                    continue
                if entry.file_size > MAX_BYTES or entry.compress_size == 0 and entry.file_size > 0:
                    fail("package_too_large", f"Archive entry exceeds limit: {raw}")
                total += entry.file_size
                if total > MAX_BYTES or len(files) >= MAX_FILES:
                    fail("package_too_large", "Package exceeds file or size limit")
                data = archive.read(entry)
                if len(data) != entry.file_size:
                    fail("invalid_archive", f"Archive size mismatch: {raw}")
                files.append((raw, data))
    else:
        fail("invalid_source", "Plugin source must be a directory or ZIP archive")

    names = [name for name, _ in files]
    roots = [name for name in names if name == "pyproject.toml"]
    wrappers = {name.split("/")[0] for name in names
                if name.count("/") == 1 and name.endswith("/pyproject.toml")}
    if roots and wrappers or len(wrappers) > 1 or not roots and len(wrappers) != 1:
        fail("invalid_root", "Package must have one unambiguous pyproject.toml root")
    prefix = "" if roots else next(iter(wrappers)) + "/"
    if prefix and any(not name.startswith(prefix) for name in names):
        fail("invalid_root", "Files outside the package wrapper are forbidden")
    normalized = [(name[len(prefix):], data) for name, data in files]
    seen: set[str] = set()
    for name, _ in normalized:
        key = name.casefold()
        if key in seen:
            fail("duplicate_path", f"Duplicate normalized package path: {name}")
        seen.add(key)
    normalized.sort(key=lambda item: item[0])
    digest = hashlib.sha256()
    for name, data in normalized:
        digest.update(name.encode("utf-8"))
        digest.update(b"\x00")
        digest.update(len(data).to_bytes(8, "big"))
        digest.update(data)
    return normalized, digest.hexdigest()


def jsonc(value: str) -> object:
    result = []
    in_string = False
    escaped = False
    index = 0
    while index < len(value):
        char = value[index]
        if in_string:
            result.append(char)
            if escaped:
                escaped = False
            elif char == "\\":
                escaped = True
            elif char == '"':
                in_string = False
            index += 1
            continue
        if char == '"':
            in_string = True
            result.append(char)
            index += 1
            continue
        if value.startswith("//", index):
            index = value.find("\n", index)
            if index < 0:
                break
            result.append("\n")
            index += 1
            continue
        if value.startswith("/*", index):
            end = value.find("*/", index + 2)
            if end < 0:
                fail("invalid_config", "Unclosed block comment in config.jsonc")
            result.append("\n" * value[index:end + 2].count("\n"))
            index = end + 2
            continue
        result.append(char)
        index += 1
    try:
        parsed = json.loads("".join(result))
    except json.JSONDecodeError as error:
        fail("invalid_config", f"Invalid config.jsonc: {error}")
    if not isinstance(parsed, dict):
        fail("invalid_config", "config.jsonc must contain an object")
    return parsed


def validate_graph_document(document: object, source: str) -> None:
    """Check archive structure; the host owns graph deserialization and semantics."""
    if not isinstance(document, dict) or not isinstance(document.get("project"), dict):
        fail("invalid_template", f"Render graph source is not a project document: {source}")
    project = document["project"]
    pool = project.get("m_resources")
    active = project.get("proj_render_graph")
    if not isinstance(pool, dict) or not isinstance(active, dict):
        fail("invalid_template", f"Missing project resource pool or active graph: {source}")
    records = pool.get("resources_")
    next_uid = pool.get("next_uid")
    selected = active.get("uid")
    if (not isinstance(records, list) or type(next_uid) is not int or next_uid < 1
            or type(selected) is not int or selected < 1):
        fail("invalid_template", f"Invalid project resource pool or active graph UID: {source}")
    seen: set[int] = set()
    graph_record = None
    for record in records:
        if not isinstance(record, dict):
            fail("invalid_template", f"Invalid resource record in {source}")
        key = record.get("key")
        kind = record.get("type")
        if (type(key) is not int or key < 1 or key in seen
                or not isinstance(kind, str) or not kind
                or not isinstance(record.get("data"), dict)):
            fail("invalid_template", f"Invalid resource record in {source}")
        seen.add(key)
        if key == selected:
            graph_record = record
    if next_uid <= max(seen, default=0):
        fail("invalid_template", f"Invalid next_uid in {source}")
    if (graph_record is None or graph_record["type"] != "neurus::RenderGraphData"
            or not isinstance(graph_record["data"].get("topology"), dict)):
        fail("invalid_template", f"Active UID does not name a render graph resource: {source}")


def normalized_manifest(files: list[tuple[str, bytes]], digest: str) -> dict:
    contents = dict(files)
    raw = contents.get("pyproject.toml", b"")
    if not raw or len(raw) > MAX_MANIFEST:
        fail("invalid_manifest", "Missing or oversized pyproject.toml")
    try:
        document = tomllib.loads(raw.decode("utf-8"))
        project = document["project"]
        plugin = document["tool"]["neurus"]["plugin"]
    except (UnicodeError, tomllib.TOMLDecodeError, KeyError, TypeError) as error:
        fail("invalid_manifest", f"Cannot parse plugin manifest: {error}")
    if not isinstance(project, dict) or not isinstance(plugin, dict):
        fail("invalid_manifest", "Project and plugin tables are required")
    name = project.get("name")
    version = project.get("version")
    if "provider" not in plugin:
        if "namespace" in plugin:
            fail("invalid_manifest", "Rename [tool.neurus.plugin].namespace to required provider")
        fail("invalid_manifest", "Missing required [tool.neurus.plugin].provider")
    namespace = plugin.get("provider")
    if not isinstance(name, str) or not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9._-]*", name):
        fail("invalid_manifest", "Invalid project name")
    if not isinstance(version, str) or not VERSION.fullmatch(version):
        fail("invalid_manifest", "Invalid project version")
    if not isinstance(namespace, str) or not PROVIDER_IDENTIFIER.fullmatch(namespace):
        fail("invalid_manifest", "Invalid plugin provider; use a Python-compatible identifier")
    if plugin.get("schema-version") != 1 or plugin.get("api-version") != 1:
        fail("incompatible", "Only plugin schema and API version 1 are supported")
    if "dynamic" in project:
        fail("invalid_manifest", "Dynamic project metadata is unsupported")
    requires_python = project.get("requires-python", "")
    if not isinstance(requires_python, str):
        fail("invalid_manifest", "requires-python must be a string")
    for clause in filter(None, (piece.strip() for piece in requires_python.split(","))):
        match = re.fullmatch(r"(>=|<=|==|>|<)(\d+(?:\.\d+)*)", clause)
        if not match:
            fail("invalid_manifest", f"Unsupported requires-python clause: {clause}")
        operator, version_text = match.groups()
        version_tuple = tuple(int(part) for part in version_text.split("."))
        current = sys.version_info[:len(version_tuple)]
        compatible = {">=": current >= version_tuple, "<=": current <= version_tuple,
                      "==": current == version_tuple, ">": current > version_tuple,
                      "<": current < version_tuple}[operator]
        if not compatible:
            fail("incompatible", f"Plugin requires Python {requires_python}; host runs {sys.version.split()[0]}")
    dependencies = project.get("dependencies", [])
    if not isinstance(dependencies, list) or any(not isinstance(item, str) or not item.strip()
                                                   for item in dependencies):
        fail("invalid_manifest", "Project dependencies must be nonempty strings")
    normalized_dependencies = []
    for requirement in dependencies:
        requirement = requirement.strip()
        if (any(character in requirement for character in "\r\n\x00@#") or
                requirement.startswith(("-", ".", "/", "\\")) or
                not re.match(r"^[A-Za-z0-9][A-Za-z0-9._-]*(?:\s|\[|[<>=!~;]|$)", requirement)):
            fail("invalid_manifest", "Unsafe or unsupported project dependency requirement")
        normalized_dependencies.append(requirement)
    python_root = plugin.get("python-root", "res/python")
    if not isinstance(python_root, str):
        fail("invalid_manifest", "python-root must be a relative path")
    safe_relative(python_root)
    display_name = plugin.get("display-name", name)
    if not isinstance(display_name, str) or not display_name.strip():
        fail("invalid_manifest", "display-name must be nonempty")
    contributions = []
    for table_name, kind in (("scripts", "script"), ("commands", "command"),
                             ("passes", "pass"), ("render-graphs", "render_graph")):
        entries = plugin.get(table_name, [])
        if not isinstance(entries, list):
            fail("invalid_manifest", f"{table_name} must be an array of tables")
        seen_ids: set[str] = set()
        for entry in entries:
            if not isinstance(entry, dict):
                fail("invalid_manifest", f"Invalid {table_name} entry")
            identifier = entry.get("id")
            if not isinstance(identifier, str) or not IDENTIFIER.fullmatch(identifier):
                fail("invalid_manifest", f"Invalid {table_name} ID")
            if kind == "command" and identifier == "test":
                fail("invalid_manifest", "Command ID test is reserved for the host test runner")
            if identifier in seen_ids:
                fail("invalid_manifest", f"Duplicate {table_name} ID: {identifier}")
            seen_ids.add(identifier)
            label = entry.get("label", entry.get("description", identifier))
            if not isinstance(label, str) or not label.strip():
                fail("invalid_manifest", f"Invalid {table_name} label")
            normalized = {"kind": kind, "id": identifier, "label": label,
                          "entry": "", "source": ""}
            if kind in ("script", "command"):
                callable_entry = entry.get("entry")
                if not isinstance(callable_entry, str) or not MODULE_ENTRY.fullmatch(callable_entry):
                    fail("invalid_manifest", f"Invalid callable entry for {identifier}")
                module = callable_entry.split(":", 1)[0].replace(".", "/")
                if (f"{python_root}/{module}.py" not in contents
                        and f"{python_root}/{module}/__init__.py" not in contents):
                    fail("missing_asset", f"Missing callable module for {identifier}")
                normalized["entry"] = callable_entry
            else:
                source = entry.get("source")
                if not isinstance(source, str):
                    fail("invalid_manifest", f"Missing source for {identifier}")
                safe_relative(source)
                if kind == "render_graph" and not source.endswith(".neurus.json"):
                    fail("invalid_manifest", f"Render graph source must be a .neurus.json document: {source}")
                if source not in contents:
                    fail("missing_asset", f"Missing template source: {source}")
                try:
                    template = json.loads(contents[source])
                except (UnicodeError, json.JSONDecodeError) as error:
                    fail("invalid_template", f"Invalid template {source}: {error}")
                if kind == "render_graph":
                    validate_graph_document(template, source)
                elif not isinstance(template, dict) or template.get("schema_version") != 1:
                    fail("invalid_template", f"Unsupported pass template schema: {source}")
                normalized["source"] = source
            contributions.append(normalized)
    tests = plugin.get("tests", {})
    if not isinstance(tests, dict):
        fail("invalid_manifest", "tests must be a table")
    if tests:
        test_path = tests.get("path", "tests")
        if not isinstance(test_path, str):
            fail("invalid_manifest", "tests.path must be relative")
        safe_relative(test_path)
        if tests.get("runner", "unittest") != "unittest":
            fail("invalid_manifest", "Only unittest is supported")
        if tests.get("mode", "host") not in ("host", "unit"):
            fail("invalid_manifest", "tests.mode must be host or unit")
        pattern = tests.get("pattern", "test_*.py")
        if not isinstance(pattern, str) or "/" in pattern or "\\" in pattern:
            fail("invalid_manifest", "tests.pattern must be a filename pattern")
        if not any(name.startswith(test_path + "/") and
                   fnmatch.fnmatchcase(name.rsplit("/", 1)[-1], pattern)
                   for name in contents):
            fail("missing_asset", "No declared plugin tests match tests.path and tests.pattern")
    validation = plugin.get("validation", {})
    if not isinstance(validation, dict):
        fail("invalid_manifest", "validation must be a table")
    cases = validation.get("cases", [])
    if not isinstance(cases, list):
        fail("invalid_manifest", "validation.cases must be an array of tables")
    normalized_cases = []
    known = {(item["kind"], item["id"]) for item in contributions}
    for case in cases:
        if not isinstance(case, dict) or case.get("kind") not in ("command", "script"):
            fail("invalid_manifest", "Validation case kind must be command or script")
        identity = (case["kind"], case.get("id"))
        if identity not in known:
            fail("invalid_manifest", f"Validation case references undeclared contribution: {identity}")
        argv = case.get("argv", [])
        if not isinstance(argv, list) or any(not isinstance(token, str) for token in argv):
            fail("invalid_manifest", "Validation case argv must be an array of strings")
        if case["kind"] == "script" and argv:
            fail("invalid_manifest", "Script validation cases cannot take argv")
        status = case.get("expected-status", "success")
        if status not in ("success", "failure"):
            fail("invalid_manifest", "Validation case expected-status is invalid")
        covers = case.get("covers", [])
        if not isinstance(covers, list) or any(not isinstance(item, str) or ":" not in item
                                                   for item in covers):
            fail("invalid_manifest", "Validation case covers must list kind:id strings")
        for covered in covers:
            kind, identifier = covered.split(":", 1)
            if (kind, identifier) not in known or kind not in ("pass", "render_graph"):
                fail("invalid_manifest", f"Invalid validation coverage target: {covered}")
        graph_nodes = case.get("expected-graph-nodes")
        graph_edges = case.get("expected-graph-edges")
        if covers and (not isinstance(graph_nodes, int) or graph_nodes < 1
                       or not isinstance(graph_edges, int) or graph_edges < 0):
            fail("invalid_manifest", "Template coverage requires expected graph node/edge counts")
        normalized_cases.append({"kind": identity[0], "id": identity[1],
                                 "argv": argv, "expected_status": status,
                                 "expected_result": case.get("expected-result"),
                                 "has_expected_result": "expected-result" in case,
                                 "covers": covers, "expected_graph_nodes": graph_nodes,
                                 "expected_graph_edges": graph_edges})
    if "config.jsonc" in contents:
        try:
            jsonc(contents["config.jsonc"].decode("utf-8"))
        except UnicodeError as error:
            fail("invalid_config", str(error))
    return {"schema_version": 1, "api_version": 1, "name": name,
            "namespace": namespace, "version": version, "display_name": display_name,
            "python_root": python_root, "requires_python": requires_python,
            "dependencies": normalized_dependencies, "contributions": contributions,
            "tests": tests, "validation_cases": normalized_cases, "manifest_digest": digest}


def registry(store: Path) -> dict:
    data = read_json(store / "registry.json", {"schema_version": 1, "generation": 0,
                                                "plugins": {}})
    if data.get("schema_version") != 1 or not isinstance(data.get("plugins"), dict):
        fail("invalid_registry", "Unsupported plugin registry schema")
    return data


def reject_provider_collision(data: dict, provider: str) -> None:
    for installed in data["plugins"]:
        if installed.casefold() == provider.casefold() and installed != provider:
            fail("provider_collision", f"Provider {provider} conflicts with installed provider {installed}")


def preflight_install(store: Path, source: Path, replacing: str = "") -> dict:
    files, digest = package_files(source)
    manifest = normalized_manifest(files, digest)
    provider = manifest["namespace"]
    if replacing and provider != replacing:
        fail("breaking_update", "Update must retain its provider")
    data = registry(store)
    reject_provider_collision(data, provider)
    for request_path in (store / ".pending").glob("job-*/request.json"):
        queued = read_json(request_path, {})
        queued_provider = queued.get("provider", "")
        if not isinstance(queued_provider, str):
            fail("invalid_pending", f"Queued provider is invalid: {request_path}")
        if queued_provider.casefold() == provider.casefold() and queued_provider != provider:
            fail("provider_collision",
                 f"Provider {provider} conflicts with queued provider {queued_provider}")
    existing = data["plugins"].get(provider)
    if existing and not replacing:
        fail("already_installed", f"Provider is already installed: {provider}")
    if replacing and not existing:
        fail("not_installed", f"Provider is not installed: {provider}")
    if existing:
        old_ids = {(item["kind"], item["id"]) for item in existing["manifest"]["contributions"]}
        new_ids = {(item["kind"], item["id"]) for item in manifest["contributions"]}
        if not old_ids.issubset(new_ids):
            fail("breaking_update", "Update removed a contribution ID")
    config = store / provider / "config.jsonc"
    if config.exists():
        jsonc(config.read_text(encoding="utf-8"))
    return manifest


def descriptor(store: Path, record: dict) -> dict:
    manifest = record["manifest"]
    root = store / manifest["namespace"] / "versions" / manifest["version"] / manifest["manifest_digest"]
    if not (root / "manifest.json").is_file():
        fail("invalid_registry", f"Missing package version: {root}")
    config = store / manifest["namespace"] / "config.jsonc"
    if config.exists():
        jsonc(config.read_text(encoding="utf-8"))
    return {"name": manifest["name"], "namespace": manifest["namespace"],
            "version": manifest["version"], "display_name": manifest["display_name"],
            "package_root": str(root), "python_root": str(root / manifest["python_root"]),
            "config_path": str(config), "manifest_digest": manifest["manifest_digest"],
            "generation": record["generation"], "desired_enabled": record["enabled"],
            "active_enabled": record["enabled"] and not record.get("pending_restart", False),
            "pending_restart": record.get("pending_restart", False),
            "diagnostic": record.get("diagnostic", ""),
            "contributions": manifest["contributions"]}


def snapshot(store: Path) -> dict:
    data = registry(store)
    return output(True, generation=data["generation"],
                  plugins=[descriptor(store, record) for _, record in sorted(data["plugins"].items())])


def write_package(store: Path, manifest: dict, files: list[tuple[str, bytes]]) -> Path:
    namespace = manifest["namespace"]
    final = store / namespace / "versions" / manifest["version"] / manifest["manifest_digest"]
    if final.exists():
        if not (final / "manifest.json").is_file():
            fail("invalid_store", f"Incomplete package destination: {final}")
        return final
    staging = store / ".staging"
    staging.mkdir(parents=True, exist_ok=True)
    temp = Path(tempfile.mkdtemp(prefix="package-", dir=staging))
    try:
        for name, content in files:
            target = temp.joinpath(*PurePosixPath(name).parts)
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(content)
        write_json_atomic(temp / "manifest.json", manifest)
        final.parent.mkdir(parents=True, exist_ok=True)
        os.replace(temp, final)
    finally:
        if temp.exists():
            shutil.rmtree(temp)
    return final


def requirements(data: dict, candidate: dict | None = None, replacing: str = "") -> list[str]:
    values = []
    for namespace, record in data["plugins"].items():
        if namespace != replacing:
            values.extend(record["manifest"]["dependencies"])
    if candidate:
        values.extend(candidate["dependencies"])
    return values


def live_sessions() -> list[str]:
    roots = {Path.home() / ".neurus" / "sessions"}
    if os.environ.get("NEURUS_SESSIONS_DIR"):
        roots.add(Path(os.environ["NEURUS_SESSIONS_DIR"]))
    result = []
    for root in roots:
        if not root.is_dir():
            continue
        for path in root.glob("*.json"):
            try:
                record = json.loads(path.read_text(encoding="utf-8"))
                if alive(int(record.get("pid", 0))):
                    result.append(str(record.get("session", path.stem)))
            except (OSError, ValueError, TypeError, json.JSONDecodeError):
                continue
    return result


def runtime_leases(environment: Path) -> list[int]:
    root = environment.parent / ".plugin-runtime-leases"
    if not root.is_dir():
        return []
    active = []
    for path in root.glob("*.json"):
        try:
            record = json.loads(path.read_text(encoding="utf-8"))
            pid = int(record.get("pid", 0))
            if alive(pid):
                active.append(pid)
            else:
                path.unlink(missing_ok=True)
        except (OSError, ValueError, TypeError, json.JSONDecodeError):
            # An unreadable lease is conservatively treated as active.
            active.append(0)
    return active


def resolve_dependencies(environment: Path, requirements_list: list[str], apply: bool) -> dict:
    if not requirements_list:
        return {"requirements": [], "resolved": [], "changed": False}
    protected = []
    for package in ("pybind11",):
        try:
            protected.append(f"{package}=={importlib.metadata.version(package)}")
        except importlib.metadata.PackageNotFoundError:
            fail("missing_host_dependency", f"Host build dependency is missing: {package}")
    requirements_list = [*protected, *requirements_list]
    uv = shutil.which("uv")
    if not uv:
        fail("missing_uv", "uv is required to resolve plugin dependencies")
    if not (environment / "pyvenv.cfg").is_file():
        fail("missing_environment", f"Shared Python environment is unavailable: {environment}")
    python = environment / ("Scripts/python.exe" if os.name == "nt" else "bin/python")
    if not python.is_file():
        fail("missing_environment", f"Shared Python interpreter is unavailable: {python}")
    lock_root = environment.parent / ".plugin-dependency-lock"
    health_path = environment.parent / ".plugin-env-health.json"
    with directory_lock(lock_root):
        with tempfile.TemporaryDirectory(prefix="neurus-plugin-requirements-") as temp_name:
            temp = Path(temp_name)
            requested = temp / "requirements.txt"
            requested.write_text("\n".join(requirements_list) + "\n", encoding="utf-8")
            locked = temp / "resolved.txt"
            command = [uv, "pip", "compile", str(requested), "--python", str(python),
                       "--generate-hashes", "--only-binary", ":all:", "-o", str(locked)]
            result = subprocess.run(command, capture_output=True, text=True,
                                    encoding="utf-8", errors="replace", timeout=300)
            if result.returncode:
                fail("dependency_conflict", (result.stderr or result.stdout)[-4000:])
            resolved = locked.read_text(encoding="utf-8")
            pinned = re.findall(r"^([A-Za-z0-9][A-Za-z0-9._-]*)==([^\s\\;]+)",
                                resolved, flags=re.MULTILINE)
            if not pinned:
                fail("dependency_resolution_failed", "uv returned no pinned distributions")
            needs_install = False
            for name, version in pinned:
                try:
                    if importlib.metadata.version(name) != version:
                        needs_install = True
                except importlib.metadata.PackageNotFoundError:
                    needs_install = True
            if apply and needs_install:
                sessions = live_sessions()
                leases = runtime_leases(environment)
                if sessions or leases:
                    detail = ", ".join(sorted(set(sessions)))
                    if leases:
                        detail += f"; process leases: {sorted(set(leases))}"
                    fail("sessions_active", "Close Neurus processes before changing shared Python dependencies: "
                         + detail)
                write_json_atomic(health_path, {
                    "healthy": False,
                    "diagnostic": "Shared dependency installation was interrupted or is in progress; run plugins sync",
                    "requirements": requirements_list,
                    "time": time.time(),
                })
                # pip install preserves unrelated packages; it never prunes the environment.
                command = [uv, "pip", "install", "--python", str(python),
                           "--require-hashes", "--only-binary", ":all:", "-r", str(locked)]
                installed = subprocess.run(command, capture_output=True, text=True,
                                           encoding="utf-8", errors="replace", timeout=600)
                if installed.returncode:
                    actual = subprocess.run([uv, "pip", "list", "--python", str(python),
                                             "--format", "json"], capture_output=True,
                                            text=True, encoding="utf-8", errors="replace", timeout=60)
                    diagnostic = ((installed.stderr or installed.stdout)[-4000:]
                                  + "\nEnvironment state after failure: " +
                                  (actual.stdout if actual.returncode == 0 else actual.stderr)[-4000:])
                    checked = subprocess.run([uv, "pip", "check", "--python", str(python)],
                                             capture_output=True, text=True,
                                             encoding="utf-8", errors="replace", timeout=60)
                    diagnostic += "\nDependency check: " + (checked.stderr or checked.stdout)[-4000:]
                    write_json_atomic(health_path, {"healthy": False, "diagnostic": diagnostic,
                                                    "time": time.time()})
                    fail("dependency_install_failed", diagnostic)
            if apply:
                checked = subprocess.run([uv, "pip", "check", "--python", str(python)],
                                         capture_output=True, text=True,
                                         encoding="utf-8", errors="replace", timeout=60)
                if checked.returncode:
                    diagnostic = (checked.stderr or checked.stdout)[-4000:]
                    write_json_atomic(health_path, {"healthy": False, "diagnostic": diagnostic,
                                                    "time": time.time()})
                    fail("dependency_unhealthy", diagnostic)
                write_json_atomic(health_path, {"healthy": True, "diagnostic": "",
                                                "time": time.time()})
            return {"requirements": requirements_list, "resolved": resolved.splitlines(),
                    "changed": apply and needs_install}


def install(store: Path, environment: Path, source: Path, replacing: str = "",
            provision: bool = True, expected_digest: str = "") -> dict:
    files, digest = package_files(source)
    if expected_digest and digest != expected_digest:
        fail("package_changed", "Package content changed after validation")
    manifest = normalized_manifest(files, digest)
    namespace = manifest["namespace"]
    if replacing and namespace != replacing:
        fail("breaking_update", "Update must retain its provider")
    with directory_lock(store / ".registry-lock"):
        data = registry(store)
        reject_provider_collision(data, namespace)
        existing = data["plugins"].get(namespace)
        if existing and not replacing:
            fail("already_installed", f"Provider is already installed: {namespace}")
        if replacing and not existing:
            fail("not_installed", f"Provider is not installed: {namespace}")
        if existing:
            old_ids = {(item["kind"], item["id"]) for item in existing["manifest"]["contributions"]}
            new_ids = {(item["kind"], item["id"]) for item in manifest["contributions"]}
            if not old_ids.issubset(new_ids):
                fail("breaking_update", "Update removed a contribution ID")
        config = store / namespace / "config.jsonc"
        if config.exists():
            jsonc(config.read_text(encoding="utf-8"))
        dependencies = {"requirements": manifest["dependencies"], "resolved": [], "changed": False}
        if provision and requirements(data, manifest, replacing):
            dependencies = resolve_dependencies(environment,
                                                requirements(data, manifest, replacing), True)
        write_package(store, manifest, files)
        if not config.exists() and "config.jsonc" in dict(files):
            config.write_bytes(dict(files)["config.jsonc"])
        data["generation"] += 1
        data["plugins"][namespace] = {"manifest": manifest, "generation": data["generation"],
                                      "enabled": True if not existing else existing["enabled"],
                                      "pending_restart": False}
        write_json_atomic(store / "registry.json", data)
    return output(True, message=f"Installed {namespace} {manifest['version']}",
                  namespace=namespace, generation=data["generation"], dependencies=dependencies)


def change(store: Path, namespace: str, action: str,
           environment: Path | None = None, expected_digest: str = "",
           expected_generation: int | None = None) -> dict:
    with directory_lock(store / ".registry-lock"):
        data = registry(store)
        record = data["plugins"].get(namespace)
        if not record:
            fail("not_installed", f"Provider is not installed: {namespace}")
        if (expected_digest and record["manifest"]["manifest_digest"] != expected_digest or
                expected_generation is not None and record["generation"] != expected_generation):
            fail("stale_plugin", f"Provider changed during validation: {namespace}")
        if action == "enable" and environment is not None:
            resolve_dependencies(environment, requirements(data), True)
        if action == "uninstall":
            del data["plugins"][namespace]
        else:
            record["enabled"] = action == "enable"
            record["pending_restart"] = False
            data["generation"] += 1
            record["generation"] = data["generation"]
        if action == "uninstall":
            data["generation"] += 1
        write_json_atomic(store / "registry.json", data)
    return output(True, message=f"{action.title()}d {namespace}", generation=data["generation"])


def schedule(store: Path, action: str, namespace: str, source: str) -> dict:
    if action not in ("install", "update", "enable", "sync"):
        fail("invalid_arguments", f"Cannot schedule action: {action}")
    if action == "update" and not namespace:
        fail("invalid_arguments", "Update needs a provider")
    if action in ("install", "update") and not source:
        fail("invalid_arguments", "Install or update needs a package source")
    if action == "enable" and not namespace:
        fail("invalid_arguments", "Enable needs a provider")
    files: list[tuple[str, bytes]] = []
    manifest = None
    if action in ("install", "update"):
        files, digest = package_files(Path(source))
        manifest = normalized_manifest(files, digest)
        if action == "update" and manifest["namespace"] != namespace:
            fail("breaking_update", "Update must retain its provider")
        data = registry(store)
        reject_provider_collision(data, manifest["namespace"])
        existing = data["plugins"].get(manifest["namespace"])
        if action == "install" and existing:
            fail("already_installed", f"Provider is already installed: {manifest['namespace']}")
        if action == "update" and not existing:
            fail("not_installed", f"Provider is not installed: {namespace}")
        if existing:
            old_ids = {(item["kind"], item["id"]) for item in existing["manifest"]["contributions"]}
            new_ids = {(item["kind"], item["id"]) for item in manifest["contributions"]}
            if not old_ids.issubset(new_ids):
                fail("breaking_update", "Update removed a contribution ID")
    with directory_lock(store / ".pending-lock"):
        pending = store / ".pending"
        pending.mkdir(parents=True, exist_ok=True)
        provider = manifest["namespace"] if manifest else namespace
        if provider:
            for request_path in pending.glob("job-*/request.json"):
                queued = read_json(request_path, {})
                queued_provider = queued.get("provider", "")
                if not isinstance(queued_provider, str):
                    fail("invalid_pending", f"Queued provider is invalid: {request_path}")
                if queued_provider.casefold() == provider.casefold():
                    if queued_provider != provider:
                        fail("provider_collision",
                             f"Provider {provider} conflicts with queued provider {queued_provider}")
                    if action == "install" and queued.get("action") == "install":
                        fail("already_queued", f"Provider installation is already queued: {provider}")
        job = Path(tempfile.mkdtemp(prefix=f"job-{time.time_ns():020d}-", dir=pending))
        try:
            if files:
                package = job / "package"
                for name, contents in files:
                    target = package.joinpath(*PurePosixPath(name).parts)
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_bytes(contents)
            write_json_atomic(job / "request.json", {"action": action, "namespace": namespace,
                                                     "provider": provider,
                                                     "manifest_digest": manifest["manifest_digest"]
                                                     if manifest else ""})
            if namespace and action in ("update", "enable"):
                with directory_lock(store / ".registry-lock"):
                    data = registry(store)
                    record = data["plugins"].get(namespace)
                    if not record:
                        fail("not_installed", f"Provider is not installed: {namespace}")
                    record["pending_restart"] = True
                    data["generation"] += 1
                    record["generation"] = data["generation"]
                    write_json_atomic(store / "registry.json", data)
        except Exception:
            shutil.rmtree(job)
            raise
    return output(True, code="queued", message=f"Queued {action} for next Neurus startup",
                  namespace=namespace, manifest=manifest)


def installed_package_root(store: Path, namespace: str, record: dict | None = None) -> Path:
    if record is None:
        record = registry(store)["plugins"].get(namespace)
    if not record:
        fail("not_installed", f"Provider is not installed: {namespace}")
    try:
        manifest = record["manifest"]
        relative = "/".join((namespace, "versions", manifest["version"],
                             manifest["manifest_digest"]))
        safe_relative(relative)
    except (KeyError, TypeError) as error:
        fail("invalid_registry", f"Invalid installed package identity: {error}")
    root = store.joinpath(*PurePosixPath(relative).parts)
    if not (root / "pyproject.toml").is_file():
        fail("invalid_registry", f"Installed package is missing: {root}")
    return root


def apply_pending(store: Path, environment: Path, cli: Path) -> dict:
    completed = []
    pending = store / ".pending"
    if not pending.is_dir():
        return output(True, message="No pending plugin actions", completed=completed)
    with directory_lock(store / ".pending-lock"):
        for job in sorted(pending.glob("job-*")):
            request = read_json(job / "request.json", {})
            action = request.get("action")
            namespace = request.get("namespace", "")
            try:
                if action == "install":
                    _, digest = package_files(job / "package")
                    if digest != request.get("manifest_digest"):
                        fail("invalid_pending", "Queued package content changed")
                    preflight_install(store, job / "package")
                    validated = validate_for_lifecycle(store, environment, cli, job / "package")
                    install(store, environment, job / "package",
                            expected_digest=validated["manifest"]["manifest_digest"])
                elif action == "update":
                    _, digest = package_files(job / "package")
                    if digest != request.get("manifest_digest"):
                        fail("invalid_pending", "Queued package content changed")
                    preflight_install(store, job / "package", namespace)
                    validated = validate_for_lifecycle(store, environment, cli, job / "package")
                    install(store, environment, job / "package", namespace,
                            expected_digest=validated["manifest"]["manifest_digest"])
                elif action == "enable":
                    record = registry(store)["plugins"].get(namespace)
                    if not record:
                        fail("not_installed", f"Provider is not installed: {namespace}")
                    validate_for_lifecycle(store, environment, cli,
                                           installed_package_root(store, namespace, record))
                    change(store, namespace, "enable", environment,
                           expected_digest=record["manifest"]["manifest_digest"],
                           expected_generation=record["generation"])
                elif action == "sync":
                    data = registry(store)
                    resolve_dependencies(environment, requirements(data), True)
                else:
                    fail("invalid_pending", f"Invalid queued action: {action}")
            except PluginError as error:
                return output(False, error.code, str(error), completed=completed,
                              pending=str(job), validation=error.report)
            completed.append({"action": action, "namespace": namespace})
            shutil.rmtree(job)
    return output(True, message="Applied pending plugin actions", completed=completed)


def run_cli(cli: Path, env: dict[str, str], args: list[str], timeout: int = 60) -> tuple[int, str, str]:
    try:
        result = subprocess.run([str(cli), *args], env=env, capture_output=True,
                                text=True, encoding="utf-8", errors="replace", timeout=timeout)
    except subprocess.TimeoutExpired as error:
        fail("host_timeout", f"CLI command timed out: {' '.join(args)}: {error}")
    stdout, stderr = result.stdout[-32_000:], result.stderr[-32_000:]
    if result.returncode != 0 and not stdout and not stderr:
        stderr = f"CLI exited with code {result.returncode}: {json.dumps(args, ensure_ascii=False)}"
    return result.returncode, stdout, stderr


def validation_stage(stages: list[dict], name: str, passed: bool, detail: str = "") -> None:
    stages.append({"name": name, "status": "passed" if passed else "failed", "detail": detail})


def host_catalog(cli: Path, env: dict[str, str], session_name: str) -> dict:
    code, stdout, stderr = run_cli(cli, env, ["plugins", "list", "--session", session_name,
                                               "--format", "json"])
    if code:
        fail("host_discovery_failed", stderr or stdout)
    try:
        return json.loads(stdout)["catalog"]
    except (ValueError, KeyError, TypeError) as error:
        fail("host_discovery_failed", f"Invalid host catalog: {error}")


def wait_host_state(cli: Path, env: dict[str, str], session_name: str,
                    namespace: str, expected: bool | None) -> tuple[bool, dict]:
    catalog = {}
    for _ in range(20):
        catalog = host_catalog(cli, env, session_name)
        item = next((item for item in catalog.get("plugins", [])
                     if item.get("namespace") == namespace), None)
        if (expected is None and item is None) or (item is not None
                                                    and item.get("enabled") is expected):
            return True, catalog
        time.sleep(0.25)
    return False, catalog


def png_dimensions(path: Path) -> tuple[int, int] | None:
    if not path.is_file() or path.stat().st_size < 64:
        return None
    with path.open("rb") as stream:
        header = stream.read(24)
    if header[:8] != b"\x89PNG\r\n\x1a\n" or header[12:16] != b"IHDR":
        return None
    width = int.from_bytes(header[16:20], "big")
    height = int.from_bytes(header[20:24], "big")
    if width < 1 or height < 1 or width > 32768 or height > 32768:
        return None
    return width, height


def _validate(store: Path, environment: Path, cli: Path, source: Path,
              static_only: bool, stages: list[dict], temporary_root: Path | None) -> dict:
    files, digest = package_files(source)
    manifest = normalized_manifest(files, digest)
    stages.append({"name": "package", "status": "passed"})
    if static_only:
        return output(True, code="static_only", message="Static package validation passed",
                      manifest=manifest, stages=stages)
    data = registry(store)
    replacing = manifest["namespace"] if manifest["namespace"] in data["plugins"] else ""
    dependencies = resolve_dependencies(environment, requirements(data, manifest, replacing), True)
    stages.append({"name": "dependencies", "status": "passed"})
    validation_started = time.monotonic()
    if not cli.is_file():
        fail("missing_cli", f"Validation CLI is unavailable: {cli}")
    contribution_results: list[dict] = []
    assert temporary_root is not None
    with contextlib.nullcontext(temporary_root) as temporary:
        test_store = temporary_root / "plugins"
        sessions = temporary_root / "sessions"
        sessions.mkdir()
        env = dict(os.environ)
        env["NEURUS_PLUGIN_ROOT"] = str(test_store)
        env["NEURUS_SESSIONS_DIR"] = str(sessions)
        env["NEURUS_TERMINAL_ID"] = f"plugin-validation-{os.getpid()}"
        session_name = f"plugin-validate-{os.getpid()}"
        opened = False
        host_pid = 0
        saved_graph: tuple[int, int] | None = None
        saved_project = temporary_root / "portable.neurus.json"
        try:
            installed = install(test_store, environment, source, provision=False)
            validation_stage(stages, "install", installed["ok"])
            code, stdout, stderr = run_cli(cli, env, ["open", "--name", session_name,
                                                        "--no-bind", "--format", "json"], 90)
            opened = code == 0
            if opened:
                try:
                    host_pid = int(json.loads(stdout)["session"]["pid"])
                except (ValueError, KeyError, TypeError):
                    host_pid = 0
            validation_stage(stages, "host_start", opened, stderr or stdout)
            if not opened:
                return output(False, "host_start_failed", "Dedicated validation host did not start",
                              manifest=manifest, stages=stages, dependencies=dependencies,
                              artifacts_path=str(temporary_root))
            code, stdout, stderr = run_cli(cli, env, ["project", "new", "--session",
                                                        session_name, "--force", "--format", "json"], 60)
            validation_stage(stages, "project", code == 0, stderr or stdout)
            if code:
                return output(False, "host_project_failed", "Dedicated host could not create a project",
                              manifest=manifest, stages=stages, dependencies=dependencies,
                              artifacts_path=str(temporary_root))
            discovered, catalog = wait_host_state(cli, env, session_name, manifest["namespace"], True)
            plugin_item = next((item for item in catalog.get("plugins", [])
                                if item.get("namespace") == manifest["namespace"]), {})
            expected_ids = {(item["kind"], item["id"]) for item in manifest["contributions"]}
            found_ids = {(item.get("kind"), item.get("id"))
                         for item in plugin_item.get("contributions", [])}
            validation_stage(stages, "discovery", discovered and found_ids == expected_ids,
                             json.dumps(plugin_item))

            # Cases use the same fixed plugin CLI and ScriptEngine path as users.
            covered: set[tuple[str, str]] = set()
            for case in manifest["validation_cases"]:
                if time.monotonic() - validation_started > 3 * 60 * 60:
                    fail("validation_timeout", "Validation exceeded its three-hour execution limit")
                identity = (case["kind"], case["id"])
                target = ("script:" if case["kind"] == "script" else "") + case["id"]
                code, stdout, stderr = run_cli(cli, env,
                                               ["plugin", manifest["namespace"], target,
                                                "--session", session_name, "--format", "json", "--",
                                                *case["argv"]], 330)
                expected_success = case["expected_status"] == "success"
                passed = (code == 0) == expected_success
                if passed and case["has_expected_result"] and code == 0:
                    try:
                        response = json.loads(stdout)
                        passed = response["plugin"]["result"] == case["expected_result"]
                    except (ValueError, KeyError, TypeError):
                        passed = False
                invocation_passed = passed
                if invocation_passed:
                    covered.add(identity)
                if passed and case["covers"]:
                    status_code, status_out, status_err = run_cli(
                        cli, env, ["render", "graph", "status", "--session", session_name,
                                   "--format", "json"])
                    try:
                        graph = json.loads(status_out)["graph"] if status_code == 0 else {}
                        passed = (graph.get("node_count") == case["expected_graph_nodes"]
                                  and graph.get("edge_count") == case["expected_graph_edges"]
                                  and not graph.get("diagnostics"))
                    except (ValueError, KeyError, TypeError):
                        passed = False
                    if passed:
                        undo_code, _, _ = run_cli(cli, env, ["history", "undo", "--session",
                                                             session_name, "--format", "json"])
                        redo_code, _, _ = run_cli(cli, env, ["history", "redo", "--session",
                                                             session_name, "--format", "json"])
                        status_code, status_out, _ = run_cli(
                            cli, env, ["render", "graph", "status", "--session", session_name,
                                       "--format", "json"])
                        try:
                            redone = json.loads(status_out)["graph"] if status_code == 0 else {}
                            passed = (undo_code == 0 and redo_code == 0
                                      and redone.get("node_count") == case["expected_graph_nodes"]
                                      and redone.get("edge_count") == case["expected_graph_edges"])
                        except (ValueError, KeyError, TypeError):
                            passed = False
                    if passed:
                        save_code, save_out, save_err = run_cli(
                            cli, env, ["project", "save", "--session", session_name,
                                       "--path", str(saved_project), "--format", "json"])
                        passed = save_code == 0 and saved_project.is_file()
                        if passed:
                            saved_graph = (case["expected_graph_nodes"],
                                           case["expected_graph_edges"])
                            validation_stage(stages, "template_history_save", True, save_err or save_out)
                            image = temporary_root / "template-capture.png"
                            for capture_attempt in range(20):
                                capture_code, capture_out, capture_err = run_cli(
                                    cli, env, ["snapshot", "capture", "--session", session_name,
                                               "--path", str(image), "--format", "json"], 15)
                                if capture_code == 0 or "no frame" not in (capture_out + capture_err).lower():
                                    break
                                time.sleep(0.5)
                            if capture_code == 0:
                                try:
                                    returned = Path(json.loads(capture_out)["snapshot"]["path"]).resolve()
                                    if not returned.is_relative_to(temporary_root.resolve()):
                                        fail("invalid_capture_path", "Host snapshot escaped validation directory")
                                    image = returned
                                except (ValueError, KeyError, TypeError) as error:
                                    fail("invalid_capture_path", f"Host returned invalid snapshot path: {error}")
                            dimensions = png_dimensions(image)
                            if capture_code != 0:
                                stages.append({"name": "render_capture", "status": "untested",
                                               "detail": capture_err or capture_out})
                            else:
                                validation_stage(stages, "render_capture", dimensions is not None,
                                                 (capture_err or capture_out) +
                                                 (f" PNG {dimensions[0]}x{dimensions[1]}"
                                                  if dimensions else ""))
                            passed = capture_code == 0 and dimensions is not None
                    else:
                        validation_stage(stages, "template_history_save", False,
                                         status_err or status_out)
                contribution_results.append({"kind": identity[0], "id": identity[1],
                                             "status": "passed" if invocation_passed else "failed",
                                             "detail": stderr or stdout})
                if passed:
                    covered.update(tuple(item.split(":", 1)) for item in case["covers"])
            validation_stage(stages, "invocations",
                             all(item["status"] != "failed" for item in contribution_results))

            tests = manifest["tests"]
            if tests and tests.get("mode", "host") == "unit":
                # Unit mode runs in a child process using this exact shared interpreter.
                root = test_store / manifest["namespace"] / "versions" / manifest["version"] / digest
                suite = root / tests.get("path", "tests")
                command = [sys.executable, "-m", "unittest", "discover", "-s", str(suite),
                           "-p", tests.get("pattern", "test_*.py")]
                result = subprocess.run(command, cwd=root, env=env, capture_output=True,
                                        text=True, encoding="utf-8", errors="replace", timeout=300)
                validation_stage(stages, "unit_tests", result.returncode == 0
                                 and "Ran 0 tests" not in result.stderr,
                                 (result.stdout + result.stderr)[-32_000:])
            elif tests:
                code, stdout, stderr = run_cli(cli, env,
                                               ["plugin", manifest["namespace"], "test", "--session",
                                                session_name, "--format", "json"], 330)
                validation_stage(stages, "host_tests", code == 0, stderr or stdout)

            change(test_store, manifest["namespace"], "disable")
            disabled, catalog = wait_host_state(cli, env, session_name,
                                                manifest["namespace"], False)
            probe = next((item for item in manifest["contributions"]
                          if item["kind"] == "command" and any(
                              case["kind"] == "command" and case["id"] == item["id"]
                              and case["expected_status"] == "success"
                              for case in manifest["validation_cases"])
                          and ("command", item["id"]) in covered), None)
            if probe:
                code, stdout, stderr = run_cli(cli, env,
                                               ["plugin", manifest["namespace"], probe["id"],
                                                "--session", session_name, "--format", "json", "--"], 30)
                validation_stage(stages, "disable", disabled and code != 0, stderr or stdout)
            else:
                validation_stage(stages, "disable", disabled, json.dumps(catalog))
            change(test_store, manifest["namespace"], "enable")
            enabled, catalog = wait_host_state(cli, env, session_name,
                                               manifest["namespace"], True)
            if probe:
                case = next(case for case in manifest["validation_cases"]
                            if case["kind"] == "command" and case["id"] == probe["id"]
                            and case["expected_status"] == "success")
                command_args = ["plugin", manifest["namespace"], probe["id"],
                                "--session", session_name, "--format", "json", "--",
                                *case["argv"]]
                code, stdout, stderr = run_cli(cli, env, command_args, 330)
                validation_stage(stages, "reenable", enabled and (code == 0) ==
                                 (case["expected_status"] == "success"),
                                 json.dumps({"catalog": next((item for item in catalog.get("plugins", [])
                                                               if item.get("namespace") == manifest["namespace"]), None),
                                             "exit_code": code, "args": command_args,
                                             "stderr": stderr, "stdout": stdout}))
            else:
                validation_stage(stages, "reenable", enabled, json.dumps(catalog))
            change(test_store, manifest["namespace"], "uninstall")
            removed, catalog = wait_host_state(cli, env, session_name,
                                               manifest["namespace"], None)
            if probe:
                code, stdout, stderr = run_cli(cli, env,
                                               ["plugin", manifest["namespace"], probe["id"],
                                                "--session", session_name, "--format", "json", "--"], 30)
                validation_stage(stages, "uninstall", removed and code != 0, stderr or stdout)
            else:
                validation_stage(stages, "uninstall", removed, json.dumps(catalog))
            if saved_graph:
                open_code, open_out, open_err = run_cli(
                    cli, env, ["project", "open", "--session", session_name, "--path",
                               str(saved_project), "--force", "--format", "json"])
                status_code, status_out, status_err = run_cli(
                    cli, env, ["render", "graph", "status", "--session", session_name,
                               "--format", "json"])
                try:
                    graph = json.loads(status_out)["graph"] if status_code == 0 else {}
                    passed = (open_code == 0 and graph.get("node_count") == saved_graph[0]
                              and graph.get("edge_count") == saved_graph[1])
                except (ValueError, KeyError, TypeError):
                    passed = False
                validation_stage(stages, "reopen_without_plugin", passed,
                                 open_err or status_err or status_out)
        finally:
            if opened:
                code, stdout, stderr = run_cli(cli, env, ["close", "--session", session_name,
                                                            "--force", "--format", "json"], 30)
                validation_stage(stages, "host_close", code == 0, stderr or stdout)
                if host_pid:
                    for _ in range(120):
                        if not alive(host_pid):
                            break
                        time.sleep(0.25)
                    else:
                        validation_stage(stages, "host_exit", False,
                                         f"Dedicated host PID {host_pid} did not exit")
                if saved_graph and code == 0:
                    restart_name = session_name + "-reopen"
                    opened_code, opened_out, opened_err = run_cli(
                        cli, env, ["open", str(saved_project), "--name", restart_name,
                                   "--no-bind", "--format", "json"], 90)
                    restart_pid = 0
                    if opened_code == 0:
                        try:
                            restart_pid = int(json.loads(opened_out)["session"]["pid"])
                        except (ValueError, KeyError, TypeError):
                            pass
                    try:
                        if opened_code == 0:
                            status_code, status_out, status_err = run_cli(
                                cli, env, ["render", "graph", "status", "--session",
                                           restart_name, "--format", "json"])
                            try:
                                graph = json.loads(status_out)["graph"] if status_code == 0 else {}
                            except (ValueError, KeyError, TypeError):
                                graph = {}
                            passed = (graph.get("node_count") == saved_graph[0]
                                      and graph.get("edge_count") == saved_graph[1])
                            validation_stage(stages, "restart_without_plugin", passed,
                                             status_err or status_out)
                        else:
                            validation_stage(stages, "restart_without_plugin", False,
                                             opened_err or opened_out)
                    finally:
                        if opened_code == 0:
                            run_cli(cli, env, ["close", "--session", restart_name,
                                               "--force", "--format", "json"], 30)
                            if restart_pid:
                                for _ in range(120):
                                    if not alive(restart_pid):
                                        break
                                    time.sleep(0.25)
                                else:
                                    validation_stage(stages, "restart_exit", False,
                                                     f"Dedicated restart PID {restart_pid} did not exit")
            for log in sessions.glob("*.log"):
                try:
                    contents = log.read_text(encoding="utf-8", errors="replace")
                except OSError as error:
                    validation_stage(stages, "validation_log", False, str(error))
                    continue
                validation_stage(stages, "validation_log", "VUID-" not in contents,
                                 f"{log.name}: " + ("VUID validation error" if "VUID-" in contents
                                                    else "no VUID diagnostics"))
    for item in manifest["contributions"]:
        identity = (item["kind"], item["id"])
        if not any(result["kind"] == identity[0] and result["id"] == identity[1]
                   for result in contribution_results):
            contribution_results.append({"kind": identity[0], "id": identity[1],
                                         "status": "passed" if identity in covered else "untested",
                                         "detail": "Covered by host fixture" if identity in covered
                                         else "No passed invocation case"})
    failed = any(item["status"] == "failed" for item in stages + contribution_results)
    untested = any(item["status"] == "untested" for item in stages + contribution_results)
    complete = not failed and not untested
    if complete:
        for cleanup_attempt in range(120):
            try:
                if temporary_root.exists():
                    shutil.rmtree(temporary_root)
                validation_stage(stages, "cleanup", True)
                break
            except OSError as error:
                busy = (getattr(error, "winerror", None) in (5, 32)
                        or isinstance(error, (PermissionError, NotADirectoryError)))
                if not busy or cleanup_attempt == 119:
                    validation_stage(stages, "cleanup", False, str(error))
                    complete = False
                    break
                time.sleep(0.25)
    return output(complete, "ok" if complete else "incomplete_validation" if untested and not failed
                  else "validation_failed", "Full validation passed" if complete else
                  "Validation failed or has untested contributions", manifest=manifest,
                  dependencies=dependencies, stages=stages, contributions=contribution_results,
                  artifacts_path="" if complete else str(temporary_root))


def validate(store: Path, environment: Path, cli: Path, source: Path, static_only: bool) -> dict:
    stages: list[dict] = []
    if static_only:
        return _validate(store, environment, cli, source, True, stages, None)
    temporary_root = Path(tempfile.mkdtemp(prefix="neurus-plugin-validate-"))
    try:
        return _validate(store, environment, cli, source, False, stages, temporary_root)
    except PluginError as error:
        validation_stage(stages, error.code, False, str(error))
        return output(False, error.code, str(error), stages=stages,
                      artifacts_path=str(temporary_root))
    except (OSError, ValueError, SystemError, subprocess.TimeoutExpired) as error:
        validation_stage(stages, "validation_error", False, str(error))
        return output(False, "validation_error", str(error), stages=stages,
                      artifacts_path=str(temporary_root))


def validate_for_lifecycle(store: Path, environment: Path, cli: Path, source: Path) -> dict:
    report = validate(store, environment, cli, source, False)
    if not report["ok"]:
        raise PluginError(report["code"], report["message"], report)
    return report


def main() -> dict:
    parser = argparse.ArgumentParser()
    parser.add_argument("--store", type=Path, required=True)
    parser.add_argument("--environment", type=Path, required=True)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--static-only", action="store_true")
    parser.add_argument("--full", action="store_true")
    parser.add_argument("action", choices=("snapshot", "install", "update", "enable", "disable",
                                           "uninstall", "sync", "validate", "schedule", "apply-pending"))
    parser.add_argument("items", nargs="*")
    args = parser.parse_args()
    store = args.store.resolve()
    environment = args.environment.resolve()
    if args.action == "snapshot":
        return snapshot(store)
    if args.action == "install" and len(args.items) == 1:
        preflight_install(store, Path(args.items[0]))
        validated = validate_for_lifecycle(store, environment, args.cli.resolve(), Path(args.items[0]))
        return install(store, environment, Path(args.items[0]),
                       expected_digest=validated["manifest"]["manifest_digest"])
    if args.action == "update" and len(args.items) == 2:
        preflight_install(store, Path(args.items[1]), args.items[0])
        validated = validate_for_lifecycle(store, environment, args.cli.resolve(), Path(args.items[1]))
        return install(store, environment, Path(args.items[1]), args.items[0],
                       expected_digest=validated["manifest"]["manifest_digest"])
    if args.action in ("enable", "disable", "uninstall") and len(args.items) == 1:
        if args.action == "enable":
            record = registry(store)["plugins"].get(args.items[0])
            if not record:
                fail("not_installed", f"Provider is not installed: {args.items[0]}")
            validate_for_lifecycle(store, environment, args.cli.resolve(),
                                   installed_package_root(store, args.items[0], record))
            return change(store, args.items[0], args.action, environment,
                          expected_digest=record["manifest"]["manifest_digest"],
                          expected_generation=record["generation"])
        return change(store, args.items[0], args.action,
                      None)
    if args.action == "sync" and not args.items:
        data = registry(store)
        result = resolve_dependencies(environment, requirements(data), True)
        return output(True, message="Shared dependencies synchronized", dependencies=result)
    if args.action == "schedule" and len(args.items) == 3:
        return schedule(store, args.items[0], args.items[1], args.items[2])
    if args.action == "apply-pending" and not args.items:
        return apply_pending(store, environment, args.cli.resolve())
    if args.action == "validate" and len(args.items) == 1 and not (args.static_only and args.full):
        return validate(store, environment, args.cli.resolve(), Path(args.items[0]), args.static_only)
    fail("invalid_arguments", "Invalid plugin helper arguments")


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    try:
        response = main()
    except PluginError as error:
        response = output(False, error.code, str(error), validation=error.report)
    except (OSError, ValueError, SystemError, subprocess.TimeoutExpired) as error:
        response = output(False, "io_error", str(error))
    print(json.dumps(response, ensure_ascii=False))
