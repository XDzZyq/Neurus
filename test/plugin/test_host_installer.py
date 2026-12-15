"""Package validation regression cases for the host-owned installer helper."""

from __future__ import annotations

import builtins
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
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
            package = self.make_package(Path(temporary), LIBRARY_MANIFEST)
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
