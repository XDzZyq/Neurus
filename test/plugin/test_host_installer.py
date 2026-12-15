"""Package validation regression cases for the host-owned installer helper."""

from __future__ import annotations

import builtins
import contextlib
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch
import zipfile


HELPER = Path(__file__).resolve().parents[2] / "res" / "plugin" / "host_installer.py"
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

LIBRARY_MANIFEST = """[project]
name = "test-tools"
version = "1.0.0"
[tool.neurus.plugin]
schema-version = 1
api-version = 1
provider = "test_tools"
[[tool.neurus.plugin.libraries]]
source = "assets/first.neurus.json"
[[tool.neurus.plugin.libraries]]
source = "assets/examples/second.neurus.json"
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

    @staticmethod
    def make_library_documents(package: Path) -> tuple[Path, Path]:
        # Installer discovery reads archive metadata, not C++ resource payloads.
        first = package / "assets" / "first.neurus.json"
        second = package / "assets" / "examples" / "second.neurus.json"
        first.parent.mkdir(parents=True)
        second.parent.mkdir(parents=True)
        first.write_text(json.dumps({"project": {
            "m_resources": {"next_uid": 4, "resources_": [
                {"key": 1, "type": "neurus::ComputeShader", "data": {}},
                {"key": 2, "type": "neurus::RenderGraphNodeData", "data": {}},
                {"key": 3, "type": "neurus::RenderGraphData", "data": {}},
            ]},
            "proj_exports": {"exports": [
                {"id": "warm", "uid": 1, "type": "neurus::ComputeShader"},
                {"id": "tint_node", "uid": 2, "type": "neurus::RenderGraphNodeData"},
                {"id": "preview", "uid": 3, "type": "neurus::RenderGraphData"},
            ]},
        }}), encoding="utf-8")
        second.write_text(json.dumps({"project": {
            "m_resources": {"next_uid": 2, "resources_": [
                {"key": 1, "type": "neurus::ComputeShader", "data": {}},
            ]},
            "proj_exports": {"exports": [
                {"id": "cool", "uid": 1, "type": "neurus::ComputeShader"},
            ]},
        }}), encoding="utf-8")
        return first, second

    def test_libraries_index_ordinary_project_exports_without_importing_python(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            self.make_library_documents(package)
            original_import = builtins.__import__

            def forbid_plugin_import(name, *args, **kwargs):
                if name == "tools" or name.startswith("neurus_plugins"):
                    raise AssertionError(f"Installer imported plugin Python: {name}")
                return original_import(name, *args, **kwargs)

            with patch.object(builtins, "__import__", side_effect=forbid_plugin_import):
                files, digest = helper.package_files(package)
                normalized = helper.normalized_manifest(files, digest)
            self.assertEqual(normalized["namespace"], "test_tools")
            self.assertEqual([item["source"] for item in normalized["libraries"]], [
                "assets/first.neurus.json", "assets/examples/second.neurus.json"])
            self.assertEqual({(item["id"], item["uid"], item["type"], item["source"])
                              for item in normalized["exports"]}, {
                ("test_tools:warm", 1, "neurus::ComputeShader", "assets/first.neurus.json"),
                ("test_tools:tint_node", 2, "neurus::RenderGraphNodeData", "assets/first.neurus.json"),
                ("test_tools:preview", 3, "neurus::RenderGraphData", "assets/first.neurus.json"),
                ("test_tools:cool", 1, "neurus::ComputeShader", "assets/examples/second.neurus.json"),
            })

    def test_library_export_identity_is_independent_of_display_name(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            first, _ = self.make_library_documents(package)
            files, digest = helper.package_files(package)
            before = helper.normalized_manifest(files, digest)["exports"]
            document = json.loads(first.read_text(encoding="utf-8"))
            document["project"]["m_resources"]["resources_"][0]["data"] = {"m_name": "Renamed"}
            first.write_text(json.dumps(document), encoding="utf-8")
            files, digest = helper.package_files(package)
            after = helper.normalized_manifest(files, digest)["exports"]
            self.assertEqual([(item["id"], item["uid"], item["type"], item["source"])
                              for item in before],
                             [(item["id"], item["uid"], item["type"], item["source"])
                              for item in after])

    def test_library_exports_share_one_canonical_id_space(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            first, second = self.make_library_documents(package)
            original = second.read_bytes()
            for identifier in ("warm", "Warm"):
                with self.subTest(identifier=identifier):
                    document = json.loads(original)
                    document["project"]["proj_exports"]["exports"][0]["id"] = identifier
                    second.write_text(json.dumps(document), encoding="utf-8")
                    files, digest = helper.package_files(package)
                    with self.assertRaises(helper.PluginError) as error:
                        helper.normalized_manifest(files, digest)
                    self.assertIn("assets/first.neurus.json", str(error.exception))
                    self.assertIn("assets/examples/second.neurus.json", str(error.exception))
            second.write_bytes(original)

    def test_library_exports_reject_missing_target_wrong_type_and_bad_id(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            first, _ = self.make_library_documents(package)
            original = json.loads(first.read_text(encoding="utf-8"))
            for field, value in (("uid", 999), ("type", "neurus::RenderGraphData"),
                                 ("id", "bad:id"), ("id", "")):
                with self.subTest(field=field, value=value):
                    document = json.loads(json.dumps(original))
                    document["project"]["proj_exports"]["exports"][0][field] = value
                    first.write_text(json.dumps(document), encoding="utf-8")
                    files, digest = helper.package_files(package)
                    with self.assertRaises(helper.PluginError) as error:
                        helper.normalized_manifest(files, digest)
                    self.assertIn("assets/first.neurus.json", str(error.exception))

    def test_library_exports_reject_matching_unregistered_archive_type(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            first, _ = self.make_library_documents(package)
            document = json.loads(first.read_text(encoding="utf-8"))
            document["project"]["m_resources"]["resources_"][0]["type"] = "neurus::NotRegistered"
            document["project"]["proj_exports"]["exports"][0]["type"] = "neurus::NotRegistered"
            first.write_text(json.dumps(document), encoding="utf-8")
            files, digest = helper.package_files(package)
            with self.assertRaises(helper.PluginError) as error:
                helper.normalized_manifest(files, digest)
            self.assertIn("neurus::NotRegistered", str(error.exception))
            self.assertIn("assets/first.neurus.json", str(error.exception))

    def test_library_rejects_unknown_unexported_resource_type(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            first, _ = self.make_library_documents(package)
            document = json.loads(first.read_text(encoding="utf-8"))
            document["project"]["m_resources"]["resources_"].append(
                {"key": 4, "type": "neurus::NotRegistered", "data": {}})
            document["project"]["m_resources"]["next_uid"] = 5
            first.write_text(json.dumps(document), encoding="utf-8")
            files, digest = helper.package_files(package)
            with self.assertRaises(helper.PluginError) as error:
                helper.normalized_manifest(files, digest)
            self.assertIn("neurus::NotRegistered", str(error.exception))
            self.assertIn("assets/first.neurus.json", str(error.exception))

    def test_library_indexes_local_export_with_unresolved_typed_external_dependency(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST +
                                        '\n[tool.neurus.plugin.dependencies]\nother_provider = ">=1"\n')
            first, _ = self.make_library_documents(package)
            document = json.loads(first.read_text(encoding="utf-8"))
            document["project"]["m_resources"]["resources_"].append(
                {"key": 4, "type": "neurus::ImageData", "external": "other_provider:noise"})
            document["project"]["m_resources"]["next_uid"] = 5
            first.write_text(json.dumps(document), encoding="utf-8")
            files, digest = helper.package_files(package)
            normalized = helper.normalized_manifest(files, digest)
            self.assertEqual([item["id"] for item in normalized["exports"][:3]],
                             ["test_tools:warm", "test_tools:tint_node", "test_tools:preview"])
            self.assertNotIn("test_tools:noise", [item["id"] for item in normalized["exports"]])

    def test_library_rejects_invalid_external_records_and_external_export_root(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            first, _ = self.make_library_documents(package)
            original = json.loads(first.read_text(encoding="utf-8"))
            base = {"key": 4, "type": "neurus::ImageData", "external": "other_provider:noise"}
            variants = {
                "body and external": ({**base, "data": {}}, False),
                "neither body nor external": ({"key": 4, "type": "neurus::ImageData"}, False),
                "empty provider": ({**base, "external": ":noise"}, False),
                "empty asset": ({**base, "external": "other_provider:"}, False),
                "multiple separators": ({**base, "external": "other_provider:noise:more"}, False),
                "invalid provider": ({**base, "external": "bad-provider:noise"}, False),
                "invalid asset": ({**base, "external": "other_provider:bad-id"}, False),
                "non-string external": ({**base, "external": 42}, False),
                "export external root": (base, True),
            }
            for description, (record, export_root) in variants.items():
                with self.subTest(description=description):
                    document = json.loads(json.dumps(original))
                    document["project"]["m_resources"]["resources_"].append(record)
                    document["project"]["m_resources"]["next_uid"] = 5
                    if export_root:
                        document["project"]["proj_exports"]["exports"].append(
                            {"id": "external_root", "uid": 4, "type": "neurus::ImageData"})
                    first.write_text(json.dumps(document), encoding="utf-8")
                    files, digest = helper.package_files(package)
                    with self.assertRaises(helper.PluginError) as error:
                        helper.normalized_manifest(files, digest)
                    self.assertIn("assets/first.neurus.json", str(error.exception))

    def test_library_rejects_stray_fields_in_local_and_external_resource_records(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            first, _ = self.make_library_documents(package)
            original = json.loads(first.read_text(encoding="utf-8"))
            for kind in ("data", "external"):
                with self.subTest(kind=kind):
                    document = json.loads(json.dumps(original))
                    if kind == "data":
                        document["project"]["m_resources"]["resources_"][0]["unexpected"] = "stray"
                    else:
                        document["project"]["m_resources"]["resources_"].append(
                            {"key": 4, "type": "neurus::ImageData",
                             "external": "other_provider:noise", "unexpected": "stray"})
                        document["project"]["m_resources"]["next_uid"] = 5
                    first.write_text(json.dumps(document), encoding="utf-8")
                    files, digest = helper.package_files(package)
                    with self.assertRaises(helper.PluginError) as error:
                        helper.normalized_manifest(files, digest)
                    self.assertEqual(error.exception.code, "invalid_library")
                    self.assertIn("assets/first.neurus.json", str(error.exception))

    def test_library_resource_uid_and_allocator_boundary(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            first, _ = self.make_library_documents(package)
            original = json.loads(first.read_text(encoding="utf-8"))
            max_uid = 2**31 - 1
            for export_maximum in (False, True):
                with self.subTest(export_maximum=export_maximum):
                    document = json.loads(json.dumps(original))
                    document["project"]["m_resources"]["resources_"][0]["key"] = max_uid
                    if export_maximum:
                        document["project"]["proj_exports"]["exports"][0]["uid"] = max_uid
                    document["project"]["m_resources"]["next_uid"] = max_uid
                    first.write_text(json.dumps(document), encoding="utf-8")
                    files, digest = helper.package_files(package)
                    with self.assertRaises(helper.PluginError):
                        helper.normalized_manifest(files, digest)
            for next_uid in (None, True, max_uid + 1, 3):
                with self.subTest(next_uid=next_uid):
                    document = json.loads(json.dumps(original))
                    if next_uid is None:
                        del document["project"]["m_resources"]["next_uid"]
                    else:
                        document["project"]["m_resources"]["next_uid"] = next_uid
                    first.write_text(json.dumps(document), encoding="utf-8")
                    files, digest = helper.package_files(package)
                    with self.assertRaises(helper.PluginError):
                        helper.normalized_manifest(files, digest)
            boundary = json.loads(json.dumps(original))
            boundary["project"]["m_resources"]["resources_"][0]["key"] = max_uid - 1
            boundary["project"]["proj_exports"]["exports"][0]["uid"] = max_uid - 1
            boundary["project"]["m_resources"]["next_uid"] = max_uid
            first.write_text(json.dumps(boundary), encoding="utf-8")
            files, digest = helper.package_files(package)
            self.assertIn({"id": "test_tools:warm", "uid": max_uid - 1,
                           "type": "neurus::ComputeShader", "source": "assets/first.neurus.json"},
                          helper.normalized_manifest(files, digest)["exports"])

    def test_library_exports_reject_malformed_uid_and_record_shape(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            first, _ = self.make_library_documents(package)
            original = json.loads(first.read_text(encoding="utf-8"))
            variants = {
                "boolean export UID": lambda doc: doc["project"]["proj_exports"]["exports"][0].update(uid=True),
                "out-of-range export UID": lambda doc: doc["project"]["proj_exports"]["exports"][0].update(uid=2**31),
                "boolean resource key": lambda doc: doc["project"]["m_resources"]["resources_"][0].update(key=True),
                "out-of-range resource key": lambda doc: doc["project"]["m_resources"]["resources_"][0].update(key=2**31),
                "missing export type": lambda doc: doc["project"]["proj_exports"]["exports"][0].pop("type"),
                "extra export field": lambda doc: doc["project"]["proj_exports"]["exports"][0].update(body={}),
                "non-object export": lambda doc: doc["project"]["proj_exports"]["exports"].__setitem__(0, []),
                "non-array exports": lambda doc: doc["project"]["proj_exports"].update(exports={}),
            }
            for description, mutate in variants.items():
                with self.subTest(description=description):
                    document = json.loads(json.dumps(original))
                    mutate(document)
                    first.write_text(json.dumps(document), encoding="utf-8")
                    files, digest = helper.package_files(package)
                    with self.assertRaises(helper.PluginError) as error:
                        helper.normalized_manifest(files, digest)
                    self.assertIn("assets/first.neurus.json", str(error.exception))

    def test_library_exports_reject_duplicate_ids_in_one_document(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            first, _ = self.make_library_documents(package)
            document = json.loads(first.read_text(encoding="utf-8"))
            document["project"]["proj_exports"]["exports"][1]["id"] = "Warm"
            first.write_text(json.dumps(document), encoding="utf-8")
            files, digest = helper.package_files(package)
            with self.assertRaises(helper.PluginError) as error:
                helper.normalized_manifest(files, digest)
            self.assertIn("assets/first.neurus.json", str(error.exception))
            self.assertIn("Warm", str(error.exception))

    def test_library_without_exports_has_no_asset_ids(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            first, second = self.make_library_documents(package)
            for source in (first, second):
                document = json.loads(source.read_text(encoding="utf-8"))
                del document["project"]["proj_exports"]
                source.write_text(json.dumps(document), encoding="utf-8")
            files, digest = helper.package_files(package)
            normalized = helper.normalized_manifest(files, digest)
            self.assertEqual(normalized["exports"], [])
            self.assertEqual(len(normalized["libraries"]), 2)

    def test_present_empty_export_component_is_not_an_absent_component(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            first, _ = self.make_library_documents(package)
            document = json.loads(first.read_text(encoding="utf-8"))
            document["project"]["proj_exports"] = {}
            first.write_text(json.dumps(document), encoding="utf-8")
            files, digest = helper.package_files(package)
            with self.assertRaises(helper.PluginError) as error:
                helper.normalized_manifest(files, digest)
            self.assertEqual(error.exception.code, "invalid_library")
            self.assertIn("exports", str(error.exception))

    def test_staged_library_validation_reports_ordinary_metadata_failure(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root, LIBRARY_MANIFEST)
            self.make_library_documents(package)
            cli = root / "neurus"
            cli.touch()
            detail = "tint_provider/assets/tint.neurus.json: UID 1 type neurus::ComputeShader: invalid ordinary resource metadata"
            response = json.dumps({"ok": False, "error": {"code": "invalid_argument",
                                                       "message": detail, "details": {}}})
            run, _ = self.validation_cli_calls(root / "store", [])

            def dispatch(cli, env, args, *rest, **kwargs):
                if args[:2] == ["plugins", "validate-libraries-internal"]:
                    return 1, response, ""
                return run(cli, env, args, *rest, **kwargs)

            with patch.object(helper, "run_cli", side_effect=dispatch), \
                 patch.object(helper, "resolve_dependencies", return_value={
                     "requirements": [], "resolved": [], "changed": False}):
                report = helper.validate(root / "store", self.make_environment(root), cli, package, False)
            self.assertEqual(report["code"], "invalid_library")
            self.assertIn(detail, report["message"])

    def test_installed_library_snapshot_uses_persisted_index(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root, LIBRARY_MANIFEST)
            self.make_library_documents(package)
            store = root / "store"
            helper.install(store, root / "env", package)
            with patch.object(helper, "normalized_manifest",
                              side_effect=AssertionError("discovery reparsed package")):
                plugins = helper.snapshot(store)["plugins"]
            self.assertEqual(len(plugins), 1)
            self.assertEqual(len(plugins[0]["libraries"]), 2)
            self.assertEqual(len(plugins[0]["exports"]), 4)

    def test_library_source_paths_are_canonical_existing_project_documents(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
            self.make_library_documents(package)
            for source in ("../first.neurus.json", "assets/./first.neurus.json",
                           "assets\\first.neurus.json", "assets/FIRST.neurus.json",
                           "assets/missing.neurus.json", "assets/first.json"):
                with self.subTest(source=source):
                    (package / "pyproject.toml").write_text(
                        LIBRARY_MANIFEST.replace("assets/first.neurus.json", source),
                        encoding="utf-8")
                    files, digest = helper.package_files(package)
                    with self.assertRaises(helper.PluginError):
                        helper.normalized_manifest(files, digest)

    def test_obsolete_resource_contributions_are_rejected(self) -> None:
        for table in ("passes", "render-graphs"):
            with self.subTest(table=table), tempfile.TemporaryDirectory() as temporary:
                manifest = MANIFEST + f"\n[[tool.neurus.plugin.{table}]]\n"
                package = self.make_package(Path(temporary), manifest)
                files, digest = helper.package_files(package)
                with self.assertRaises(helper.PluginError) as error:
                    helper.normalized_manifest(files, digest)
                self.assertEqual(error.exception.code, "invalid_manifest")
                self.assertIn(table, str(error.exception))

    def test_obsolete_template_validation_fields_are_rejected(self) -> None:
        for field, value in (("covers", '["pass:tint"]'),
                             ("expected-graph-nodes", "1"), ("expected-graph-edges", "0")):
            with self.subTest(field=field), tempfile.TemporaryDirectory() as temporary:
                package = self.make_package(Path(temporary), MANIFEST + f"""
[[tool.neurus.plugin.validation.cases]]
kind = "command"
id = "run"
{field} = {value}
""")
                files, digest = helper.package_files(package)
                with self.assertRaises(helper.PluginError) as error:
                    helper.normalized_manifest(files, digest)
                self.assertEqual(error.exception.code, "invalid_manifest")
                self.assertIn(field, str(error.exception))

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

    def test_full_validation_rejects_source_changed_before_staging(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root)
            store = root / "store"
            cli = root / "neurus"
            cli.write_bytes(b"")
            source = package / "res" / "python" / "tools.py"
            original_package_files = helper.package_files
            reads = 0

            def change_after_first_read(path):
                nonlocal reads
                result = original_package_files(path)
                if Path(path) == package:
                    reads += 1
                    if reads == 1:
                        source.write_text("def run(ctx, argv): return ['changed']\n",
                                          encoding="utf-8")
                return result

            with patch.object(helper, "package_files", side_effect=change_after_first_read), \
                 patch.object(helper, "run_cli", return_value=(1, "", "host invocation reached")) as run_cli:
                report = helper.validate(store, root / "env", cli, package, False)

            self.assertGreaterEqual(reads, 2, "Staging must re-read the source after validation")
            self.assertFalse(report["ok"], report)
            self.assertEqual(report["code"], "package_changed", report)
            self.assertFalse(run_cli.called, "Changed package must be rejected before host invocation")
            self.assertFalse((store / "registry.json").exists(),
                             "Staged validation must not publish into the real registry")

    def test_enable_rejects_generation_changed_during_validation(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_package(root)
            store = root / "store"
            helper.install(store, root / "env", package)
            helper.change(store, "test_tools", "disable")

            def concurrent_change(*args, **kwargs):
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

    def test_generation_changed_during_direct_or_queued_validation_rejects_before_provision(self) -> None:
        for action in ("install", "update", "enable"):
            for queued in (False, True):
                with self.subTest(action=action, queued=queued), tempfile.TemporaryDirectory() as temporary:
                    root = Path(temporary)
                    store, environment = root / "store", self.make_environment(root)
                    package = self.dependency_package(root / "candidate", "common", "1.1.0",
                                                      python=("example==2.0.0",))
                    if action != "install":
                        old = self.dependency_package(root / "old", "common")
                        helper.install(store, environment, old)
                        if action == "enable":
                            helper.change(store, "common", "disable")
                            # Enabling validates the already installed package.
                            helper.install(store, environment, package, replacing="common",
                                           provision=False)
                            helper.install(store, environment,
                                           self.dependency_package(root / "unrelated", "other"))
                    initial = helper.registry(store)
                    if queued:
                        helper.schedule(store, action, "" if action == "install" else "common",
                                        str(package) if action != "enable" else "")
                    calls = []

                    def concurrent_change(*args, **kwargs):
                        data = helper.registry(store)
                        data["generation"] += 1
                        if action == "enable":
                            data["plugins"]["other"]["generation"] = data["generation"]
                        else:
                            for record in data["plugins"].values():
                                record["generation"] = data["generation"]
                        helper.write_json_atomic(store / "registry.json", data)
                        return {"ok": True, "manifest": {"manifest_digest":
                                helper.package_files(package)[1]}}

                    def forbid_provision(*args, **kwargs):
                        calls.append((args, kwargs))
                        raise AssertionError("stale validation must not provision")

                    cli = root / "neurus"
                    arguments = ["helper", "--store", str(store), "--environment", str(environment),
                                 "--cli", str(cli), action]
                    if action == "enable":
                        arguments.append("common")
                    elif action == "update":
                        arguments.extend(("common", str(package)))
                    else:
                        arguments.append(str(package))
                    with patch.object(helper, "validate_for_lifecycle", side_effect=concurrent_change), \
                         patch.object(helper, "resolve_dependencies", side_effect=forbid_provision):
                        if queued:
                            result = helper.apply_pending(store, environment, cli)
                            self.assertFalse(result["ok"])
                            self.assertEqual(result["code"], "stale_plugin")
                        else:
                            with patch.object(sys, "argv", arguments):
                                with self.assertRaises(helper.PluginError) as error:
                                    helper.main()
                            self.assertEqual(error.exception.code, "stale_plugin")
                    self.assertEqual(calls, [])
                    after = helper.registry(store)
                    self.assertEqual(after["generation"], initial["generation"] + 1)
                    if action == "install":
                        self.assertNotIn("common", after["plugins"])
                    else:
                        self.assertEqual(after["plugins"]["common"]["manifest"],
                                         initial["plugins"]["common"]["manifest"])
                        if action == "enable":
                            self.assertEqual(after["plugins"]["common"]["generation"],
                                             initial["plugins"]["common"]["generation"])
                    if queued:
                        self.assertTrue(list((store / ".pending").glob("job-*/request.json")))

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

    @staticmethod
    def dependency_package(root: Path, provider: str, version: str = "1.0.0",
                           providers: dict[str, str] | None = None,
                           python: tuple[str, ...] = (),
                           external: str = "", python_import: str = "") -> Path:
        package = root / provider
        package.mkdir(parents=True)
        requirements = ("dependencies = " + json.dumps(list(python)) + "\n") if python else ""
        declared = "".join(f'{name} = "{range_}"\n'
                           for name, range_ in (providers or {}).items())
        manifest = (f'[project]\nname = "{provider}"\nversion = "{version}"\n'
                    + requirements + '[tool.neurus.plugin]\nschema-version = 1\n'
                    f'api-version = 1\nprovider = "{provider}"\n'
                    + ('[[tool.neurus.plugin.libraries]]\nsource = "assets/main.neurus.json"\n'
                       if external else '')
                    + ('[[tool.neurus.plugin.commands]]\nid = "run"\nentry = "tools:run"\n'
                       if python_import else '')
                    + ('[tool.neurus.plugin.dependencies]\n' + declared if declared else ''))
        (package / "pyproject.toml").write_text(manifest, encoding="utf-8")
        if external:
            document = {"project": {
                "m_resources": {"next_uid": 3, "resources_": [
                    {"key": 1, "type": "neurus::ImageData", "data": {}},
                    {"key": 2, "type": "neurus::ImageData", "external": external}]},
                "proj_exports": {"exports": [
                    {"id": "image", "uid": 1, "type": "neurus::ImageData"}]}}}
            asset = package / "assets" / "main.neurus.json"
            asset.parent.mkdir()
            asset.write_text(json.dumps(document), encoding="utf-8")
        if python_import:
            module = package / "res" / "python" / "tools.py"
            module.parent.mkdir(parents=True)
            module.write_text(f'import neurus_plugins.{python_import}.tools\n'
                              'def run(ctx, argv): return argv\n', encoding="utf-8")
        return package

    def test_provider_constraints_chain_and_update_preserve_catalog(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            store, environment = root / "store", root / "env"
            common = self.dependency_package(root, "common")
            middle = self.dependency_package(root, "middle", providers={"common": ">=1,<2"})
            consumer = self.dependency_package(root, "consumer", providers={"middle": ">=1,<2"})
            for package in (common, middle, consumer):
                helper.install(store, environment, package)
            before = (store / "registry.json").read_bytes()
            previous = helper.snapshot(store)
            incompatible = self.dependency_package(root / "updates", "common", "2.0.0")
            with self.assertRaises(helper.PluginError) as error:
                helper.install(store, environment, incompatible, replacing="common")
            self.assertIn("middle", str(error.exception))
            self.assertEqual((store / "registry.json").read_bytes(), before)
            self.assertEqual(helper.snapshot(store), previous)
            self.assertTrue(helper.installed_package_root(store, "common").is_dir())

    def test_conflicting_provider_ranges_report_all_requester_chains(self) -> None:
        # middle sorts before root; reporting only the first DFS failure would
        # omit the root's full transitive chain and the competing direct range.
        for selected in ("1.5.0", "2.5.0"):
            with self.subTest(selected=selected), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                packages = (
                    self.dependency_package(root, "common", selected),
                    self.dependency_package(root, "aaa_direct",
                                            providers={"common": ">=1,<2"}),
                    self.dependency_package(root, "bbb_middle",
                                            providers={"common": ">=2,<3"}),
                    self.dependency_package(root, "zzz_root",
                                            providers={"bbb_middle": ">=1,<2"}),
                )
                manifests = {}
                for package in packages:
                    files, digest = helper.package_files(package)
                    manifest = helper.normalized_manifest(files, digest)
                    manifests[manifest["namespace"]] = manifest
                self.assertLess("bbb_middle", "zzz_root")
                data = {"plugins": {name: {"manifest": manifest, "enabled": True}
                                    for name, manifest in manifests.items()}}
                with self.assertRaises(helper.PluginError) as error:
                    helper.proposed_providers(data)
                self.assertEqual(error.exception.code, "incompatible_provider")
                detail = str(error.exception)
                self.assertIn("aaa_direct -> common", detail)
                self.assertIn("bbb_middle -> common", detail)
                self.assertIn("zzz_root -> bbb_middle -> common", detail)
                self.assertIn(">=1,<2", detail)
                self.assertIn(">=2,<3", detail)
                self.assertIn(selected, detail)

    def test_provider_missing_and_undeclared_resource_and_python_imports(self) -> None:
        for kind in ("resource", "python"):
            for declared in (False, True):
                with self.subTest(kind=kind, declared=declared), tempfile.TemporaryDirectory() as temporary:
                    root = Path(temporary)
                    package = self.dependency_package(
                        root, "consumer", providers={"common": ">=1,<2"} if declared else None,
                        external="common:noise" if kind == "resource" else "",
                        python_import="common" if kind == "python" else "")
                    store = root / "store"
                    with self.assertRaises(helper.PluginError) as error:
                        helper.install(store, root / "env", package)
                    self.assertIn("common", str(error.exception))
                    self.assertEqual(helper.snapshot(store)["plugins"], [])

    def test_undeclared_provider_use_rejected_even_when_installed(self) -> None:
        for kind in ("resource", "python"):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                store = root / "store"
                helper.install(store, root / "env", self.dependency_package(root, "common"))
                previous = (store / "registry.json").read_bytes()
                consumer = self.dependency_package(
                    root, "consumer", external="common:noise" if kind == "resource" else "",
                    python_import="common" if kind == "python" else "")
                with self.assertRaises(helper.PluginError) as error:
                    helper.install(store, root / "env", consumer)
                self.assertIn("common", str(error.exception))
                self.assertEqual((store / "registry.json").read_bytes(), previous)

    def test_provider_cycle_rejected_before_activation(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            store = root / "store"
            first = self.dependency_package(root, "first", providers={"second": ">=1,<2"})
            second = self.dependency_package(root, "second", providers={"first": ">=1,<2"})
            # Staging the two manifests allows cycle detection without activating
            # a provider whose declared dependency is missing.
            helper.schedule(store, "install", "", str(first))
            with self.assertRaises(helper.PluginError) as error:
                helper.schedule(store, "install", "", str(second))
            self.assertIn("first", str(error.exception))
            self.assertIn("second", str(error.exception))
            self.assertEqual(helper.snapshot(store)["plugins"], [])

    def test_enabled_dependents_block_disable_and_uninstall(self) -> None:
        for action in ("disable", "uninstall"):
            with self.subTest(action=action), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                store = root / "store"
                helper.install(store, root / "env", self.dependency_package(root, "common"))
                helper.install(store, root / "env", self.dependency_package(
                    root, "consumer", providers={"common": ">=1,<2"}))
                previous = (store / "registry.json").read_bytes()
                with self.assertRaises(helper.PluginError) as error:
                    helper.change(store, "common", action)
                self.assertIn("consumer", str(error.exception))
                self.assertEqual((store / "registry.json").read_bytes(), previous)

    def test_enabled_plugins_solve_python_requirements_together(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            store = root / "store"
            environment = self.make_environment(root)
            first = self.dependency_package(root, "first", python=("example<2",))
            second = self.dependency_package(root, "second", python=("example>=2",))
            def compile_conflict(command, **kwargs):
                self.assertEqual(command[1:3], ["pip", "compile"])
                requested = Path(command[3]).read_text(encoding="utf-8")
                self.assertIn("example<2", requested)
                self.assertIn("example>=2", requested)
                return helper.subprocess.CompletedProcess(command, 1, "", "No solution found")
            with patch.object(helper.shutil, "which", return_value="uv"), \
                 patch.object(helper.importlib.metadata, "version", return_value="2.13.0"), \
                 patch.object(helper.subprocess, "run", side_effect=compile_conflict):
                helper.install(store, environment, first, provision=False)
                before = (store / "registry.json").read_bytes()
                with self.assertRaises(helper.PluginError) as error:
                    helper.install(store, environment, second)
            self.assertEqual(error.exception.code, "dependency_conflict")
            self.assertEqual((store / "registry.json").read_bytes(), before)
            self.assertNotIn("second", helper.registry(store)["plugins"])

    def test_partial_python_install_never_publishes_healthy_catalog(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            store = root / "store"
            environment = self.make_environment(root)
            helper.install(store, environment, self.dependency_package(root, "first"))
            before = (store / "registry.json").read_bytes()
            candidate = self.dependency_package(root, "second", python=("example==2.0.0",))
            def partial_install(command, **kwargs):
                if command[1:3] == ["pip", "compile"]:
                    Path(command[command.index("-o") + 1]).write_text(
                        "pybind11==2.13.0\nexample==2.0.0\n", encoding="utf-8")
                    return helper.subprocess.CompletedProcess(command, 0, "", "")
                return helper.subprocess.CompletedProcess(command, 1, "", "partial install")
            def installed_version(name):
                if name == "pybind11":
                    return "2.13.0"
                raise helper.importlib.metadata.PackageNotFoundError(name)
            with patch.object(helper.shutil, "which", return_value="uv"), \
                 patch.object(helper.importlib.metadata, "version", side_effect=installed_version), \
                 patch.object(helper, "runtime_leases", return_value=[]), \
                 patch.object(helper, "live_sessions", return_value=[]), \
                 patch.object(helper.subprocess, "run", side_effect=partial_install):
                with self.assertRaises(helper.PluginError):
                    helper.install(store, environment, candidate)
            self.assertEqual((store / "registry.json").read_bytes(), before)
            health = helper.read_json(environment.parent / ".plugin-env-health.json", {})
            self.assertFalse(health.get("healthy", True))
            self.assertTrue(health.get("diagnostic"))

    @staticmethod
    def make_validation_package(root: Path, provider: str, version: str = "1.0.0",
                                mode: str = "unit", providers: dict[str, str] | None = None) -> Path:
        root.mkdir(parents=True, exist_ok=True)
        package = PackageTests.dependency_package(root, provider, version, providers)
        manifest = (package / "pyproject.toml").read_text(encoding="utf-8")
        # The declaration stays in the plugin table when provider requirements
        # are present; both paths are approved current-format manifest tables.
        manifest += f'\n[tool.neurus.plugin.tests]\npath = "tests"\nmode = "{mode}"\n'
        (package / "pyproject.toml").write_text(manifest, encoding="utf-8")
        tests = package / "tests"
        tests.mkdir()
        (tests / "test_smoke.py").write_text(
            "import unittest\nclass Smoke(unittest.TestCase):\n"
            "    def test_ok(self): self.assertTrue(True)\n", encoding="utf-8")
        return package

    @staticmethod
    def validation_cli_calls(store: Path, calls: list[tuple[dict, list[str]]]):
        def fake_run(cli, env, args, timeout=60):
            calls.append((dict(env), list(args)))
            if args[:3] == ["plugin", "consumer", "test"] or args[:3] == ["plugin", "common", "test"]:
                staged = Path(env["NEURUS_PLUGIN_ROOT"])
                assert staged.is_dir()
                assert (staged / args[1]).is_dir()
            if args[0] == "open":
                return 0, json.dumps({"session": {"pid": 0}}), ""
            return 0, "{}", ""

        def fake_state(cli, env, session_name, namespace, expected):
            registry = helper.registry(Path(env["NEURUS_PLUGIN_ROOT"]))
            record = registry["plugins"].get(namespace)
            active = bool(record and record["enabled"])
            return (record is None if expected is None else active == expected,
                    {"plugins": [{"namespace": namespace, "contributions": [],
                                  "enabled": active}] if record else []})

        return fake_run, fake_state

    def test_full_validation_both_test_modes_use_plugin_command_in_same_session(self) -> None:
        for mode in ("unit", "host"):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                package = self.make_validation_package(root, "consumer", mode=mode)
                cli = root / "neurus"
                cli.write_bytes(b"")
                calls: list[tuple[dict, list[str]]] = []
                fake_run, fake_state = self.validation_cli_calls(root / "store", calls)
                with patch.object(helper, "run_cli", side_effect=fake_run), \
                     patch.object(helper, "wait_host_state", side_effect=fake_state), \
                     patch.object(helper, "resolve_dependencies", return_value={
                         "requirements": [], "resolved": [], "changed": False}):
                    report = helper.validate(root / "store", root / "env", cli, package, False)
                opened = next(args for _, args in calls if args[0] == "open")
                session = opened[opened.index("--name") + 1]
                dispatched = [(env, args) for env, args in calls if args[:3] == [
                    "plugin", "consumer", "test"]]
                self.assertEqual(len(dispatched), 1, calls)
                self.assertEqual(dispatched[0][1][dispatched[0][1].index("--session") + 1], session)
                self.assertEqual(dispatched[0][0]["NEURUS_PLUGIN_ROOT"],
                                 next(env["NEURUS_PLUGIN_ROOT"] for env, args in calls
                                      if args[0] == "open"))
                names = [stage["name"] for stage in report["stages"]]
                self.assertIn(f"{mode}_tests", names)
                self.assertNotIn("host_tests" if mode == "unit" else "unit_tests", names)

    def test_compatible_required_provider_update_validates_without_removing_dependents(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            store, environment = root / "store", root / "env"
            common = self.make_validation_package(root / "initial", "common", mode="host")
            consumer = self.dependency_package(root, "consumer", providers={"common": ">=1,<2"})
            helper.install(store, environment, common)
            helper.install(store, environment, consumer)
            before = (store / "registry.json").read_bytes()
            update = self.make_validation_package(root / "update", "common", "1.1.0", "host")
            cli = root / "neurus"
            cli.write_bytes(b"")
            calls: list[tuple[dict, list[str]]] = []
            fake_run, fake_state = self.validation_cli_calls(store, calls)
            with patch.object(helper, "run_cli", side_effect=fake_run), \
                 patch.object(helper, "wait_host_state", side_effect=fake_state), \
                 patch.object(helper, "resolve_dependencies", return_value={
                     "requirements": [], "resolved": [], "changed": False}):
                report = helper.validate(store, environment, cli, update, False)
            self.assertTrue(report["ok"], report)
            self.assertEqual((store / "registry.json").read_bytes(), before)
            self.assertIn("consumer", helper.registry(store)["plugins"])
            self.assertTrue(helper.registry(store)["plugins"]["consumer"]["enabled"])
            self.assertIn("host_tests", [stage["name"] for stage in report["stages"]])
            self.assertFalse(any(stage["name"] in ("disable", "reenable", "uninstall")
                                 for stage in report["stages"]))

    def test_failed_validation_provisions_only_isolated_python_environment(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            store, environment = root / "store", self.make_environment(root)
            helper.install(store, environment, self.dependency_package(root, "existing"))
            original_registry = (store / "registry.json").read_bytes()
            package = self.make_validation_package(root, "consumer", mode="host")
            manifest = package / "pyproject.toml"
            manifest.write_text(manifest.read_text(encoding="utf-8").replace(
                'version = "1.0.0"', 'version = "1.0.0"\ndependencies = ["example==2.0.0"]'),
                encoding="utf-8")
            cli = root / "neurus"
            cli.write_bytes(b"")
            health = environment.parent / ".plugin-env-health.json"
            health.write_text('{"healthy":true,"diagnostic":"original"}\n', encoding="utf-8")
            original_health = health.read_bytes()
            original_environment = (environment / "pyvenv.cfg").read_bytes()
            calls: list[tuple[Path, tuple[str, ...], bool]] = []
            cli_calls: list[tuple[dict, list[str]]] = []
            fake_run, fake_state = self.validation_cli_calls(store, cli_calls)

            def isolated_resolver(target: Path, selected: list[str], apply: bool,
                                  *, isolated: bool = False) -> dict:
                if apply:
                    self.assertTrue(isolated)
                calls.append((target, tuple(selected), apply))
                if apply:
                    # Simulate a resolver that writes installed packages and
                    # health only to the environment it was given.
                    target.mkdir(parents=True, exist_ok=True)
                    (target / "installed-example.txt").write_text("2.0.0", encoding="utf-8")
                    (target.parent / ".plugin-env-health.json").write_text(
                        '{"healthy":false,"diagnostic":"changed"}\n', encoding="utf-8")
                return {"requirements": selected, "resolved": ["example==2.0.0"],
                        "changed": apply}

            def fail_plugin_tests(target, env, args, timeout=60):
                if args[:3] == ["plugin", "consumer", "test"]:
                    cli_calls.append((dict(env), list(args)))
                    return 1, "", "intentional test failure"
                return fake_run(target, env, args, timeout)

            with patch.object(helper, "resolve_dependencies", side_effect=isolated_resolver), \
                 patch.object(helper, "run_cli", side_effect=fail_plugin_tests), \
                 patch.object(helper, "wait_host_state", side_effect=fake_state):
                report = helper.validate(store, environment, cli, package, False)

            self.assertFalse(report["ok"], report)
            self.assertIn("consumer", [args[1] for _, args in cli_calls
                                       if args[:1] == ["plugin"]])
            self.assertEqual((store / "registry.json").read_bytes(), original_registry)
            self.assertEqual(set(helper.registry(store)["plugins"]), {"existing"})
            self.assertEqual(health.read_bytes(), original_health)
            self.assertEqual((environment / "pyvenv.cfg").read_bytes(), original_environment)
            self.assertFalse((environment / "installed-example.txt").exists())
            self.assertTrue(calls)
            self.assertTrue(all(target != environment for target, _, apply in calls if apply))
            staged = [(env, args) for env, args in cli_calls
                      if args[:3] == ["plugin", "consumer", "test"]]
            self.assertEqual(len(staged), 1)
            validation_env = Path(staged[0][0]["NEURUS_PLUGIN_VALIDATION_ENV"])
            self.assertNotEqual(validation_env, environment)
            self.assertTrue(any(target == validation_env and apply for target, _, apply in calls))
            self.assertEqual(next(env["NEURUS_PLUGIN_VALIDATION_ENV"] for env, args in cli_calls
                                  if args[0] == "open"), str(validation_env))
            self.assertTrue(any(stage["name"] == "host_tests" and stage["status"] == "failed"
                                for stage in report["stages"]))

    def test_publish_provisions_shared_python_environment_under_lease_gate(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            store, environment = root / "store", self.make_environment(root)
            package = self.dependency_package(root, "consumer", python=("example==2.0.0",))
            calls: list[list[str]] = []

            def installed_version(name):
                if name == "pybind11":
                    return "2.13.0"
                raise helper.importlib.metadata.PackageNotFoundError(name)

            def fake_uv(command, **kwargs):
                calls.append(command)
                if command[1:3] == ["pip", "compile"]:
                    self.assertIn("example==2.0.0", Path(command[3]).read_text(encoding="utf-8"))
                    Path(command[command.index("-o") + 1]).write_text(
                        "pybind11==2.13.0\nexample==2.0.0\n", encoding="utf-8")
                return helper.subprocess.CompletedProcess(command, 0, "", "")

            with patch.object(helper.shutil, "which", return_value="uv"), \
                 patch.object(helper.importlib.metadata, "version", side_effect=installed_version), \
                 patch.object(helper.subprocess, "run", side_effect=fake_uv), \
                 patch.object(helper, "live_sessions", return_value=[]), \
                 patch.object(helper, "runtime_leases", side_effect=[[123], []]) as leases:
                with self.assertRaises(helper.PluginError) as error:
                    helper.install(store, environment, package)
                self.assertEqual(error.exception.code, "sessions_active")
                self.assertFalse((store / "registry.json").exists())
                result = helper.install(store, environment, package)
            self.assertTrue(result["ok"])
            self.assertTrue(result["dependencies"]["changed"])
            self.assertEqual(leases.call_count, 2)
            installs = [command for command in calls if command[1:3] == ["pip", "install"]]
            self.assertEqual(len(installs), 1)
            self.assertEqual(installs[0][installs[0].index("--python") + 1],
                             str(environment / ("Scripts/python.exe" if helper.os.name == "nt"
                                                else "bin/python")))
            self.assertIn("consumer", helper.registry(store)["plugins"])

    def test_successful_python_provision_then_package_failure_keeps_repair_marker(self) -> None:
        for failure in ("package", "registry"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                store, environment = root / "store", self.make_environment(root)
                package = self.dependency_package(root, "consumer", python=("example==2.0.0",))
                commands = []

                def uv(command, **kwargs):
                    commands.append(command)
                    if command[1:3] == ["pip", "compile"]:
                        Path(command[command.index("-o") + 1]).write_text(
                            "pybind11==2.13.0\nexample==2.0.0\n", encoding="utf-8")
                    return helper.subprocess.CompletedProcess(command, 0, "", "")

                def publication_failure(*args):
                    self.assertTrue((store / ".registry-lock").is_dir())
                    self.assertTrue((environment.parent / ".plugin-dependency-lock").is_dir())
                    raise OSError("cannot publish " + failure)

                original_write = helper.write_json_atomic

                def fail_registry(path, value):
                    if path == store / "registry.json":
                        publication_failure(path, value)
                    return original_write(path, value)

                original_package = helper.write_package
                with patch.object(helper.shutil, "which", return_value="uv"), \
                     patch.object(helper.importlib.metadata, "version", return_value="2.13.0"), \
                     patch.object(helper, "installed_versions", return_value={"pybind11": "2.13.0"}), \
                     patch.object(helper, "live_sessions", return_value=[]), \
                     patch.object(helper, "runtime_leases", return_value=[]), \
                     patch.object(helper.subprocess, "run", side_effect=uv), \
                     patch.object(helper, "write_package", side_effect=publication_failure
                                  if failure == "package" else original_package), \
                     patch.object(helper, "write_json_atomic", side_effect=fail_registry):
                    with self.assertRaisesRegex(OSError, "cannot publish " + failure):
                        helper.install(store, environment, package)
                self.assertTrue(any(command[1:3] == ["pip", "install"] for command in commands))
                self.assertTrue(any(command[1:3] == ["pip", "check"] for command in commands))
                self.assertFalse((store / "registry.json").exists())
                health = helper.read_json(environment.parent / ".plugin-env-health.json", {})
                self.assertFalse(health.get("healthy", True))
                self.assertTrue(health.get("diagnostic"))

    def test_retried_publication_keeps_unhealthy_marker_until_update_or_enable_commits(self) -> None:
        for action in ("update", "enable"):
            with self.subTest(action=action), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                store, environment = root / "store", self.make_environment(root)
                original = self.dependency_package(root / "original", "common")
                helper.install(store, environment, original)
                if action == "update":
                    candidate = self.dependency_package(root / "revision", "common", "1.1.0",
                                                        python=("example==2.0.0",))
                else:
                    helper.change(store, "common", "disable")
                    candidate = self.dependency_package(root / "revision", "common", "1.0.0",
                                                        python=("example==2.0.0",))
                    helper.install(store, environment, candidate, replacing="common",
                                   provision=False)
                before = (store / "registry.json").read_bytes()
                health_path = environment.parent / ".plugin-env-health.json"
                versions = {"pybind11": "2.13.0"}
                commands = []
                writes = []
                original_write = helper.write_json_atomic

                def uv(command, **kwargs):
                    commands.append(command)
                    if command[1:3] == ["pip", "compile"]:
                        Path(command[command.index("-o") + 1]).write_text(
                            "pybind11==2.13.0\nexample==2.0.0\n", encoding="utf-8")
                    if command[1:3] == ["pip", "install"]:
                        versions["example"] = "2.0.0"
                    return helper.subprocess.CompletedProcess(command, 0, "", "")

                def fail_registry(path, value):
                    if path == store / "registry.json":
                        self.assertTrue((environment.parent / ".plugin-dependency-lock").is_dir())
                        writes.append(helper.read_json(health_path, {}))
                        if len(writes) <= 2:
                            raise OSError("registry publication failed")
                    return original_write(path, value)

                def publish():
                    if action == "update":
                        return helper.install(store, environment, candidate, replacing="common")
                    return helper.change(store, "common", "enable", environment)

                with patch.object(helper.shutil, "which", return_value="uv"), \
                     patch.object(helper.importlib.metadata, "version", return_value="2.13.0"), \
                     patch.object(helper, "installed_versions", side_effect=lambda _: dict(versions)), \
                     patch.object(helper, "live_sessions", return_value=[]), \
                     patch.object(helper, "runtime_leases", return_value=[]), \
                     patch.object(helper.subprocess, "run", side_effect=uv), \
                     patch.object(helper, "write_json_atomic", side_effect=fail_registry):
                    for attempt in range(2):
                        with self.subTest(attempt=attempt), self.assertRaisesRegex(
                                OSError, "registry publication failed"):
                            publish()
                        self.assertEqual((store / "registry.json").read_bytes(), before)
                        self.assertFalse(helper.read_json(health_path, {}).get("healthy", True))
                        self.assertTrue(helper.read_json(health_path, {}).get("diagnostic"))
                    result = publish()
                self.assertTrue(result["ok"])
                self.assertEqual(len(writes), 3)
                self.assertTrue(all(not marker.get("healthy", True) for marker in writes))
                self.assertEqual(sum(command[1:3] == ["pip", "install"] for command in commands), 1)
                self.assertTrue(helper.read_json(health_path, {}).get("healthy"))
                self.assertNotEqual((store / "registry.json").read_bytes(), before)
                record = helper.registry(store)["plugins"]["common"]
                self.assertTrue(record["enabled"])
                if action == "update":
                    self.assertEqual(record["manifest"]["version"], "1.1.0")

    def test_failed_queued_update_retains_old_active_provider_and_job(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_validation_package(root, "common", mode="host")
            store, environment = root / "store", root / "env"
            helper.install(store, environment, package)
            old_root = helper.installed_package_root(store, "common")
            (package / "pyproject.toml").write_text(
                (package / "pyproject.toml").read_text(encoding="utf-8").replace(
                    'version = "1.0.0"', 'version = "1.1.0"'), encoding="utf-8")
            helper.schedule(store, "update", "common", str(package))
            queued = (store / "registry.json").read_bytes()
            with patch.object(helper, "validate_for_lifecycle", side_effect=helper.PluginError(
                "validation_failed", "candidate tests failed")):
                result = helper.apply_pending(store, environment, root / "neurus")
            self.assertFalse(result["ok"])
            self.assertEqual(result["code"], "validation_failed")
            self.assertEqual((store / "registry.json").read_bytes(), queued)
            self.assertEqual(helper.registry(store)["plugins"]["common"]["manifest"]["version"], "1.0.0")
            self.assertTrue(helper.registry(store)["plugins"]["common"]["enabled"])
            self.assertTrue(helper.snapshot(store)["plugins"][0]["active_enabled"])
            self.assertTrue(old_root.is_dir())
            self.assertTrue(list((store / ".pending").glob("job-*/request.json")))

    def test_empty_requirements_sync_repairs_health_or_reports_failure(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            store, environment = root / "store", self.make_environment(root)
            helper.install(store, environment, self.dependency_package(root, "common"))
            health = environment.parent / ".plugin-env-health.json"
            health.write_text('{"healthy":false,"diagnostic":"interrupted"}', encoding="utf-8")
            args = ["helper", "--store", str(store), "--environment", str(environment),
                    "--cli", str(root / "neurus"), "sync"]
            checks = []

            def check_environment(command, **kwargs):
                checks.append(command)
                return helper.subprocess.CompletedProcess(command, 0, "", "")

            with patch.object(sys, "argv", args), \
                 patch.object(helper.shutil, "which", return_value="uv"), \
                 patch.object(helper.subprocess, "run", side_effect=check_environment):
                try:
                    result = helper.main()
                except helper.PluginError as error:
                    self.assertFalse(helper.read_json(health, {}).get("healthy", True))
                else:
                    if result["ok"]:
                        self.assertTrue(any(command[1:3] == ["pip", "check"]
                                            for command in checks),
                                        "Empty-requirements sync needs a host consistency check")
                        self.assertTrue(helper.read_json(health, {}).get("healthy"))
                    else:
                        self.assertFalse(helper.read_json(health, {}).get("healthy", True))

    def test_direct_and_pending_sync_hold_registry_before_dependency_lock(self) -> None:
        for queued in (False, True):
            with self.subTest(queued=queued), tempfile.TemporaryDirectory() as temporary:
                # main() resolves CLI paths; use the same canonical spelling
                # for lock-order assertions (macOS aliases /var to /private/var).
                root = Path(temporary).resolve()
                store, environment = root / "store", self.make_environment(root)
                helper.install(store, environment, self.dependency_package(
                    root / "initial", "common", python=("example==1",)), provision=False)
                if queued:
                    helper.schedule(store, "sync", "", "")
                writer_attempting = threading.Event()
                writer_done = threading.Event()
                start_writer = threading.Event()
                selected = []
                lock_order = []
                original_registry = helper.registry
                original_requirements = helper.requirements
                original_lock = helper.directory_lock

                @contextlib.contextmanager
                def trace_lock(path):
                    if path == environment.parent / ".plugin-dependency-lock":
                        self.assertTrue((store / ".registry-lock").is_dir(),
                                        "Acquire registry lock before dependency lock")
                    with original_lock(path):
                        if path in (store / ".registry-lock",
                                    environment.parent / ".plugin-dependency-lock"):
                            lock_order.append(path)
                        yield

                def writer():
                    if not start_writer.wait(5):
                        return
                    writer_attempting.set()
                    with original_lock(store / ".registry-lock"):
                        data = original_registry(store)
                        data["plugins"]["common"]["manifest"]["dependencies"] = ["example==2"]
                        data["generation"] += 1
                        helper.write_json_atomic(store / "registry.json", data)
                    writer_done.set()

                thread = threading.Thread(target=writer)
                thread.start()

                def observe_requirements(data, *args, **kwargs):
                    self.assertTrue((store / ".registry-lock").is_dir(),
                                    "Registry snapshot must be read under its lock")
                    start_writer.set()
                    self.assertTrue(writer_attempting.wait(5))
                    return original_requirements(data, *args, **kwargs)

                def observe_resolver(target, requirements, apply, **kwargs):
                    self.assertTrue((store / ".registry-lock").is_dir())
                    self.assertTrue((environment.parent / ".plugin-dependency-lock").is_dir())
                    self.assertFalse(writer_done.is_set(),
                                     "Concurrent registry writer overtook the dependency snapshot")
                    selected.extend(requirements)
                    return {"requirements": requirements, "resolved": [], "changed": False}

                args = ["helper", "--store", str(store), "--environment", str(environment),
                        "--cli", str(root / "neurus"), "sync"]
                try:
                    with patch.object(helper, "requirements", side_effect=observe_requirements), \
                         patch.object(helper, "resolve_dependencies", side_effect=observe_resolver), \
                         patch.object(helper, "directory_lock", side_effect=trace_lock), \
                         patch.object(sys, "argv", args):
                        result = (helper.apply_pending(store, environment, root / "neurus")
                                  if queued else helper.main())
                    self.assertTrue(result["ok"], result)
                    self.assertIn("example==1", selected)
                    self.assertEqual(lock_order[:2], [store / ".registry-lock",
                                                       environment.parent / ".plugin-dependency-lock"])
                finally:
                    start_writer.set()
                    thread.join(timeout=5)
                self.assertFalse(thread.is_alive(), "Concurrent writer must finish after sync")
                self.assertTrue(writer_done.is_set())
                self.assertEqual(helper.registry(store)["plugins"]["common"]["manifest"]
                                 ["dependencies"], ["example==2"])

    def test_disabled_provider_update_validates_enabled_staged_but_publishes_disabled(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            store, environment = root / "store", self.make_environment(root)
            initial = self.make_validation_package(root / "initial", "common", mode="host")
            helper.install(store, environment, initial)
            helper.change(store, "common", "disable")
            update = self.make_validation_package(root / "revision", "common", "1.1.0", "host")
            manifest = update / "pyproject.toml"
            manifest.write_text(manifest.read_text(encoding="utf-8").replace(
                'version = "1.1.0"', 'version = "1.1.0"\ndependencies = ["example==2"]'),
                encoding="utf-8")
            cli = root / "neurus"
            cli.write_bytes(b"")
            calls = []
            fake_run, fake_state = self.validation_cli_calls(store, calls)
            staged_enabled = []

            def observe_cli(target, env, args, timeout=60):
                if args[0] == "open":
                    staged_enabled.append(helper.registry(Path(env["NEURUS_PLUGIN_ROOT"]))
                                          ["plugins"]["common"]["enabled"])
                return fake_run(target, env, args, timeout)

            with patch.object(helper, "resolve_dependencies", return_value={
                "requirements": ["example==2"], "resolved": [], "changed": True}), \
                 patch.object(helper, "run_cli", side_effect=observe_cli), \
                 patch.object(helper, "wait_host_state", side_effect=fake_state):
                report = helper.validate(store, environment, cli, update, False)
            self.assertTrue(report["ok"], report)
            self.assertEqual(staged_enabled, [True])
            with patch.object(helper, "resolve_dependencies", side_effect=AssertionError(
                    "disabled update must not provision shared requirements")):
                helper.install(store, environment, update, replacing="common")
            self.assertFalse(helper.registry(store)["plugins"]["common"]["enabled"])

    def test_provider_update_runs_transitive_dependent_cases_and_tests(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            store, environment = root / "store", root / "env"
            common = self.make_validation_package(root / "initial", "common", mode="host")
            middle = self.dependency_package(root, "middle", providers={"common": ">=1,<2"})
            consumer = self.make_validation_package(root / "consumer_package", "consumer", "1.0.0",
                                                    "unit", {"middle": ">=1,<2"})
            manifest = consumer / "pyproject.toml"
            manifest.write_text(manifest.read_text(encoding="utf-8") +
                '\n[[tool.neurus.plugin.commands]]\nid = "probe"\nentry = "tools:run"\n' +
                '\n[[tool.neurus.plugin.validation.cases]]\nkind = "command"\n'
                'id = "probe"\nexpected-status = "success"\n', encoding="utf-8")
            module = consumer / "res" / "python" / "tools.py"
            module.parent.mkdir(parents=True)
            module.write_text("def run(ctx, argv): return True\n", encoding="utf-8")
            for package in (common, middle, consumer):
                helper.install(store, environment, package)
            update = self.make_validation_package(root / "revision", "common", "1.1.0", "host")
            cli = root / "neurus"
            cli.write_bytes(b"")
            real_registry = (store / "registry.json").read_bytes()
            calls = []
            fake_run, fake_state = self.validation_cli_calls(store, calls)

            def reject_broken_consumer(target, env, args, timeout=60):
                if args[:3] in (["plugin", "consumer", "test"], ["plugin", "consumer", "probe"]):
                    calls.append((dict(env), list(args)))
                    return 1, "", "consumer API break"
                return fake_run(target, env, args, timeout)

            with patch.object(helper, "run_cli", side_effect=reject_broken_consumer), \
                 patch.object(helper, "wait_host_state", side_effect=fake_state):
                report = helper.validate(store, environment, cli, update, False)
            self.assertFalse(report["ok"], report)
            self.assertIn("consumer", [args[1] for _, args in calls if args[:1] == ["plugin"]])
            self.assertTrue(any(args[:3] == ["plugin", "consumer", "probe"] for _, args in calls),
                            "Dependent validation cases must run, not just dependent tests")
            self.assertTrue(any(args[:3] == ["plugin", "consumer", "test"] for _, args in calls),
                            "Dependent test suite must run, not just catalog discovery")
            self.assertTrue(any(stage["status"] == "failed" for stage in report["stages"]),
                            report)
            self.assertEqual((store / "registry.json").read_bytes(), real_registry)

    def test_custom_tests_root_and_relative_provider_import_need_declaration(self) -> None:
        for root_name in ("quality", "tests"):
            with self.subTest(root=root_name), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                package = self.dependency_package(root, "consumer")
                manifest = package / "pyproject.toml"
                manifest.write_text(manifest.read_text(encoding="utf-8") +
                                    f'\n[tool.neurus.plugin.tests]\npath = "{root_name}"\n'
                                    'mode = "unit"\n', encoding="utf-8")
                suite = package / root_name
                suite.mkdir()
                (suite / "test_import.py").write_text(
                    'from ..common import tools\nimport unittest\n'
                    'class Smoke(unittest.TestCase):\n'
                    '    def test_ok(self): self.assertTrue(True)\n', encoding="utf-8")
                files, digest = helper.package_files(package)
                with self.assertRaises(helper.PluginError) as error:
                    helper.normalized_manifest(files, digest)
                self.assertEqual(error.exception.code, "undeclared_provider")
                self.assertIn("common", str(error.exception))
                manifest.write_text(manifest.read_text(encoding="utf-8") +
                                    '\n[tool.neurus.plugin.dependencies]\ncommon = ">=1,<2"\n',
                                    encoding="utf-8")
                files, digest = helper.package_files(package)
                self.assertEqual(helper.normalized_manifest(files, digest)
                                 ["provider_dependencies"], {"common": ">=1,<2"})

    def test_host_tests_relative_own_module_is_not_sibling_provider(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            package = self.make_validation_package(root, "consumer", mode="host")
            module = package / "res" / "python" / "tools.py"
            module.parent.mkdir(parents=True, exist_ok=True)
            module.write_text("def grade(): return True\n", encoding="utf-8")
            test_file = package / "tests" / "test_tools.py"
            test_file.write_text("from ..tools import grade\n"
                                 "import unittest\n"
                                 "class Smoke(unittest.TestCase):\n"
                                 "    def test_grade(self): self.assertTrue(grade())\n",
                                 encoding="utf-8")
            files, digest = helper.package_files(package)
            manifest = helper.normalized_manifest(files, digest)
            self.assertEqual(manifest["python_provider_imports"], [])
            self.assertEqual(manifest["provider_dependencies"], {})
            test_file.write_text("from ..tools import grade\n"
                                 "from ...common import tools\n"
                                 "import unittest\n"
                                 "class Smoke(unittest.TestCase):\n"
                                 "    def test_grade(self): self.assertTrue(grade())\n",
                                 encoding="utf-8")
            files, digest = helper.package_files(package)
            with self.assertRaises(helper.PluginError) as error:
                helper.normalized_manifest(files, digest)
            self.assertEqual(error.exception.code, "undeclared_provider")
            self.assertIn("common", str(error.exception))
            manifest_path = package / "pyproject.toml"
            manifest_path.write_text(manifest_path.read_text(encoding="utf-8") +
                                     '\n[tool.neurus.plugin.dependencies]\ncommon = ">=1,<2"\n',
                                     encoding="utf-8")
            files, digest = helper.package_files(package)
            self.assertEqual(helper.normalized_manifest(files, digest)
                             ["provider_dependencies"], {"common": ">=1,<2"})

    def test_provider_versions_and_constraints_reject_suffixes_and_large_components(self) -> None:
        huge = str(2**31)
        for version in ("1.0rc1", "1.0+build", "1.0.post1", f"{huge}.0", f"1.{huge}"):
            with self.subTest(version=version), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                package = self.dependency_package(root, "common", version)
                files, digest = helper.package_files(package)
                with self.assertRaises(helper.PluginError) as error:
                    helper.normalized_manifest(files, digest)
                self.assertEqual(error.exception.code, "invalid_manifest")
        for constraint in (">=1.0rc1", "==1.0+build", "<1.0.post1",
                           f">={huge}", f"<1.{huge}"):
            with self.subTest(constraint=constraint), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                package = self.dependency_package(root, "consumer",
                                                  providers={"common": constraint})
                files, digest = helper.package_files(package)
                with self.assertRaises(helper.PluginError) as error:
                    helper.normalized_manifest(files, digest)
                self.assertEqual(error.exception.code, "invalid_manifest")

    def test_satisfied_dependencies_with_lease_never_install(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            environment = self.make_environment(Path(temporary))
            for name, version in (("pybind11", "2.13.0"), ("example", "1.0.0")):
                info = environment / "Lib" / "site-packages" / f"{name}-{version}.dist-info"
                info.mkdir(parents=True)
                (info / "METADATA").write_text(f"Name: {name}\nVersion: {version}\n", encoding="utf-8")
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
