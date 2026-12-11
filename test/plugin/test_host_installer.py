"""Package validation regression cases for the host-owned installer helper."""

from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile


HELPER = Path(__file__).resolve().parents[2] / "res" / "plugin" / "host_installer.py"
GRAPH_FIXTURE = (Path(__file__).resolve().parents[1] / "fixtures" / "plugin_templates"
                 / "render_graphs" / "preview.neurus.json")
SPEC = importlib.util.spec_from_file_location("neurus_plugin_host_installer", HELPER)
assert SPEC is not None and SPEC.loader is not None
helper = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(helper)


MANIFEST = """[project]
name = "test-tools"
version = "1.0.0"
[tool.neurus.plugin]
schema-version = 1
api-version = 1
provider = "test_tools"
[[tool.neurus.plugin.commands]]
id = "run"
entry = "tools:run"
"""


class PackageTests(unittest.TestCase):
    @staticmethod
    def make_package(root: Path, manifest: str = MANIFEST) -> Path:
        package = root / "package"
        (package / "res" / "python").mkdir(parents=True)
        (package / "pyproject.toml").write_text(manifest, encoding="utf-8")
        (package / "res" / "python" / "tools.py").write_text(
            "def run(ctx, argv): return argv\n", encoding="utf-8")
        return package

    @staticmethod
    def pretend_validation(store: Path, environment: Path, cli: Path, source: Path) -> dict:
        _, digest = helper.package_files(source)
        return {"ok": True, "manifest": {"manifest_digest": digest}}

    def test_saved_project_graph_source_is_accepted(self) -> None:
        manifest = MANIFEST + """
[[tool.neurus.plugin.render-graphs]]
id = "preview"
source = "render_graphs/preview.neurus.json"
"""
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), manifest)
            source = package / "render_graphs" / "preview.neurus.json"
            source.parent.mkdir()
            source.write_bytes(GRAPH_FIXTURE.read_bytes())
            files, digest = helper.package_files(package)
            normalized = helper.normalized_manifest(files, digest)
            self.assertEqual(normalized["contributions"][-1]["source"],
                             "render_graphs/preview.neurus.json")

    def test_graph_source_requires_selected_standard_resource(self) -> None:
        manifest = MANIFEST + """
[[tool.neurus.plugin.render-graphs]]
id = "preview"
source = "render_graphs/preview.neurus.json"
"""
        original = json.loads(GRAPH_FIXTURE.read_text(encoding="utf-8"))
        wrong_type = json.loads(json.dumps(original))
        selected = wrong_type["project"]["proj_render_graph"]["uid"]
        for record in wrong_type["project"]["m_resources"]["resources_"]:
            if record["key"] == selected:
                record["type"] = "neurus::ComputeShader"
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), manifest)
            source = package / "render_graphs" / "preview.neurus.json"
            source.parent.mkdir()
            variants = {
                "legacy graph template": {"schema_version": 1, "nodes": [], "edges": []},
                "unknown selected uid": {**original, "project": {**original["project"],
                    "proj_render_graph": {"uid": 999}}},
                "selected non-graph resource": wrong_type,
                "invalid allocator": {**original, "project": {**original["project"],
                    "m_resources": {**original["project"]["m_resources"], "next_uid": 2}}},
            }
            for description, document in variants.items():
                with self.subTest(description=description):
                    source.write_text(json.dumps(document), encoding="utf-8")
                    files, digest = helper.package_files(package)
                    with self.assertRaises(helper.PluginError) as error:
                        helper.normalized_manifest(files, digest)
                    self.assertEqual(error.exception.code, "invalid_template")

    def test_pass_source_keeps_compact_schema(self) -> None:
        manifest = MANIFEST + """
[[tool.neurus.plugin.passes]]
id = "tint"
source = "passes/tint.json"
"""
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), manifest)
            source = package / "passes" / "tint.json"
            source.parent.mkdir()
            source.write_text('{"schema_version":1,"kind":"CustomComputePass"}', encoding="utf-8")
            files, digest = helper.package_files(package)
            self.assertEqual(helper.normalized_manifest(files, digest)["contributions"][-1]["kind"], "pass")

    def test_run_cli_reports_silent_failure(self) -> None:
        args = ["plugin", "Neurus", "preview", "--format", "json"]
        completed = helper.subprocess.CompletedProcess(["neurus", *args], 17, "", "")
        with patch.object(helper.subprocess, "run", return_value=completed):
            code, stdout, stderr = helper.run_cli(Path("neurus"), {}, args)
        self.assertEqual(code, 17)
        self.assertEqual(stdout, "")
        self.assertIn("code 17", stderr)
        self.assertIn('"Neurus", "preview"', stderr)

    def test_folder_and_wrapped_zip_have_same_digest(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root)
            files, folder_digest = helper.package_files(package)
            archive = root / "package.zip"
            with zipfile.ZipFile(archive, "w") as stream:
                for name, contents in files:
                    stream.writestr("wrapper/" + name, contents)
            archive_files, archive_digest = helper.package_files(archive)
            self.assertEqual(folder_digest, archive_digest)
            self.assertEqual(helper.normalized_manifest(files, folder_digest),
                             helper.normalized_manifest(archive_files, archive_digest))

    def test_case_preserving_neurus_provider_is_accepted(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary),
                                        MANIFEST.replace('provider = "test_tools"',
                                                         'provider = "Neurus"'))
            files, digest = helper.package_files(package)
            self.assertEqual(helper.normalized_manifest(files, digest)["namespace"], "Neurus")
            (package / "pyproject.toml").write_text(
                MANIFEST.replace('provider = "test_tools"', ''), encoding="utf-8")
            files, digest = helper.package_files(package)
            with self.assertRaises(helper.PluginError) as error:
                helper.normalized_manifest(files, digest)
            self.assertIn("provider", str(error.exception))
            (package / "pyproject.toml").write_text(
                MANIFEST.replace("provider =", "namespace ="), encoding="utf-8")
            files, digest = helper.package_files(package)
            with self.assertRaises(helper.PluginError) as error:
                helper.normalized_manifest(files, digest)
            self.assertIn("Rename", str(error.exception))

    def test_installed_and_queued_provider_case_collisions_are_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root, MANIFEST.replace('provider = "test_tools"',
                                                               'provider = "Neurus"'))
            store = root / "store"
            helper.install(store, root / "env", package)
            (package / "pyproject.toml").write_text(
                MANIFEST.replace('provider = "test_tools"', 'provider = "neurus"'),
                encoding="utf-8")
            with self.assertRaises(helper.PluginError) as error:
                helper.install(store, root / "env", package)
            self.assertEqual(error.exception.code, "provider_collision")

            queued_store = root / "queued"
            (package / "pyproject.toml").write_text(
                MANIFEST.replace('provider = "test_tools"', 'provider = "Neurus"'),
                encoding="utf-8")
            helper.schedule(queued_store, "install", "", str(package))
            (package / "pyproject.toml").write_text(
                MANIFEST.replace('provider = "test_tools"', 'provider = "neurus"'),
                encoding="utf-8")
            with self.assertRaises(helper.PluginError) as error:
                helper.schedule(queued_store, "install", "", str(package))
            self.assertEqual(error.exception.code, "provider_collision")

    def test_archive_traversal_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            archive = Path(temporary) / "bad.zip"
            with zipfile.ZipFile(archive, "w") as stream:
                stream.writestr("pyproject.toml", MANIFEST)
                stream.writestr("../outside.py", "bad")
            with self.assertRaises(helper.PluginError) as error:
                helper.package_files(archive)
            self.assertEqual(error.exception.code, "invalid_path")

    def test_nonportable_paths_are_rejected(self) -> None:
        for name in ("res/file:stream", "res/NUL.txt", "res/COM1", "res/trailing.",
                     "res/trailing "):
            with self.subTest(name=name), self.assertRaises(helper.PluginError):
                helper.safe_relative(name)

    def test_requirement_file_injection_and_direct_urls_are_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary))
            for dependency in ("\"-r other.txt\"", "\"  --index-url evil\"",
                               "\"safe\\n-r other.txt\"", "\"name@https://evil.test/w.whl\""):
                with self.subTest(dependency=dependency):
                    manifest = MANIFEST.replace('version = "1.0.0"',
                                                'version = "1.0.0"\ndependencies = [' + dependency + ']')
                    (package / "pyproject.toml").write_text(manifest, encoding="utf-8")
                    files, digest = helper.package_files(package)
                    with self.assertRaises(helper.PluginError):
                        helper.normalized_manifest(files, digest)

    def test_jsonc_preserves_comment_syntax_inside_strings(self) -> None:
        self.assertEqual(helper.jsonc('{"url":"https://example.test/a", // note\n "x":1}'),
                         {"url": "https://example.test/a", "x": 1})
        with self.assertRaises(helper.PluginError):
            helper.jsonc('{"x":1,}')

    def test_case_insensitive_archive_collision_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            archive = Path(temporary) / "bad.zip"
            with zipfile.ZipFile(archive, "w") as stream:
                stream.writestr("pyproject.toml", MANIFEST)
                stream.writestr("res/python/tools.py", "def run(ctx, argv): pass")
                stream.writestr("res/python/TOOLS.py", "def run(ctx, argv): pass")
            with self.assertRaises(helper.PluginError) as error:
                helper.package_files(archive)
            self.assertEqual(error.exception.code, "duplicate_path")

    def test_failed_update_preserves_registry_and_config(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root)
            (package / "config.jsonc").write_text('{"value": 1}\n', encoding="utf-8")
            store = root / "store"
            environment = root / "env"
            helper.install(store, environment, package)
            config = store / "test_tools" / "config.jsonc"
            config.write_text('// user comment\n{"value": 2}\n', encoding="utf-8")
            previous = (store / "registry.json").read_bytes()
            (package / "pyproject.toml").write_text(
                MANIFEST.replace('provider = "test_tools"', 'provider = "other_tools"'),
                encoding="utf-8")
            with self.assertRaises(helper.PluginError) as error:
                helper.install(store, environment, package, replacing="test_tools")
            self.assertEqual(error.exception.code, "breaking_update")
            self.assertEqual(previous, (store / "registry.json").read_bytes())
            self.assertIn("user comment", config.read_text(encoding="utf-8"))

    def test_auto_validation_failure_leaves_update_and_enable_unpublished(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root)
            store = root / "store"
            environment = root / "env"
            helper.install(store, environment, package)
            config = store / "test_tools" / "config.jsonc"
            config.write_text('// user settings\n{"value":2}', encoding="utf-8")
            (package / "pyproject.toml").write_text(
                MANIFEST.replace('version = "1.0.0"', 'version = "1.1.0"'), encoding="utf-8")
            previous = (store / "registry.json").read_bytes()
            report = {"ok": False, "code": "incomplete_validation", "message": "untested",
                      "stages": [{"name": "render_capture", "status": "untested"}]}
            arguments = ["helper", "--store", str(store), "--environment", str(environment),
                         "--cli", str(root / "cli"), "update", "test_tools", str(package)]
            with patch.object(helper, "validate_for_lifecycle",
                              side_effect=helper.PluginError("incomplete_validation", "untested", report)), \
                 patch.object(sys, "argv", arguments):
                with self.assertRaises(helper.PluginError):
                    helper.main()
            self.assertEqual((store / "registry.json").read_bytes(), previous)
            self.assertIn("user settings", config.read_text(encoding="utf-8"))

            helper.change(store, "test_tools", "disable")
            disabled = (store / "registry.json").read_bytes()
            arguments = ["helper", "--store", str(store), "--environment", str(environment),
                         "--cli", str(root / "cli"), "enable", "test_tools"]
            with patch.object(helper, "validate_for_lifecycle",
                              side_effect=helper.PluginError("incomplete_validation", "untested", report)), \
                 patch.object(sys, "argv", arguments):
                with self.assertRaises(helper.PluginError):
                    helper.main()
            self.assertEqual((store / "registry.json").read_bytes(), disabled)

    def test_pending_update_keeps_job_when_auto_validation_fails(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root)
            store = root / "store"
            environment = root / "env"
            helper.install(store, environment, package)
            config = store / "test_tools" / "config.jsonc"
            config.write_text('// user settings\n{"value":2}', encoding="utf-8")
            (package / "pyproject.toml").write_text(
                MANIFEST.replace('version = "1.0.0"', 'version = "1.1.0"'), encoding="utf-8")
            helper.schedule(store, "update", "test_tools", str(package))
            previous = (store / "registry.json").read_bytes()
            report = {"ok": False, "code": "validation_failed", "message": "failed fixture"}
            with patch.object(helper, "validate_for_lifecycle",
                              side_effect=helper.PluginError("validation_failed", "failed fixture", report)):
                result = helper.apply_pending(store, environment, root / "cli")
            self.assertFalse(result["ok"])
            self.assertEqual(result["validation"], report)
            self.assertTrue(list((store / ".pending").glob("job-*/request.json")))
            self.assertEqual((store / "registry.json").read_bytes(), previous)
            self.assertIn("user settings", config.read_text(encoding="utf-8"))

    def test_changed_source_after_validation_is_not_published(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root)
            store = root / "store"
            _, expected = helper.package_files(package)

            def change_source(*args):
                (package / "res" / "python" / "tools.py").write_text("changed\n", encoding="utf-8")
                return {"ok": True, "manifest": {"manifest_digest": expected}}

            arguments = ["helper", "--store", str(store), "--environment", str(root / "env"),
                         "--cli", str(root / "cli"), "install", str(package)]
            with patch.object(helper, "validate_for_lifecycle", side_effect=change_source), \
                 patch.object(sys, "argv", arguments):
                with self.assertRaises(helper.PluginError) as error:
                    helper.main()
            self.assertEqual(error.exception.code, "package_changed")
            self.assertFalse((store / "registry.json").exists())

    def test_enable_rejects_generation_changed_during_validation(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root)
            store = root / "store"
            helper.install(store, root / "env", package)
            helper.change(store, "test_tools", "disable")

            def concurrent_change(*args):
                data = helper.registry(store)
                data["generation"] += 1
                data["plugins"]["test_tools"]["generation"] = data["generation"]
                helper.write_json_atomic(store / "registry.json", data)
                return {"ok": True}

            arguments = ["helper", "--store", str(store), "--environment", str(root / "env"),
                         "--cli", str(root / "cli"), "enable", "test_tools"]
            with patch.object(helper, "validate_for_lifecycle", side_effect=concurrent_change), \
                 patch.object(sys, "argv", arguments):
                with self.assertRaises(helper.PluginError) as error:
                    helper.main()
            self.assertEqual(error.exception.code, "stale_plugin")
            self.assertFalse(helper.registry(store)["plugins"]["test_tools"]["enabled"])

    def test_dependency_conflict_never_runs_install(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            environment = Path(temporary) / ".venv"
            environment.mkdir()
            (environment / "pyvenv.cfg").write_text("home = test\n", encoding="utf-8")
            executable = environment / ("Scripts/python.exe" if helper.os.name == "nt"
                                        else "bin/python")
            executable.parent.mkdir()
            executable.write_bytes(b"")
            calls = []

            def fake_run(command, **kwargs):
                calls.append(command)
                return helper.subprocess.CompletedProcess(command, 1, "", "No solution found")

            with patch.object(helper.importlib.metadata, "version", return_value="2.13.0"), \
                 patch.object(helper.shutil, "which", return_value="uv"), \
                 patch.object(helper.subprocess, "run", side_effect=fake_run):
                with self.assertRaises(helper.PluginError) as error:
                    helper.resolve_dependencies(environment, ["example<1", "example>=2"], True)
            self.assertEqual(error.exception.code, "dependency_conflict")
            self.assertEqual(len(calls), 1)
            self.assertEqual(calls[0][1:3], ["pip", "compile"])

    @unittest.skipUnless(helper.os.name == "nt", "Windows process query")
    def test_liveness_query_never_uses_killing_signal(self) -> None:
        with patch.object(helper.os, "kill", side_effect=AssertionError("os.kill called")):
            self.assertTrue(helper.alive(helper.os.getpid()))

    def test_runtime_leases_block_until_process_exits(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            environment = Path(temporary) / ".venv"
            lease_root = environment.parent / ".plugin-runtime-leases"
            lease_root.mkdir()
            lease = lease_root / "123.json"
            lease.write_text('{"pid":123}', encoding="utf-8")
            with patch.object(helper, "alive", return_value=True):
                self.assertEqual(helper.runtime_leases(environment), [123])
                self.assertTrue(lease.exists())
            with patch.object(helper, "alive", return_value=False):
                self.assertEqual(helper.runtime_leases(environment), [])
                self.assertFalse(lease.exists())

    def test_queued_install_uses_staged_package(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root)
            store = root / "store"
            environment = root / "env"
            queued = helper.schedule(store, "install", "", str(package))
            self.assertEqual(queued["code"], "queued")
            (package / "pyproject.toml").unlink()
            with patch.object(helper, "validate_for_lifecycle", side_effect=self.pretend_validation):
                applied = helper.apply_pending(store, environment, root / "cli")
            self.assertTrue(applied["ok"])
            self.assertIn("test_tools", helper.registry(store)["plugins"])

    def test_queued_update_preserves_user_config(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root)
            (package / "config.jsonc").write_text('{"value":1}', encoding="utf-8")
            store = root / "store"
            environment = root / "env"
            helper.schedule(store, "install", "", str(package))
            with patch.object(helper, "validate_for_lifecycle", side_effect=self.pretend_validation):
                self.assertTrue(helper.apply_pending(store, environment, root / "cli")["ok"])
            config = store / "test_tools" / "config.jsonc"
            config.write_text('// keep\n{"value":2}', encoding="utf-8")
            (package / "pyproject.toml").write_text(
                MANIFEST.replace('version = "1.0.0"', 'version = "1.1.0"'), encoding="utf-8")
            helper.schedule(store, "update", "test_tools", str(package))
            with patch.object(helper, "validate_for_lifecycle", side_effect=self.pretend_validation):
                self.assertTrue(helper.apply_pending(store, environment, root / "cli")["ok"])
            self.assertEqual(config.read_text(encoding="utf-8"), '// keep\n{"value":2}')

    def test_queued_updates_apply_in_request_order(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root)
            store = root / "store"
            environment = root / "env"
            helper.install(store, environment, package)
            for version in ("1.1.0", "1.2.0"):
                (package / "pyproject.toml").write_text(
                    MANIFEST.replace('version = "1.0.0"', f'version = "{version}"'),
                    encoding="utf-8")
                helper.schedule(store, "update", "test_tools", str(package))
            with patch.object(helper, "validate_for_lifecycle", side_effect=self.pretend_validation):
                self.assertTrue(helper.apply_pending(store, environment, root / "cli")["ok"])
            self.assertEqual(helper.registry(store)["plugins"]["test_tools"]["manifest"]["version"],
                             "1.2.0")

    def test_corrupt_queued_package_is_not_published(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root)
            store = root / "store"
            helper.schedule(store, "install", "", str(package))
            staged = next((store / ".pending").glob("job-*/package/res/python/tools.py"))
            staged.write_text("changed", encoding="utf-8")
            result = helper.apply_pending(store, root / "env", root / "cli")
            self.assertFalse(result["ok"])
            self.assertEqual(result["code"], "invalid_pending")
            self.assertFalse((store / "registry.json").exists())

    @staticmethod
    def make_environment(root: Path) -> Path:
        environment = root / ".venv"
        environment.mkdir()
        (environment / "pyvenv.cfg").write_text("home = test\n", encoding="utf-8")
        executable = environment / ("Scripts/python.exe" if helper.os.name == "nt"
                                    else "bin/python")
        executable.parent.mkdir()
        executable.write_bytes(b"")
        return environment

    def test_satisfied_dependencies_with_lease_never_install(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            environment = self.make_environment(Path(temporary))
            calls = []

            def fake_run(command, **kwargs):
                calls.append(command)
                if command[1:3] == ["pip", "compile"]:
                    Path(command[command.index("-o") + 1]).write_text(
                        "pybind11==2.13.0\nexample==1.0.0\n", encoding="utf-8")
                return helper.subprocess.CompletedProcess(command, 0, "checked", "")

            with patch.object(helper.shutil, "which", return_value="uv"), \
                 patch.object(helper.importlib.metadata, "version",
                              side_effect=lambda name: "2.13.0" if name == "pybind11" else "1.0.0"), \
                 patch.object(helper, "runtime_leases", return_value=[123]), \
                 patch.object(helper.subprocess, "run", side_effect=fake_run):
                result = helper.resolve_dependencies(environment, ["example==1.0.0"], True)
            self.assertFalse(result["changed"])
            self.assertFalse(any(command[1:3] == ["pip", "install"] for command in calls))

    def test_partial_install_failure_marks_environment_unhealthy(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            environment = self.make_environment(Path(temporary))

            def fake_run(command, **kwargs):
                if command[1:3] == ["pip", "compile"]:
                    Path(command[command.index("-o") + 1]).write_text(
                        "pybind11==2.13.0\nexample==2.0.0\n", encoding="utf-8")
                    return helper.subprocess.CompletedProcess(command, 0, "", "")
                if command[1:3] == ["pip", "install"]:
                    return helper.subprocess.CompletedProcess(command, 1, "", "install failed")
                return helper.subprocess.CompletedProcess(command, 0, "[]", "")

            with patch.object(helper.shutil, "which", return_value="uv"), \
                 patch.object(helper.importlib.metadata, "version",
                              side_effect=lambda name: "2.13.0" if name == "pybind11" else
                              helper.importlib.metadata.PackageNotFoundError(name)), \
                 patch.object(helper, "runtime_leases", return_value=[]), \
                 patch.object(helper, "live_sessions", return_value=[]), \
                 patch.object(helper.subprocess, "run", side_effect=fake_run):
                with self.assertRaises(helper.PluginError) as error:
                    helper.resolve_dependencies(environment, ["example==2.0.0"], True)
            self.assertEqual(error.exception.code, "dependency_install_failed")
            health = helper.read_json(environment.parent / ".plugin-env-health.json", {})
            self.assertFalse(health["healthy"])

    def test_interrupted_install_leaves_durable_unhealthy_state(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            environment = self.make_environment(Path(temporary))

            def fake_run(command, **kwargs):
                if command[1:3] == ["pip", "compile"]:
                    Path(command[command.index("-o") + 1]).write_text(
                        "pybind11==2.13.0\nexample==2.0.0\n", encoding="utf-8")
                    return helper.subprocess.CompletedProcess(command, 0, "", "")
                raise helper.subprocess.TimeoutExpired(command, 600)

            with patch.object(helper.shutil, "which", return_value="uv"), \
                 patch.object(helper.importlib.metadata, "version",
                              side_effect=lambda name: "2.13.0" if name == "pybind11" else
                              helper.importlib.metadata.PackageNotFoundError(name)), \
                 patch.object(helper, "runtime_leases", return_value=[]), \
                 patch.object(helper, "live_sessions", return_value=[]), \
                 patch.object(helper.subprocess, "run", side_effect=fake_run):
                with self.assertRaises(helper.subprocess.TimeoutExpired):
                    helper.resolve_dependencies(environment, ["example==2.0.0"], True)
            health = helper.read_json(environment.parent / ".plugin-env-health.json", {})
            self.assertFalse(health["healthy"])
            self.assertIn("interrupted", health["diagnostic"])

    def test_validation_timeout_reports_artifacts_and_stage(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root)
            cli = root / "neurus"
            cli.write_bytes(b"")
            with patch.object(helper, "run_cli", side_effect=helper.PluginError("host_timeout", "timed out")):
                result = helper.validate(root / "store", root / "env", cli, package, False)
            self.assertFalse(result["ok"])
            self.assertEqual(result["code"], "host_timeout")
            self.assertTrue(Path(result["artifacts_path"]).is_dir())
            self.assertEqual(result["stages"][-1]["status"], "failed")
            helper.shutil.rmtree(result["artifacts_path"])


if __name__ == "__main__":
    unittest.main()
