#!/usr/bin/env python3
"""Regression checks for the dependency-free layer-isolation CI gate."""

import contextlib
import io
from pathlib import Path
import tempfile
import unittest

import check_layer_boundaries as checker


class LayerBoundariesTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="neurus-layer-check-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name) / "src"
        original_root = checker.SOURCE_ROOT
        self.addCleanup(setattr, checker, "SOURCE_ROOT", original_root)
        checker.SOURCE_ROOT = self.root
        self.write("platform/NativeWindow.hpp", "using NativeWindowHandle = void*;\n")
        self.write("platform/PlatformSurface.hpp", "#include <vulkan/vulkan_raii.hpp>\n")

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def check(self, text, layer="ui"):
        self.write(layer + "/Consumer.hpp", text)
        output = io.StringIO()
        errors = io.StringIO()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
            result = checker.main()
        return result, errors.getvalue()

    def test_ui_native_handle_stays_vulkan_free(self):
        result, errors = self.check('#include "platform/NativeWindow.hpp"\n')
        self.assertEqual(result, 0, errors)

    def test_plugin_lifecycle_is_cpu_only_and_independent_of_editor(self):
        self.write("editor/Editor.hpp", "// concrete Editor\n")
        for header in ['"editor/Editor.hpp"', '<QWidget>', '<vulkan/vulkan.hpp>']:
            with self.subTest(header=header):
                result, errors = self.check(f'#include {header}\n', "plugin")
                self.assertEqual(result, 1)
                self.assertIn("plugin must", errors)

    def test_ui_qt_includes_are_allowed(self):
        result, errors = self.check("#include <QWidget>\n")
        self.assertEqual(result, 0, errors)

    def test_ui_vulkan_include_is_rejected(self):
        result, errors = self.check("#include <vulkan/vulkan_raii.hpp>\n")
        self.assertEqual(result, 1)
        self.assertIn("src/ui/Consumer.hpp:1: ui must remain Vulkan-free", errors)

    def test_ui_surface_api_is_rejected_for_all_include_spellings(self):
        for header in ["platform/PlatformSurface.hpp", "../platform/PlatformSurface.hpp", "PlatformSurface.hpp"]:
            with self.subTest(header=header):
                result, errors = self.check('#include "' + header + '"\n')
                self.assertEqual(result, 1)
                self.assertIn("ui must remain Vulkan-free", errors)

    def test_cpu_surface_api_is_rejected(self):
        result, errors = self.check('#include "platform/PlatformSurface.hpp"\n', "editor")
        self.assertEqual(result, 1)
        self.assertIn("editor must remain Vulkan-free", errors)

    def test_renderer_surface_api_is_allowed(self):
        result, errors = self.check('#include "platform/PlatformSurface.hpp"\n', "render")
        self.assertEqual(result, 0, errors)

    def test_editor_qt_include_is_rejected(self):
        result, errors = self.check("#include <QWidget>\n", "editor")
        self.assertEqual(result, 1)
        self.assertIn("editor must remain Qt-free", errors)

    def test_only_operations_include_the_replay_context(self):
        self.write("editor/operations/OperationContext.hpp", "// replay API\n")
        for layer in ["editor/controllers", "app"]:
            for header in ["editor/operations/OperationContext.hpp", "OperationContext.hpp"]:
                with self.subTest(layer=layer, header=header):
                    result, errors = self.check(f'#include "{header}"\n', layer)
                    self.assertEqual(result, 1)
                    self.assertIn(f"src/{layer}/Consumer.hpp:1:", errors)
                    self.assertIn("operation replay belongs to editor/operations", errors)

    def test_operation_implementation_can_include_its_local_context(self):
        self.write("editor/operations/OperationContext.hpp", "// replay API\n")
        result, errors = self.check('#include "OperationContext.hpp"\n', "editor/operations")
        self.assertEqual(result, 0, errors)

    def test_controller_can_submit_history_or_call_an_unrelated_apply(self):
        result, errors = self.check(
            '#include "editor/operations/IOperationSink.hpp"\n'
            '#include "editor/operations/GraphOperations.hpp"\n'
            'void Update(Filter& filter) { filter.Apply(); }\n',
            "editor/controllers")
        self.assertEqual(result, 0, errors)

    def test_controller_uses_operation_sink_instead_of_concrete_manager(self):
        self.write("editor/operations/OperationManager.hpp", "// history owner\n")
        for header in ['"editor/operations/OperationManager.hpp"', '"../operations/OperationManager.hpp"',
                       '<OperationManager.hpp>']:
            with self.subTest(header=header):
                result, errors = self.check(f'#include {header}\n', "editor/controllers")
                self.assertEqual(result, 1)
                self.assertIn("src/editor/controllers/Consumer.hpp:1: controllers record history through IOperationSink", errors)

    def test_forbidden_layer_include_is_rejected(self):
        result, errors = self.check('#include "editor/Editor.hpp"\n', "render")
        self.assertEqual(result, 1)
        self.assertIn("render must not include editor internals", errors)

    def test_shader_data_cannot_include_graph_policy(self):
        self.write("asset/data/render_graph/CPUPorts.hpp", "// graph contracts\n")
        for source in ["asset/data/shader/ShaderInterface.cpp", "asset/data/ShaderData.cpp"]:
            for header in ["asset/data/render_graph/CPUPorts.hpp", "CPUPorts.hpp",
                           "asset/data/RenderGraphData.hpp"]:
                with self.subTest(source=source, header=header):
                    self.write(source, f'#include "{header}"\n')
                    result, errors = self.check("", "asset/data")
                    self.assertEqual(result, 1)
                    self.assertIn("shader reflection must not depend on render graph policy", errors)
                    self.write(source, "")

    def test_graph_policy_can_consume_shader_reflection(self):
        result, errors = self.check('#include "asset/data/shader/ShaderInterface.hpp"\n',
                                    "asset/data/render_graph")
        self.assertEqual(result, 0, errors)

    def test_history_manager_rejects_domain_dependencies(self):
        self.write("editor/operations/GraphOperations.hpp", "// graph edit\n")
        for header in ["editor/operations/GraphOperations.hpp", "GraphOperations.hpp",
                       "editor/operations/ShaderEditOperations.hpp", "editor/events/GraphEvents.hpp",
                        "editor/controllers/GraphEditController.hpp", "asset/data/RenderGraphData.hpp"]:
            with self.subTest(header=header):
                self.write("editor/operations/OperationManager.cpp", f'#include "{header}"\n')
                result, errors = self.check("", "editor/operations")
                self.assertEqual(result, 1)
                self.assertIn("OperationManager must depend only on generic history and replay contracts", errors)

    def test_history_manager_can_use_generic_lifecycle_and_record_contracts(self):
        self.write("editor/operations/OperationManager.cpp",
                   '#include "editor/operations/Operation.hpp"\n'
                   '#include "editor/operations/ScriptOperations.hpp"\n'
                   '#include "editor/events/OperationEvents.hpp"\n')
        result, errors = self.check("", "editor/operations")
        self.assertEqual(result, 0, errors)

    def test_editor_wires_graph_controller_without_owning_graph_policy(self):
        for policy in ["ValidateCPUGraph(graph, ports);", "ValidatePassShader(kind, shader, catalog);",
                       "events.Emit(editor::event::GraphFlushRequested{});",
                       "events.Subscribe<editor::event::OperationCommitRequested>(handler);",
                       "GraphEditCoordinator coordinator;"]:
            with self.subTest(policy=policy):
                self.write("editor/Editor.cpp", f"void Wire() {{ {policy} }}\n")
                result, errors = self.check("", "editor")
                self.assertEqual(result, 1)
                self.assertIn("graph edit policy belongs to GraphEditController", errors)

        self.write("editor/Editor.cpp",
                   '#include "editor/controllers/GraphEditController.hpp"\n'
                   'void Wire() { ed_graphEdits = std::make_unique<GraphEditController>(ed_ctx); }\n')
        result, errors = self.check("", "editor")
        self.assertEqual(result, 0, errors)

    def test_ui_and_script_can_use_their_editor_contracts(self):
        self.write("editor/events/SceneEvents.hpp", "// event values\n")
        for layer, extra in [("ui", "editor/operations/HistoryView.hpp"),
                             ("ui", "editor/contexts/RenderGraphView.hpp"),
                             ("ui", "editor/contexts/ShaderEditorView.hpp"),
                             ("ui", "editor/events/GraphEvents.hpp"),
                             ("script", "editor/events/GraphEvents.hpp"),
                             ("script", "editor/events/IEventQueue.hpp")]:
            with self.subTest(layer=layer):
                self.write(extra, "// public contract\n")
                result, errors = self.check(f'#include <SceneEvents.hpp>\n#include "../{extra}"\n', layer)
                self.assertEqual(result, 0, errors)

    def test_ui_and_script_reject_editor_internals_across_include_spellings(self):
        self.write("editor/Editor.hpp", "// editor implementation\n")
        for layer in ["ui", "script"]:
            for header in ['"editor/Editor.hpp"', '"../editor/Editor.hpp"', '<Editor.hpp>',
                           '"editor/events/EventBus.hpp"', '"editor/controllers/ControllerContext.hpp"']:
                with self.subTest(layer=layer, header=header):
                    result, errors = self.check(f'#include {header}\n', layer)
                    self.assertEqual(result, 1)
                    self.assertIn(f"src/{layer}/Consumer.hpp:1: {layer} must use a public Editor contract", errors)

    def test_contracts_are_specific_to_the_consumer_and_full_header_path(self):
        for layer, header in [("ui", "editor/events/IEventQueue.hpp"),
                              ("script", "editor/operations/HistoryView.hpp"),
                              ("ui", "editor/controllers/SceneEvents.hpp")]:
            with self.subTest(layer=layer, header=header):
                result, errors = self.check(f'#include "{header}"\n', layer)
                self.assertEqual(result, 1)
                self.assertIn("must use a public Editor contract", errors)

    def test_application_wires_components_in_one_direction(self):
        self.write("app/Application.hpp", '#include "editor/Editor.hpp"\n#include "render/RenderThread.hpp"\n')
        result, errors = self.check('#include "app/Application.hpp"\n', "app")
        self.assertEqual(result, 0, errors)
        for layer in ["ui", "platform"]:
            with self.subTest(layer=layer):
                result, errors = self.check('#include "Application.hpp"\n', layer)
                self.assertEqual(result, 1)
                self.assertIn(f"{layer} must not include app internals", errors)

    def test_neural_uses_script_runtime_contract_and_render_api_only(self):
        self.write("script/PythonRuntime.hpp", "// runtime contract\n")
        self.write("script/ScriptEngine.hpp", "// script internals\n")
        self.write("render_api/NeuralPassExecutor.hpp", "// render contract\n")
        self.write("render/RenderCache.hpp", "// render internals\n")
        result, errors = self.check(
            '#include "script/PythonRuntime.hpp"\n#include "render_api/NeuralPassExecutor.hpp"\n', "neural")
        self.assertEqual(result, 0, errors)
        result, errors = self.check('#include "script/ScriptEngine.hpp"\n', "neural")
        self.assertEqual(result, 1)
        self.assertIn("neural must use the public Python runtime contract", errors)
        result, errors = self.check('#include "render/RenderCache.hpp"\n', "neural")
        self.assertEqual(result, 1)
        self.assertIn("neural must not include render internals", errors)

    def test_commented_include_is_ignored_and_lines_are_preserved(self):
        result, errors = self.check('// #include <QWidget>\n/* #include <vulkan/vulkan.hpp> */\n')
        self.assertEqual(result, 0, errors)
        result, errors = self.check('// comment\n#include <vulkan/vulkan.hpp>\n')
        self.assertEqual(result, 1)
        self.assertIn("Consumer.hpp:2:", errors)


if __name__ == "__main__":
    unittest.main()
