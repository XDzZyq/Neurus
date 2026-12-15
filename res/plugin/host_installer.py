"""Host-owned, stdlib-only plugin package and registry helper.

This helper parses third-party TOML as data. It never imports package code or
runs a package build backend. Every public operation emits one bounded JSON
object to stdout; diagnostics and subprocess output stay in the JSON result.
"""

from __future__ import annotations

import argparse
import ast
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
MAX_UID = 2**31 - 1
IDENTIFIER = re.compile(r"^[a-z][a-z0-9_]*$")
EXPORT_IDENTIFIER = re.compile(r"^[A-Za-z][A-Za-z0-9_]*$")
REGISTERED_TYPES = frozenset(json.loads(
    Path(__file__).with_name("resource_types.json").read_text(encoding="utf-8")))
PROVIDER_IDENTIFIER = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
MODULE_ENTRY = re.compile(r"^[a-zA-Z_]\w*(?:\.[a-zA-Z_]\w*)*:[a-zA-Z_]\w*$")
VERSION = re.compile(r"[0-9]+(?:\.[0-9]+)*")
MAX_VERSION_COMPONENT = 2**31 - 1
WINDOWS_DEVICES = {"con", "prn", "aux", "nul"} | {f"com{i}" for i in range(1, 10)} | \
                  {f"lpt{i}" for i in range(1, 10)}


def bounded_version_parts(version: str) -> tuple[int, ...] | None:
    if not VERSION.fullmatch(version):
        return None
    parts = []
    for component in version.split("."):
        digits = component.lstrip("0") or "0"
        if (len(digits) > 10 or len(digits) == 10
                and digits > str(MAX_VERSION_COMPONENT)):
            return None
        parts.append(int(digits))
    return tuple(parts)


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


def index_libraries(plugin: dict, contents: dict[str, bytes], provider: str) -> tuple[list[dict], list[dict], list[dict]]:
    entries = plugin.get("libraries", [])
    if not isinstance(entries, list):
        fail("invalid_manifest", "libraries must be an array of tables")
    libraries: list[dict] = []
    exports: list[dict] = []
    references: list[dict] = []
    seen_sources: set[str] = set()
    seen_ids: dict[str, str] = {}
    for entry in entries:
        if not isinstance(entry, dict) or not isinstance(entry.get("source"), str):
            fail("invalid_manifest", "Library source must be a package-relative project path")
        source = entry["source"]
        safe_relative(source)
        if not source.endswith(".neurus.json"):
            fail("invalid_manifest", f"Library source must be a .neurus.json document: {source}")
        if source.casefold() in seen_sources:
            fail("invalid_manifest", f"Duplicate library source: {source}")
        seen_sources.add(source.casefold())
        if source not in contents:
            fail("missing_asset", f"Missing library document: {source}")
        try:
            document = json.loads(contents[source])
        except (UnicodeError, json.JSONDecodeError) as error:
            fail("invalid_library", f"Invalid library document {source}: {error}")
        if not isinstance(document, dict) or not isinstance(document.get("project"), dict):
            fail("invalid_library", f"Library is not a project document: {source}")
        project = document["project"]
        resources = project.get("m_resources")
        if not isinstance(resources, dict) or not isinstance(resources.get("resources_"), list):
            fail("invalid_library", f"Missing resource records in {source}")
        records: dict[int, tuple[str, bool]] = {}
        for record in resources["resources_"]:
            if (not isinstance(record, dict) or type(record.get("key")) is not int
                    or not 0 < record["key"] < MAX_UID or not isinstance(record.get("type"), str)
                    or not record["type"] or record["key"] in records):
                fail("invalid_library", f"Invalid resource metadata in {source}")
            if record["type"] not in REGISTERED_TYPES:
                fail("invalid_library", f"Unknown resource type {record['type']} in {source}")
            if ("data" in record) == ("external" in record) or len(record) != 3:
                fail("invalid_library", f"Resource UID {record['key']} in {source} needs exactly one data or external field")
            if "data" in record:
                if not isinstance(record["data"], dict):
                    fail("invalid_library", f"Invalid resource payload shape for UID {record['key']} in {source}")
            else:
                external = record["external"]
                if (not isinstance(external, str) or external.count(":") != 1
                        or not PROVIDER_IDENTIFIER.fullmatch(external.split(":", 1)[0])
                        or not EXPORT_IDENTIFIER.fullmatch(external.split(":", 1)[1])):
                    fail("invalid_library", f"Invalid external ID {external!r} for UID {record['key']} in {source}")
                references.append({"id": external, "type": record["type"], "source": source})
            records[record["key"]] = record["type"], "external" in record
        next_uid = resources.get("next_uid")
        if (type(next_uid) is not int or not max(records, default=0) < next_uid <= MAX_UID):
            fail("invalid_library", f"Invalid resource pool next_uid in {source}")
        component = project.get("proj_exports", {"exports": []})
        if not isinstance(component, dict) or not isinstance(component.get("exports"), list):
            fail("invalid_library", f"Invalid exports in {source}")
        for item in component.get("exports", []):
            if not isinstance(item, dict) or set(item) != {"id", "uid", "type"}:
                fail("invalid_library", f"Invalid export in {source}")
            identifier, uid, resource_type = item.get("id"), item.get("uid"), item.get("type")
            if not isinstance(identifier, str) or not EXPORT_IDENTIFIER.fullmatch(identifier):
                fail("invalid_library", f"Invalid export ID in {source}: {identifier!r}")
            if (type(uid) is not int or not 0 < uid < MAX_UID
                    or not isinstance(resource_type, str)):
                fail("invalid_library", f"Invalid export {identifier} in {source}")
            if resource_type not in REGISTERED_TYPES:
                fail("invalid_library", f"Export {identifier} has unregistered type {resource_type} in {source}")
            if uid not in records or records[uid][0] != resource_type:
                fail("invalid_library", f"Export {identifier} has missing target or wrong type in {source}")
            if records[uid][1]:
                fail("invalid_library", f"Export {identifier} must target a local resource in {source}")
            previous = seen_ids.get(identifier.casefold())
            if previous is not None:
                fail("duplicate_export", f"Export {identifier} in {source} conflicts with {previous}")
            seen_ids[identifier.casefold()] = source
            exports.append({"id": f"{provider}:{identifier}", "uid": uid,
                            "type": resource_type, "source": source})
        libraries.append({"source": source})
    return libraries, exports, references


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


def python_provider_imports(contents: dict[str, bytes], python_root: str,
                            namespace: str = "", host_tests: bool = False) -> list[dict]:
    imports = []
    for path, body in contents.items():
        if not path.endswith(".py") or not path.startswith(python_root + "/"):
            continue
        try:
            tree = ast.parse(body.decode("utf-8"), filename=path)
        except (UnicodeError, SyntaxError) as error:
            fail("invalid_manifest", f"Cannot inspect Python imports in {path}: {error}")
        for node in ast.walk(tree):
            modules = []
            if isinstance(node, ast.Import):
                modules = [alias.name for alias in node.names]
            elif isinstance(node, ast.ImportFrom) and node.level == 0:
                modules = [node.module or ""]
                if node.module == "neurus_plugins":
                    modules.extend("neurus_plugins." + alias.name for alias in node.names)
            elif isinstance(node, ast.ImportFrom) and node.level:
                relative = PurePosixPath(path).relative_to(python_root)
                # Host tests execute below neurus_plugins.<provider>.__tests__.
                # Unit tests and ordinary package modules have no __tests__ level.
                package_depth = len(relative.parts) - 1
                if node.level > package_depth + 1 + int(host_tests):
                    if node.module:
                        providers = [node.module.split(".")[0]]
                    else:
                        providers = [alias.name for alias in node.names]
                    imports.extend({"provider": provider, "source": path}
                                   for provider in providers if provider != "*")
            for module in modules:
                parts = module.split(".")
                if len(parts) > 1 and parts[0] == "neurus_plugins":
                    imports.append({"provider": parts[1], "source": path})
    return imports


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
    if not isinstance(version, str) or bounded_version_parts(version) is None:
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
    for obsolete in ("passes", "render-graphs"):
        if obsolete in plugin:
            fail("invalid_manifest", f"{obsolete} declarations are unsupported; export resources from libraries")
    provider_dependencies = plugin.get("dependencies", {})
    if not isinstance(provider_dependencies, dict):
        fail("invalid_manifest", "Provider dependencies must be a table")
    for provider, constraint in provider_dependencies.items():
        if (not PROVIDER_IDENTIFIER.fullmatch(provider) or provider.casefold() == namespace.casefold()
                or not isinstance(constraint, str) or not constraint.strip()):
            fail("invalid_manifest", f"Invalid provider dependency: {provider}")
        parse_provider_range(constraint)
    if len({name.casefold() for name in provider_dependencies}) != len(provider_dependencies):
        fail("invalid_manifest", "Ambiguous provider dependency names")
    libraries, exports, external_references = index_libraries(plugin, contents, namespace)
    declared_tests = plugin.get("tests", {})
    if not isinstance(declared_tests, dict):
        fail("invalid_manifest", "tests must be a table")
    test_root = declared_tests.get("path", "tests")
    if not isinstance(test_root, str):
        fail("invalid_manifest", "tests.path must be relative")
    safe_relative(test_root)
    python_imports = python_provider_imports(contents, python_root, namespace)
    if declared_tests and test_root != python_root:
        python_imports.extend(python_provider_imports(
            contents, test_root, namespace, declared_tests.get("mode", "host") == "host"))
    for item in external_references:
        provider = item["id"].split(":", 1)[0]
        if provider != namespace and provider not in provider_dependencies:
            fail("undeclared_provider", f"{namespace} uses {item['id']} in {item['source']} without declaring {provider}")
    for item in python_imports:
        provider = item["provider"]
        if provider != namespace and provider not in provider_dependencies:
            fail("undeclared_provider", f"{namespace} imports {provider} in {item['source']} without declaring it")
    contributions = []
    for table_name, kind in (("scripts", "script"), ("commands", "command")):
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
            callable_entry = entry.get("entry")
            if not isinstance(callable_entry, str) or not MODULE_ENTRY.fullmatch(callable_entry):
                fail("invalid_manifest", f"Invalid callable entry for {identifier}")
            module = callable_entry.split(":", 1)[0].replace(".", "/")
            if (f"{python_root}/{module}.py" not in contents
                    and f"{python_root}/{module}/__init__.py" not in contents):
                fail("missing_asset", f"Missing callable module for {identifier}")
            normalized["entry"] = callable_entry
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
        for obsolete in ("covers", "expected-graph-nodes", "expected-graph-edges"):
            if obsolete in case:
                fail("invalid_manifest", f"{obsolete} validation is unsupported; use library exports")
        normalized_cases.append({"kind": identity[0], "id": identity[1],
                                  "argv": argv, "expected_status": status,
                                  "expected_result": case.get("expected-result"),
                                  "has_expected_result": "expected-result" in case})
    if "config.jsonc" in contents:
        try:
            jsonc(contents["config.jsonc"].decode("utf-8"))
        except UnicodeError as error:
            fail("invalid_config", str(error))
    return {"schema_version": 1, "api_version": 1, "name": name,
            "namespace": namespace, "version": version, "display_name": display_name,
            "python_root": python_root, "requires_python": requires_python,
            "dependencies": normalized_dependencies, "provider_dependencies": provider_dependencies,
            "external_references": external_references, "python_provider_imports": python_imports,
            "contributions": contributions,
            "libraries": libraries, "exports": exports,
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


def parse_provider_range(text: str) -> list[tuple[str, tuple[int, ...]]]:
    clauses = []
    for raw in text.split(","):
        match = re.fullmatch(r"\s*(>=|<=|==|!=|>|<|~=)\s*([0-9]+(?:\.[0-9]+)*)\s*", raw)
        if not match:
            fail("invalid_manifest", f"Unsupported provider version constraint: {text}")
        parts = bounded_version_parts(match[2])
        if parts is None:
            fail("invalid_manifest", f"Provider version component is out of range: {text}")
        clauses.append((match[1], parts))
    return clauses


def provider_version_matches(version: str, constraint: str) -> bool:
    actual = bounded_version_parts(version)
    if actual is None:
        return False
    for operator, expected in parse_provider_range(constraint):
        left, right = (actual + (0,) * max(0, len(expected) - len(actual)),
                       expected + (0,) * max(0, len(actual) - len(expected)))
        if operator == "~=":
            prefix = expected[:-1] if len(expected) > 1 else expected[:1]
            matches = left >= right and actual[:len(prefix)] == prefix
        else:
            matches = {">=": left >= right, "<=": left <= right, "==": left == right,
                       "!=": left != right, ">": left > right, "<": left < right}[operator]
        if not matches:
            return False
    return True


def proposed_providers(data: dict, candidate: dict | None = None,
                       action: str = "install", namespace: str = "",
                       allow_missing: bool = False) -> tuple[dict, list[str]]:
    proposed = {name: record["manifest"] for name, record in data["plugins"].items()
                if record["enabled"]}
    if action in ("disable", "uninstall"):
        proposed.pop(namespace, None)
    elif candidate is not None and (action != "update" or namespace in proposed):
        proposed[candidate["namespace"]] = candidate
    elif action == "enable":
        proposed[namespace] = data["plugins"][namespace]["manifest"]
    elif candidate is not None and action == "validate":
        proposed[candidate["namespace"]] = candidate
    visiting: set[str] = set()
    order: list[str] = []

    def visit(provider: str, chain: list[str]) -> None:
        if provider in visiting:
            fail("provider_cycle", "Provider dependency cycle: " + " -> ".join([*chain, provider]))
        if provider in order:
            return
        visiting.add(provider)
        manifest = proposed[provider]
        for reference in manifest.get("external_references", []):
            owner = reference["id"].split(":", 1)[0]
            requester = " -> ".join([*chain, provider, reference["id"]])
            if owner not in proposed:
                if allow_missing:
                    continue
                fail("missing_provider", f"{requester} in {reference['source']}: provider not enabled")
            if not any(item["id"] == reference["id"] and item["type"] == reference["type"]
                       for item in proposed[owner].get("exports", [])):
                fail("missing_export", f"{requester} in {reference['source']}: missing export or wrong type")
        for dependency, constraint in manifest.get("provider_dependencies", {}).items():
            path = " -> ".join([*chain, provider, dependency])
            if dependency not in proposed:
                if allow_missing:
                    continue
                fail("missing_provider", f"Required provider {dependency} is not enabled: {path} ({constraint})")
            visit(dependency, [*chain, provider])
        visiting.remove(provider)
        order.append(provider)

    for provider in sorted(proposed):
        visit(provider, [])

    # The graph is now checked for missing providers and cycles. Propagate one
    # deterministic representative chain per node without enumerating every
    # possible path through shared dependencies.
    chains: dict[str, tuple[str, ...]] = {}
    for provider in reversed(order):
        chain = chains.setdefault(provider, (provider,))
        for dependency in sorted(proposed[provider].get("provider_dependencies", {})):
            if dependency not in proposed:
                continue  # Queued preflight may permit temporarily missing providers.
            candidate_chain = (*chain, dependency)
            previous = chains.get(dependency)
            if (previous is None or len(candidate_chain) > len(previous)
                    or len(candidate_chain) == len(previous) and candidate_chain < previous):
                chains[dependency] = candidate_chain

    requesters: dict[str, list[tuple[str, str]]] = {}
    for provider in sorted(proposed):
        for dependency, constraint in sorted(proposed[provider].get("provider_dependencies", {}).items()):
            if dependency in proposed:
                requesters.setdefault(dependency, []).append((provider, constraint))
    conflicts = []
    for dependency in sorted(requesters):
        selected = proposed[dependency]["version"]
        if all(provider_version_matches(selected, constraint)
               for _, constraint in requesters[dependency]):
            continue
        details = "; ".join(
            f"{' -> '.join((*chains[provider], dependency))} requires {constraint}"
            for provider, constraint in requesters[dependency])
        conflicts.append(f"{dependency} selected {selected}: {details}")
    if conflicts:
        fail("incompatible_provider", "Incompatible provider constraints: " + " | ".join(conflicts))
    return proposed, order


def check_provider_action(data: dict, candidate: dict | None = None,
                          action: str = "install", namespace: str = "") -> tuple[dict, list[str]]:
    if action in ("disable", "uninstall"):
        dependents = sorted(name for name, record in data["plugins"].items()
                            if record["enabled"] and name != namespace
                            and namespace in record["manifest"].get("provider_dependencies", {}))
        if dependents:
            fail("provider_required", f"Cannot {action} {namespace}; required by: {', '.join(dependents)}")
    return proposed_providers(data, candidate, action, namespace)


def check_queued_providers(data: dict, store: Path, candidate: dict,
                           action: str) -> None:
    queued = {name: dict(record) for name, record in data["plugins"].items()}
    for request_path in (store / ".pending").glob("job-*/request.json"):
        request = read_json(request_path, {})
        staged = request.get("manifest")
        if request.get("action") in ("install", "update") and staged:
            queued[staged["namespace"]] = {"manifest": staged, "enabled": True}
    queued[candidate["namespace"]] = {"manifest": candidate, "enabled": True}
    proposed_providers({"plugins": queued}, allow_missing=True)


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
    check_provider_action(data, manifest, "update" if replacing else "install", replacing)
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
            "contributions": manifest["contributions"],
            "libraries": manifest.get("libraries", []), "exports": manifest.get("exports", []),
            "provider_dependencies": manifest.get("provider_dependencies", {})}


def snapshot(store: Path) -> dict:
    data = registry(store)
    _, enabled_order = proposed_providers(data)
    order = [*enabled_order, *(name for name in sorted(data["plugins"])
                               if name not in enabled_order)]
    return output(True, generation=data["generation"],
                  plugins=[descriptor(store, data["plugins"][name]) for name in order])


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


def requirements(data: dict, candidate: dict | None = None, replacing: str = "",
                 action: str = "install") -> list[str]:
    proposed, order = proposed_providers(data, candidate, action, replacing)
    return [requirement for provider in order
            for requirement in proposed[provider]["dependencies"]]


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


def installed_versions(environment: Path) -> dict[str, str]:
    """Read distribution metadata from this venv, never the helper's interpreter."""
    paths = [environment / "Lib" / "site-packages"]
    paths.extend((environment / "lib").glob("python*/site-packages"))
    paths.extend((environment / "lib64").glob("python*/site-packages"))
    versions = {}
    for distribution in importlib.metadata.distributions(path=[str(path) for path in paths]):
        name = distribution.metadata.get("Name")
        if name:
            versions[re.sub(r"[-_.]+", "-", name).lower()] = distribution.version
    return versions


def resolve_dependencies(environment: Path, requirements_list: list[str], apply: bool,
                         *, isolated: bool = False, lock_held: bool = False,
                         defer_health: bool = False) -> dict:
    if not requirements_list:
        health_path = environment.parent / ".plugin-env-health.json"
        if apply and not isolated and read_json(health_path, {}).get("healthy") is False:
            uv = shutil.which("uv")
            if not uv:
                fail("missing_uv", "uv is required to check shared Python dependencies")
            python = environment / ("Scripts/python.exe" if os.name == "nt" else "bin/python")
            if not python.is_file():
                fail("missing_environment", f"Shared Python interpreter is unavailable: {python}")
            with contextlib.nullcontext() if lock_held else directory_lock(environment.parent / ".plugin-dependency-lock"):
                checked = subprocess.run([uv, "pip", "check", "--python", str(python)],
                                         capture_output=True, text=True, encoding="utf-8",
                                         errors="replace", timeout=60)
                if checked.returncode:
                    fail("dependency_unhealthy", (checked.stderr or checked.stdout)[-4000:])
                if not defer_health:
                    write_json_atomic(health_path, {"healthy": True, "diagnostic": "", "time": time.time()})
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
    with contextlib.nullcontext() if lock_held else directory_lock(lock_root):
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
                fail("dependency_conflict", "Cannot resolve requirements " +
                     ", ".join(requirements_list) + ": " + (result.stderr or result.stdout)[-4000:])
            resolved = locked.read_text(encoding="utf-8")
            pinned = re.findall(r"^([A-Za-z0-9][A-Za-z0-9._-]*)==([^\s\\;]+)",
                                resolved, flags=re.MULTILINE)
            if not pinned:
                fail("dependency_resolution_failed", "uv returned no pinned distributions")
            versions = installed_versions(environment)
            needs_install = False
            for name, version in pinned:
                if versions.get(re.sub(r"[-_.]+", "-", name).lower()) != version:
                    needs_install = True
            if apply and needs_install:
                if not isolated:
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
                if not defer_health:
                    write_json_atomic(health_path, {"healthy": True, "diagnostic": "",
                                                     "time": time.time()})
            return {"requirements": requirements_list, "resolved": resolved.splitlines(),
                    "changed": apply and needs_install}


def install(store: Path, environment: Path, source: Path, replacing: str = "",
            provision: bool = True, expected_digest: str = "",
            expected_generation: int | None = None) -> dict:
    files, digest = package_files(source)
    if expected_digest and digest != expected_digest:
        fail("package_changed", "Package content changed after validation")
    manifest = normalized_manifest(files, digest)
    namespace = manifest["namespace"]
    if replacing and namespace != replacing:
        fail("breaking_update", "Update must retain its provider")
    with directory_lock(store / ".registry-lock"):
        data = registry(store)
        if expected_generation is not None and data["generation"] != expected_generation:
            fail("stale_plugin", f"Plugin catalog changed during validation: {namespace}")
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
            old_exports = {(item["id"], item["type"]) for item in existing["manifest"].get("exports", [])}
            new_exports = {(item["id"], item["type"]) for item in manifest["exports"]}
            if not old_exports.issubset(new_exports):
                fail("breaking_update", "Update removed or changed an exported resource")
        check_provider_action(data, manifest, "update" if replacing else "install", replacing)
        config = store / namespace / "config.jsonc"
        if config.exists():
            jsonc(config.read_text(encoding="utf-8"))
        dependencies = {"requirements": manifest["dependencies"], "resolved": [], "changed": False}
        selected = requirements(data, manifest, replacing, "update" if replacing else "install")
        with (directory_lock(environment.parent / ".plugin-dependency-lock")
              if provision and selected else contextlib.nullcontext()):
            if provision and selected:
                dependencies = resolve_dependencies(environment, selected, True,
                                                    lock_held=True, defer_health=True)
            write_package(store, manifest, files)
            if not config.exists() and "config.jsonc" in dict(files):
                config.write_bytes(dict(files)["config.jsonc"])
            data["generation"] += 1
            data["plugins"][namespace] = {"manifest": manifest, "generation": data["generation"],
                                          "enabled": True if not existing else existing["enabled"],
                                          "pending_restart": False}
            write_json_atomic(store / "registry.json", data)
            if provision and selected:
                write_json_atomic(environment.parent / ".plugin-env-health.json", {
                    "healthy": True, "diagnostic": "", "time": time.time(),
                })
    return output(True, message=f"Installed {namespace} {manifest['version']}",
                  namespace=namespace, generation=data["generation"], dependencies=dependencies)


def change(store: Path, namespace: str, action: str,
            environment: Path | None = None, expected_digest: str = "",
            expected_generation: int | None = None,
            expected_catalog_generation: int | None = None) -> dict:
    with directory_lock(store / ".registry-lock"):
        data = registry(store)
        if (expected_catalog_generation is not None
                and data["generation"] != expected_catalog_generation):
            fail("stale_plugin", f"Plugin catalog changed during validation: {namespace}")
        record = data["plugins"].get(namespace)
        if not record:
            fail("not_installed", f"Provider is not installed: {namespace}")
        if (expected_digest and record["manifest"]["manifest_digest"] != expected_digest or
                expected_generation is not None and record["generation"] != expected_generation):
            fail("stale_plugin", f"Provider changed during validation: {namespace}")
        check_provider_action(data, action=action, namespace=namespace)
        selected = (requirements(data, action="enable", replacing=namespace)
                    if action == "enable" and environment is not None else [])
        with (directory_lock(environment.parent / ".plugin-dependency-lock")
              if selected else contextlib.nullcontext()):
            dependencies = (resolve_dependencies(environment, selected, True,
                                                 lock_held=True, defer_health=True)
                            if selected else None)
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
            if dependencies:
                write_json_atomic(environment.parent / ".plugin-env-health.json", {
                    "healthy": True, "diagnostic": "", "time": time.time(),
                })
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
            old_exports = {(item["id"], item["type"]) for item in existing["manifest"].get("exports", [])}
            if not old_exports.issubset({(item["id"], item["type"]) for item in manifest["exports"]}):
                fail("breaking_update", "Update removed or changed an exported resource")
        # Queued jobs may declare a provider supplied by a later queued job.
        # Full dependency checks run again before applying any job.
        proposed_providers(data, manifest, action, namespace, allow_missing=True)
    elif action == "enable":
        data = registry(store)
        if namespace not in data["plugins"]:
            fail("not_installed", f"Provider is not installed: {namespace}")
        check_provider_action(data, action="enable", namespace=namespace)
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
        if manifest is not None:
            check_queued_providers(data, store, manifest, action)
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
                                                      "manifest": manifest,
                                                     "manifest_digest": manifest["manifest_digest"]
                                                     if manifest else ""})
            # The queued revision has no authority until it passes validation.
            # In particular, keep the installed provider active while an update
            # awaits its next-startup attempt or fails that attempt.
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


def sync_dependencies(store: Path, environment: Path) -> dict:
    with directory_lock(store / ".registry-lock"):
        data = registry(store)
        selected = requirements(data)
        with directory_lock(environment.parent / ".plugin-dependency-lock"):
            return resolve_dependencies(environment, selected, True, lock_held=True)


def apply_pending(store: Path, environment: Path, cli: Path) -> dict:
    completed = []
    pending = store / ".pending"
    if not pending.is_dir():
        return output(True, message="No pending plugin actions", completed=completed)
    with directory_lock(store / ".pending-lock"):
        jobs = sorted(pending.glob("job-*"))
        # A queued consumer may precede its provider. Apply ready providers
        # first while preserving request order among independent actions.
        ordered = []
        installed = {name for name, record in registry(store)["plugins"].items()
                     if record["enabled"]}
        while jobs:
            ready = next((job for job in jobs if not (
                set((read_json(job / "request.json", {}).get("manifest") or {})
                    .get("provider_dependencies", {})) - installed)), None)
            if ready is None:
                ready = jobs[0]  # Let preflight report the missing chain or cycle.
            jobs.remove(ready)
            ordered.append(ready)
            staged = read_json(ready / "request.json", {})
            if staged.get("action") in ("install", "update", "enable"):
                installed.add(staged.get("provider", staged.get("namespace", "")))
        for job in ordered:
            request = read_json(job / "request.json", {})
            action = request.get("action")
            namespace = request.get("namespace", "")
            try:
                if action == "install":
                    _, digest = package_files(job / "package")
                    if digest != request.get("manifest_digest"):
                        fail("invalid_pending", "Queued package content changed")
                    preflight_install(store, job / "package")
                    with directory_lock(store / ".registry-lock"):
                        expected_generation = registry(store)["generation"]
                    validated = validate_for_lifecycle(store, environment, cli, job / "package")
                    install(store, environment, job / "package",
                            expected_digest=validated["manifest"]["manifest_digest"],
                            expected_generation=expected_generation)
                elif action == "update":
                    _, digest = package_files(job / "package")
                    if digest != request.get("manifest_digest"):
                        fail("invalid_pending", "Queued package content changed")
                    preflight_install(store, job / "package", namespace)
                    with directory_lock(store / ".registry-lock"):
                        expected_generation = registry(store)["generation"]
                    validated = validate_for_lifecycle(store, environment, cli, job / "package")
                    install(store, environment, job / "package", namespace,
                            expected_digest=validated["manifest"]["manifest_digest"],
                            expected_generation=expected_generation)
                elif action == "enable":
                    with directory_lock(store / ".registry-lock"):
                        data = registry(store)
                        expected_generation = data["generation"]
                        record = data["plugins"].get(namespace)
                    if not record:
                        fail("not_installed", f"Provider is not installed: {namespace}")
                    validate_for_lifecycle(store, environment, cli,
                                           installed_package_root(store, namespace, record), enabling=True)
                    change(store, namespace, "enable", environment,
                            expected_digest=record["manifest"]["manifest_digest"],
                            expected_generation=record["generation"],
                            expected_catalog_generation=expected_generation)
                elif action == "sync":
                    sync_dependencies(store, environment)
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


def dependent_chains(data: dict, provider: str) -> dict[str, list[str]]:
    chains = {provider: [provider]}
    while True:
        previous = len(chains)
        for name, record in sorted(data["plugins"].items()):
            if not record["enabled"] or name in chains:
                continue
            for dependency in sorted(record["manifest"].get("provider_dependencies", {})):
                if dependency in chains:
                    chains[name] = [name, *chains[dependency]]
                    break
        if len(chains) == previous:
            break
    chains.pop(provider)
    return chains


def host_catalog(cli: Path, env: dict[str, str], session_name: str) -> dict:
    code, stdout, stderr = run_cli(cli, env, ["plugins", "list", "--session", session_name,
                                               "--format", "json"])
    if code:
        try:
            result = json.loads(stdout)
            message = result.get("message") or result.get("error", {}).get("message")
        except (ValueError, TypeError, AttributeError):
            message = None
        fail("host_discovery_failed", message or stderr or stdout)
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
        if expected is True and item is not None and item.get("diagnostic"):
            fail("host_discovery_failed", f"{namespace}: {item['diagnostic']}")
        if (expected is None and item is None) or (item is not None
                                                    and item.get("enabled") is expected):
            return True, catalog
        time.sleep(0.25)
    return False, catalog


def _validate(store: Path, environment: Path, cli: Path, source: Path,
              static_only: bool, stages: list[dict], temporary_root: Path | None,
              enabling: bool = False) -> dict:
    files, digest = package_files(source)
    manifest = normalized_manifest(files, digest)
    stages.append({"name": "package", "status": "passed"})
    data = registry(store)
    replacing = manifest["namespace"] if manifest["namespace"] in data["plugins"] else ""
    check_provider_action(data, manifest, "enable" if enabling else
                          "update" if replacing else "install", replacing)
    if static_only:
        return output(True, code="static_only", message="Static package validation passed",
                      manifest=manifest, stages=stages)
    selected = requirements(data, manifest, replacing, "enable" if enabling else
                            "validate" if replacing and not data["plugins"][replacing]["enabled"]
                            else "update" if replacing else "install")
    validation_started = time.monotonic()
    if not cli.is_file():
        fail("missing_cli", f"Validation CLI is unavailable: {cli}")
    contribution_results: list[dict] = []
    assert temporary_root is not None
    with contextlib.nullcontext(temporary_root) as temporary:
        validation_environment = temporary_root / "python-env"
        if selected:
            if not (environment / "pyvenv.cfg").is_file():
                fail("missing_environment", f"Shared Python environment is unavailable: {environment}")
            shutil.copytree(environment, validation_environment, symlinks=False)
            dependencies = resolve_dependencies(validation_environment, selected, True, isolated=True)
        else:
            dependencies = {"requirements": [], "resolved": [], "changed": False}
            if (environment / "pyvenv.cfg").is_file():
                shutil.copytree(environment, validation_environment, symlinks=False)
            elif manifest["libraries"]:
                fail("missing_environment", f"Staged library validation requires the shared Python environment: {environment}")
        stages.append({"name": "dependencies", "status": "passed"})
        test_store = temporary_root / "plugins"
        if store.is_dir():
            shutil.copytree(store, test_store, dirs_exist_ok=True,
                            ignore=shutil.ignore_patterns(".pending", ".staging",
                                                          ".registry-lock", ".pending-lock"))
        if replacing and (enabling or not data["plugins"][replacing]["enabled"]):
            staged_registry = registry(test_store)
            staged_registry["plugins"][replacing]["enabled"] = True
            write_json_atomic(test_store / "registry.json", staged_registry)
        sessions = temporary_root / "sessions"
        sessions.mkdir()
        env = dict(os.environ)
        env["NEURUS_PLUGIN_ROOT"] = str(test_store)
        if (validation_environment / "pyvenv.cfg").is_file():
            env["NEURUS_PLUGIN_VALIDATION_ENV"] = str(validation_environment.resolve())
        else:
            env.pop("NEURUS_PLUGIN_VALIDATION_ENV", None)
        env["NEURUS_SESSIONS_DIR"] = str(sessions)
        env["NEURUS_TERMINAL_ID"] = f"plugin-validation-{os.getpid()}"
        session_name = f"plugin-validate-{os.getpid()}"
        opened = False
        host_pid = 0
        try:
            installed = install(test_store, environment, source, replacing=replacing,
                                 provision=False, expected_digest=digest)
            if replacing and not data["plugins"][replacing]["enabled"]:
                staged_registry = registry(test_store)
                staged_registry["plugins"][replacing]["enabled"] = True
                write_json_atomic(test_store / "registry.json", staged_registry)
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
            if manifest["libraries"]:
                try:
                    code, stdout, stderr = run_cli(
                        cli, env, ["plugins", "validate-libraries-internal", "--session",
                                   session_name, "--format", "json"], 60)
                    if code:
                        fail("invalid_library", stderr or stdout)
                except PluginError as error:
                    validation_stage(stages, "library_metadata", False, str(error))
                    return output(False, "invalid_library", str(error), manifest=manifest,
                                  stages=stages, dependencies=dependencies,
                                  artifacts_path=str(temporary_root))
                validation_stage(stages, "library_metadata", True)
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
                contribution_results.append({"kind": identity[0], "id": identity[1],
                                             "status": "passed" if invocation_passed else "failed",
                                             "detail": stderr or stdout})
            validation_stage(stages, "invocations",
                             all(item["status"] != "failed" for item in contribution_results))

            tests = manifest["tests"]
            if tests:
                code, stdout, stderr = run_cli(cli, env,
                                               ["plugin", manifest["namespace"], "test", "--session",
                                                session_name, "--format", "json"], 330)
                validation_stage(stages, tests.get("mode", "host") + "_tests", code == 0,
                                 stderr or stdout)

            staged = registry(test_store)
            chains = dependent_chains(staged, manifest["namespace"])
            dependents = sorted(chains)
            if dependents:
                preserved = all(staged["plugins"][name]["enabled"] for name in dependents)
                for dependent in dependents:
                    ready, _ = wait_host_state(cli, env, session_name, dependent, True)
                    preserved = preserved and ready
                    dependent_manifest = staged["plugins"][dependent]["manifest"]
                    chain = " -> ".join(chains[dependent])
                    for case in dependent_manifest.get("validation_cases", []):
                        target = ("script:" if case["kind"] == "script" else "") + case["id"]
                        code, stdout, stderr = run_cli(cli, env,
                                                       ["plugin", dependent, target,
                                                        "--session", session_name, "--format", "json",
                                                        "--", *case["argv"]], 330)
                        passed = (code == 0) == (case["expected_status"] == "success")
                        if passed and case.get("has_expected_result") and code == 0:
                            try:
                                passed = json.loads(stdout)["plugin"]["result"] == case["expected_result"]
                            except (ValueError, KeyError, TypeError):
                                passed = False
                        validation_stage(stages, "dependent_invocation", passed,
                                         f"{chain} {target}: {stderr or stdout}")
                    if dependent_manifest.get("tests"):
                        code, stdout, stderr = run_cli(cli, env,
                                                       ["plugin", dependent, "test", "--session",
                                                        session_name, "--format", "json"], 330)
                        validation_stage(stages, "dependent_tests", code == 0,
                                         f"{chain} test: {stderr or stdout}")
                validation_stage(stages, "dependent_providers", preserved,
                                 "Enabled dependents retained: " + ", ".join(
                                     " -> ".join(chains[name]) for name in dependents))
                disabled, catalog = False, {}
            else:
                change(test_store, manifest["namespace"], "disable")
                disabled, catalog = wait_host_state(cli, env, session_name,
                                                    manifest["namespace"], False)
            probe = next((item for item in manifest["contributions"]
                          if item["kind"] == "command" and any(
                              case["kind"] == "command" and case["id"] == item["id"]
                              and case["expected_status"] == "success"
                              for case in manifest["validation_cases"])
                          and ("command", item["id"]) in covered), None)
            if probe and not dependents:
                code, stdout, stderr = run_cli(cli, env,
                                               ["plugin", manifest["namespace"], probe["id"],
                                                "--session", session_name, "--format", "json", "--"], 30)
                validation_stage(stages, "disable", disabled and code != 0, stderr or stdout)
            elif not dependents:
                validation_stage(stages, "disable", disabled, json.dumps(catalog))
            if not dependents:
                change(test_store, manifest["namespace"], "enable")
                enabled, catalog = wait_host_state(cli, env, session_name,
                                                   manifest["namespace"], True)
            if probe and not dependents:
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
            elif not dependents:
                validation_stage(stages, "reenable", enabled, json.dumps(catalog))
            if not dependents:
                change(test_store, manifest["namespace"], "uninstall")
                removed, catalog = wait_host_state(cli, env, session_name,
                                                   manifest["namespace"], None)
            if probe and not dependents:
                code, stdout, stderr = run_cli(cli, env,
                                               ["plugin", manifest["namespace"], probe["id"],
                                                "--session", session_name, "--format", "json", "--"], 30)
                validation_stage(stages, "uninstall", removed and code != 0, stderr or stdout)
            elif not dependents:
                validation_stage(stages, "uninstall", removed, json.dumps(catalog))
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


def validate(store: Path, environment: Path, cli: Path, source: Path, static_only: bool,
             enabling: bool = False) -> dict:
    stages: list[dict] = []
    if static_only:
        return _validate(store, environment, cli, source, True, stages, None, enabling)
    temporary_root = Path(tempfile.mkdtemp(prefix="neurus-plugin-validate-")).resolve()
    try:
        return _validate(store, environment, cli, source, False, stages, temporary_root, enabling)
    except PluginError as error:
        validation_stage(stages, error.code, False, str(error))
        return output(False, error.code, str(error), stages=stages,
                      artifacts_path=str(temporary_root))
    except (OSError, ValueError, SystemError, subprocess.TimeoutExpired) as error:
        validation_stage(stages, "validation_error", False, str(error))
        return output(False, "validation_error", str(error), stages=stages,
                      artifacts_path=str(temporary_root))


def validate_for_lifecycle(store: Path, environment: Path, cli: Path, source: Path,
                           enabling: bool = False) -> dict:
    report = validate(store, environment, cli, source, False, enabling)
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
        with directory_lock(store / ".registry-lock"):
            expected_generation = registry(store)["generation"]
        validated = validate_for_lifecycle(store, environment, args.cli.resolve(), Path(args.items[0]))
        return install(store, environment, Path(args.items[0]),
                       expected_digest=validated["manifest"]["manifest_digest"],
                       expected_generation=expected_generation)
    if args.action == "update" and len(args.items) == 2:
        preflight_install(store, Path(args.items[1]), args.items[0])
        with directory_lock(store / ".registry-lock"):
            expected_generation = registry(store)["generation"]
        validated = validate_for_lifecycle(store, environment, args.cli.resolve(), Path(args.items[1]))
        return install(store, environment, Path(args.items[1]), args.items[0],
                       expected_digest=validated["manifest"]["manifest_digest"],
                       expected_generation=expected_generation)
    if args.action in ("enable", "disable", "uninstall") and len(args.items) == 1:
        if args.action == "enable":
            with directory_lock(store / ".registry-lock"):
                data = registry(store)
                expected_generation = data["generation"]
                record = data["plugins"].get(args.items[0])
            if not record:
                fail("not_installed", f"Provider is not installed: {args.items[0]}")
            validate_for_lifecycle(store, environment, args.cli.resolve(),
                                   installed_package_root(store, args.items[0], record), enabling=True)
            return change(store, args.items[0], args.action, environment,
                           expected_digest=record["manifest"]["manifest_digest"],
                           expected_generation=record["generation"],
                           expected_catalog_generation=expected_generation)
        return change(store, args.items[0], args.action,
                      None)
    if args.action == "sync" and not args.items:
        result = sync_dependencies(store, environment)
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
